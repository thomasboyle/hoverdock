#pragma once

#include <algorithm>
#include <cwctype>
#include <string>
#include <string_view>

namespace tray_policy {

namespace detail {

[[nodiscard]] inline wchar_t FastLower(wchar_t c) noexcept {
    if (c >= L'A' && c <= L'Z') {
        return static_cast<wchar_t>(c + (L'a' - L'A'));
    }
    if (c < 128) {
        return c;
    }
    return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
}

[[nodiscard]] inline bool FastIsSpace(wchar_t c) noexcept {
    if (c < 128) {
        return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == L'\v' || c == L'\f';
    }
    return std::iswspace(static_cast<wint_t>(c)) != 0;
}

[[nodiscard]] inline bool FastIsAlnum(wchar_t c) noexcept {
    if (c < 128) {
        return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
    }
    return std::iswalnum(static_cast<wint_t>(c)) != 0;
}

[[nodiscard]] inline std::wstring_view TrimEdgesView(std::wstring_view value) noexcept {
    size_t begin = 0;
    while (begin < value.size() && FastIsSpace(value[begin])) {
        ++begin;
    }
    size_t end = value.size();
    while (end > begin && FastIsSpace(value[end - 1])) {
        --end;
    }
    return value.substr(begin, end - begin);
}

[[nodiscard]] inline std::wstring_view FileStemView(std::wstring_view path) noexcept {
    const wchar_t* const data = path.data();
    size_t start = path.size();
    while (start > 0 && data[start - 1] != L'\\' && data[start - 1] != L'/') {
        --start;
    }
    const size_t fileLen = path.size() - start;
    const wchar_t* const fileData = data + start;
    size_t dot = fileLen;
    while (dot > 0 && fileData[dot - 1] != L'.') {
        --dot;
    }
    return dot == 0 ? std::wstring_view(fileData, fileLen)
                    : std::wstring_view(fileData, dot - 1);
}

[[nodiscard]] inline bool EqualsInsensitive(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (FastLower(a[i]) != FastLower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool EndsWithLowerAscii(std::wstring_view value,
    std::wstring_view lowerSuffix) noexcept {
    if (value.size() < lowerSuffix.size()) {
        return false;
    }
    const size_t offset = value.size() - lowerSuffix.size();
    for (size_t i = 0; i < lowerSuffix.size(); ++i) {
        if (FastLower(value[offset + i]) != lowerSuffix[i]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool StartsWithInsensitive(std::wstring_view value,
    std::wstring_view prefix) noexcept {
    if (value.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (FastLower(value[i]) != FastLower(prefix[i])) {
            return false;
        }
    }
    return true;
}

inline constexpr std::wstring_view kHelperSuffixes[] = {
    L"webhelper", L"systray", L"helper", L"launcher", L"updater", L"service", L"tray"};

[[nodiscard]] inline std::wstring_view StripHelperSuffixView(std::wstring_view stem,
    size_t minRemaining) noexcept {
    const size_t n = stem.size();
    if (n < 4U + minRemaining) {
        return stem;
    }
    // Every suffix in kHelperSuffixes ends in 'r', 'y', or 'e'; dispatch on
    // the last character to reject >80% of app stems in a single compare.
    switch (FastLower(stem[n - 1])) {
    case L'r':
        if (n >= 9U + minRemaining && EndsWithLowerAscii(stem, L"webhelper")) {
            return stem.substr(0, n - 9U);
        }
        if (n >= 6U + minRemaining && EndsWithLowerAscii(stem, L"helper")) {
            return stem.substr(0, n - 6U);
        }
        if (n >= 8U + minRemaining && EndsWithLowerAscii(stem, L"launcher")) {
            return stem.substr(0, n - 8U);
        }
        if (n >= 7U + minRemaining && EndsWithLowerAscii(stem, L"updater")) {
            return stem.substr(0, n - 7U);
        }
        return stem;
    case L'y':
        if (n >= 7U + minRemaining && EndsWithLowerAscii(stem, L"systray")) {
            return stem.substr(0, n - 7U);
        }
        if (EndsWithLowerAscii(stem, L"tray")) {
            return stem.substr(0, n - 4U);
        }
        return stem;
    case L'e':
        if (n >= 7U + minRemaining && EndsWithLowerAscii(stem, L"service")) {
            return stem.substr(0, n - 7U);
        }
        return stem;
    default:
        return stem;
    }
}

[[nodiscard]] inline std::wstring_view CanonicalAppKeyView(std::wstring_view exePath) noexcept {
    return StripHelperSuffixView(FileStemView(exePath), 3);
}

[[nodiscard]] inline std::wstring_view FirstTitleSegmentView(std::wstring_view text) noexcept {
    std::wstring_view trimmed = TrimEdgesView(text);
    const size_t n = trimmed.size();
    for (size_t i = 1; i < n; ++i) {
        const wchar_t c = trimmed[i];
        if (c == L'\r' || c == L'\n') {
            trimmed = trimmed.substr(0, i);
            break;
        }
        if (c == L' ') {
            if (i + 1 < n && trimmed[i + 1] == L'(') {
                trimmed = trimmed.substr(0, i);
                break;
            }
            if (i + 2 < n && trimmed[i + 1] == L'-' && trimmed[i + 2] == L' ') {
                trimmed = trimmed.substr(0, i);
                break;
            }
        }
    }
    return TrimEdgesView(trimmed);
}

[[nodiscard]] inline bool CompactEqualsInsensitive(std::wstring_view a, std::wstring_view b,
    size_t minLen) noexcept {
    size_t i = 0;
    size_t j = 0;
    size_t matched = 0;
    for (;;) {
        while (i < a.size() && !FastIsAlnum(a[i])) ++i;
        while (j < b.size() && !FastIsAlnum(b[j])) ++j;
        if (i == a.size() || j == b.size()) {
            return i == a.size() && j == b.size() && matched >= minLen;
        }
        if (FastLower(a[i]) != FastLower(b[j])) {
            return false;
        }
        ++i;
        ++j;
        ++matched;
    }
}

[[nodiscard]] inline bool WholeWordPrefixInsensitive(std::wstring_view shorter,
    std::wstring_view longer) noexcept {
    return shorter.size() >= 3 && longer.size() > shorter.size() &&
        StartsWithInsensitive(longer, shorter) && !FastIsAlnum(longer[shorter.size()]);
}

[[nodiscard]] inline bool IsPathUnderParentDirInsensitive(std::wstring_view childPath,
    std::wstring_view parentExe) noexcept {
    const wchar_t* const pData = parentExe.data();
    size_t sep = parentExe.size();
    while (sep > 0 && pData[sep - 1] != L'\\' && pData[sep - 1] != L'/') {
        --sep;
    }
    if (sep <= 1) {
        return false;
    }
    const size_t dirLen = sep - 1;
    return childPath.size() > dirLen &&
        (childPath[dirLen] == L'\\' || childPath[dirLen] == L'/') &&
        StartsWithInsensitive(childPath, parentExe.substr(0, dirLen));
}

[[nodiscard]] inline int ScoreAgainstPreparsedButton(std::wstring_view query,
    std::wstring_view b, std::wstring_view bTitle) noexcept {
    const std::wstring_view q = TrimEdgesView(query);
    if (q.empty()) {
        return 0;
    }
    if (EqualsInsensitive(q, b)) {
        return 100000;
    }

    const std::wstring_view qTitle = FirstTitleSegmentView(q);
    if (!qTitle.empty() && EqualsInsensitive(qTitle, bTitle)) {
        return 90000;
    }

    if (CompactEqualsInsensitive(qTitle, bTitle, 4)) {
        return 80000;
    }

    if (WholeWordPrefixInsensitive(qTitle, bTitle)) {
        return 50000 + static_cast<int>(qTitle.size());
    }
    if (WholeWordPrefixInsensitive(bTitle, qTitle)) {
        return 50000 + static_cast<int>(bTitle.size());
    }

    size_t prefixLen = 0;
    const size_t limit = std::min(q.size(), b.size());
    while (prefixLen < limit && FastLower(q[prefixLen]) == FastLower(b[prefixLen])) {
        ++prefixLen;
    }
    return static_cast<int>(prefixLen);
}

}  // namespace detail

[[nodiscard]] inline std::wstring LowerCopy(std::wstring_view value) {
    std::wstring out(value);
    for (wchar_t& character : out) {
        character = detail::FastLower(character);
    }
    return out;
}

[[nodiscard]] inline std::wstring TrimEdges(std::wstring_view value) {
    return std::wstring(detail::TrimEdgesView(value));
}

[[nodiscard]] inline std::wstring FileStem(std::wstring_view path) {
    return std::wstring(detail::FileStemView(path));
}

[[nodiscard]] inline std::wstring CompactLower(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t character : text) {
        if (detail::FastIsAlnum(character)) {
            out.push_back(detail::FastLower(character));
        }
    }
    return out;
}

inline constexpr std::wstring_view kHelperSuffixes[] = {
    L"webhelper", L"systray", L"helper", L"launcher", L"updater", L"service", L"tray"};

[[nodiscard]] inline std::wstring StripHelperSuffix(std::wstring_view stem, size_t minRemaining) {
    return std::wstring(detail::StripHelperSuffixView(stem, minRemaining));
}

[[nodiscard]] inline bool HasHelperSuffix(std::wstring_view stem) noexcept {
    return detail::StripHelperSuffixView(stem, 1).size() < stem.size();
}

// Display name for a tray host executable: strip helper suffixes (steamwebhelper
// identifies as Steam, not as a second app) and capitalize the stem.
[[nodiscard]] inline std::wstring PrettyTrayName(std::wstring_view exePath) {
    std::wstring stem(detail::StripHelperSuffixView(detail::FileStemView(exePath), 1));
    if (!stem.empty()) {
        stem[0] = static_cast<wchar_t>(std::towupper(static_cast<wint_t>(stem[0])));
    }
    return stem;
}

// Canonical lowercase app key used to merge helper processes with their parent
// executable (e.g. steam.exe and steamwebhelper.exe both map to "steam").
// Keeps at least 3 chars when stripping so short stems (e.g. "nvtray") stay distinct.
[[nodiscard]] inline std::wstring CanonicalAppKey(std::wstring_view exePath) {
    return LowerCopy(detail::CanonicalAppKeyView(exePath));
}

[[nodiscard]] inline bool IsPathUnderParentDir(std::wstring_view childPathLower,
    std::wstring_view parentExeLower) noexcept {
    const size_t sep = parentExeLower.find_last_of(L"\\/");
    if (sep == std::wstring_view::npos || sep == 0) {
        return false;
    }
    const std::wstring_view dir = parentExeLower.substr(0, sep);
    return childPathLower.size() > dir.size() &&
        childPathLower.compare(0, dir.size(), dir) == 0 &&
        (childPathLower[dir.size()] == L'\\' || childPathLower[dir.size()] == L'/');
}

// True when candidateExePath is the same executable as targetExePath or a
// helper process under the same app directory tree (e.g. steamwebhelper.exe for steam.exe).
[[nodiscard]] inline bool MatchesTrayAppExe(std::wstring_view candidateExePath,
    std::wstring_view targetExePath) noexcept {
    if (candidateExePath.empty() || targetExePath.empty()) {
        return false;
    }
    if (detail::EqualsInsensitive(candidateExePath, targetExePath)) {
        return true;
    }
    const std::wstring_view candKey = detail::CanonicalAppKeyView(candidateExePath);
    return candKey.size() >= 3 &&
        detail::EqualsInsensitive(candKey, detail::CanonicalAppKeyView(targetExePath)) &&
        (detail::IsPathUnderParentDirInsensitive(candidateExePath, targetExePath) ||
            detail::IsPathUnderParentDirInsensitive(targetExePath, candidateExePath));
}

// Extracts the app title segment from a tray tooltip: first line, before " - "
// or " (" status suffixes, trimmed and lowercased.
[[nodiscard]] inline std::wstring FirstTitleSegmentLower(std::wstring_view text) {
    return LowerCopy(detail::FirstTitleSegmentView(text));
}

// Case-insensitive score for matching a tray query against a Windows UIA
// NotifyItemIcon button name. Scores >= 12 are strong matches.
[[nodiscard]] inline int ShellButtonMatchScore(std::wstring_view query,
    std::wstring_view buttonName) noexcept {
    const std::wstring_view b = detail::TrimEdgesView(buttonName);
    if (b.empty()) {
        return 0;
    }
    return detail::ScoreAgainstPreparsedButton(query, b, detail::FirstTitleSegmentView(b));
}

[[nodiscard]] inline bool IsStrongShellButtonMatch(int score) noexcept {
    return score >= 12;
}

struct TrayIdentity {
    std::wstring executablePath;
    std::wstring exeName;
    std::wstring tip;
    std::wstring shellName;
};

[[nodiscard]] inline bool AreSameTrayApp(const TrayIdentity& left, const TrayIdentity& right) noexcept {
    if (!left.shellName.empty() && !right.shellName.empty() &&
        detail::EqualsInsensitive(detail::TrimEdgesView(left.shellName),
            detail::TrimEdgesView(right.shellName))) {
        return true;
    }
    const std::wstring_view leftKey = detail::CanonicalAppKeyView(
        left.executablePath.empty() ? std::wstring_view(left.exeName)
                                    : std::wstring_view(left.executablePath));
    const std::wstring_view rightKey = detail::CanonicalAppKeyView(
        right.executablePath.empty() ? std::wstring_view(right.exeName)
                                     : std::wstring_view(right.executablePath));
    if (!leftKey.empty() && !rightKey.empty()) {
        return detail::EqualsInsensitive(leftKey, rightKey);
    }
    if (leftKey.empty() && rightKey.empty()) {
        const std::wstring_view leftTitle = detail::FirstTitleSegmentView(left.tip);
        return !leftTitle.empty() &&
            detail::EqualsInsensitive(leftTitle, detail::FirstTitleSegmentView(right.tip));
    }
    return false;
}

// Prefer a primary executable (e.g. steam.exe) over a helper (steamwebhelper.exe).
[[nodiscard]] inline bool PreferExecutablePath(std::wstring_view candidate,
    std::wstring_view existing) noexcept {
    if (candidate.empty()) {
        return false;
    }
    return existing.empty() ||
        (!HasHelperSuffix(detail::FileStemView(candidate)) &&
            HasHelperSuffix(detail::FileStemView(existing)));
}

[[nodiscard]] inline int BestShellButtonMatchScore(const TrayIdentity& icon,
    std::wstring_view buttonName) noexcept {
    const std::wstring_view b = detail::TrimEdgesView(buttonName);
    if (b.empty()) {
        return 0;
    }
    const std::wstring_view bTitle = detail::FirstTitleSegmentView(b);
    int best = detail::ScoreAgainstPreparsedButton(icon.shellName, b, bTitle);
    if (best == 100000) return best;
    best = std::max(best, detail::ScoreAgainstPreparsedButton(icon.tip, b, bTitle));
    if (best == 100000) return best;
    const std::wstring_view prettyView =
        detail::StripHelperSuffixView(detail::FileStemView(icon.executablePath), 1);
    best = std::max(best, detail::ScoreAgainstPreparsedButton(prettyView, b, bTitle));
    if (best == 100000) return best;
    return std::max(best, detail::ScoreAgainstPreparsedButton(icon.exeName, b, bTitle));
}

}  // namespace tray_policy
