#include "WindowCatalog.h"
#include "Profile.h"
#include "WindowActivationPolicy.h"

#include <ShObjIdl.h>
#include <Shellapi.h>
#include <appmodel.h>
#include <dwmapi.h>
#include <propkey.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <vector>

#include <winver.h>

namespace {

constexpr wchar_t kAppsFolderPrefix[] = L"shell:AppsFolder\\";
constexpr size_t kMaximumPathLength = 32768;

bool EqualInsensitive(const std::wstring& left, const std::wstring& right) {
    return left.size() == right.size() && _wcsicmp(left.c_str(), right.c_str()) == 0;
}

std::wstring FileNameWithoutExtension(const std::wstring& path) {
    const std::filesystem::path file(path);
    return file.stem().wstring();
}

bool IsPictureInPictureWindow(HWND window, const std::wstring& title) {
    const LONG_PTR extendedStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
    const bool isTopmost = (extendedStyle & WS_EX_TOPMOST) != 0;
    return window_activation_policy::IsPictureInPictureWindow(title, isTopmost);
}

bool IsWindowProcessElevated(HWND window) noexcept {
    if (window == nullptr) {
        return false;
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId == 0) {
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    HANDLE token = nullptr;
    bool elevated = false;
    if (OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE) {
        TOKEN_ELEVATION elevation{};
        DWORD returned = 0;
        if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation),
                &returned) != FALSE) {
            elevated = elevation.TokenIsElevated != 0;
        }
        CloseHandle(token);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        elevated = true;
    }
    CloseHandle(process);
    return elevated;
}

bool ResolveAppExecLink(const std::wstring& path,
    window_activation_policy::AppExecLinkInfo& info) {
    info = {};
    if (path.empty()) {
        return false;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        return false;
    }
    HANDLE file = CreateFileW(path.c_str(), 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::array<uint8_t, 4096> buffer{};
    DWORD bytesReturned = 0;
    const BOOL ok = DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, nullptr, 0, buffer.data(),
        static_cast<DWORD>(buffer.size()), &bytesReturned, nullptr);
    CloseHandle(file);
    if (ok == FALSE || bytesReturned < 12U) {
        return false;
    }
    return window_activation_policy::ParseAppExecLinkPayload(
        std::span<const uint8_t>(buffer.data(), bytesReturned), info);
}

bool EndsWithInsensitive(const std::wstring& value, std::wstring_view suffix) {
    if (value.size() < suffix.size()) {
        return false;
    }
    return _wcsnicmp(value.c_str() + (value.size() - suffix.size()), suffix.data(), suffix.size()) == 0;
}

bool ContainsInsensitive(const std::wstring& haystack, const std::wstring& needle) {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }

    for (size_t index = 0; index + needle.size() <= haystack.size(); ++index) {
        if (_wcsnicmp(haystack.c_str() + index, needle.c_str(), needle.size()) == 0) {
            return true;
        }
    }
    return false;
}

bool PathMatchesPackageFamily(const std::wstring& normalizedPath,
    const std::wstring& packageFamily) {
    if (packageFamily.empty()) {
        return false;
    }

    const size_t underscore = packageFamily.rfind(L'_');
    if (underscore == std::wstring::npos || underscore + 1 >= packageFamily.size()) {
        return ContainsInsensitive(normalizedPath, packageFamily);
    }

    const std::wstring packageName = packageFamily.substr(0, underscore);
    const std::wstring publisherId = packageFamily.substr(underscore + 1);
    return ContainsInsensitive(normalizedPath, packageName) &&
        ContainsInsensitive(normalizedPath, publisherId);
}

bool AumidMatchesPackageFamily(const std::wstring& aumid, const std::wstring& packageFamily) {
    if (aumid.empty() || packageFamily.empty()) {
        return false;
    }
    if (EqualInsensitive(aumid, packageFamily)) {
        return true;
    }

    const size_t bang = aumid.find(L'!');
    const std::wstring aumidFamily = bang == std::wstring::npos ? aumid : aumid.substr(0, bang);
    return EqualInsensitive(aumidFamily, packageFamily);
}

class ComApartment {
public:
    ComApartment()
        : m_result(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {
    }

    ~ComApartment() {
        if (m_result == S_OK) {
            CoUninitialize();
        }
    }

    [[nodiscard]] bool CanUse() const noexcept {
        return SUCCEEDED(m_result) || m_result == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT m_result = E_FAIL;
};

bool IsExistingFile(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

uint64_t PathMetadataStamp(const std::wstring& path) noexcept {
    if (path.empty()) {
        return 0;
    }
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) == FALSE) {
        return 1ULL;
    }
    const uint64_t writeTime =
        (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32U) |
        data.ftLastWriteTime.dwLowDateTime;
    const uint64_t size =
        (static_cast<uint64_t>(data.nFileSizeHigh) << 32U) | data.nFileSizeLow;
    return (writeTime * 1099511628211ULL) ^ (size + 0x9e3779b97f4a7c15ULL) ^
        static_cast<uint64_t>(data.dwFileAttributes);
}

std::wstring StripExtendedPathPrefix(std::wstring path) {
    constexpr std::wstring_view kLongPathPrefix = L"\\\\?\\";
    if (path.size() >= kLongPathPrefix.size() &&
        EqualInsensitive(path.substr(0, kLongPathPrefix.size()), std::wstring(kLongPathPrefix))) {
        if (path.size() >= kLongPathPrefix.size() + 4 &&
            EqualInsensitive(path.substr(kLongPathPrefix.size(), 4), L"UNC\\")) {
            return L"\\\\" + path.substr(kLongPathPrefix.size() + 4);
        }
        return path.substr(kLongPathPrefix.size());
    }
    return path;
}

bool IsAumidCharacter(wchar_t character) {
    return std::iswalnum(character) != 0 || character == L'.' || character == L'_' ||
        character == L'-' || character == L'!';
}

bool IsAppsFolderTarget(const std::wstring& target) {
    return target.size() > std::size(kAppsFolderPrefix) - 1 &&
        EqualInsensitive(target.substr(0, std::size(kAppsFolderPrefix) - 1),
            std::wstring(kAppsFolderPrefix, std::size(kAppsFolderPrefix) - 1)) &&
        target.find(L'!') != std::wstring::npos;
}

std::wstring ExtractAppsFolderFromText(const std::wstring& text) {
    const std::wstring lower = [&text]() {
        std::wstring value(text);
        std::transform(value.begin(), value.end(), value.begin(), [](wchar_t character) {
            return static_cast<wchar_t>(std::towlower(character));
        });
        return value;
    }();
    const std::wstring_view prefix(kAppsFolderPrefix, std::size(kAppsFolderPrefix) - 1);
    const size_t position = lower.find(prefix);
    if (position == std::wstring::npos) {
        return {};
    }

    const size_t start = position + prefix.size();
    size_t end = start;
    while (end < text.size() && IsAumidCharacter(text[end])) {
        ++end;
    }
    if (end <= start) {
        return {};
    }

    const std::wstring target = std::wstring(kAppsFolderPrefix) + text.substr(start, end - start);
    return IsAppsFolderTarget(target) ? target : std::wstring{};
}

std::wstring AppsFolderAumid(const std::wstring& target) {
    if (!IsAppsFolderTarget(target)) {
        return {};
    }
    return target.substr(std::size(kAppsFolderPrefix) - 1);
}

std::wstring ExtractProcessStartArgument(const std::wstring& arguments) {
    std::wstring lowercase(arguments);
    std::transform(lowercase.begin(), lowercase.end(), lowercase.begin(), [](wchar_t character) {
        return static_cast<wchar_t>(std::towlower(character));
    });

    constexpr std::wstring_view token = L"--processstart";
    const size_t position = lowercase.find(token);
    if (position == std::wstring::npos) {
        return {};
    }

    size_t start = position + token.size();
    while (start < arguments.size() && std::iswspace(arguments[start]) != 0) {
        ++start;
    }
    if (start >= arguments.size()) {
        return {};
    }

    size_t end = start;
    while (end < arguments.size() && std::iswspace(arguments[end]) == 0) {
        ++end;
    }
    return arguments.substr(start, end - start);
}

std::wstring CombinePath(const std::wstring& directory, const std::wstring& fileName) {
    if (directory.empty()) {
        return fileName;
    }
    if (directory.back() == L'\\' || directory.back() == L'/') {
        return directory + fileName;
    }
    return directory + L"\\" + fileName;
}

void AppendCandidatePath(std::vector<std::wstring>& candidates, const std::wstring& candidate) {
    if (candidate.empty()) {
        return;
    }
    for (const std::wstring& existing : candidates) {
        if (EqualInsensitive(existing, candidate)) {
            return;
        }
    }
    candidates.push_back(candidate);
}

std::wstring FindProcessStartInSiblingAppFolders(const std::wstring& anchorDirectory,
    const std::wstring& processStart) {
    if (anchorDirectory.empty() || processStart.empty()) {
        return {};
    }

    const std::filesystem::path parent = std::filesystem::path(anchorDirectory).parent_path();
    if (parent.empty() || !std::filesystem::is_directory(parent)) {
        return {};
    }

    std::filesystem::path bestPath;
    std::filesystem::file_time_type bestTime{};
    bool found = false;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(parent)) {
        if (!entry.is_directory()) {
            continue;
        }
        const std::wstring folderName = entry.path().filename().wstring();
        if (folderName.size() < 4 || !EqualInsensitive(folderName.substr(0, 4), L"app-")) {
            continue;
        }
        const std::filesystem::path candidate = entry.path() / processStart;
        if (!IsExistingFile(candidate.wstring())) {
            continue;
        }
        const std::filesystem::file_time_type writeTime = entry.last_write_time();
        if (!found || writeTime > bestTime) {
            bestPath = candidate;
            bestTime = writeTime;
            found = true;
        }
    }

    return found ? bestPath.wstring() : std::wstring{};
}

void AppendProcessStartCandidates(std::vector<std::wstring>& candidates, const PinnedApp& app) {
    const std::wstring processStart = ExtractProcessStartArgument(app.arguments);
    if (processStart.empty()) {
        return;
    }

    if (!app.workingDirectory.empty()) {
        // The direct combination may reference a removed version folder (e.g. a
        // Squirrel app-* directory from a previous update). Only offer it when it
        // exists: otherwise the generic-icon fallback for the missing path would
        // poison resolution and hide the real executable's icon.
        const std::wstring direct = CombinePath(app.workingDirectory, processStart);
        if (IsExistingFile(direct)) {
            AppendCandidatePath(candidates, direct);
        }
        AppendCandidatePath(candidates,
            FindProcessStartInSiblingAppFolders(app.workingDirectory, processStart));
    }

    if (IsExistingFile(app.target)) {
        const std::filesystem::path targetDirectory = std::filesystem::path(app.target).parent_path();
        if (!targetDirectory.empty()) {
            AppendCandidatePath(candidates,
                FindProcessStartInSiblingAppFolders(targetDirectory.wstring(), processStart));
        }
    }
}

// --- Steam game resolution ------------------------------------------------
// A Steam pin (steam.exe -applaunch <id>, steam://rungameid/<id>, or a .url
// desktop shortcut) launches a game process with a different exe
// (valheim.exe, ...). Without resolving the AppID to the installed game
// exe, the pin never matches its windows and every click launches a
// duplicate instead of activating.

std::wstring Lowercased(std::wstring value) {
    _wcslwr_s(value.data(), value.size() + 1);
    return value;
}

// Digit run following `marker` in already-lowercased text. Characters that
// cannot separate a flag from its value (letters, '-') abort the match so
// "applaunchfoo" never parses; separators like ' ', '/', '=' are skipped.
std::wstring DigitsAfter(const std::wstring& lower, std::wstring_view marker) {
    size_t position = lower.find(marker);
    while (position != std::wstring::npos) {
        size_t start = position + marker.size();
        bool aborted = false;
        while (start < lower.size() && (lower[start] < L'0' || lower[start] > L'9')) {
            const wchar_t c = lower[start];
            if ((c >= L'a' && c <= L'z') || c == L'-') {
                aborted = true;
                break;
            }
            ++start;
        }
        if (!aborted) {
            size_t end = start;
            while (end < lower.size() && lower[end] >= L'0' && lower[end] <= L'9') {
                ++end;
            }
            if (end > start) {
                return lower.substr(start, end - start);
            }
        }
        position = lower.find(marker, position + 1);
    }
    return {};
}

std::wstring ExtractSteamAppIdFromText(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const std::wstring lower = Lowercased(text);
    if (lower.find(L"steam") == std::wstring::npos &&
        lower.find(L"rungameid") == std::wstring::npos &&
        lower.find(L"applaunch") == std::wstring::npos) {
        return {};
    }
    if (std::wstring id = DigitsAfter(lower, L"rungameid/"); !id.empty()) {
        return id;
    }
    if (std::wstring id = DigitsAfter(lower, L"-applaunch"); !id.empty()) {
        return id;
    }
    if (std::wstring id = DigitsAfter(lower, L"/applaunch"); !id.empty()) {
        return id;
    }
    return {};
}

std::string ReadSmallFileBytes(const std::wstring& path, size_t maxBytes) {
    std::ifstream file(path, std::ios::binary);
    if (!file || maxBytes == 0) {
        return {};
    }
    std::string bytes(maxBytes, '\0');
    file.read(bytes.data(), static_cast<std::streamsize>(maxBytes));
    bytes.resize(static_cast<size_t>(file.gcount()));
    return bytes;
}

std::wstring WidenUtf8(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(),
        static_cast<int>(text.size()), nullptr, 0);
    if (count <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), count);
    return out;
}

std::wstring ExtractSteamAppId(const std::wstring& target, const std::wstring& arguments) {
    // Steam desktop shortcuts are .url files ([InternetShortcut] URL=...).
    if (EndsWithInsensitive(target, L".url")) {
        const std::string bytes = ReadSmallFileBytes(target, 8192);
        if (!bytes.empty()) {
            if (std::wstring id = ExtractSteamAppIdFromText(WidenUtf8(bytes)); !id.empty()) {
                return id;
            }
        }
    }
    if (std::wstring id = ExtractSteamAppIdFromText(arguments); !id.empty()) {
        return id;
    }
    return ExtractSteamAppIdFromText(target);
}

std::wstring ReadSteamRegistryString(HKEY root, const wchar_t* valueName) {
    wchar_t buffer[1024]{};
    DWORD size = sizeof(buffer);
    DWORD type = 0;
    if (RegGetValueW(root, L"Software\\Valve\\Steam", valueName, RRF_RT_REG_SZ, &type, buffer,
            &size) != ERROR_SUCCESS ||
        type != REG_SZ) {
        return {};
    }
    return buffer;
}

bool IsExistingDirectory(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    std::error_code statusError;
    return std::filesystem::is_directory(path, statusError);
}

std::wstring SteamInstallDirectory() {
    // SteamPath uses forward slashes ("C:/Program Files (x86)/Steam").
    if (std::wstring path = ReadSteamRegistryString(HKEY_CURRENT_USER, L"SteamPath");
        !path.empty()) {
        std::replace(path.begin(), path.end(), L'/', L'\\');
        if (IsExistingDirectory(path)) {
            return path;
        }
    }
    // SteamExe points at steam.exe; its folder is the install dir.
    if (std::wstring exe = ReadSteamRegistryString(HKEY_CURRENT_USER, L"SteamExe");
        !exe.empty()) {
        const std::filesystem::path parent = std::filesystem::path(exe).parent_path();
        if (!parent.empty() && IsExistingDirectory(parent.wstring())) {
            return parent.wstring();
        }
    }
    // 64-bit view first, then the 32-bit view where 32-bit Steam registers.
    for (const wchar_t* subkey :
        {L"SOFTWARE\\Valve\\Steam", L"SOFTWARE\\Wow6432Node\\Valve\\Steam"}) {
        wchar_t buffer[1024]{};
        DWORD size = sizeof(buffer);
        DWORD type = 0;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, subkey, L"InstallPath", RRF_RT_REG_SZ, &type,
                buffer, &size) == ERROR_SUCCESS &&
            type == REG_SZ && buffer[0] != L'\0' && IsExistingDirectory(buffer)) {
            return buffer;
        }
    }
    constexpr wchar_t kDefault[] = L"C:\\Program Files (x86)\\Steam";
    if (IsExistingDirectory(kDefault)) {
        return kDefault;
    }
    return {};
}

// Value of the first `"key" "value"` pair in VDF/ACF text (case-insensitive
// key). libraryfolders.vdf and appmanifest_*.acf are flat enough for this.
std::string FindVdfStringValue(const std::string& bytes, const char* key) {
    const std::string wanted(key);
    size_t position = 0;
    while ((position = bytes.find('"', position)) != std::string::npos) {
        const size_t keyEnd = bytes.find('"', position + 1);
        if (keyEnd == std::string::npos) {
            return {};
        }
        const std::string found = bytes.substr(position + 1, keyEnd - position - 1);
        size_t valueQuote = keyEnd + 1;
        while (valueQuote < bytes.size() &&
            (bytes[valueQuote] == ' ' || bytes[valueQuote] == '\t' ||
                bytes[valueQuote] == '\r' || bytes[valueQuote] == '\n')) {
            ++valueQuote;
        }
        if (valueQuote >= bytes.size() || bytes[valueQuote] != '"') {
            position = keyEnd + 1;
            continue;
        }
        const size_t valueEnd = bytes.find('"', valueQuote + 1);
        if (valueEnd == std::string::npos) {
            return {};
        }
        if (found.size() == wanted.size() &&
            std::equal(found.begin(), found.end(), wanted.begin(), [](char left, char right) {
                return std::tolower(static_cast<unsigned char>(left)) ==
                    std::tolower(static_cast<unsigned char>(right));
            })) {
            return bytes.substr(valueQuote + 1, valueEnd - valueQuote - 1);
        }
        position = valueEnd + 1;
    }
    return {};
}

void UnescapeVdfSeparators(std::string& path) {
    // VDF escapes backslashes: "C:\\Steam" -> "C:\Steam".
    std::string out;
    out.reserve(path.size());
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '\\' && i + 1 < path.size() && path[i + 1] == '\\') {
            out.push_back('\\');
            ++i;
        } else {
            out.push_back(path[i]);
        }
    }
    path = std::move(out);
}

std::vector<std::wstring> SteamLibraryDirectories(const std::wstring& steamDir) {
    std::vector<std::wstring> libraries{steamDir};
    const std::string bytes =
        ReadSmallFileBytes(steamDir + L"\\steamapps\\libraryfolders.vdf", 65536);
    if (bytes.empty()) {
        return libraries;
    }
    // New format: "path" "<dir>". Old format: "1" "<dir>". Every entry is
    // validated as a directory; junk pairs are harmless.
    size_t position = 0;
    while ((position = bytes.find('"', position)) != std::string::npos) {
        const size_t keyEnd = bytes.find('"', position + 1);
        if (keyEnd == std::string::npos) {
            break;
        }
        const std::string key = bytes.substr(position + 1, keyEnd - position - 1);
        size_t valueQuote = keyEnd + 1;
        while (valueQuote < bytes.size() &&
            (bytes[valueQuote] == ' ' || bytes[valueQuote] == '\t' ||
                bytes[valueQuote] == '\r' || bytes[valueQuote] == '\n')) {
            ++valueQuote;
        }
        if (valueQuote >= bytes.size() || bytes[valueQuote] != '"') {
            position = keyEnd + 1;
            continue;
        }
        const size_t valueEnd = bytes.find('"', valueQuote + 1);
        if (valueEnd == std::string::npos) {
            break;
        }
        std::string value = bytes.substr(valueQuote + 1, valueEnd - valueQuote - 1);
        position = valueEnd + 1;
        const bool isPathKey = key.size() == 4 &&
            std::equal(key.begin(), key.end(), "path", [](char left, char right) {
                return std::tolower(static_cast<unsigned char>(left)) ==
                    std::tolower(static_cast<unsigned char>(right));
            });
        const bool isNumberedKey = !key.empty() &&
            std::all_of(key.begin(), key.end(), [](char c) { return c >= '0' && c <= '9'; });
        if (!isPathKey && !isNumberedKey) {
            continue;
        }
        UnescapeVdfSeparators(value);
        const std::wstring directory = WidenUtf8(value);
        if (directory.empty() || !IsExistingDirectory(directory)) {
            continue;
        }
        const bool known = std::ranges::any_of(libraries, [&directory](const std::wstring& knownDir) {
            return EqualInsensitive(knownDir, directory);
        });
        if (!known) {
            libraries.push_back(directory);
        }
    }
    return libraries;
}

bool IsSteamHelperExeName(const std::wstring& stemLower) {
    if (stemLower.starts_with(L"unins")) {
        return true;
    }
    constexpr std::wstring_view kHelpers[] = {L"unitycrashhandler", L"unitycrashhandler64",
        L"unitycrashhandler32", L"crashhandler", L"crashreporter", L"crashpad_handler", L"setup",
        L"vcredist", L"vcredist_x64", L"vcredist_x86", L"dxsetup", L"oalinst", L"dotnet",
        L"uninstall"};
    return std::ranges::any_of(kHelpers,
        [&stemLower](std::wstring_view helper) { return stemLower == helper; });
}

std::vector<std::wstring> DiscoverSteamGameExecutables(
    const std::wstring& gameDir, const std::wstring& installDirName) {
    std::vector<std::wstring> exes;
    std::vector<std::wstring> allExes;
    std::error_code iterateError;
    // Bounded recursive walk (depth <= 3) reaches nested game binaries such as
    // Source 2's game\bin\win64\cs2.exe or UE's <Game>\Binaries\Win64\*.exe.
    std::filesystem::recursive_directory_iterator entries(
        gameDir, std::filesystem::directory_options::skip_permission_denied, iterateError);
    if (iterateError) {
        return {};
    }
    const std::wstring wanted = Lowercased(installDirName);
    const std::filesystem::recursive_directory_iterator end;
    for (; !iterateError && entries != end; entries.increment(iterateError)) {
        std::error_code entryError;
        if (entries->is_directory(entryError)) {
            if (entryError || entries.depth() >= 3 ||
                window_activation_policy::IsSkippedSteamSubdirectory(
                    entries->path().filename().wstring())) {
                entries.disable_recursion_pending();
            }
            continue;
        }
        if (entryError || !entries->is_regular_file(entryError) || entryError) {
            continue;
        }
        const std::filesystem::path file = entries->path();
        if (!EqualInsensitive(file.extension().wstring(), L".exe")) {
            continue;
        }
        const std::wstring stemLower = Lowercased(file.stem().wstring());
        allExes.push_back(file.wstring());
        // installdir "Valheim" -> valheim.exe: the common convention, exact.
        if (entries.depth() == 0 && !wanted.empty() && stemLower == wanted) {
            return {file.wstring()};
        }
        if (!IsSteamHelperExeName(stemLower)) {
            exes.push_back(file.wstring());
            if (exes.size() >= 16U) {
                break;
            }
        }
    }
    // Last resort: every discovered exe (a crash handler has no app window, so
    // an extra candidate here is harmless; a missing one launches dupes).
    return !exes.empty() ? exes : allExes;
}

struct SteamGameInfo {
    std::wstring installDirectory;
    std::vector<std::wstring> executables;
};

SteamGameInfo ResolveSteamGameInfo(const std::wstring& appId) {
    static std::mutex mutex;
    static std::unordered_map<std::wstring, SteamGameInfo> cache;
    {
        const std::lock_guard lock(mutex);
        if (const auto cached = cache.find(appId); cached != cache.end()) {
            return cached->second;
        }
    }
    SteamGameInfo info;
    if (const std::wstring steamDir = SteamInstallDirectory(); !steamDir.empty()) {
        const std::vector<std::wstring> libraries = SteamLibraryDirectories(steamDir);
        const std::wstring manifestName = L"\\steamapps\\appmanifest_" + appId + L".acf";
        for (const std::wstring& library : libraries) {
            std::string installDir = FindVdfStringValue(
                ReadSmallFileBytes(library + manifestName, 32768), "installdir");
            if (installDir.empty()) {
                continue;
            }
            const std::wstring gameDir =
                library + L"\\steamapps\\common\\" + WidenUtf8(installDir);
            if (!IsExistingDirectory(gameDir)) {
                continue;
            }
            info.installDirectory = gameDir;
            info.executables = DiscoverSteamGameExecutables(gameDir, WidenUtf8(installDir));
            break;
        }
    }
    {
        const std::lock_guard lock(mutex);
        if (cache.size() >= 64) {
            cache.clear();
        }
        cache.emplace(appId, info);
    }
    return info;
}

bool IsApplicationFrameHostPath(const std::wstring& path) {
    return EqualInsensitive(FileNameWithoutExtension(path), L"ApplicationFrameHost");
}

bool IsApplicationFrameHostWindow(HWND window) {
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == 0) {
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr) {
        return false;
    }
    wchar_t pathBuf[kMaximumPathLength];
    DWORD length = static_cast<DWORD>(std::size(pathBuf));
    const BOOL success = QueryFullProcessImageNameW(process, 0, pathBuf, &length);
    CloseHandle(process);
    if (success == FALSE || length == 0 || length >= std::size(pathBuf)) {
        return false;
    }
    return IsApplicationFrameHostPath(std::wstring(pathBuf, length));
}

std::wstring HostedAppUserModelId(HWND frame) {
    struct Search {
        DWORD framePid = 0;
        std::wstring aumid;
    };
    Search search;
    GetWindowThreadProcessId(frame, &search.framePid);

    EnumChildWindows(frame,
        [](HWND child, LPARAM data) -> BOOL {
            auto* search = reinterpret_cast<Search*>(data);
            DWORD pid = 0;
            GetWindowThreadProcessId(child, &pid);
            if (pid == 0 || pid == search->framePid) {
                return TRUE;
            }
            HANDLE process =
                OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (process == nullptr) {
                return TRUE;
            }
            UINT32 length = 256;
            std::wstring candidate(length, L'\0');
            LONG result = GetApplicationUserModelId(process, &length, candidate.data());
            if (result == ERROR_INSUFFICIENT_BUFFER && length > 1) {
                candidate.assign(length, L'\0');
                result = GetApplicationUserModelId(process, &length, candidate.data());
            }
            CloseHandle(process);
            if (result != ERROR_SUCCESS || length == 0) {
                return TRUE;
            }
            candidate.resize(length);
            while (!candidate.empty() && candidate.back() == L'\0') {
                candidate.pop_back();
            }
            if (!candidate.empty()) {
                search->aumid = std::move(candidate);
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.aumid;
}

std::wstring AppUserModelId(HWND window) {
    IPropertyStore* store = nullptr;
    if (FAILED(SHGetPropertyStoreForWindow(window, IID_PPV_ARGS(&store)))) {
        return {};
    }

    PROPVARIANT value;
    PropVariantInit(&value);
    const HRESULT result = store->GetValue(PKEY_AppUserModel_ID, &value);
    store->Release();
    if (FAILED(result) || value.vt != VT_LPWSTR || value.pwszVal == nullptr) {
        PropVariantClear(&value);
        return {};
    }

    std::wstring aumid(value.pwszVal);
    PropVariantClear(&value);
    if (!aumid.empty()) {
        return aumid;
    }

    // Immersive apps (Settings, Store, ...) run hosted inside
    // ApplicationFrameHost.exe, whose frame windows expose no AppUserModelId of
    // their own. Drill into the hosted child process, which does.
    if (IsApplicationFrameHostWindow(window)) {
        return HostedAppUserModelId(window);
    }
    return {};
}

// System.AppUserModel.ID stored on a shortcut file; empty when absent.
std::wstring ShortcutAppUserModelId(const std::wstring& shortcut) {
    IPropertyStore* store = nullptr;
    if (FAILED(SHGetPropertyStoreFromParsingName(shortcut.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store))) ||
        store == nullptr) {
        return {};
    }
    PROPVARIANT value;
    PropVariantInit(&value);
    std::wstring aumid;
    if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &value)) && value.vt == VT_LPWSTR &&
        value.pwszVal != nullptr) {
        aumid = value.pwszVal;
    }
    PropVariantClear(&value);
    store->Release();
    return aumid;
}

std::wstring ResolveShortcutTarget(const std::wstring& shortcut) {
    ComApartment apartment;
    if (!apartment.CanUse()) {
        return {};
    }

    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&link)))) {
        return {};
    }

    IPersistFile* persist = nullptr;
    const HRESULT persistResult = link->QueryInterface(IID_PPV_ARGS(&persist));
    if (FAILED(persistResult)) {
        link->Release();
        return {};
    }

    const bool loaded = SUCCEEDED(persist->Load(shortcut.c_str(), STGM_READ));
    persist->Release();
    if (!loaded) {
        link->Release();
        return {};
    }

    link->Resolve(nullptr, SLR_NO_UI | SLR_NOSEARCH | SLR_NOTRACK);
    wchar_t target[kMaximumPathLength];
    target[0] = L'\0';
    target[kMaximumPathLength - 1] = L'\0';
    WIN32_FIND_DATAW findData{};
    const bool hasTarget = SUCCEEDED(link->GetPath(target, static_cast<int>(std::size(target)),
        &findData, SLGP_RAWPATH));
    wchar_t arguments[kMaximumPathLength];
    arguments[0] = L'\0';
    arguments[kMaximumPathLength - 1] = L'\0';
    const bool hasArguments = SUCCEEDED(link->GetArguments(arguments,
        static_cast<int>(std::size(arguments))));
    link->Release();
    if (!hasTarget && !hasArguments) {
        return {};
    }

    if (hasTarget && target[0] != L'\0') {
        const std::wstring appsFolder = ExtractAppsFolderFromText(target);
        if (!appsFolder.empty()) {
            return appsFolder;
        }
        if (IsAppsFolderTarget(target)) {
            return target;
        }
        return target;
    }

    if (hasArguments && arguments[0] != L'\0') {
        return ExtractAppsFolderFromText(arguments);
    }

    return {};
}

std::wstring SanitizeAppDisplayName(std::wstring name) {
    const size_t urlSuffix = name.find(L" - http");
    if (urlSuffix != std::wstring::npos) {
        name.resize(urlSuffix);
    }
    while (!name.empty() && std::iswspace(name.back()) != 0) {
        name.pop_back();
    }
    return name;
}

bool IsGenericDisplayName(const std::wstring& name) {
    if (name.empty()) {
        return true;
    }
    if (ContainsInsensitive(name, L"installation package")) {
        return true;
    }
    return ContainsInsensitive(name, L"http://") || ContainsInsensitive(name, L"https://");
}

bool IsUsableDisplayName(const std::wstring& name) {
    return !name.empty() && !IsGenericDisplayName(name);
}

std::wstring QueryVersionString(const std::wstring& path, const wchar_t* valueName) {
    const DWORD versionSize = GetFileVersionInfoSizeW(path.c_str(), nullptr);
    if (versionSize == 0) {
        return {};
    }

    std::vector<BYTE> data(versionSize);
    if (GetFileVersionInfoW(path.c_str(), 0, versionSize, data.data()) == FALSE) {
        return {};
    }

    struct LangAndCodePage {
        WORD language;
        WORD codePage;
    };
    LangAndCodePage* translations = nullptr;
    UINT translationSize = 0;
    if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation",
            reinterpret_cast<void**>(&translations), &translationSize) == FALSE ||
        translationSize < sizeof(LangAndCodePage) || translations == nullptr) {
        return {};
    }

    wchar_t subBlock[128]{};
    swprintf_s(subBlock, L"\\StringFileInfo\\%04x%04x\\%s", translations[0].language,
        translations[0].codePage, valueName);
    void* value = nullptr;
    UINT valueSize = 0;
    if (VerQueryValueW(data.data(), subBlock, &value, &valueSize) == FALSE || value == nullptr) {
        return {};
    }
    return SanitizeAppDisplayName(std::wstring(static_cast<wchar_t*>(value)));
}

std::wstring ExecutableDisplayName(const std::wstring& path) {
    if (path.empty() || !IsExistingFile(path)) {
        return {};
    }

    for (const wchar_t* key : {L"FileDescription", L"ProductName"}) {
        const std::wstring candidate = QueryVersionString(path, key);
        if (IsUsableDisplayName(candidate)) {
            return candidate;
        }
    }

    const std::wstring fileName = FileNameWithoutExtension(path);
    return IsUsableDisplayName(fileName) ? fileName : std::wstring{};
}

std::wstring ShellItemDisplayName(const std::wstring& target) {
    ComApartment apartment;
    IShellItem* item = nullptr;
    if (FAILED(SHCreateItemFromParsingName(target.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
        return {};
    }

    const std::array<SIGDN, 2> formats = {SIGDN_PARENTRELATIVEFORUI, SIGDN_NORMALDISPLAY};
    for (const SIGDN format : formats) {
        PWSTR name = nullptr;
        const HRESULT result = item->GetDisplayName(format, &name);
        if (FAILED(result) || name == nullptr) {
            continue;
        }
        const std::wstring displayName = SanitizeAppDisplayName(name);
        CoTaskMemFree(name);
        if (IsUsableDisplayName(displayName)) {
            item->Release();
            return displayName;
        }
    }

    item->Release();
    return {};
}

}  // namespace

bool WindowCatalog::WindowsSnapshotEqual(const std::vector<RunningWindow>& left,
    const std::vector<RunningWindow>& right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t index = 0; index < left.size(); ++index) {
        if (left[index].handle != right[index].handle ||
            left[index].executablePath != right[index].executablePath ||
            left[index].title != right[index].title) {
            return false;
        }
    }
    return true;
}

std::wstring WindowCatalog::CachedNormalizedPath(const std::wstring& path) {
    // Shared static store so throwaway background-refresh catalogs benefit too.
    return CachedNormalizedPathStatic(path);
}

void WindowCatalog::EnrichWindows() {
    for (RunningWindow& window : m_windows) {
        GetWindowThreadProcessId(window.handle, &window.processId);
        window.normalizedPath = CachedNormalizedPath(window.executablePath);
        window.executableName = FileNameWithoutExtension(window.executablePath);
        if (m_pinMatchingNeedsAumid) {
            window.appUserModelId = CachedAppUserModelId(window.handle);
        } else {
            window.appUserModelId.clear();
        }
    }
    m_enrichedAumid = m_pinMatchingNeedsAumid;
}

std::wstring WindowCatalog::CachedNormalizedPathStatic(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }
    {
        const std::lock_guard lock(s_normalizedPathMutex);
        const auto cached = s_normalizedPathCache.find(path);
        if (cached != s_normalizedPathCache.end()) {
            return cached->second;
        }
    }
    const std::wstring normalized = NormalizedPath(path);
    {
        const std::lock_guard lock(s_normalizedPathMutex);
        if (s_normalizedPathCache.size() >= 512) {
            s_normalizedPathCache.clear();
        }
        s_normalizedPathCache.emplace(path, normalized);
    }
    return normalized;
}

std::wstring WindowCatalog::CachedAppUserModelId(HWND window) {
    if (window == nullptr || IsWindow(window) == FALSE) {
        return {};
    }
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(window, &pid);
    if (pid != 0 && tid != 0) {
        const std::lock_guard lock(s_aumidMutex);
        const auto cached = s_aumidCache.find(window);
        if (cached != s_aumidCache.end() && cached->second.processId == pid &&
            cached->second.threadId == tid) {
            return cached->second.aumid;
        }
    }
    std::wstring aumid = AppUserModelId(window);
    if (pid != 0 && tid != 0) {
        const std::lock_guard lock(s_aumidMutex);
        if (s_aumidCache.size() >= 512) {
            s_aumidCache.clear();
        }
        s_aumidCache[window] = {pid, tid, aumid};
    }
    return aumid;
}

bool WindowCatalog::Refresh() {
    ProfileScope scope("WindowCatalog::Refresh");
    m_previousWindowsScratch.swap(m_windows);
    m_windows.clear();
    // Hidden windows only matter for pins (tray-resident apps), so skip the
    // candidate gathering entirely when nothing is pinned.
    m_hiddenCandidatesScratch.clear();
    m_hiddenCandidates = m_pinProfiles.empty() ? nullptr : &m_hiddenCandidatesScratch;
    EnumWindows(&WindowCatalog::EnumerateWindows, reinterpret_cast<LPARAM>(this));
    m_hiddenCandidates = nullptr;
    std::ranges::sort(m_windows, {}, &RunningWindow::handle);

    bool windowsChanged = true;
    if (!m_previousWindowsScratch.empty()) {
        std::ranges::sort(m_previousWindowsScratch, {}, &RunningWindow::handle);
        // The snapshot comparison ignores enrichment, so a stable window set must
        // still be re-enriched when the AppUserModelId coverage changed (e.g. an
        // apps-folder pin appeared after the windows were first seen); otherwise
        // AUMID matching would never engage for them.
        if (WindowsSnapshotEqual(m_previousWindowsScratch, m_windows) &&
            m_enrichedAumid == m_pinMatchingNeedsAumid) {
            m_windows.swap(m_previousWindowsScratch);
            windowsChanged = false;
        }
    }
    m_previousWindowsScratch.clear();
    if (windowsChanged) {
        EnrichWindows();
    }

    m_previousBackgroundScratch.swap(m_backgroundProcesses);
    m_backgroundProcesses.clear();
    CollectBackgroundProcesses(m_hiddenCandidatesScratch);
    m_hiddenCandidatesScratch.clear();
    const bool backgroundEqual = m_previousBackgroundScratch.size() == m_backgroundProcesses.size() &&
        std::equal(m_previousBackgroundScratch.begin(), m_previousBackgroundScratch.end(),
            m_backgroundProcesses.begin(),
            [](const RunningWindow& left, const RunningWindow& right) {
                return left.processId == right.processId &&
                    left.executablePath == right.executablePath;
            });
    m_previousBackgroundScratch.clear();
    return windowsChanged || !backgroundEqual;
}

bool WindowCatalog::RebuildPinProfiles(const std::vector<PinnedApp>& pins) {
    const bool samePins = pins.size() == m_cachedPinProfileSources.size() &&
        std::equal(pins.begin(), pins.end(), m_cachedPinProfileSources.begin(),
            [](const PinnedApp& left, const PinnedApp& right) {
                return left.name == right.name && left.target == right.target &&
                    left.arguments == right.arguments && left.workingDirectory == right.workingDirectory;
            });
    if (samePins) {
        const bool stampsMatch = std::ranges::all_of(m_cachedPinFileStamps,
            [](const std::pair<std::wstring, uint64_t>& entry) {
                return PathMetadataStamp(entry.first) == entry.second;
            });
        if (stampsMatch) {
            return false;
        }
    }
    m_cachedPinProfileSources = pins;
    m_cachedPinFileStamps.clear();
    m_pinMatchingNeedsAumid = false;

    const auto recordStamp = [this](const std::wstring& path) {
        if (path.empty()) {
            return;
        }
        for (const auto& existing : m_cachedPinFileStamps) {
            if (EqualInsensitive(existing.first, path)) {
                return;
            }
        }
        m_cachedPinFileStamps.emplace_back(path, PathMetadataStamp(path));
    };

    ComApartment apartment;
    static_cast<void>(apartment);

    m_pinProfiles.clear();
    m_pinProfiles.reserve(pins.size());
    for (const PinnedApp& pin : pins) {
        if (IsShellTarget(pin.target) && !IsAppsFolderTarget(pin.target)) {
            continue;
        }

        if (EndsWithInsensitive(pin.target, L".lnk") || EndsWithInsensitive(pin.target, L".url")) {
            recordStamp(pin.target);
        }
        if (!ExtractProcessStartArgument(pin.arguments).empty()) {
            if (!pin.workingDirectory.empty()) {
                const std::filesystem::path parent = std::filesystem::path(pin.workingDirectory).parent_path();
                if (!parent.empty()) {
                    recordStamp(parent.wstring());
                }
            }
            if (!pin.target.empty() && !IsShellTarget(pin.target)) {
                const std::filesystem::path targetDir = std::filesystem::path(pin.target).parent_path();
                if (!targetDir.empty()) {
                    recordStamp(targetDir.wstring());
                }
            }
        }

        PinMatchProfile profile;
        profile.sourceTarget = pin.target;

        const auto addExecutableName = [&profile](const std::wstring& executableName) {
            if (executableName.empty()) {
                return;
            }
            const bool nameKnown = std::ranges::any_of(profile.executableNames,
                [&executableName](const std::wstring& existing) {
                    return EqualInsensitive(existing, executableName);
                });
            if (!nameKnown) {
                profile.executableNames.push_back(executableName);
            }
        };

        const auto addDirectoryPrefix = [&profile](const std::wstring& directory) {
            if (directory.empty()) {
                return;
            }
            const std::wstring normalized = NormalizedPath(directory);
            const bool known = std::ranges::any_of(profile.directoryPrefixes,
                [&normalized](const std::wstring& existing) {
                    return EqualInsensitive(existing, normalized);
                });
            if (!known) {
                profile.directoryPrefixes.push_back(normalized);
            }
        };

        const auto addCandidate = [this, &profile, &addExecutableName](const std::wstring& candidate) {
            if (candidate.empty()) {
                return;
            }
            if (IsAppsFolderTarget(candidate)) {
                profile.appsFolderAumid = AppsFolderAumid(candidate);
                m_pinMatchingNeedsAumid = true;
                const size_t bang = profile.appsFolderAumid.find(L'!');
                if (bang != std::wstring::npos) {
                    profile.packageFamily = profile.appsFolderAumid.substr(0, bang);
                    addExecutableName(profile.appsFolderAumid.substr(bang + 1));
                }
                return;
            }
            if (IsShellTarget(candidate)) {
                return;
            }

            const std::wstring normalized = NormalizedPath(candidate);
            const bool pathKnown = std::ranges::any_of(profile.normalizedPaths,
                [&normalized](const std::wstring& existing) {
                    return EqualInsensitive(existing, normalized);
                });
            if (!pathKnown) {
                profile.normalizedPaths.push_back(normalized);
            }

            addExecutableName(FileNameWithoutExtension(normalized));
        };

        const auto addAppExecAlias = [&addCandidate](const std::wstring& candidatePath) {
            if (candidatePath.empty() || IsShellTarget(candidatePath)) {
                return;
            }
            window_activation_policy::AppExecLinkInfo alias{};
            if (ResolveAppExecLink(candidatePath, alias)) {
                if (!alias.aumid.empty()) {
                    addCandidate(std::wstring(kAppsFolderPrefix) + alias.aumid);
                }
                if (!alias.targetPath.empty()) {
                    addCandidate(alias.targetPath);
                }
            }
        };

        addCandidate(pin.target);
        addAppExecAlias(pin.target);
        const std::wstring launchedProcess = ResolveLauncherProcessPath(pin);
        if (!TargetsMatch(launchedProcess, pin.target)) {
            addCandidate(launchedProcess);
            addAppExecAlias(launchedProcess);
        }
        if (EndsWithInsensitive(pin.target, L".lnk") && IsExistingFile(pin.target)) {
            const std::wstring shortcutTarget = ResolveShortcutTarget(pin.target);
            addCandidate(shortcutTarget);
            addAppExecAlias(shortcutTarget);
            profile.shortcutAumid = ShortcutAppUserModelId(pin.target);
        }
        // Steam pins launch a different exe than the shortcut names (e.g.
        // cs2.exe inside game\bin\win64 for steam://rungameid/730). Match both
        // discovered game exes and the game's install directory prefix so even
        // deeply nested binaries activate instead of launching duplicates.
        if (const std::wstring steamAppId = ExtractSteamAppId(pin.target, pin.arguments);
            !steamAppId.empty()) {
            const SteamGameInfo game = ResolveSteamGameInfo(steamAppId);
            addDirectoryPrefix(game.installDirectory);
            for (const std::wstring& gameExe : game.executables) {
                addCandidate(gameExe);
            }
        }

        m_pinProfiles.push_back(std::move(profile));
    }
    return true;
}

const std::vector<RunningWindow>& WindowCatalog::RunningWindows() const noexcept {
    return m_windows;
}

bool WindowCatalog::IsRunning(const PinnedApp& app) const {
    return FindWindowFor(app) != nullptr;
}

HWND WindowCatalog::FindWindowFor(const PinnedApp& app) const {
    if (IsShellTarget(app.target) && !IsAppsFolderTarget(app.target)) {
        return nullptr;
    }

    for (const RunningWindow& window : m_windows) {
        if (MatchesPin(app, window)) {
            return window.handle;
        }
    }
    return nullptr;
}

bool IsHelperExecutableAlias(const std::wstring& windowName, const std::wstring& windowPath,
    const std::wstring& pinPath) {
    // Matches helper processes that live under their app's folder tree, e.g.
    // Steam's bin\cef\cef.win64\steamwebhelper.exe for a steam.exe pin. The
    // suffix allowlist keeps adjacent-but-distinct apps (e.g. putty/puttygen)
    // from merging.
    const std::wstring pinName = FileNameWithoutExtension(pinPath);
    if (pinName.empty() || windowName.size() <= pinName.size() ||
        !EqualInsensitive(windowName.substr(0, pinName.size()), pinName)) {
        return false;
    }
    const std::wstring suffix = windowName.substr(pinName.size());
    static constexpr std::wstring_view kHelperSuffixes[] = {
        L"webhelper", L"helper", L"launcher", L"updater", L"service", L"tray"};
    bool knownSuffix = false;
    for (const std::wstring_view known : kHelperSuffixes) {
        if (EqualInsensitive(suffix, std::wstring(known))) {
            knownSuffix = true;
            break;
        }
    }
    if (!knownSuffix) {
        return false;
    }
    const size_t separator = pinPath.find_last_of(L"\\/");
    if (separator == std::wstring::npos || separator == 0) {
        return false;
    }
    const std::wstring pinDirectory = pinPath.substr(0, separator);
    return windowPath.size() > pinDirectory.size() &&
        EqualInsensitive(windowPath.substr(0, pinDirectory.size()), pinDirectory) &&
        (windowPath[pinDirectory.size()] == L'\\' || windowPath[pinDirectory.size()] == L'/');
}

bool WindowCatalog::MatchProcessAgainstProfile(const PinMatchProfile& profile,
    const std::wstring& normalizedPath, const std::wstring& executableName) const noexcept {
    if (!profile.packageFamily.empty() &&
        PathMatchesPackageFamily(normalizedPath, profile.packageFamily)) {
        return true;
    }

    for (const std::wstring& path : profile.normalizedPaths) {
        if (EqualInsensitive(path, normalizedPath)) {
            return true;
        }
    }

    for (const std::wstring& directory : profile.directoryPrefixes) {
        if (window_activation_policy::PathMatchesDirectoryPrefix(normalizedPath, directory)) {
            return true;
        }
    }

    for (const std::wstring& name : profile.executableNames) {
        if (EqualInsensitive(name, executableName)) {
            return true;
        }
    }

    for (const std::wstring& path : profile.normalizedPaths) {
        if (IsHelperExecutableAlias(executableName, normalizedPath, path)) {
            return true;
        }
    }

    return false;
}

bool WindowCatalog::MatchWindowAgainstProfile(const PinMatchProfile& profile,
    const RunningWindow& window) const noexcept {
    if (MatchProcessAgainstProfile(profile, window.normalizedPath, window.executableName)) {
        return true;
    }

    if (!window.appUserModelId.empty()) {
        if (!profile.packageFamily.empty() &&
            AumidMatchesPackageFamily(window.appUserModelId, profile.packageFamily)) {
            return true;
        }
        if (!profile.appsFolderAumid.empty() &&
            EqualInsensitive(profile.appsFolderAumid, window.appUserModelId)) {
            return true;
        }
        for (const std::wstring& path : profile.normalizedPaths) {
            if (EqualInsensitive(path, window.appUserModelId)) {
                return true;
            }
        }
    }

    return false;
}

bool WindowCatalog::MatchesAppUserModelId(const PinnedApp& app, HWND runningWindow,
    const std::wstring& aumid) const {
    if (aumid.empty()) {
        return false;
    }
    const size_t bang = aumid.find(L'!');
    const std::wstring family = bang == std::wstring::npos ? std::wstring{} : aumid.substr(0, bang);

    if (const PinMatchProfile* profile = ProfileForPin(app); profile != nullptr) {
        if (!profile->appsFolderAumid.empty() && EqualInsensitive(profile->appsFolderAumid, aumid)) {
            return true;
        }
        if (!profile->shortcutAumid.empty() && EqualInsensitive(profile->shortcutAumid, aumid)) {
            return true;
        }
        if (family.empty()) {
            // Unpackaged AUMIDs commonly end in the exe name (Squirrel /
            // Electron: com.squirrel.Discord.Discord, com.squirrel.slack.slack),
            // which matches even when the app runs only in the tray.
            std::wstring last = aumid.substr(aumid.find_last_of(L'.') == std::wstring::npos
                    ? 0
                    : aumid.find_last_of(L'.') + 1);
            if (EqualInsensitive(last, L"exe") && aumid.size() > 4) {
                const std::wstring trimmed = aumid.substr(0, aumid.size() - 4);
                const size_t dot = trimmed.find_last_of(L'.');
                last = dot == std::wstring::npos ? trimmed : trimmed.substr(dot + 1);
            }
            if (!last.empty() && std::ranges::any_of(profile->executableNames,
                                     [&last](const std::wstring& name) { return EqualInsensitive(name, last); })) {
                return true;
            }
        }
        if (!family.empty()) {
            if (!profile->packageFamily.empty() && EqualInsensitive(profile->packageFamily, family)) {
                return true;
            }
            for (const std::wstring& path : profile->normalizedPaths) {
                if (PathMatchesPackageFamily(path, family)) {
                    return true;
                }
            }
        }
    } else if (IsAppsFolderTarget(app.target)) {
        const std::wstring pinAumid = AppsFolderAumid(app.target);
        if (EqualInsensitive(pinAumid, aumid) || AumidMatchesPackageFamily(pinAumid, family)) {
            return true;
        }
    } else if (!family.empty() && !IsShellTarget(app.target) &&
        PathMatchesPackageFamily(CachedNormalizedPathStatic(app.target), family)) {
        return true;
    }

    if (runningWindow == nullptr) {
        return false;
    }
    const std::wstring windowAumid = CachedAppUserModelId(runningWindow);
    if (!windowAumid.empty() &&
        (EqualInsensitive(windowAumid, aumid) || AumidMatchesPackageFamily(windowAumid, family))) {
        return true;
    }
    if (family.empty()) {
        return false;
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(runningWindow, &processId);
    const std::wstring path = processId == 0 ? std::wstring{} : CachedExecutablePath(processId);
    return !path.empty() && PathMatchesPackageFamily(CachedNormalizedPathStatic(path), family);
}

void WindowCatalog::BadgeIdentifiersForWindow(HWND window, std::wstring& outAumid,
    std::wstring& outExecutableName) {
    outAumid.clear();
    outExecutableName.clear();
    if (window == nullptr || IsWindow(window) == FALSE) {
        return;
    }
    outAumid = CachedAppUserModelId(window);
    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId != 0) {
        const std::wstring path = CachedExecutablePath(processId);
        if (!path.empty()) {
            outExecutableName = FileNameWithoutExtension(path);
        }
    }
}

const WindowCatalog::PinMatchProfile* WindowCatalog::ProfileForPin(
    const PinnedApp& pin) const noexcept {
    for (const PinMatchProfile& profile : m_pinProfiles) {
        if (EqualInsensitive(profile.sourceTarget, pin.target) ||
            TargetsMatch(profile.sourceTarget, pin.target)) {
            return &profile;
        }
    }
    return nullptr;
}

bool WindowCatalog::MatchesPin(const PinnedApp& pin, const RunningWindow& window) const {
    const PinMatchProfile* profile = ProfileForPin(pin);
    if (profile == nullptr) {
        return false;
    }
    return MatchWindowAgainstProfile(*profile, window);
}

bool WindowCatalog::MatchesAnyPin(const RunningWindow& window) const {
    for (const PinMatchProfile& profile : m_pinProfiles) {
        if (MatchWindowAgainstProfile(profile, window)) {
            return true;
        }
    }
    return false;
}

bool WindowCatalog::ActivateOrLaunch(const PinnedApp& app, HWND preferredWindow) const {
    if (TryActivate(app, preferredWindow)) {
        return true;
    }
    return LaunchApp(app);
}

std::vector<HWND> WindowCatalog::FindWindowsFor(const PinnedApp& app) const {
    std::vector<HWND> matches;
    if (IsShellTarget(app.target) && !IsAppsFolderTarget(app.target)) {
        return matches;
    }
    // Unpinned running entries (target = exe path) and freshly pinned
    // AppsFolder entries before the worker syncs profiles have no cached
    // profile; match them directly so clicks activate instead of launching
    // duplicates.
    const PinMatchProfile* profile = ProfileForPin(app);
    const bool directExeMatch = profile == nullptr && !IsShellTarget(app.target);
    const bool directAppsFolderMatch = profile == nullptr && IsAppsFolderTarget(app.target);
    if (profile == nullptr && !directExeMatch && !directAppsFolderMatch) {
        return matches;
    }
    std::wstring directAumid;
    std::wstring directFamily;
    if (directAppsFolderMatch) {
        directAumid = AppsFolderAumid(app.target);
        const size_t bang = directAumid.find(L'!');
        if (bang != std::wstring::npos) {
            directFamily = directAumid.substr(0, bang);
        }
    }
    const bool needAumid = m_pinMatchingNeedsAumid || directAppsFolderMatch;
    // GetTopWindow + GW_HWNDNEXT walks top-level windows topmost-first, the
    // same z-order EnumWindows uses. Fresh walk (not the snapshot) so a
    // window opened since the last refresh is still found on click.
    for (HWND window = GetTopWindow(nullptr); window != nullptr;
         window = GetWindow(window, GW_HWNDNEXT)) {
        if (!IsApplicationWindow(window)) {
            continue;
        }
        if (IsPictureInPictureWindow(window, WindowTitle(window))) {
            continue;
        }
        const std::wstring path = ExecutablePath(window);
        if (path.empty()) {
            continue;
        }
        RunningWindow candidate{};
        candidate.handle = window;
        candidate.executablePath = path;
        candidate.normalizedPath = CachedNormalizedPathStatic(path);
        candidate.executableName = FileNameWithoutExtension(path);
        if (needAumid) {
            candidate.appUserModelId = CachedAppUserModelId(window);
        }
        bool matched = false;
        if (profile != nullptr) {
            matched = MatchWindowAgainstProfile(*profile, candidate);
        } else if (directAppsFolderMatch) {
            matched = (!directFamily.empty() &&
                          PathMatchesPackageFamily(candidate.normalizedPath, directFamily)) ||
                (!candidate.appUserModelId.empty() &&
                    (EqualInsensitive(directAumid, candidate.appUserModelId) ||
                        (!directFamily.empty() &&
                            AumidMatchesPackageFamily(candidate.appUserModelId, directFamily))));
        } else {
            matched = TargetsMatch(app.target, path);
        }
        if (matched) {
            matches.push_back(window);
        }
    }
    return matches;
}

bool WindowCatalog::TryActivate(const PinnedApp& app, HWND preferredWindow,
    HWND fallbackWindow) const {
    // macOS-style: activate the application, not one window. Every live
    // window comes forward together with its relative z-order preserved and
    // the frontmost focused. No minimize toggle: clicking an already-active
    // app is a harmless re-assertion, exactly like the macOS Dock.
    std::vector<HWND> windows = FindWindowsFor(app);
    if (windows.empty() && fallbackWindow != nullptr && IsWindow(fallbackWindow) != FALSE &&
        IsApplicationWindow(fallbackWindow)) {
        windows.push_back(fallbackWindow);
    }
    if (windows.empty()) {
        return false;
    }

    size_t preferredIndex = windows.size();
    if (preferredWindow != nullptr && IsWindow(preferredWindow) != FALSE) {
        if (const auto found = std::ranges::find(windows, preferredWindow);
            found != windows.end()) {
            preferredIndex = static_cast<size_t>(std::distance(windows.begin(), found));
        }
    }
    std::vector<window_activation_policy::WindowCandidateInfo> candidateInfos;
    candidateInfos.reserve(windows.size());
    for (HWND window : windows) {
        candidateInfos.push_back({
            GetWindowTextLengthW(window) > 0,
            IsWindowEnabled(window) == FALSE,
        });
    }
    const size_t primaryIndex =
        window_activation_policy::SelectPrimaryWindowIndex(candidateInfos, preferredIndex);
    HWND foreground = windows[primaryIndex];

    // If the main window has an active modal/owned popup, focus the popup so
    // it is not left buried behind a disabled owner.
    HWND target = foreground;
    if (const HWND popup = GetLastActivePopup(foreground);
        popup != nullptr && popup != foreground && IsWindow(popup) != FALSE &&
        IsWindowVisible(popup) != FALSE && IsWindowEnabled(popup) != FALSE) {
        target = popup;
    }

    const bool targetHung = IsHungAppWindow(target) != FALSE;
    const auto windowRestoresToMaximized = [](HWND window) noexcept -> bool {
        WINDOWPLACEMENT placement{};
        placement.length = sizeof(placement);
        return GetWindowPlacement(window, &placement) != FALSE &&
            (placement.flags & WPF_RESTORETOMAXIMIZED) != 0;
    };
    const auto restoreMinimizedAsync = [&windowRestoresToMaximized](HWND window) noexcept {
        if (IsIconic(window) == FALSE) {
            return;
        }
        const auto cmd = window_activation_policy::RestoreCommandForMinimizedWindow(
            true, windowRestoresToMaximized(window));
        if (cmd == window_activation_policy::RestoreShowCommand::ShowMaximized) {
            ShowWindowAsync(window, SW_SHOWMAXIMIZED);
        } else if (cmd == window_activation_policy::RestoreShowCommand::Restore) {
            ShowWindowAsync(window, SW_RESTORE);
        }
    };
    const bool restoreToMaximized =
        IsIconic(target) != FALSE && windowRestoresToMaximized(target);

    // Restore minimized windows bottom-first (async: never blocks on a hung
    // app). Choose SW_SHOWMAXIMIZED vs SW_RESTORE from GetWindowPlacement so
    // maximized windows restore directly to maximized while frameless/fullscreen
    // games (e.g. CS2 after Win+D + Alt+Tab) un-minimize reliably instead of
    // depending on SwitchToThisWindow's WM_SYSCOMMAND/SC_RESTORE path.
    constexpr UINT kAsyncRaiseFlags =
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
    for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
        restoreMinimizedAsync(*it);
    }
    if (target != foreground) {
        restoreMinimizedAsync(target);
    }
    if (windows.size() > 1U) {
        for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
            if (*it == foreground || *it == target || IsHungAppWindow(*it) != FALSE) {
                continue;
            }
            SetWindowPos(*it, HWND_TOP, 0, 0, 0, 0, kAsyncRaiseFlags);
        }
    }
    if (!targetHung) {
        if (foreground != target && IsHungAppWindow(foreground) == FALSE) {
            SetWindowPos(foreground, HWND_TOP, 0, 0, 0, 0, kAsyncRaiseFlags);
        }
        SetWindowPos(target, HWND_TOP, 0, 0, 0, 0, kAsyncRaiseFlags);
    }

    DWORD targetPid = 0;
    GetWindowThreadProcessId(target, &targetPid);
    AllowSetForegroundWindow(targetPid != 0 ? targetPid : ASFW_ANY);

    const auto isTargetActivated = [](HWND candidate) noexcept -> bool {
        const HWND active = GetForegroundWindow();
        if (active == nullptr) {
            return false;
        }
        if (active == candidate) {
            return true;
        }
        return GetAncestor(active, GA_ROOTOWNER) == GetAncestor(candidate, GA_ROOTOWNER);
    };

    const DWORD thisThread = GetCurrentThreadId();
    uint8_t stage = 0U;
    for (int iteration = 0; iteration < 8; ++iteration) {
        const HWND currentFg = GetForegroundWindow();
        const DWORD currentFgThread =
            currentFg != nullptr ? GetWindowThreadProcessId(currentFg, nullptr) : 0;
        const bool activated = isTargetActivated(target);
        const bool currentlyIconic = IsIconic(target) != FALSE;
        const window_activation_policy::ActivationState state{
            stage,
            targetHung,
            restoreToMaximized,
            currentlyIconic,
            activated,
            currentFg != nullptr,
            currentFg == target,
            currentFg != nullptr && IsHungAppWindow(currentFg) != FALSE,
            currentFgThread == thisThread,
            currentFg != nullptr && IsWindowProcessElevated(currentFg),
        };
        const window_activation_policy::ActivationTransition transition =
            window_activation_policy::NextActivationStep(state);
        stage = transition.nextStage;

        switch (transition.step) {
        case window_activation_policy::ActivationStep::Done:
            return true;

        case window_activation_policy::ActivationStep::DirectForeground:
            SetForegroundWindow(target);
            break;

        case window_activation_policy::ActivationStep::AttachForegroundThread:
            if (AttachThreadInput(thisThread, currentFgThread, TRUE) != FALSE) {
                AllowSetForegroundWindow(targetPid != 0 ? targetPid : ASFW_ANY);
                SetWindowPos(target, HWND_TOP, 0, 0, 0, 0, kAsyncRaiseFlags);
                SetForegroundWindow(target);
                AttachThreadInput(thisThread, currentFgThread, FALSE);
            }
            break;

        case window_activation_policy::ActivationStep::InputNudgeForeground: {
            INPUT nudge{};
            nudge.type = INPUT_MOUSE;
            SendInput(1, &nudge, sizeof(nudge));
            AllowSetForegroundWindow(targetPid != 0 ? targetPid : ASFW_ANY);
            SetForegroundWindow(target);
            break;
        }

        case window_activation_policy::ActivationStep::SwitchToWindow:
            SwitchToThisWindow(target, TRUE);
            if (!isTargetActivated(target)) {
                SetForegroundWindow(target);
            }
            break;

        case window_activation_policy::ActivationStep::AsyncRaiseAndFlash: {
            SetWindowPos(target, HWND_TOP, 0, 0, 0, 0, kAsyncRaiseFlags);
            FLASHWINFO flash{sizeof(flash)};
            flash.hwnd = target;
            flash.dwFlags = FLASHW_TRAY;
            flash.uCount = 3;
            FlashWindowEx(&flash);
            return true;
        }
        }
    }
    // The app is running and activation was attempted: a denied foreground grab
    // (foreground-lock timeout / UIPI) must not read as "not running" and
    // launch a duplicate.
    return true;
}

bool WindowCatalog::LaunchApp(const PinnedApp& app) {
    // Reject targets containing control characters or shell metacharacters.
    auto unsafe = [](const std::wstring& value) {
        for (wchar_t c : value) {
            if (c < 0x20 || c == L'"' || c == L'\r' || c == L'\n') {
                return true;
            }
        }
        return false;
    };
    if (app.target.empty() || unsafe(app.target) || unsafe(app.arguments) || unsafe(app.workingDirectory)) {
        return false;
    }

    // A stale working directory (e.g. a Squirrel app-* folder removed by an
    // update) makes ShellExecute fail outright, so a tray-hidden app could never
    // be restored. Fall back to the resolved launcher's folder, else inherit.
    std::wstring workingDirectory = app.workingDirectory;
    if (!workingDirectory.empty()) {
        std::error_code statusError;
        if (!std::filesystem::is_directory(workingDirectory, statusError)) {
            workingDirectory.clear();
            const std::wstring resolved = ResolveLauncherProcessPath(app);
            if (!resolved.empty() && !IsShellTarget(resolved)) {
                const std::filesystem::path parent =
                    std::filesystem::path(resolved).parent_path();
                std::error_code parentError;
                if (!parent.empty() && std::filesystem::is_directory(parent, parentError)) {
                    workingDirectory = parent.wstring();
                }
            }
        }
    }

    SHELLEXECUTEINFOW launch{sizeof(launch)};
    // CRITICAL: use SEE_MASK_ASYNCOK, never SEE_MASK_NOASYNC here. NOASYNC blocks
    // the caller until the target finishes its launch-phase DDE/COM handshake.
    // DockApp calls this from the same thread that services WH_MOUSE_LL, so a
    // heavy app (e.g. Grok/Electron) froze the system cursor until its window
    // appeared. ASYNCOK returns as soon as the launch is dispatched.
    launch.fMask = SEE_MASK_ASYNCOK | SEE_MASK_FLAG_NO_UI;
    launch.lpVerb = L"open";
    launch.lpFile = app.target.c_str();
    launch.lpParameters = app.arguments.empty() ? nullptr : app.arguments.c_str();
    launch.lpDirectory = workingDirectory.empty() ? nullptr : workingDirectory.c_str();
    launch.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&launch) != FALSE;
}

bool WindowCatalog::Close(const PinnedApp& app, HWND preferredWindow) const {
    HWND window = preferredWindow;
    if (window == nullptr || IsWindow(window) == FALSE) {
        window = FindWindowFor(app);
    }
    return window != nullptr && PostMessageW(window, WM_CLOSE, 0, 0) != FALSE;
}

bool WindowCatalog::EndTask(const PinnedApp& app, HWND preferredWindow) const {
    HWND window = preferredWindow;
    if (window == nullptr || IsWindow(window) == FALSE) {
        window = FindWindowFor(app);
    }
    DWORD processId = 0;
    if (window != nullptr) {
        GetWindowThreadProcessId(window, &processId);
    } else if (const RunningWindow* background = FindBackgroundProcessFor(app);
               background != nullptr &&
               CachedExecutablePath(background->processId) == background->executablePath) {
        processId = background->processId;
    }
    if (processId == 0 || processId == GetCurrentProcessId()) {
        return false;
    }

    HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, processId);
    if (process == nullptr) {
        return false;
    }
    const BOOL terminated = TerminateProcess(process, 1);
    CloseHandle(process);
    return terminated != FALSE;
}

bool WindowCatalog::OpenLocation(const PinnedApp& app) const {
    if (IsShellTarget(app.target)) {
        return false;
    }
    // Guard against command injection through a crafted pin target: the
    // target is embedded into explorer's /select argument list.
    for (wchar_t c : app.target) {
        if (c < 0x20 || c == L'"' || c == 13 || c == 10) {
            return false;
        }
    }
    const std::wstring parameters = L"/select,\"" + app.target + L"\"";
    return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"explorer.exe",
        parameters.c_str(), nullptr, SW_SHOWNORMAL)) > 32;
}

bool WindowCatalog::AddForegroundApplication(std::vector<PinnedApp>& pins) const {
    const HWND foreground = GetForegroundWindow();
    if (foreground == nullptr || !IsApplicationWindow(foreground)) {
        return false;
    }

    const std::wstring path = ExecutablePath(foreground);
    if (path.empty()) {
        return false;
    }

    const bool alreadyPinned = std::ranges::any_of(pins, [&path](const PinnedApp& app) {
        return WindowCatalog::TargetsMatch(app.target, path);
    });
    if (alreadyPinned) {
        return false;
    }

    PinnedApp app;
    app.target = path;
    app.name = WindowCatalog::DisplayNameForApp(app, foreground);
    pins.push_back(std::move(app));
    return true;
}

bool WindowCatalog::TargetsMatch(const std::wstring& left, const std::wstring& right) {
    return EqualInsensitive(
        CachedNormalizedPathStatic(left), CachedNormalizedPathStatic(right));
}

std::wstring WindowCatalog::ResolveLauncherProcessPath(const PinnedApp& app) {
    const std::wstring processStart = ExtractProcessStartArgument(app.arguments);
    if (processStart.empty()) {
        return app.target;
    }

    if (!app.workingDirectory.empty()) {
        const std::wstring direct =
            NormalizedPath(CombinePath(app.workingDirectory, processStart));
        if (IsExistingFile(direct)) {
            return direct;
        }

        const std::wstring sibling = FindProcessStartInSiblingAppFolders(app.workingDirectory, processStart);
        if (!sibling.empty()) {
            return sibling;
        }
    }

    if (IsExistingFile(app.target)) {
        const std::filesystem::path targetDirectory = std::filesystem::path(app.target).parent_path();
        if (!targetDirectory.empty()) {
            const std::wstring sibling =
                FindProcessStartInSiblingAppFolders(targetDirectory.wstring(), processStart);
            if (!sibling.empty()) {
                return sibling;
            }
        }
    }

    return app.target;
}

std::wstring WindowCatalog::IconCacheKey(const PinnedApp& app) {
    return app.target;
}

void AppendUniqueCandidate(std::vector<std::wstring>& candidates, const std::wstring& candidate) {
    if (candidate.empty()) {
        return;
    }
    for (const std::wstring& existing : candidates) {
        if (existing == candidate || WindowCatalog::TargetsMatch(existing, candidate)) {
            return;
        }
    }
    candidates.push_back(candidate);
}

std::vector<std::wstring> WindowCatalog::IconFallbackCandidates(const PinnedApp& app) {
    std::vector<std::wstring> result;
    const std::wstring exeStem = FileNameWithoutExtension(app.target);
    std::vector<std::filesystem::path> roots;
    for (const wchar_t* variable : {L"APPDATA", L"ProgramData"}) {
        wchar_t buffer[MAX_PATH]{};
        const DWORD length = GetEnvironmentVariableW(variable, buffer, MAX_PATH);
        if (length > 0 && length < MAX_PATH) {
            roots.push_back(std::filesystem::path(buffer) / L"Microsoft" / L"Windows" / L"Start Menu" /
                L"Programs");
        }
    }
    for (const std::filesystem::path& root : roots) {
        std::error_code error;
        std::filesystem::recursive_directory_iterator iterator(
            root, std::filesystem::directory_options::skip_permission_denied, error);
        const std::filesystem::recursive_directory_iterator end;
        for (; !error && iterator != end; iterator.increment(error)) {
            if (iterator.depth() > 3) {
                continue;
            }
            const std::filesystem::path& path = iterator->path();
            if (!EndsWithInsensitive(path.wstring(), L".lnk")) {
                continue;
            }
            const std::wstring stem = path.stem().wstring();
            if ((!app.name.empty() && EqualInsensitive(stem, app.name)) ||
                (!exeStem.empty() && EqualInsensitive(stem, exeStem))) {
                AppendUniqueCandidate(result, path.wstring());
                AppendUniqueCandidate(result, ResolveShortcutTarget(path.wstring()));
                return result;
            }
        }
    }
    return result;
}

std::vector<std::wstring> WindowCatalog::IconResolutionCandidates(const PinnedApp& app,    HWND runningWindow) {
    std::vector<std::wstring> candidates;
    candidates.reserve(12);

    if (runningWindow != nullptr) {
        const std::wstring runningPath = NormalizedPath(ExecutablePath(runningWindow));
        // A frame host's own executable icon would mislabel (and outrank) the
        // hosted app; the AppUserModelId candidate below carries the real icon.
        if (!IsApplicationFrameHostPath(runningPath)) {
            AppendUniqueCandidate(candidates, runningPath);
        }
        const std::wstring aumid = AppUserModelId(runningWindow);
        if (!aumid.empty()) {
            AppendUniqueCandidate(candidates, std::wstring(kAppsFolderPrefix) + aumid);
        }
    }

    AppendProcessStartCandidates(candidates, app);

    if (IsAppsFolderTarget(app.target)) {
        AppendUniqueCandidate(candidates, app.target);
    }

    if (EndsWithInsensitive(app.target, L".lnk") && IsExistingFile(app.target)) {
        AppendUniqueCandidate(candidates, app.target);
        AppendUniqueCandidate(candidates, ResolveShortcutTarget(app.target));
    }

    const std::wstring launchedProcess = ResolveLauncherProcessPath(app);
    if (!launchedProcess.empty() && !IsShellTarget(launchedProcess)) {
        AppendUniqueCandidate(candidates, launchedProcess);
    }

    AppendUniqueCandidate(candidates, app.target);

    return candidates;
}

std::wstring WindowCatalog::DisplayNameForApp(const PinnedApp& app, HWND runningWindow) {
    const std::wstring runningExe =
        runningWindow != nullptr ? ExecutablePath(runningWindow) : std::wstring{};
    const std::wstring key = app.target + L'|' + app.name + L'|' + runningExe;
    {
        const std::lock_guard lock(s_displayNameMutex);
        const auto cached = s_displayNameCache.find(key);
        if (cached != s_displayNameCache.end()) {
            return cached->second;
        }
    }
    std::wstring name = DisplayNameForAppSlow(app, runningWindow);
    {
        const std::lock_guard lock(s_displayNameMutex);
        if (s_displayNameCache.size() >= 128) {
            s_displayNameCache.clear();
        }
        s_displayNameCache.emplace(key, name);
    }
    return name;
}

std::wstring WindowCatalog::CachedDisplayNameForApp(const PinnedApp& app, HWND runningWindow,
    bool* cacheHitOut) {
    const std::wstring runningExe =
        runningWindow != nullptr ? ExecutablePath(runningWindow) : std::wstring{};
    const std::wstring key = app.target + L'|' + app.name + L'|' + runningExe;
    {
        const std::lock_guard lock(s_displayNameMutex);
        const auto cached = s_displayNameCache.find(key);
        if (cached != s_displayNameCache.end()) {
            if (cacheHitOut != nullptr) {
                *cacheHitOut = true;
            }
            return cached->second;
        }
    }
    if (cacheHitOut != nullptr) {
        *cacheHitOut = false;
    }
    const std::wstring sanitizedStoredName = SanitizeAppDisplayName(app.name);
    if (IsUsableDisplayName(sanitizedStoredName)) {
        return sanitizedStoredName;
    }
    return FileNameWithoutExtension(app.target);
}

std::unordered_map<std::wstring, std::wstring> WindowCatalog::s_displayNameCache;
std::mutex WindowCatalog::s_displayNameMutex;

std::wstring WindowCatalog::DisplayNameForAppSlow(const PinnedApp& app, HWND runningWindow) {
    if (runningWindow != nullptr &&
        IsApplicationFrameHostPath(NormalizedPath(ExecutablePath(runningWindow)))) {
        // The frame host's product name ("Application Frame Host") would mislabel
        // the entry; identify the hosted app through its AppUserModelId instead.
        const std::wstring hosted = AppUserModelId(runningWindow);
        if (!hosted.empty()) {
            const std::wstring shellName =
                ShellItemDisplayName(std::wstring(kAppsFolderPrefix) + hosted);
            if (IsUsableDisplayName(shellName)) {
                return shellName;
            }
        }
    }
    std::wstring resolvedPath;
    if (runningWindow != nullptr) {
        resolvedPath = NormalizedPath(ExecutablePath(runningWindow));
        if (!resolvedPath.empty()) {
            // A helper process (e.g. steamwebhelper for a Steam pin) carries the
            // helper's product name; identify the entry by the pin instead so the
            // app keeps a single stable name.
            const std::wstring pinResolved = ResolveLauncherProcessPath(app);
            if (!pinResolved.empty() && !IsShellTarget(pinResolved) &&
                !EqualInsensitive(FileNameWithoutExtension(resolvedPath),
                    FileNameWithoutExtension(pinResolved))) {
                resolvedPath.clear();
            }
        }
    }
    if (resolvedPath.empty()) {
        resolvedPath = ResolveLauncherProcessPath(app);
    }
    if (!resolvedPath.empty() && !IsShellTarget(resolvedPath)) {
        const std::wstring executableName = ExecutableDisplayName(resolvedPath);
        if (IsUsableDisplayName(executableName)) {
            return executableName;
        }
    }

    if (IsAppsFolderTarget(app.target)) {
        const std::wstring shellName = ShellItemDisplayName(app.target);
        if (IsUsableDisplayName(shellName)) {
            return shellName;
        }
    }

    const std::wstring sanitizedStoredName = SanitizeAppDisplayName(app.name);
    if (IsUsableDisplayName(sanitizedStoredName)) {
        return sanitizedStoredName;
    }

    if (!IsShellTarget(app.target)) {
        const std::wstring targetName = ExecutableDisplayName(app.target);
        if (IsUsableDisplayName(targetName)) {
            return targetName;
        }
    }

    if (!resolvedPath.empty()) {
        const std::wstring fallback = FileNameWithoutExtension(resolvedPath);
        if (IsUsableDisplayName(fallback)) {
            return fallback;
        }
    }

    return FileNameWithoutExtension(app.target);
}

BOOL CALLBACK WindowCatalog::EnumerateWindows(HWND window, LPARAM data) {
    auto* catalog = reinterpret_cast<WindowCatalog*>(data);
    if (!IsApplicationWindow(window)) {
        if (catalog->m_hiddenCandidates != nullptr && IsBackgroundCandidateWindow(window)) {
            DWORD processId = 0;
            GetWindowThreadProcessId(window, &processId);
            if (processId != 0) {
                catalog->m_hiddenCandidates->push_back({processId, window});
            }
        }
        return TRUE;
    }

    const std::wstring title = WindowTitle(window);
    if (IsPictureInPictureWindow(window, title)) {
        return TRUE;
    }

    const std::wstring path = ExecutablePath(window);
    if (path.empty()) {
        return TRUE;
    }

    RunningWindow entry{window, path, {}, {}, title};
    GetWindowThreadProcessId(window, &entry.processId);
    catalog->m_windows.push_back(std::move(entry));
    return TRUE;
}

bool WindowCatalog::IsBackgroundCandidateWindow(HWND window) {
    if (IsWindowVisible(window) != FALSE || GetWindow(window, GW_OWNER) != nullptr) {
        return false;
    }
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    if ((style & WS_CHILD) != 0) {
        return false;
    }
    // Suspended UWP apps leave hidden CoreWindows behind after closing; they
    // are not tray-resident and are revived by activation, not shown as running.
    wchar_t className[64]{};
    if (GetClassNameW(window, className, static_cast<int>(std::size(className))) > 0 &&
        (wcscmp(className, L"Windows.UI.Core.CoreWindow") == 0 ||
            wcscmp(className, L"ApplicationFrameWindow") == 0)) {
        return false;
    }
    return true;
}

void WindowCatalog::CollectBackgroundProcesses(std::vector<HiddenWindowCandidate>& candidates) {
    if (candidates.empty() || m_pinProfiles.empty()) {
        return;
    }
    std::ranges::sort(candidates, {}, &HiddenWindowCandidate::processId);
    const auto duplicates = std::ranges::unique(candidates, {}, &HiddenWindowCandidate::processId);
    candidates.erase(duplicates.begin(), duplicates.end());

    // Pins already lit by a visible window need no background lookup; when
    // every pin is visible the per-process queries below are skipped.
    m_unmatchedProfilesScratch.clear();
    m_unmatchedProfilesScratch.reserve(m_pinProfiles.size());
    for (const PinMatchProfile& profile : m_pinProfiles) {
        const bool visible = std::ranges::any_of(m_windows,
            [this, &profile](const RunningWindow& window) {
                return MatchWindowAgainstProfile(profile, window);
            });
        if (!visible) {
            m_unmatchedProfilesScratch.push_back(&profile);
        }
    }
    if (m_unmatchedProfilesScratch.empty()) {
        return;
    }

    const DWORD ownProcessId = GetCurrentProcessId();
    for (const HiddenWindowCandidate& candidate : candidates) {
        if (candidate.processId == ownProcessId) {
            continue;
        }
        const bool hasVisibleWindow = std::ranges::any_of(m_windows,
            [&candidate](const RunningWindow& window) {
                return window.processId == candidate.processId;
            });
        if (hasVisibleWindow) {
            continue;
        }

        HANDLE processHandle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
            candidate.processId);
        if (processHandle == nullptr) {
            continue;
        }
        FILETIME createdFileTime{};
        FILETIME ignored{};
        ULONGLONG creationTime = 0;
        if (GetProcessTimes(processHandle, &createdFileTime, &ignored, &ignored, &ignored) != FALSE) {
            creationTime = (static_cast<ULONGLONG>(createdFileTime.dwHighDateTime) << 32) |
                createdFileTime.dwLowDateTime;
        }

        RunningWindow matched{};
        bool cacheHit = false;
        bool isMatch = false;
        {
            const std::lock_guard lock(s_processPathMutex);
            const auto cached = s_processPathCache.find(candidate.processId);
            if (cached != s_processPathCache.end() && cached->second.creationTime == creationTime &&
                creationTime != 0) {
                cacheHit = true;
                const ProcessPathEntry& entry = cached->second;
                if (!entry.ignoredBackground) {
                    isMatch = std::ranges::any_of(m_unmatchedProfilesScratch,
                        [this, &entry](const PinMatchProfile* profile) {
                            return MatchProcessAgainstProfile(
                                *profile, entry.normalizedPath, entry.executableName);
                        });
                    if (isMatch) {
                        matched.handle = candidate.handle;
                        matched.executablePath = entry.path;
                        matched.normalizedPath = entry.normalizedPath;
                        matched.executableName = entry.executableName;
                        matched.processId = candidate.processId;
                    }
                }
            }
        }

        if (!cacheHit) {
            wchar_t pathBuf[kMaximumPathLength];
            DWORD length = static_cast<DWORD>(std::size(pathBuf));
            const BOOL success = QueryFullProcessImageNameW(processHandle, 0, pathBuf, &length);
            if (success != FALSE && length > 0 && length < std::size(pathBuf)) {
                ProcessPathEntry entry;
                entry.path.assign(pathBuf, length);
                entry.normalizedPath = CachedNormalizedPath(entry.path);
                entry.executableName = FileNameWithoutExtension(entry.path);
                entry.creationTime = creationTime;
                // The shell and the UWP frame host always own hidden windows; a File
                // Explorer pin would otherwise read as permanently running.
                entry.ignoredBackground = EqualInsensitive(entry.executableName, L"explorer") ||
                    IsApplicationFrameHostPath(entry.normalizedPath);
                if (!entry.ignoredBackground) {
                    isMatch = std::ranges::any_of(m_unmatchedProfilesScratch,
                        [this, &entry](const PinMatchProfile* profile) {
                            return MatchProcessAgainstProfile(
                                *profile, entry.normalizedPath, entry.executableName);
                        });
                    if (isMatch) {
                        matched.handle = candidate.handle;
                        matched.executablePath = entry.path;
                        matched.normalizedPath = entry.normalizedPath;
                        matched.executableName = entry.executableName;
                        matched.processId = candidate.processId;
                    }
                }
                const std::lock_guard lock(s_processPathMutex);
                if (s_processPathCache.size() >= 512) {
                    s_processPathCache.clear();
                }
                s_processPathCache[candidate.processId] = std::move(entry);
            }
        }

        if (isMatch && !IsBackgroundPreloadProcess(processHandle)) {
            m_backgroundProcesses.push_back(std::move(matched));
        }
        CloseHandle(processHandle);
    }
    m_unmatchedProfilesScratch.clear();
}

const RunningWindow* WindowCatalog::FindBackgroundProcessFor(const PinnedApp& app) const {
    if (m_backgroundProcesses.empty()) {
        return nullptr;
    }
    const PinMatchProfile* profile = ProfileForPin(app);
    if (profile == nullptr) {
        return nullptr;
    }
    for (const RunningWindow& process : m_backgroundProcesses) {
        if (MatchWindowAgainstProfile(*profile, process)) {
            return &process;
        }
    }
    return nullptr;
}

bool WindowCatalog::IsRunningInBackground(const PinnedApp& app) const {
    return FindBackgroundProcessFor(app) != nullptr;
}

bool WindowCatalog::IsBackgroundPreloadProcess(HANDLE process) {
    using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<NtQueryInformationProcessFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    if (query == nullptr || process == nullptr) {
        return false;
    }
    // ProcessCommandLineInformation (60) yields a UNICODE_STRING header
    // followed by the command line; works with limited query access.
    constexpr ULONG kProcessCommandLineInformation = 60;
    struct CommandLineString {
        USHORT length;
        USHORT maximumLength;
        PWSTR buffer;
    };
    thread_local std::vector<BYTE> storage(4096);
    if (storage.size() < 4096) {
        storage.resize(4096);
    }
    ULONG needed = 0;
    LONG status = query(process, kProcessCommandLineInformation, storage.data(),
        static_cast<ULONG>(storage.size()), &needed);
    if (status < 0 && needed > storage.size() && needed <= 1U << 20U) {
        storage.resize(needed);
        status = query(process, kProcessCommandLineInformation, storage.data(),
            static_cast<ULONG>(storage.size()), &needed);
    }
    if (status < 0) {
        return false;
    }
    const auto* commandLine = reinterpret_cast<const CommandLineString*>(storage.data());
    if (commandLine->buffer == nullptr || commandLine->length == 0) {
        return false;
    }
    const std::wstring_view text(commandLine->buffer, commandLine->length / sizeof(wchar_t));
    return text.find(L"--no-startup-window") != std::wstring_view::npos ||
        text.find(L" --type=") != std::wstring_view::npos;
}

bool WindowCatalog::IsApplicationWindow(HWND window) {
    if (IsWindowVisible(window) == FALSE) {
        return false;
    }

    const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    const LONG_PTR extendedStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
    const bool hasAppWindow = (extendedStyle & WS_EX_APPWINDOW) != 0;
    const bool hasOwner = GetWindow(window, GW_OWNER) != nullptr;
    if ((style & WS_CHILD) != 0 || (extendedStyle & WS_EX_TOOLWINDOW) != 0 ||
        (extendedStyle & WS_EX_NOACTIVATE) != 0 || (hasOwner && !hasAppWindow)) {
        return false;
    }

    DWORD cloaked = 0;
    const bool isCloaked =
        SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0;
    if (isCloaked) {
        return false;
    }

    const bool isIconic = IsIconic(window) != FALSE;
    RECT bounds{};
    const bool hasBounds = !isIconic && GetWindowRect(window, &bounds) != FALSE;
    const long width = hasBounds ? (bounds.right - bounds.left) : 240L;
    const long height = hasBounds ? (bounds.bottom - bounds.top) : 180L;

    bool hasZeroAlphaLayered = false;
    if (!isIconic && (extendedStyle & WS_EX_LAYERED) != 0) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(window, nullptr, &alpha, &flags) != FALSE &&
            (flags & LWA_ALPHA) != 0 && alpha == 0) {
            hasZeroAlphaLayered = true;
        }
    }

    const window_activation_policy::WindowEligibilityInput input{
        true,
        false,
        false,
        false,
        false,
        hasOwner,
        hasAppWindow,
        isIconic,
        (style & WS_OVERLAPPEDWINDOW) == WS_OVERLAPPEDWINDOW,
        hasZeroAlphaLayered,
        width,
        height,
    };
    return window_activation_policy::ShouldIncludeAsApplicationWindow(input);
}

std::wstring WindowCatalog::ExecutablePath(HWND window) {
    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId == 0) {
        return {};
    }
    return CachedExecutablePath(processId);
}

std::unordered_map<DWORD, WindowCatalog::ProcessPathEntry> WindowCatalog::s_processPathCache;
std::mutex WindowCatalog::s_processPathMutex;
std::unordered_map<std::wstring, std::wstring> WindowCatalog::s_normalizedPathCache;
std::mutex WindowCatalog::s_normalizedPathMutex;
std::unordered_map<HWND, WindowCatalog::AumidEntry> WindowCatalog::s_aumidCache;
std::mutex WindowCatalog::s_aumidMutex;

std::wstring WindowCatalog::CachedExecutablePath(DWORD processId) {
    if (processId == 0) {
        return {};
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr) {
        return {};
    }
    FILETIME createdFileTime{};
    FILETIME ignored{};
    ULONGLONG creationTime = 0;
    if (GetProcessTimes(process, &createdFileTime, &ignored, &ignored, &ignored) != FALSE) {
        creationTime = (static_cast<ULONGLONG>(createdFileTime.dwHighDateTime) << 32) |
            createdFileTime.dwLowDateTime;
    }
    {
        const std::lock_guard lock(s_processPathMutex);
        const auto cached = s_processPathCache.find(processId);
        if (cached != s_processPathCache.end() && cached->second.creationTime == creationTime &&
            creationTime != 0) {
            CloseHandle(process);
            return cached->second.path;
        }
    }

    wchar_t pathBuf[kMaximumPathLength];
    DWORD length = static_cast<DWORD>(std::size(pathBuf));
    const BOOL success = QueryFullProcessImageNameW(process, 0, pathBuf, &length);
    CloseHandle(process);
    if (success == FALSE || length == 0 || length >= std::size(pathBuf)) {
        return {};
    }
    std::wstring path(pathBuf, length);
    ProcessPathEntry entry;
    entry.path = path;
    entry.normalizedPath = CachedNormalizedPathStatic(path);
    entry.executableName = FileNameWithoutExtension(path);
    entry.creationTime = creationTime;
    entry.ignoredBackground = EqualInsensitive(entry.executableName, L"explorer") ||
        IsApplicationFrameHostPath(entry.normalizedPath);
    {
        const std::lock_guard lock(s_processPathMutex);
        // Bounded: process tables turn over; drop the cache rather than grow it.
        if (s_processPathCache.size() >= 512) {
            s_processPathCache.clear();
        }
        s_processPathCache[processId] = std::move(entry);
    }
    return path;
}

std::wstring WindowCatalog::WindowTitle(HWND window) {
    const int length = GetWindowTextLengthW(window);
    if (length <= 0) {
        return {};
    }

    std::wstring title(static_cast<size_t>(length) + 1, L'\0');
    GetWindowTextW(window, title.data(), length + 1);
    title.resize(static_cast<size_t>(length));
    return title;
}

std::wstring WindowCatalog::NormalizedPath(const std::wstring& path) {
    if (path.empty() || WindowCatalog::IsShellTarget(path)) {
        return StripExtendedPathPrefix(path);
    }

    const std::wstring stripped = StripExtendedPathPrefix(path);
    // Only the [0, length) range the API writes is read: no zero fill (64 KB).
    wchar_t fullPath[32768];
    const DWORD length = GetFullPathNameW(stripped.c_str(), static_cast<DWORD>(std::size(fullPath)),
        fullPath, nullptr);
    std::wstring normalized = length == 0 || length >= std::size(fullPath)
        ? stripped
        : std::wstring(fullPath, length);

    wchar_t longPath[32768];
    const DWORD longLength = GetLongPathNameW(normalized.c_str(), longPath,
        static_cast<DWORD>(std::size(longPath)));
    if (longLength > 0 && longLength < std::size(longPath)) {
        normalized.assign(longPath, longLength);
    }
    return StripExtendedPathPrefix(normalized);
}

bool WindowCatalog::IsShellTarget(const std::wstring& target) {
    return target.rfind(L"shell:", 0) == 0;
}
