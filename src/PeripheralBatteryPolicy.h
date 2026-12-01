#pragma once

// Portable wireless peripheral battery & Apple AirPods protocol policy.
// Zero Win32 dependencies; compiles and tests cleanly on macOS and Windows.
//
// Informed by macOS 26 Control Centre / BatteryCenterUI / CoreTypes:
// - Apple Bluetooth Vendor ID 0x004C AirPods & Beats product IDs
// - Apple Continuity Proximity Pairing (BLE Manufacturer Data 0x004C, type 0x07)
// - Apple Accessory Protocol (AAP) 1%-step Left / Right / Case / Single packets
// - macOS BatteryCenterUI thresholds (<=20% low battery red, green otherwise)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace peripheral_battery {

inline constexpr uint16_t kAppleVendorId = 0x004CU;
inline constexpr uint16_t kLogitechVendorId = 0x046DU;
inline constexpr int kLowBatteryThreshold = 20;
inline constexpr int kBleMinRssiDbm = -90;
inline constexpr int kBleUnmatchedMinRssiDbm = -84;

inline constexpr std::array<uint8_t, 16> kAapHandshakePacket = {
    0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x02, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
inline constexpr std::array<uint8_t, 10> kAapSubscribeNotificationsPacket = {
    0x04, 0x00, 0x04, 0x00, 0x0F, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
};

enum class PeripheralKind : uint8_t {
    Unknown = 0, AirPods, AirPodsMax, BeatsEarbuds, Headphones,
    Mouse, Keyboard, Trackpad, Gamepad, Speaker, Pen,
};

// Visual AirPods silhouette family for model-accurate icons.
enum class AirPodsStyle : uint8_t {
    Normal = 0, // AirPods 1 / 2 (slender long stem, tall vertical case)
    Gen3,       // AirPods 3 / 4 (short contoured stem, wide horizontal case)
    Pro,        // AirPods Pro 1 / 2 / 3 (angled housing + silicone ear tip + short stem, wide case)
    Max,        // AirPods Max (over-ear arch headband + tall rounded earcups)
};

enum class BatterySource : uint8_t {
    Unknown = 0, AppleAap, AppleBleBeacon, BluetoothPnp,
    BluetoothGatt, WirelessXInput, WirelessHid,
};

enum class BatteryLevelBand : uint8_t { Unknown = 0, Normal, Low, Charging };

struct AirPodsModelSpec {
    uint16_t productId = 0;
    const wchar_t* name = L"AirPods";
    PeripheralKind kind = PeripheralKind::AirPods;
    bool hasSplitPods = true;
    AirPodsStyle style = AirPodsStyle::Normal;
};

// Apple Bluetooth Product IDs (Vendor ID 0x004C).
inline constexpr AirPodsModelSpec kAppleAudioModels[] = {
    {0x2002U, L"AirPods", PeripheralKind::AirPods, true, AirPodsStyle::Normal},
    {0x200FU, L"AirPods (2nd gen)", PeripheralKind::AirPods, true, AirPodsStyle::Normal},
    {0x2013U, L"AirPods (3rd gen)", PeripheralKind::AirPods, true, AirPodsStyle::Gen3},
    {0x2019U, L"AirPods 4", PeripheralKind::AirPods, true, AirPodsStyle::Gen3},
    {0x201BU, L"AirPods 4 (ANC)", PeripheralKind::AirPods, true, AirPodsStyle::Gen3},
    {0x200EU, L"AirPods Pro", PeripheralKind::AirPods, true, AirPodsStyle::Pro},
    {0x2014U, L"AirPods Pro 2", PeripheralKind::AirPods, true, AirPodsStyle::Pro},
    {0x2024U, L"AirPods Pro 2", PeripheralKind::AirPods, true, AirPodsStyle::Pro},
    {0x2027U, L"AirPods Pro 3", PeripheralKind::AirPods, true, AirPodsStyle::Pro},
    {0x200AU, L"AirPods Max", PeripheralKind::AirPodsMax, false, AirPodsStyle::Max},
    {0x201FU, L"AirPods Max", PeripheralKind::AirPodsMax, false, AirPodsStyle::Max},
    {0x200BU, L"Powerbeats Pro", PeripheralKind::BeatsEarbuds, true, AirPodsStyle::Pro},
    {0x201DU, L"Powerbeats Pro 2", PeripheralKind::BeatsEarbuds, true, AirPodsStyle::Pro},
    {0x2012U, L"Beats Fit Pro", PeripheralKind::BeatsEarbuds, true, AirPodsStyle::Pro},
    {0x2011U, L"Beats Studio Buds", PeripheralKind::BeatsEarbuds, true, AirPodsStyle::Pro},
    {0x2016U, L"Beats Studio Buds +", PeripheralKind::BeatsEarbuds, true, AirPodsStyle::Pro},
    {0x2026U, L"Beats Solo Buds", PeripheralKind::BeatsEarbuds, true, AirPodsStyle::Pro},
    {0x2010U, L"Beats Flex", PeripheralKind::Headphones, false, AirPodsStyle::Normal},
    {0x2003U, L"Powerbeats 3", PeripheralKind::Headphones, false, AirPodsStyle::Normal},
    {0x200DU, L"Powerbeats 4", PeripheralKind::Headphones, false, AirPodsStyle::Normal},
    {0x2006U, L"Beats Solo3", PeripheralKind::Headphones, false, AirPodsStyle::Max},
    {0x200CU, L"Beats Solo Pro", PeripheralKind::Headphones, false, AirPodsStyle::Max},
    {0x2009U, L"Beats Studio3", PeripheralKind::Headphones, false, AirPodsStyle::Max},
    {0x2017U, L"Beats Studio Pro", PeripheralKind::Headphones, false, AirPodsStyle::Max},
    {0x2025U, L"Beats Solo 4", PeripheralKind::Headphones, false, AirPodsStyle::Max},
};

[[nodiscard]] inline const AirPodsModelSpec* LookupAppleAudioModel(uint16_t productId) noexcept {
    for (const AirPodsModelSpec& spec : kAppleAudioModels) {
        if (spec.productId == productId) return &spec;
    }
    return nullptr;
}

[[nodiscard]] inline AirPodsStyle ResolveAirPodsStyle(uint16_t vendorId, uint16_t productId,
    PeripheralKind kind, std::wstring_view name) noexcept;

[[nodiscard]] inline constexpr wchar_t AsciiLower(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch;
}

[[nodiscard]] inline bool EqualsAsciiI(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) return false;
    }
    return true;
}

[[nodiscard]] inline bool StartsWithAsciiI(std::wstring_view text, std::wstring_view prefix) noexcept {
    return text.size() >= prefix.size() && EqualsAsciiI(text.substr(0, prefix.size()), prefix);
}

[[nodiscard]] inline bool EndsWithAsciiI(std::wstring_view text, std::wstring_view suffix) noexcept {
    return text.size() >= suffix.size() && EqualsAsciiI(text.substr(text.size() - suffix.size()), suffix);
}

[[nodiscard]] inline bool ContainsAsciiI(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (EqualsAsciiI(haystack.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

[[nodiscard]] inline int HexNibble(wchar_t ch) noexcept {
    if (ch >= L'0' && ch <= L'9') return ch - L'0';
    if (ch >= L'a' && ch <= L'f') return 10 + (ch - L'a');
    if (ch >= L'A' && ch <= L'F') return 10 + (ch - L'A');
    return -1;
}

// Parse VID and PID from Windows PnP HardwareId strings (e.g. "VID&0001004C_PID&2024", "VID_046D&PID_B034").
[[nodiscard]] inline bool ParseVidPidFromHardwareId(std::wstring_view hwid,
    uint16_t& outVid, uint16_t& outPid) noexcept {
    outVid = 0;
    outPid = 0;
    bool gotVid = false, gotPid = false;
    for (size_t i = 0; i + 8U <= hwid.size() && !(gotVid && gotPid); ++i) {
        const wchar_t c0 = AsciiLower(hwid[i]);
        if ((c0 != L'v' && c0 != L'p') || AsciiLower(hwid[i + 1U]) != L'i' ||
            AsciiLower(hwid[i + 2U]) != L'd' || (hwid[i + 3U] != L'&' && hwid[i + 3U] != L'_')) {
            continue;
        }
        const bool isVid = (c0 == L'v');
        if ((isVid && gotVid) || (!isVid && gotPid)) continue;
        size_t pos = i + 4U, digits = 0;
        uint32_t val = 0;
        for (int nib = 0; pos < hwid.size() && digits < 8U && (nib = HexNibble(hwid[pos])) >= 0; ++pos, ++digits) {
            val = (val << 4U) | static_cast<uint32_t>(nib);
        }
        if (digits >= 4U) {
            (isVid ? outVid : outPid) = static_cast<uint16_t>(val & 0xFFFFU);
            (isVid ? gotVid : gotPid) = true;
            i = pos - 1U;
        }
    }
    return gotVid && gotPid;
}

[[nodiscard]] inline bool IsAppleAirPodsOrBeats(uint16_t vid, uint16_t pid,
    std::wstring_view name) noexcept {
    if (vid == kAppleVendorId && LookupAppleAudioModel(pid) != nullptr) return true;
    static constexpr std::wstring_view kNames[] = {
        L"airpods", L"powerbeats", L"beats fit", L"beats studio", L"beats solo",
    };
    for (const std::wstring_view needle : kNames) {
        if (ContainsAsciiI(name, needle)) return true;
    }
    return false;
}

[[nodiscard]] inline AirPodsStyle ResolveAirPodsStyle(uint16_t vendorId, uint16_t productId,
    PeripheralKind kind, std::wstring_view name) noexcept {
    if (vendorId == kAppleVendorId) {
        if (const AirPodsModelSpec* spec = LookupAppleAudioModel(productId)) return spec->style;
    }
    if (kind == PeripheralKind::AirPodsMax || ContainsAsciiI(name, L"airpods max")) {
        return AirPodsStyle::Max;
    }
    if (kind == PeripheralKind::BeatsEarbuds || ContainsAsciiI(name, L"airpods pro") ||
        ContainsAsciiI(name, L"pro 2") || ContainsAsciiI(name, L"pro 3")) {
        return AirPodsStyle::Pro;
    }
    if (ContainsAsciiI(name, L"airpods 3") || ContainsAsciiI(name, L"airpods (3") ||
        ContainsAsciiI(name, L"airpods 4") || ContainsAsciiI(name, L"3rd gen") ||
        ContainsAsciiI(name, L"4th gen")) {
        return AirPodsStyle::Gen3;
    }
    return AirPodsStyle::Normal;
}

// Classify a wireless peripheral from VID/PID, Bluetooth Class of Device, and name (zero heap allocs).
[[nodiscard]] inline PeripheralKind ClassifyPeripheral(uint16_t vid, uint16_t pid,
    uint32_t classOfDevice, std::wstring_view name) noexcept {
    if (vid == kAppleVendorId) {
        if (const AirPodsModelSpec* spec = LookupAppleAudioModel(pid)) return spec->kind;
    }
    if (!name.empty()) {
        char buf[128];
        const size_t len = std::min(name.size(), sizeof(buf));
        for (size_t i = 0; i < len; ++i) {
            const wchar_t ch = name[i];
            buf[i] = ch < 128 ? static_cast<char>(AsciiLower(ch)) : '?';
        }
        const std::string_view lower(buf, len);
        struct Rule { std::string_view key; PeripheralKind kind; };
        static constexpr Rule kRules[] = {
            {"airpods max", PeripheralKind::AirPodsMax},
            {"airpods", PeripheralKind::AirPods},
            {"beats fit", PeripheralKind::BeatsEarbuds},
            {"studio buds", PeripheralKind::BeatsEarbuds},
            {"powerbeats pro", PeripheralKind::BeatsEarbuds},
            {"solo buds", PeripheralKind::BeatsEarbuds},
            {"trackpad", PeripheralKind::Trackpad},
            {"touchpad", PeripheralKind::Trackpad},
            {"mouse", PeripheralKind::Mouse},
            {"mx master", PeripheralKind::Mouse},
            {"mx anywhere", PeripheralKind::Mouse},
            {"mx vertical", PeripheralKind::Mouse},
            {"g pro x", PeripheralKind::Mouse},
            {"deathadder", PeripheralKind::Mouse},
            {"viper", PeripheralKind::Mouse},
            {"basilisk", PeripheralKind::Mouse},
            {"aerox", PeripheralKind::Mouse},
            {"model o", PeripheralKind::Mouse},
            {"keyboard", PeripheralKind::Keyboard},
            {"keychron", PeripheralKind::Keyboard},
            {"mx keys", PeripheralKind::Keyboard},
            {"mx mechanical", PeripheralKind::Keyboard},
            {"hhkb", PeripheralKind::Keyboard},
            {"nuphy", PeripheralKind::Keyboard},
            {"anne pro", PeripheralKind::Keyboard},
            {"controller", PeripheralKind::Gamepad},
            {"gamepad", PeripheralKind::Gamepad},
            {"xbox", PeripheralKind::Gamepad},
            {"dualsense", PeripheralKind::Gamepad},
            {"dualshock", PeripheralKind::Gamepad},
            {"joy-con", PeripheralKind::Gamepad},
            {"8bitdo", PeripheralKind::Gamepad},
            {"pencil", PeripheralKind::Pen},
            {"stylus", PeripheralKind::Pen},
            {"slim pen", PeripheralKind::Pen},
            {"surface pen", PeripheralKind::Pen},
            {"speaker", PeripheralKind::Speaker},
            {"soundbar", PeripheralKind::Speaker},
            {"homepod", PeripheralKind::Speaker},
            {"boom", PeripheralKind::Speaker},
            {"flip ", PeripheralKind::Speaker},
            {"charge ", PeripheralKind::Speaker},
            {"pulse ", PeripheralKind::Speaker},
            {"headphone", PeripheralKind::Headphones},
            {"headset", PeripheralKind::Headphones},
            {"earbud", PeripheralKind::Headphones},
            {"earphone", PeripheralKind::Headphones},
            {"buds", PeripheralKind::Headphones},
            {"wh-1000", PeripheralKind::Headphones},
            {"wf-1000", PeripheralKind::Headphones},
            {"quietcomfort", PeripheralKind::Headphones},
            {"bose", PeripheralKind::Headphones},
            {"beats", PeripheralKind::Headphones},
            {"momentum", PeripheralKind::Headphones},
            {"arctis", PeripheralKind::Headphones},
            {"cloud ", PeripheralKind::Headphones},
        };
        for (const Rule& r : kRules) {
            if (lower.find(r.key) != std::string_view::npos) return r.kind;
        }
    }
    if (classOfDevice != 0U) {
        const uint32_t major = (classOfDevice >> 8U) & 0x1FU;
        const uint32_t minor = (classOfDevice >> 2U) & 0x3FU;
        if (major == 0x05U) {
            const uint32_t hi = (minor >> 4U) & 0x03U, lo = minor & 0x0FU;
            if (hi == 0x01U || hi == 0x03U) return PeripheralKind::Keyboard;
            if (hi == 0x02U) return PeripheralKind::Mouse;
            if (lo == 0x01U || lo == 0x02U) return PeripheralKind::Gamepad;
            if (lo == 0x05U) return PeripheralKind::Pen;
        } else if (major == 0x04U) {
            return minor == 0x05U ? PeripheralKind::Speaker : PeripheralKind::Headphones;
        }
    }
    return PeripheralKind::Unknown;
}

struct PeripheralBatteryDevice {
    std::wstring id;
    std::wstring name;
    uint64_t bluetoothAddress = 0;
    uint16_t vendorId = 0;
    uint16_t productId = 0;
    PeripheralKind kind = PeripheralKind::Unknown;
    BatterySource source = BatterySource::Unknown;
    bool connected = true;
    int batteryPercent = -1;
    bool charging = false;
    bool hasSplitPods = false;
    int leftPercent = -1;
    int rightPercent = -1;
    int casePercent = -1;
    bool leftCharging = false;
    bool rightCharging = false;
    bool caseCharging = false;
    bool leftInEar = false;
    bool rightInEar = false;

    [[nodiscard]] bool HasAnyBattery() const noexcept {
        return batteryPercent >= 0 || leftPercent >= 0 || rightPercent >= 0 || casePercent >= 0;
    }

    [[nodiscard]] int SummaryPercent() const noexcept {
        if (!hasSplitPods) return batteryPercent;
        int low = 101;
        if (leftPercent >= 0) low = std::min(low, leftPercent);
        if (rightPercent >= 0) low = std::min(low, rightPercent);
        if (low <= 100) return low;
        return batteryPercent >= 0 ? batteryPercent : casePercent;
    }

    [[nodiscard]] bool AnyCharging() const noexcept {
        return hasSplitPods ? (leftCharging || rightCharging || caseCharging || charging) : charging;
    }

    [[nodiscard]] AirPodsStyle ResolvedAirPodsStyle() const noexcept {
        return ResolveAirPodsStyle(vendorId, productId, kind, name);
    }

    bool operator==(const PeripheralBatteryDevice&) const = default;
};

struct PeripheralBatterySnapshot {
    std::vector<PeripheralBatteryDevice> devices;
    bool initialized = false;
    bool scanning = false;
    bool bluetoothRadioOn = true;
    uint64_t stamp = 0;

    bool operator==(const PeripheralBatterySnapshot&) const = default;
};

[[nodiscard]] inline bool SnapshotsEqualIgnoringStamp(
    const PeripheralBatterySnapshot& a, const PeripheralBatterySnapshot& b) noexcept {
    return a.initialized == b.initialized && a.scanning == b.scanning &&
        a.bluetoothRadioOn == b.bluetoothRadioOn && a.devices == b.devices;
}

struct AppleProximityBattery {
    uint16_t productId = 0;
    const wchar_t* modelName = L"AirPods";
    PeripheralKind kind = PeripheralKind::AirPods;
    bool hasSplitPods = true;
    int leftPercent = -1, rightPercent = -1, casePercent = -1;
    bool leftCharging = false, rightCharging = false, caseCharging = false;
    bool leftInEar = false, rightInEar = false, lidOpen = false;
    int rssi = -60;
};

// Parse Apple Continuity BLE Manufacturer Data (0x004C), Proximity Pairing (type 0x07).
// Wire format (bytes [0..1] = 0x07, len >= 0x12):
//   [2]     = prefix/status (bit 0 set on paired beacons, typically 0x01)
//   [3..4]  = Apple Bluetooth Product ID, little-endian (e.g. 0x0E 0x20 = 0x200E AirPods Pro)
//   [5]     = status flags (bit 5 == 0 => flipped nibbles; in-ear bits 0x02/0x08)
//   [6]     = pod battery nibbles (0..10 -> 0..100%, 0x0F -> unavailable)
//   [7]     = high nibble: charging flags (L/R/Case); low nibble: case battery
//   [8]     = lid open counter (bit 3 == 0 => lid open)
// Rejects 15-byte 0x07/0x0F MAC-address frames (len < 0x12).
[[nodiscard]] inline bool ParseAppleProximityBattery(const uint8_t* data, size_t size,
    AppleProximityBattery& out) noexcept {
    out = {};
    if (data == nullptr || size < 10U) return false;
    for (size_t off = 0; off + 2U <= size;) {
        const uint8_t type = data[off], len = data[off + 1U];
        if (type == 0x07U && len >= 0x12U && off + 2U + static_cast<size_t>(len) <= size) {
            const uint8_t* p = data + off;
            // Only 0x00 (pairing mode) uses a different layout; other non-zero mode
            // bytes (0x01, 0x02, 0x04, ...) carry the standard battery fields.
            if (p[2] == 0x00U) return false;
            // Real AirPods beacons send Model ID little-endian (e.g. 0x24, 0x20 -> 0x2024).
            uint16_t modelId = static_cast<uint16_t>(p[3] | (static_cast<uint16_t>(p[4]) << 8U));
            const AirPodsModelSpec* spec = LookupAppleAudioModel(modelId);
            if (spec == nullptr) {
                const uint16_t beId = static_cast<uint16_t>((static_cast<uint16_t>(p[3]) << 8U) | p[4]);
                spec = LookupAppleAudioModel(beId);
                if (spec != nullptr) modelId = beId;
            }
            if (spec == nullptr) return false;
            const uint8_t status = p[5];
            const bool flipped = (status & 0x20U) == 0U;
            const uint8_t podHi = static_cast<uint8_t>((p[6] >> 4U) & 0x0FU);
            const uint8_t podLo = static_cast<uint8_t>(p[6] & 0x0FU);
            const uint8_t chg = static_cast<uint8_t>((p[7] >> 4U) & 0x0FU);
            const uint8_t caseNib = static_cast<uint8_t>(p[7] & 0x0FU);
            auto dec = [](uint8_t n) noexcept -> int { return n <= 10U ? static_cast<int>(n) * 10 : -1; };

            out.productId = modelId;
            out.modelName = spec->name;
            out.kind = spec->kind;
            out.hasSplitPods = spec->hasSplitPods;
            out.leftPercent = dec(flipped ? podHi : podLo);
            out.rightPercent = dec(flipped ? podLo : podHi);
            out.casePercent = spec->hasSplitPods ? dec(caseNib) : -1;
            out.leftCharging = (chg & (flipped ? 0x02U : 0x01U)) != 0U;
            out.rightCharging = (chg & (flipped ? 0x01U : 0x02U)) != 0U;
            out.caseCharging = spec->hasSplitPods && ((chg & 0x04U) != 0U);
            out.leftInEar = (status & (flipped ? 0x02U : 0x08U)) != 0U;
            out.rightInEar = (status & (flipped ? 0x08U : 0x02U)) != 0U;
            out.lidOpen = (p[8] & 0x08U) == 0U;

            if (!spec->hasSplitPods) {
                out.leftPercent = out.leftPercent >= 0 ? out.leftPercent : out.rightPercent;
                out.leftCharging = out.leftCharging || out.rightCharging;
                out.rightPercent = out.casePercent = -1;
                out.rightCharging = out.caseCharging = false;
            }
            return out.leftPercent >= 0 || out.rightPercent >= 0 || out.casePercent >= 0;
        }
        if (len == 0U) break;
        off += 2U + static_cast<size_t>(len);
    }
    return false;
}

struct AppleAapBattery {
    bool hasSingle = false, singleCharging = false;
    int singlePercent = -1;
    bool hasLeft = false, leftCharging = false;
    int leftPercent = -1;
    bool hasRight = false, rightCharging = false;
    int rightPercent = -1;
    bool hasCase = false, caseCharging = false;
    int casePercent = -1;
};

// Parse Apple Accessory Protocol (AAP) battery notification (04 00 04 00 04 00 <count> <5-byte records>...).
[[nodiscard]] inline bool ParseAppleAapBatteryPacket(const uint8_t* data, size_t size,
    AppleAapBattery& out) noexcept {
    out = {};
    if (data == nullptr || size < 12U || data[0] != 0x04U || data[1] != 0x00U ||
        data[2] != 0x04U || data[3] != 0x00U || data[4] != 0x04U || data[5] != 0x00U) {
        return false;
    }
    const size_t count = data[6];
    if (count == 0U || count > 4U || size < 7U + count * 5U) return false;
    bool any = false;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* r = data + 7U + i * 5U;
        const int pct = (r[3] != 0x04U && r[2] <= 100U) ? static_cast<int>(r[2]) : -1;
        const bool chg = (r[3] == 0x01U);
        auto set = [&](bool& has, int& lvl, bool& c) noexcept {
            has = true; lvl = pct; c = chg; any = any || pct >= 0;
        };
        if (r[0] == 0x01U) set(out.hasSingle, out.singlePercent, out.singleCharging);
        else if (r[0] == 0x02U) set(out.hasRight, out.rightPercent, out.rightCharging);
        else if (r[0] == 0x04U) set(out.hasLeft, out.leftPercent, out.leftCharging);
        else if (r[0] == 0x08U) set(out.hasCase, out.casePercent, out.caseCharging);
    }
    return any;
}

[[nodiscard]] inline int XInputLevelToPercent(uint8_t xinputLevel) noexcept {
    static constexpr int kLevels[4] = {5, 25, 65, 100};
    return xinputLevel < 4U ? kLevels[xinputLevel] : -1;
}

// ---- Logitech HID++ 2.0 Battery Decoders (Unifying / Logi Bolt / Lightspeed) ----
struct HidppBatteryReading {
    int percent = -1;
    bool charging = false;
};

// Feature 0x1004 (Unified Battery), fn 1 get_battery_info: payload [pct, level, status].
[[nodiscard]] inline bool ParseHidppUnifiedBattery(const uint8_t* payload, size_t len,
    HidppBatteryReading& out) noexcept {
    out = {};
    if (payload == nullptr || len < 3U) return false;
    const uint8_t pct = payload[0], level = payload[1], status = payload[2];
    if (status > 7U) return false;
    out.charging = (status == 1U || status == 2U || status == 3U || status == 4U);
    if (pct >= 1U && pct <= 100U) {
        out.percent = static_cast<int>(pct);
    } else if (status == 3U) {
        out.percent = 100;
    } else if (level == 8U) {
        out.percent = 100;
    } else if (level == 4U) {
        out.percent = 60;
    } else if (level == 2U) {
        out.percent = 20;
    } else if (level == 1U) {
        out.percent = 5;
    } else {
        return false;
    }
    return true;
}

// Feature 0x1000 (Legacy Battery Status), fn 0 get_battery_level_status: payload [pct, next, status].
[[nodiscard]] inline bool ParseHidppBatteryStatus(const uint8_t* payload, size_t len,
    HidppBatteryReading& out) noexcept {
    out = {};
    if (payload == nullptr || len < 3U) return false;
    const uint8_t pct = payload[0], status = payload[2];
    if (status > 7U || pct > 100U) return false;
    out.charging = (status == 1U || status == 2U || status == 3U || status == 4U);
    if (pct > 0U || status == 0U) {
        out.percent = static_cast<int>(pct);
    } else if (status == 3U) {
        out.percent = 100;
    } else {
        return false;
    }
    return true;
}

// Single-cell Li-Po discharge curve (mV -> 0..100%) matching Linux hid-logitech-hidpp.
[[nodiscard]] inline int LipoMvToPercent(int mv) noexcept {
    static constexpr auto kLut = []() consteval {
        struct Pt { int mv; int pct; };
        constexpr Pt kCurve[] = {
            {3500, 0}, {3650, 5}, {3700, 10}, {3740, 20}, {3780, 35},
            {3820, 50}, {3880, 65}, {3950, 80}, {4050, 92}, {4180, 100},
        };
        constexpr size_t kN = sizeof(kCurve) / sizeof(kCurve[0]);
        std::array<uint8_t, 681U> lut{};
        for (size_t idx = 0; idx < lut.size(); ++idx) {
            const int v = 3500 + static_cast<int>(idx);
            int pct = 100;
            for (size_t i = 0; i + 1U < kN; ++i) {
                if (v <= kCurve[i + 1U].mv) {
                    const int dMv = kCurve[i + 1U].mv - kCurve[i].mv;
                    const int dPct = kCurve[i + 1U].pct - kCurve[i].pct;
                    pct = kCurve[i].pct + ((v - kCurve[i].mv) * dPct + dMv / 2) / dMv;
                    break;
                }
            }
            lut[idx] = static_cast<uint8_t>(pct);
        }
        return lut;
    }();
    if (mv <= 3500) return 0;
    if (mv >= 4180) return 100;
    return static_cast<int>(kLut[static_cast<size_t>(mv - 3500)]);
}

// Feature 0x1001 (Battery Voltage, G-series Lightspeed), fn 0: payload [mvHi, mvLo, flags].
[[nodiscard]] inline bool ParseHidppBatteryVoltage(const uint8_t* payload, size_t len,
    HidppBatteryReading& out) noexcept {
    out = {};
    if (payload == nullptr || len < 3U) return false;
    const int mv = (static_cast<int>(payload[0]) << 8) | static_cast<int>(payload[1]);
    if (mv < 2000 || mv > 5500) return false;
    const uint8_t flags = payload[2];
    const bool extPower = (flags & 0x80U) != 0U;
    const uint8_t chgCode = flags & 0x07U;
    out.charging = extPower && (chgCode == 0U || chgCode == 1U);
    out.percent = (extPower && chgCode == 1U) ? 100 : LipoMvToPercent(mv);
    return true;
}

[[nodiscard]] inline PeripheralKind HidppDeviceTypeToKind(uint8_t devType) noexcept {
    switch (devType) {
    case 0U: return PeripheralKind::Keyboard;
    case 3U: case 5U: return PeripheralKind::Mouse;
    case 4U: return PeripheralKind::Trackpad;
    case 8U: return PeripheralKind::Headphones;
    default: return PeripheralKind::Unknown;
    }
}

[[nodiscard]] inline BatteryLevelBand ClassifyBatteryBand(int percent, bool charging) noexcept {
    if (percent < 0) return BatteryLevelBand::Unknown;
    if (charging) return BatteryLevelBand::Charging;
    return percent <= kLowBatteryThreshold ? BatteryLevelBand::Low : BatteryLevelBand::Normal;
}

struct BatteryColorRgb { uint8_t r = 48, g = 209, b = 88; };

// Authentic macOS BatteryCenterUI systemGreen / systemRed colors.
[[nodiscard]] inline BatteryColorRgb ResolveBatteryColor(int percent, bool charging,
    bool lightSurface) noexcept {
    if (ClassifyBatteryBand(percent, charging) == BatteryLevelBand::Low) {
        return lightSurface ? BatteryColorRgb{255, 59, 48} : BatteryColorRgb{255, 69, 58};
    }
    return lightSurface ? BatteryColorRgb{52, 199, 89} : BatteryColorRgb{48, 209, 88};
}

[[nodiscard]] inline uint32_t DesiredBatteryPollIntervalMs(bool homeTileVisible,
    bool batteryPageOpen) noexcept {
    return batteryPageOpen ? 3000U : (homeTileVisible ? 5000U : 0U);
}

inline void ApplyAapBattery(PeripheralBatteryDevice& dev, const AppleAapBattery& aap) noexcept {
    dev.source = BatterySource::AppleAap;
    if (aap.hasLeft || aap.hasRight || aap.hasCase) {
        dev.hasSplitPods = true;
        if (aap.hasLeft) { dev.leftPercent = aap.leftPercent; dev.leftCharging = aap.leftCharging; }
        if (aap.hasRight) { dev.rightPercent = aap.rightPercent; dev.rightCharging = aap.rightCharging; }
        if (aap.hasCase) { dev.casePercent = aap.casePercent; dev.caseCharging = aap.caseCharging; }
        if (const int s = dev.SummaryPercent(); s >= 0) dev.batteryPercent = s;
        dev.charging = dev.leftCharging || dev.rightCharging;
    } else if (aap.hasSingle && aap.singlePercent >= 0) {
        dev.hasSplitPods = false;
        dev.batteryPercent = aap.singlePercent;
        dev.charging = aap.singleCharging;
    }
}

// Merge a new BLE Continuity beacon into a per-model accumulator without
// overwriting valid Left/Right/Case levels when a subsequent packet omits a
// component (e.g., AirPods Pro 2 buds broadcast case=0x0F while the MagSafe
// case broadcasts left=0x0F, right=0x0F, case=70% on its own schedule).
struct AccumulatedAppleBeacon {
    AppleProximityBattery data{};
    uint64_t leftSeenAt = 0;
    uint64_t rightSeenAt = 0;
    uint64_t caseSeenAt = 0;
    uint64_t lastSeenAt = 0;
};

inline bool MergeAppleProximityBeacon(AccumulatedAppleBeacon& acc,
    const AppleProximityBattery& incoming, uint64_t nowMs) noexcept {
    bool changed = acc.lastSeenAt == 0ULL;
    acc.data.productId = incoming.productId;
    acc.data.modelName = incoming.modelName;
    acc.data.kind = incoming.kind;
    acc.data.hasSplitPods = incoming.hasSplitPods;
    acc.data.rssi = std::max(acc.data.rssi == 0 ? incoming.rssi : acc.data.rssi, incoming.rssi);
    if (acc.lastSeenAt == 0ULL || nowMs - acc.lastSeenAt > 3000ULL) {
        acc.data.rssi = incoming.rssi;
    }
    if (acc.data.lidOpen != incoming.lidOpen && (incoming.casePercent >= 0 || incoming.lidOpen)) {
        acc.data.lidOpen = incoming.lidOpen;
        changed = true;
    }
    if (incoming.leftPercent >= 0) {
        if (acc.data.leftPercent != incoming.leftPercent || acc.data.leftCharging != incoming.leftCharging) {
            changed = true;
        }
        acc.data.leftPercent = incoming.leftPercent;
        acc.data.leftCharging = incoming.leftCharging;
        acc.data.leftInEar = incoming.leftInEar;
        acc.leftSeenAt = nowMs;
    }
    if (incoming.rightPercent >= 0) {
        if (acc.data.rightPercent != incoming.rightPercent || acc.data.rightCharging != incoming.rightCharging) {
            changed = true;
        }
        acc.data.rightPercent = incoming.rightPercent;
        acc.data.rightCharging = incoming.rightCharging;
        acc.data.rightInEar = incoming.rightInEar;
        acc.rightSeenAt = nowMs;
    }
    if (incoming.casePercent >= 0) {
        if (acc.data.casePercent != incoming.casePercent || acc.data.caseCharging != incoming.caseCharging) {
            changed = true;
        }
        acc.data.casePercent = incoming.casePercent;
        acc.data.caseCharging = incoming.caseCharging;
        acc.caseSeenAt = nowMs;
    }
    acc.lastSeenAt = nowMs;
    return changed;
}

// Expire stale components independently (buds: 60 s; case: 10 min since closed
// cases sleep or broadcast infrequently). Returns false when nothing remains.
inline bool PruneAppleBeacon(AccumulatedAppleBeacon& acc, uint64_t nowMs,
    uint64_t podExpiryMs = 60000ULL, uint64_t caseExpiryMs = 600000ULL) noexcept {
    if (acc.data.leftPercent >= 0 && nowMs - acc.leftSeenAt > podExpiryMs) {
        acc.data.leftPercent = -1;
        acc.data.leftCharging = false;
    }
    if (acc.data.rightPercent >= 0 && nowMs - acc.rightSeenAt > podExpiryMs) {
        acc.data.rightPercent = -1;
        acc.data.rightCharging = false;
    }
    if (acc.data.casePercent >= 0 && nowMs - acc.caseSeenAt > caseExpiryMs) {
        acc.data.casePercent = -1;
        acc.data.caseCharging = false;
    }
    return acc.data.leftPercent >= 0 || acc.data.rightPercent >= 0 || acc.data.casePercent >= 0;
}

inline void ApplyBleProximityBattery(PeripheralBatteryDevice& dev,
    const AppleProximityBattery& ble, bool overwriteAap = false) noexcept {
    if (!overwriteAap && dev.source == BatterySource::AppleAap) {
        if (dev.hasSplitPods && dev.casePercent < 0 && ble.casePercent >= 0) {
            dev.casePercent = ble.casePercent;
            dev.caseCharging = ble.caseCharging;
        }
        return;
    }
    dev.source = BatterySource::AppleBleBeacon;
    if (dev.vendorId != kAppleVendorId || LookupAppleAudioModel(dev.productId) == nullptr) {
        dev.vendorId = kAppleVendorId;
        dev.productId = ble.productId;
    }
    if (dev.kind == PeripheralKind::Unknown || dev.kind == PeripheralKind::Headphones) dev.kind = ble.kind;
    dev.hasSplitPods = ble.hasSplitPods;
    if (ble.hasSplitPods) {
        if (ble.leftPercent >= 0) { dev.leftPercent = ble.leftPercent; dev.leftCharging = ble.leftCharging; dev.leftInEar = ble.leftInEar; }
        if (ble.rightPercent >= 0) { dev.rightPercent = ble.rightPercent; dev.rightCharging = ble.rightCharging; dev.rightInEar = ble.rightInEar; }
        if (ble.casePercent >= 0) { dev.casePercent = ble.casePercent; dev.caseCharging = ble.caseCharging; }
        if (const int s = dev.SummaryPercent(); s >= 0) dev.batteryPercent = s;
        dev.charging = dev.leftCharging || dev.rightCharging;
    } else if (ble.leftPercent >= 0) {
        dev.batteryPercent = ble.leftPercent;
        dev.charging = ble.leftCharging;
    }
}

[[nodiscard]] inline int SourcePriority(BatterySource src) noexcept {
    switch (src) {
    case BatterySource::AppleAap: return 6;
    case BatterySource::AppleBleBeacon: return 5;
    case BatterySource::BluetoothPnp: return 4;
    case BatterySource::BluetoothGatt: return 3;
    case BatterySource::WirelessHid: return 2;
    case BatterySource::WirelessXInput: return 1;
    default: return 0;
    }
}

namespace detail {

inline size_t AppendUint(wchar_t* dst, size_t val) noexcept {
    wchar_t rev[24];
    size_t n = 0;
    do { rev[n++] = static_cast<wchar_t>(L'0' + (val % 10U)); val /= 10U; } while (val != 0U);
    for (size_t i = 0; i < n; ++i) dst[i] = rev[n - 1U - i];
    return n;
}

}  // namespace detail

// In-place merge, deduplication, BLE beacon enrichment, and priority sort.
[[nodiscard]] inline std::vector<PeripheralBatteryDevice> MergePeripheralDevices(
    std::vector<PeripheralBatteryDevice> raw,
    const std::vector<AppleProximityBattery>& nearbyBeacons) {
    size_t writeIdx = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
        PeripheralBatteryDevice& cand = raw[i];
        PeripheralBatteryDevice* dup = nullptr;
        for (size_t j = 0; j < writeIdx; ++j) {
            if ((raw[j].bluetoothAddress != 0ULL && raw[j].bluetoothAddress == cand.bluetoothAddress) ||
                (!raw[j].id.empty() && raw[j].id == cand.id)) {
                dup = &raw[j];
                break;
            }
        }
        if (dup == nullptr) {
            if (writeIdx != i) raw[writeIdx] = std::move(cand);
            ++writeIdx;
            continue;
        }
        if (dup->name.empty() && !cand.name.empty()) dup->name = std::move(cand.name);
        if (dup->vendorId == 0U) dup->vendorId = cand.vendorId;
        if (dup->productId == 0U) dup->productId = cand.productId;
        if (dup->kind == PeripheralKind::Unknown) dup->kind = cand.kind;
        dup->connected = dup->connected || cand.connected;
        if (SourcePriority(cand.source) > SourcePriority(dup->source) ||
            (!dup->HasAnyBattery() && cand.HasAnyBattery())) {
            dup->source = cand.source;
            dup->batteryPercent = cand.batteryPercent;
            dup->charging = cand.charging;
            if (cand.hasSplitPods) {
                dup->hasSplitPods = true;
                dup->leftPercent = cand.leftPercent; dup->rightPercent = cand.rightPercent; dup->casePercent = cand.casePercent;
                dup->leftCharging = cand.leftCharging; dup->rightCharging = cand.rightCharging; dup->caseCharging = cand.caseCharging;
                dup->leftInEar = cand.leftInEar; dup->rightInEar = cand.rightInEar;
            }
        }
    }
    raw.resize(writeIdx);

    for (const AppleProximityBattery& beacon : nearbyBeacons) {
        PeripheralBatteryDevice* matched = nullptr;
        for (PeripheralBatteryDevice& dev : raw) {
            if (dev.vendorId == kAppleVendorId && dev.productId == beacon.productId) { matched = &dev; break; }
        }
        if (matched == nullptr) {
            for (PeripheralBatteryDevice& dev : raw) {
                if (dev.kind == beacon.kind && (dev.kind == PeripheralKind::AirPods ||
                    dev.kind == PeripheralKind::AirPodsMax || dev.kind == PeripheralKind::BeatsEarbuds)) {
                    matched = &dev;
                    break;
                }
            }
        }
        if (matched != nullptr) {
            ApplyBleProximityBattery(*matched, beacon, false);
        } else if (beacon.lidOpen || beacon.rssi >= kBleUnmatchedMinRssiDbm) {
            PeripheralBatteryDevice nearby;
            wchar_t idBuf[24] = L"ble-apple:";
            const size_t n = 10U + detail::AppendUint(idBuf + 10U, beacon.productId);
            nearby.id.assign(idBuf, n);
            nearby.name = beacon.modelName;
            nearby.vendorId = kAppleVendorId;
            nearby.productId = beacon.productId;
            nearby.kind = beacon.kind;
            nearby.connected = false;
            ApplyBleProximityBattery(nearby, beacon, true);
            if (nearby.HasAnyBattery()) raw.push_back(std::move(nearby));
        }
    }

    const bool hasExactGamepad = std::any_of(raw.begin(), raw.end(), [](const PeripheralBatteryDevice& d) {
        return d.kind == PeripheralKind::Gamepad && d.source != BatterySource::WirelessXInput && d.HasAnyBattery();
    });
    std::erase_if(raw, [&](const PeripheralBatteryDevice& d) {
        return !d.HasAnyBattery() || (hasExactGamepad && d.source == BatterySource::WirelessXInput);
    });

    auto sortRank = [](const PeripheralBatteryDevice& d) noexcept -> uint8_t {
        return static_cast<uint8_t>((d.connected ? 0U : 4U) |
            (ClassifyBatteryBand(d.SummaryPercent(), d.AnyCharging()) == BatteryLevelBand::Low ? 0U : 2U) |
            ((d.kind == PeripheralKind::AirPods || d.kind == PeripheralKind::AirPodsMax) ? 0U : 1U));
    };
    std::sort(raw.begin(), raw.end(), [&](const PeripheralBatteryDevice& a, const PeripheralBatteryDevice& b) noexcept {
        const uint8_t ra = sortRank(a), rb = sortRank(b);
        return ra != rb ? ra < rb : (a.name != b.name ? a.name < b.name : a.id < b.id);
    });
    return raw;
}

[[nodiscard]] inline const PeripheralBatteryDevice* PrimaryTileDevice(
    const PeripheralBatterySnapshot& snap) noexcept {
    if (snap.devices.empty()) return nullptr;
    const PeripheralBatteryDevice* lowest = nullptr;
    int lowestPct = 101;
    for (const PeripheralBatteryDevice& dev : snap.devices) {
        const int pct = dev.SummaryPercent();
        if (pct >= 0 && pct < lowestPct) { lowestPct = pct; lowest = &dev; }
    }
    return (lowest != nullptr && lowestPct <= kLowBatteryThreshold && !lowest->AnyCharging())
        ? lowest : &snap.devices.front();
}

[[nodiscard]] inline std::wstring FormatBatteryTileStatus(
    const PeripheralBatterySnapshot& snap, bool radioOn) {
    if (!snap.initialized && snap.scanning) return L"Checking\u2026";
    if (snap.devices.empty()) return radioOn ? L"No devices" : L"Bluetooth off";
    const PeripheralBatteryDevice* primary = PrimaryTileDevice(snap);
    const int pct = primary != nullptr ? primary->SummaryPercent() : -1;
    wchar_t buf[48];
    size_t len = 0;
    if (snap.devices.size() == 1U) {
        if (pct < 0) return L"1 device";
        len = detail::AppendUint(buf, static_cast<size_t>(pct));
        buf[len++] = L'%';
        return std::wstring(buf, len);
    }
    len = detail::AppendUint(buf, snap.devices.size());
    for (const wchar_t ch : std::wstring_view(L" devices")) buf[len++] = ch;
    if (pct >= 0 && pct <= kLowBatteryThreshold) {
        buf[len++] = L' '; buf[len++] = L'\u00B7'; buf[len++] = L' ';
        len += detail::AppendUint(buf + len, static_cast<size_t>(pct));
        buf[len++] = L'%';
    }
    return std::wstring(buf, len);
}

[[nodiscard]] inline std::wstring FormatBatteryTileStatus(const PeripheralBatterySnapshot& snap) {
    return FormatBatteryTileStatus(snap, snap.bluetoothRadioOn);
}

[[nodiscard]] inline const wchar_t* FormatDeviceSubtitle(const PeripheralBatteryDevice& dev) noexcept {
    const int pct = dev.SummaryPercent();
    if (!dev.connected) return L"Nearby \u00B7 Case open";
    if (dev.hasSplitPods) {
        if (dev.leftCharging || dev.rightCharging || dev.caseCharging) return L"Charging";
        return (pct >= 0 && pct <= kLowBatteryThreshold) ? L"Low Battery" : L"Connected";
    }
    if (dev.charging) return pct == 100 ? L"Charged" : L"Charging";
    if (pct >= 0 && pct <= kLowBatteryThreshold) return L"Low Battery";
    switch (dev.source) {
    case BatterySource::AppleAap: return L"AirPods";
    case BatterySource::AppleBleBeacon: return L"AirPods \u00B7 BLE";
    case BatterySource::BluetoothPnp: return L"Bluetooth";
    case BatterySource::BluetoothGatt: return L"Bluetooth LE";
    default: return L"Wireless";
    }
}

}  // namespace peripheral_battery
