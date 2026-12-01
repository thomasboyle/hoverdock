#pragma once

// Portable Quick Settings Home grid module list, packing, optional/removable
// control management ("Edit Controls"), and dock.ini layout serialization.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

// Home Control Centre modules.
enum class QsModule : uint8_t {
    Wifi = 0,
    Bluetooth,
    Boost,
    Power,
    SystemTray,
    Microphone,
    Sound,
    Display,
    // CPU temperature / watts tile (2x1; dock.ini name "temps" for layouts
    // saved when it was the combined CPU+GPU 2x2 module).
    Temps,
    Media,
    Gpu,
    // Machine Fan Control (2x1; opt-in via "Edit Controls").
    Fans,
    // Wireless Peripheral & AirPods Battery (2x1; enabled by default).
    Battery,
};

inline constexpr size_t kQsModuleCount = 13;
inline constexpr int kQsGridCols = 4;
inline constexpr int kQsDefaultGridRows = 8;

// Inline fixed-capacity active module list (13 bytes, zero heap allocations).
struct QsModuleOrder {
    uint8_t items[kQsModuleCount]{};
    uint8_t count = 0;

    constexpr QsModuleOrder() noexcept = default;
    constexpr QsModuleOrder(std::initializer_list<uint8_t> init) noexcept {
        for (const uint8_t v : init) {
            if (count < kQsModuleCount) {
                items[count++] = v;
            }
        }
    }

    [[nodiscard]] constexpr size_t size() const noexcept { return count; }
    [[nodiscard]] constexpr bool empty() const noexcept { return count == 0; }
    constexpr void clear() noexcept { count = 0; }
    constexpr void reserve(size_t) noexcept {}
    constexpr void push_back(uint8_t value) noexcept {
        if (count < kQsModuleCount) {
            items[count++] = value;
        }
    }
    constexpr uint8_t* begin() noexcept { return items; }
    constexpr uint8_t* end() noexcept { return items + count; }
    constexpr const uint8_t* begin() const noexcept { return items; }
    constexpr const uint8_t* end() const noexcept { return items + count; }
    constexpr uint8_t& operator[](size_t index) noexcept { return items[index]; }
    constexpr const uint8_t& operator[](size_t index) const noexcept { return items[index]; }
    constexpr uint8_t* erase(uint8_t* pos) noexcept {
        if (pos >= items && pos < items + count) {
            for (uint8_t* cur = pos; cur + 1 < items + count; ++cur) {
                *cur = *(cur + 1);
            }
            --count;
        }
        return pos;
    }
    [[nodiscard]] constexpr bool operator==(const QsModuleOrder& other) const noexcept {
        if (count != other.count) {
            return false;
        }
        for (uint8_t i = 0; i < count; ++i) {
            if (items[i] != other.items[i]) {
                return false;
            }
        }
        return true;
    }
};

struct QsGridCell {
    int col = -1;
    int row = -1;

    [[nodiscard]] bool Placed() const noexcept { return col >= 0 && row >= 0; }
};

namespace qs_layout {

inline constexpr std::array<int, kQsModuleCount> kModuleW = {
    2, 2, 2, 2, 2, 2, 4, 4, 2, 2, 2, 2, 2};
inline constexpr std::array<int, kQsModuleCount> kModuleH = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 1, 1, 1};
inline constexpr std::array<const wchar_t*, kQsModuleCount> kModuleNames = {
    L"wifi", L"bluetooth", L"boost", L"power", L"tray", L"mic",
    L"sound", L"display", L"temps", L"media", L"gpu", L"fans", L"battery"};
inline constexpr std::array<const wchar_t*, kQsModuleCount> kModuleLabels = {
    L"Wi-Fi", L"Bluetooth", L"Boost", L"Power", L"Tray", L"Mic",
    L"Sound", L"Display", L"CPU", L"Now Playing", L"GPU", L"Fans", L"Battery"};
// Default visibility on a fresh layout: Fans is opt-in via Edit Controls;
// Battery is enabled by default.
inline constexpr std::array<bool, kQsModuleCount> kModuleDefaultVisible = {
    true, true, true, true, true, true, true, true, true, true, true, false, true};

[[nodiscard]] inline QsModuleOrder DefaultOrder() {
    QsModuleOrder order;
    order.reserve(kQsModuleCount);
    for (size_t index = 0; index < kQsModuleCount; ++index) {
        if (kModuleDefaultVisible[index]) {
            order.push_back(static_cast<uint8_t>(index));
        }
    }
    return order;
}

[[nodiscard]] inline int ModuleCols(size_t module) noexcept {
    return module < kQsModuleCount ? kModuleW[module] : 1;
}

[[nodiscard]] inline int ModuleRows(size_t module) noexcept {
    return module < kQsModuleCount ? kModuleH[module] : 1;
}

[[nodiscard]] inline const wchar_t* ModuleLabel(size_t module) noexcept {
    return module < kQsModuleCount ? kModuleLabels[module] : L"";
}

[[nodiscard]] inline bool ContainsModule(const QsModuleOrder& order, QsModule module) noexcept {
    const uint8_t value = static_cast<uint8_t>(module);
    return std::find(order.begin(), order.end(), value) != order.end();
}

// Modules not currently placed on the grid, returned in canonical catalog order
// for the "Add Controls" section in Edit Controls mode.
[[nodiscard]] inline QsModuleOrder AvailableModules(const QsModuleOrder& active) {
    bool present[kQsModuleCount]{};
    for (const uint8_t module : active) {
        if (module < kQsModuleCount) {
            present[module] = true;
        }
    }
    QsModuleOrder available;
    // Surface opt-in controls (such as Fans) first so newly added optional
    // controls are immediately prominent in Edit Controls.
    for (size_t index = 0; index < kQsModuleCount; ++index) {
        if (!present[index] && !kModuleDefaultVisible[index]) {
            available.push_back(static_cast<uint8_t>(index));
        }
    }
    for (size_t index = 0; index < kQsModuleCount; ++index) {
        if (!present[index] && kModuleDefaultVisible[index]) {
            available.push_back(static_cast<uint8_t>(index));
        }
    }
    return available;
}

inline bool AddModule(QsModuleOrder& order, QsModule module) {
    const uint8_t value = static_cast<uint8_t>(module);
    if (value >= kQsModuleCount || ContainsModule(order, module)) {
        return false;
    }
    order.push_back(value);
    return true;
}

inline bool RemoveModule(QsModuleOrder& order, QsModule module) {
    // Keep at least one module in the grid so Edit Controls never produces an empty panel.
    if (order.size() <= 1U) {
        return false;
    }
    const uint8_t value = static_cast<uint8_t>(module);
    const auto it = std::find(order.begin(), order.end(), value);
    if (it == order.end()) {
        return false;
    }
    order.erase(it);
    return true;
}

inline bool Pack(const QsModuleOrder& order, QsGridCell (&cells)[kQsModuleCount], int& rows) noexcept {
    constexpr int kMaxRows = 16;  // 16 rows x 4 cols = 64 bits (max needed for 12 modules is 13)
    for (size_t i = 0; i < kQsModuleCount; ++i) {
        cells[i] = {-1, -1};
    }
    rows = 0;
    const size_t n = order.size();
    if (n == 0 || n > kQsModuleCount) {
        return false;
    }
    uint64_t grid = 0ULL;
    uint32_t seenMask = 0U;
    int firstOpenRow = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t module = order[i];
        if (module >= kQsModuleCount) {
            return false;
        }
        const uint32_t bit = 1U << module;
        if ((seenMask & bit) != 0U) {
            return false;
        }
        seenMask |= bit;
        const int w = kModuleW[module];
        const int h = kModuleH[module];
        const uint64_t rowBits = (1ULL << w) - 1ULL;
        const uint64_t shapeBits = h == 1 ? rowBits : (rowBits | (rowBits << 4U));
        const int maxCol = kQsGridCols - w;
        bool placed = false;
        for (int row = firstOpenRow; row + h <= kMaxRows; ++row) {
            const uint32_t shiftBase = static_cast<uint32_t>(row * 4);
            if (((grid >> shiftBase) & 0xFULL) == 0xFULL) {
                if (row == firstOpenRow) {
                    ++firstOpenRow;
                }
                continue;
            }
            for (int col = 0; col <= maxCol; ++col) {
                const uint64_t mask = shapeBits << (shiftBase + static_cast<uint32_t>(col));
                if ((grid & mask) == 0ULL) {
                    grid |= mask;
                    cells[module] = {col, row};
                    const int endRow = row + h;
                    if (endRow > rows) {
                        rows = endRow;
                    }
                    placed = true;
                    break;
                }
            }
            if (placed) {
                break;
            }
        }
        if (!placed) {
            return false;
        }
    }
    return rows > 0;
}

[[nodiscard]] inline bool AsciiEqualsI(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') {
            ca = static_cast<wchar_t>(ca + (L'a' - L'A'));
        }
        if (cb >= L'A' && cb <= L'Z') {
            cb = static_cast<wchar_t>(cb + (L'a' - L'A'));
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::wstring FormatOrder(const QsModuleOrder& order) {
    std::wstring text;
    text.reserve(order.size() * 10U);
    for (const uint8_t module : order) {
        if (module >= kQsModuleCount) {
            continue;
        }
        if (!text.empty()) {
            text.push_back(L',');
        }
        text.append(kModuleNames[module]);
    }
    return text;
}

[[nodiscard]] inline int LookupModuleName(std::wstring_view token) noexcept {
    if (token.empty()) {
        return -1;
    }
    wchar_t first = token[0];
    if (first >= L'A' && first <= L'Z') {
        first = static_cast<wchar_t>(first + (L'a' - L'A'));
    }
    switch (token.size()) {
    case 3:
        if (first == L'm' && AsciiEqualsI(token, L"mic")) return static_cast<int>(QsModule::Microphone);
        if (first == L'g' && AsciiEqualsI(token, L"gpu")) return static_cast<int>(QsModule::Gpu);
        return -1;
    case 4:
        if (first == L'w' && AsciiEqualsI(token, L"wifi")) return static_cast<int>(QsModule::Wifi);
        if (first == L't' && AsciiEqualsI(token, L"tray")) return static_cast<int>(QsModule::SystemTray);
        if (first == L'f' && AsciiEqualsI(token, L"fans")) return static_cast<int>(QsModule::Fans);
        return -1;
    case 5:
        if (first == L'b' && AsciiEqualsI(token, L"boost")) return static_cast<int>(QsModule::Boost);
        if (first == L'p' && AsciiEqualsI(token, L"power")) return static_cast<int>(QsModule::Power);
        if (first == L's' && AsciiEqualsI(token, L"sound")) return static_cast<int>(QsModule::Sound);
        if (first == L't' && AsciiEqualsI(token, L"temps")) return static_cast<int>(QsModule::Temps);
        if (first == L'm' && AsciiEqualsI(token, L"media")) return static_cast<int>(QsModule::Media);
        return -1;
    case 7:
        if (first == L'd' && AsciiEqualsI(token, L"display")) return static_cast<int>(QsModule::Display);
        if (first == L'b' && AsciiEqualsI(token, L"battery")) return static_cast<int>(QsModule::Battery);
        return -1;
    case 9:
        if (first == L'b' && AsciiEqualsI(token, L"bluetooth")) return static_cast<int>(QsModule::Bluetooth);
        return -1;
    default:
        return -1;
    }
}

[[nodiscard]] inline bool ParseOrder(std::wstring_view text, QsModuleOrder& order) {
    QsModuleOrder parsed;
    uint32_t seenMask = 0U;
    size_t start = 0;
    const size_t len = text.size();
    while (start <= len) {
        size_t end = text.find(L',', start);
        if (end == std::wstring_view::npos) {
            end = len;
        }
        size_t first = start;
        while (first < end && (text[first] == L' ' || text[first] == L'\t')) {
            ++first;
        }
        size_t last = end;
        while (last > first && (text[last - 1] == L' ' || text[last - 1] == L'\t')) {
            --last;
        }
        if (last > first) {
            const int mod = LookupModuleName(text.substr(first, last - first));
            if (mod >= 0) {
                const uint32_t bit = 1U << static_cast<unsigned>(mod);
                if ((seenMask & bit) == 0U) {
                    seenMask |= bit;
                    parsed.push_back(static_cast<uint8_t>(mod));
                }
            }
        }
        if (end == len) {
            break;
        }
        start = end + 1;
    }
    if (parsed.empty()) {
        return false;
    }
    QsGridCell cells[kQsModuleCount]{};
    int rows = 0;
    if (!Pack(parsed, cells, rows)) {
        return false;
    }
    order = parsed;
    return true;
}

}  // namespace qs_layout
