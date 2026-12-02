#pragma once

// Portable fan-control math, curve evaluation, hysteresis/slew limiting,
// fan-to-tachometer identification pairing, Super I/O chip tables, laptop EC
// allowlist profiles, worker sleep policy, and INI persistence.
// Kept Win32-free so unit tests build and run both on Windows and off-Windows.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace fan_policy {

enum class FanControlMode : uint8_t {
    Auto = 0,
    Quiet = 1,
    Balanced = 2,
    Performance = 3,
    Manual = 4,
};

enum class FanTempSource : uint8_t {
    Cpu = 0,
    Gpu = 1,
    MaxCpuGpu = 2,
};

enum class FanBackendKind : uint8_t {
    Unknown = 0,
    NvidiaNvapi,
    NvidiaNvml,
    AmdAdl,
    SuperIoNuvoton,
    SuperIoIte,
    SuperIoFintek,
    LaptopAsusWmi,
    LaptopLenovoWmi,
    LaptopAlienwareWmi,
    LaptopHpWmi,
    LaptopAcerWmi,
    LaptopDellSmm,
    LaptopAcpiEc,
    AcpiReadOnly,
};

struct FanCurvePoint {
    int tempC = 0;
    int percent = 0;

    constexpr bool operator==(const FanCurvePoint&) const = default;
};

inline constexpr size_t kCustomCurvePoints = 5;
using FanCurveArray = std::array<FanCurvePoint, kCustomCurvePoints>;

inline constexpr int kCurveMinTempC = 20;
inline constexpr int kCurveMaxTempC = 95;
inline constexpr int kCurveMinPointGapC = 3;

struct FanSlewState {
    int lastAppliedPct = -1;
    int lastTempC = -1;
};

inline constexpr int kEmergencyCpuTempC = 90;
inline constexpr int kEmergencyGpuTempC = 86;
inline constexpr int kIdentifyPulsePct = 85;
inline constexpr int kIdentifyMinDeltaRpm = 180;
inline constexpr int kDefaultHysteresisPct = 2;
inline constexpr int kDefaultMaxStepUpPct = 15;
inline constexpr int kDefaultMaxStepDownPct = 8;
inline constexpr int kMaxFans = 16;

// Built-in curves tuned for desktop & laptop thermals with low acoustic churn.
inline constexpr std::array<FanCurvePoint, 5> kCurveQuiet = {{
    {40, 20},
    {60, 35},
    {75, 55},
    {85, 80},
    {92, 100},
}};

inline constexpr std::array<FanCurvePoint, 5> kCurveBalanced = {{
    {35, 30},
    {55, 45},
    {70, 68},
    {82, 90},
    {88, 100},
}};

inline constexpr std::array<FanCurvePoint, 4> kCurvePerformance = {{
    {30, 45},
    {50, 65},
    {65, 85},
    {78, 100},
}};

[[nodiscard]] inline const wchar_t* ModeLabel(FanControlMode mode) noexcept {
    switch (mode) {
    case FanControlMode::Auto:
        return L"Auto";
    case FanControlMode::Quiet:
        return L"Quiet";
    case FanControlMode::Balanced:
        return L"Balanced";
    case FanControlMode::Performance:
        return L"Cool";
    case FanControlMode::Manual:
        return L"Manual";
    default:
        return L"Auto";
    }
}

[[nodiscard]] inline const wchar_t* BackendShortName(FanBackendKind backend) noexcept {
    switch (backend) {
    case FanBackendKind::NvidiaNvapi:
        return L"NVAPI";
    case FanBackendKind::NvidiaNvml:
        return L"NVML";
    case FanBackendKind::AmdAdl:
        return L"AMD ADL";
    case FanBackendKind::SuperIoNuvoton:
        return L"Nuvoton";
    case FanBackendKind::SuperIoIte:
        return L"ITE";
    case FanBackendKind::SuperIoFintek:
        return L"Fintek";
    case FanBackendKind::LaptopAsusWmi:
        return L"ASUS WMI";
    case FanBackendKind::LaptopLenovoWmi:
        return L"Lenovo WMI";
    case FanBackendKind::LaptopAlienwareWmi:
        return L"Dell AWCC";
    case FanBackendKind::LaptopHpWmi:
        return L"HP WMI";
    case FanBackendKind::LaptopAcerWmi:
        return L"Acer WMI";
    case FanBackendKind::LaptopDellSmm:
        return L"Dell SMM";
    case FanBackendKind::LaptopAcpiEc:
        return L"ACPI EC";
    case FanBackendKind::AcpiReadOnly:
        return L"ACPI";
    default:
        return L"System";
    }
}

[[nodiscard]] inline int ClampPercent(int pct, int minPct = 0, int maxPct = 100) noexcept {
    const int lo = std::clamp(minPct, 0, 100);
    const int hi = std::clamp(maxPct, lo, 100);
    return std::clamp(pct, lo, hi);
}

// Piecewise-linear curve evaluation (pure integer rounded interpolation).
// Points must be sorted by tempC ascending.
[[nodiscard]] constexpr int EvaluateFanCurve(const FanCurvePoint* points, size_t count, int tempC,
    int minPct = 0, int maxPct = 100) noexcept {
    const int lo = minPct < 0 ? 0 : (minPct > 100 ? 100 : minPct);
    const int hi = maxPct < lo ? lo : (maxPct > 100 ? 100 : maxPct);
    auto clampVal = [lo, hi](int v) constexpr noexcept {
        return v < lo ? lo : (v > hi ? hi : v);
    };
    if (points == nullptr || count == 0) {
        return clampVal(50);
    }
    if (tempC <= points[0].tempC) {
        return clampVal(points[0].percent);
    }
    if (tempC >= points[count - 1].tempC) {
        return clampVal(points[count - 1].percent);
    }
    for (size_t i = 0; i + 1 < count; ++i) {
        const FanCurvePoint& a = points[i];
        const FanCurvePoint& b = points[i + 1];
        if (tempC <= b.tempC) {
            const int span = b.tempC - a.tempC;
            if (span <= 0) {
                return clampVal(b.percent);
            }
            const int num = (tempC - a.tempC) * (b.percent - a.percent);
            const int rounded = num >= 0 ? (num + span / 2) / span : (num - span / 2) / span;
            return clampVal(a.percent + rounded);
        }
    }
    return clampVal(points[count - 1].percent);
}

namespace detail {
inline constexpr size_t kPresetLutSize = 100;
template <size_t N>
consteval std::array<uint8_t, kPresetLutSize> BuildPresetLut(const std::array<FanCurvePoint, N>& curve) {
    std::array<uint8_t, kPresetLutSize> lut{};
    for (size_t t = 0; t < kPresetLutSize; ++t) {
        lut[t] = static_cast<uint8_t>(EvaluateFanCurve(curve.data(), N, static_cast<int>(t), 0, 100));
    }
    return lut;
}
inline constexpr auto kLutQuiet = BuildPresetLut(kCurveQuiet);
inline constexpr auto kLutBalanced = BuildPresetLut(kCurveBalanced);
inline constexpr auto kLutPerformance = BuildPresetLut(kCurvePerformance);
}  // namespace detail

[[nodiscard]] inline int EvaluatePresetCurve(FanControlMode mode, int tempC, int minPct = 0,
    int maxPct = 100) noexcept {
    const int idx = std::clamp(tempC, 0, static_cast<int>(detail::kPresetLutSize - 1U));
    int raw = 50;
    switch (mode) {
    case FanControlMode::Quiet:
        raw = detail::kLutQuiet[static_cast<size_t>(idx)];
        break;
    case FanControlMode::Balanced:
        raw = detail::kLutBalanced[static_cast<size_t>(idx)];
        break;
    case FanControlMode::Performance:
        raw = detail::kLutPerformance[static_cast<size_t>(idx)];
        break;
    default:
        break;
    }
    return ClampPercent(raw, minPct, maxPct);
}

inline void NormalizeFanCurve(FanCurveArray& curve, int minPct = 0, int maxPct = 100) noexcept {
    for (FanCurvePoint& pt : curve) {
        pt.tempC = std::clamp(pt.tempC, kCurveMinTempC, kCurveMaxTempC);
        pt.percent = ClampPercent(pt.percent, minPct, maxPct);
    }
    std::sort(curve.begin(), curve.end(), [](const FanCurvePoint& a, const FanCurvePoint& b) {
        return a.tempC < b.tempC;
    });
    // Forward pass: enforce minimum temperature separation between adjacent points.
    for (size_t i = 1; i < curve.size(); ++i) {
        const int minTemp = curve[i - 1].tempC + kCurveMinPointGapC;
        if (curve[i].tempC < minTemp) {
            curve[i].tempC = std::min(kCurveMaxTempC, minTemp);
        }
    }
    // Backward pass: pull earlier points left if the tail was clamped against kCurveMaxTempC.
    for (size_t i = curve.size() - 1; i > 0; --i) {
        const int maxPrev = curve[i].tempC - kCurveMinPointGapC;
        if (curve[i - 1].tempC > maxPrev) {
            curve[i - 1].tempC = std::max(kCurveMinTempC, maxPrev);
        }
    }
}

[[nodiscard]] inline bool IsDefaultBalancedCurve(const FanCurveArray& curve) noexcept {
    return curve == kCurveBalanced;
}

[[nodiscard]] inline int EvaluateFanCurveForChannel(FanControlMode mode, bool hasCustomCurve,
    const FanCurveArray& customCurve, int tempC, int minPct = 0, int maxPct = 100) noexcept {
    if (mode == FanControlMode::Balanced && hasCustomCurve) {
        return EvaluateFanCurve(customCurve.data(), customCurve.size(), tempC, minPct, maxPct);
    }
    return EvaluatePresetCurve(mode, tempC, minPct, maxPct);
}

[[nodiscard]] inline int SelectControlTempC(FanTempSource source, int cpuC, int gpuC) noexcept {
    switch (source) {
    case FanTempSource::Cpu:
        return cpuC >= 0 ? cpuC : gpuC;
    case FanTempSource::Gpu:
        return gpuC >= 0 ? gpuC : cpuC;
    case FanTempSource::MaxCpuGpu:
    default:
        if (cpuC >= 0 && gpuC >= 0) {
            return std::max(cpuC, gpuC);
        }
        return cpuC >= 0 ? cpuC : gpuC;
    }
}

[[nodiscard]] inline bool IsThermalEmergency(FanTempSource source, int cpuC, int gpuC) noexcept {
    if (source == FanTempSource::Gpu) {
        return gpuC >= kEmergencyGpuTempC;
    }
    if (source == FanTempSource::Cpu) {
        return cpuC >= kEmergencyCpuTempC;
    }
    return cpuC >= kEmergencyCpuTempC || gpuC >= kEmergencyGpuTempC;
}

// Compute the next hardware duty % and whether a hardware write should be
// emitted. Returns true if the caller must write `outPercent` to hardware.
[[nodiscard]] inline bool ComputeNextFanPercent(int desiredPct, bool thermalEmergency,
    int minPct, int maxPct, int hysteresisPct, int maxStepUpPct, int maxStepDownPct,
    FanSlewState& state, int& outPercent) noexcept {
    const int clampedDesired = ClampPercent(desiredPct, minPct, maxPct);
    if (thermalEmergency) {
        const int panicPct = ClampPercent(100, minPct, maxPct);
        const bool write = state.lastAppliedPct != panicPct;
        state.lastAppliedPct = panicPct;
        outPercent = panicPct;
        return write;
    }
    if (state.lastAppliedPct < 0) {
        state.lastAppliedPct = clampedDesired;
        outPercent = clampedDesired;
        return true;
    }
    const int delta = clampedDesired - state.lastAppliedPct;
    const int hyst = std::max(0, hysteresisPct);
    // Always allow reaching exact endpoints (minPct or maxPct) without sticking.
    const bool atEndpoint = (clampedDesired == ClampPercent(minPct, 0, 100) ||
                             clampedDesired == ClampPercent(maxPct, 0, 100));
    if (std::abs(delta) < hyst && !atEndpoint) {
        outPercent = state.lastAppliedPct;
        return false;
    }
    int next = clampedDesired;
    if (delta > 0 && maxStepUpPct > 0 && delta > maxStepUpPct) {
        next = state.lastAppliedPct + maxStepUpPct;
    } else if (delta < 0 && maxStepDownPct > 0 && -delta > maxStepDownPct) {
        next = state.lastAppliedPct - maxStepDownPct;
    }
    next = ClampPercent(next, minPct, maxPct);
    if (next == state.lastAppliedPct) {
        outPercent = state.lastAppliedPct;
        return false;
    }
    state.lastAppliedPct = next;
    outPercent = next;
    return true;
}

// Ultra-low-resource worker sleep policy (milliseconds).
// Returns 0 when the worker should park indefinitely on its condition variable:
// no UI is visible, no identify pulse is active, and every fan is in Auto mode.
[[nodiscard]] inline uint32_t DesiredFanPollIntervalMs(bool uiPageOpen, bool homeTileVisible,
    bool anyActiveControl, bool anyIdentifyActive) noexcept {
    if (anyIdentifyActive) {
        return 400U;
    }
    if (uiPageOpen) {
        return 1000U;
    }
    if (anyActiveControl) {
        return 2000U;
    }
    if (homeTileVisible) {
        return 2500U;
    }
    return 0U;
}

// Given baseline RPM readings across tachometer channels before pulsing a PWM
// output to kIdentifyPulsePct and readings after the spin-up window, return the
// best-matching tachometer index (or -1 if no tachometer responded reliably).
[[nodiscard]] inline int MatchIdentifiedTachometer(const std::vector<int>& baselineRpm,
    const std::vector<int>& pulsedRpm, int minDeltaRpm = kIdentifyMinDeltaRpm) noexcept {
    const size_t count = std::min(baselineRpm.size(), pulsedRpm.size());
    int bestIndex = -1;
    int bestDelta = 0;
    for (size_t i = 0; i < count; ++i) {
        const int base = baselineRpm[i];
        const int peak = pulsedRpm[i];
        if (peak <= 0) {
            continue;
        }
        const int effectiveBase = base > 0 ? base : 0;
        const int delta = peak - effectiveBase;
        // Require both an absolute RPM jump and a meaningful relative jump
        // (unless the fan started from 0 RPM / zero-RPM stop mode).
        const bool relOk = effectiveBase == 0 || (delta * 100 >= effectiveBase * 15);
        if (delta >= minDeltaRpm && relOk && delta > bestDelta) {
            bestDelta = delta;
            bestIndex = static_cast<int>(i);
        }
    }
    return bestIndex;
}

// ---- Super I/O desktop chip tables & register math ------------------------

enum class SuperIoFamily : uint8_t {
    None = 0,
    NuvotonNct677x,
    IteIt87xx,
    FintekF718xx,
};

struct SuperIoChipSpec {
    SuperIoFamily family = SuperIoFamily::None;
    const wchar_t* name = L"";
    int fanCount = 0;
    int pwmCount = 0;
    uint8_t hwmLdn = 0;
    bool nct679xLayout = false;
    bool ite16BitTach = true;
};

[[nodiscard]] inline SuperIoChipSpec IdentifyNuvotonChip(uint16_t chipId) noexcept {
    switch (chipId & 0xFFF0U) {
    case 0xB470U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6775F", 4, 3, 0x0B, false, false};
    case 0xC330U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6776F", 5, 3, 0x0B, false, false};
    case 0xC560U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6779D", 5, 5, 0x0B, true, false};
    case 0xC800U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6791D", 6, 6, 0x0B, true, false};
    case 0xC910U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6792D", 6, 6, 0x0B, true, false};
    case 0xD120U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6793D", 6, 6, 0x0B, true, false};
    case 0xD350U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6795D", 6, 6, 0x0B, true, false};
    case 0xD420U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6796D", 7, 7, 0x0B, true, false};
    case 0xD450U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6797D", 7, 7, 0x0B, true, false};
    case 0xD428U:
    case 0xD42AU:
    case 0xD590U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6798D", 7, 7, 0x0B, true, false};
    case 0xD800U:
        return {SuperIoFamily::NuvotonNct677x, L"NCT6799D", 7, 7, 0x0B, true, false};
    default:
        return {};
    }
}

[[nodiscard]] inline SuperIoChipSpec IdentifyIteChip(uint16_t chipId) noexcept {
    switch (chipId) {
    case 0x8620U:
        return {SuperIoFamily::IteIt87xx, L"IT8620E", 5, 5, 0x04, false, true};
    case 0x8628U:
        return {SuperIoFamily::IteIt87xx, L"IT8628E", 5, 5, 0x04, false, true};
    case 0x8655U:
        return {SuperIoFamily::IteIt87xx, L"IT8655E", 3, 3, 0x04, false, true};
    case 0x8665U:
        return {SuperIoFamily::IteIt87xx, L"IT8665E", 6, 5, 0x04, false, true};
    case 0x8686U:
        return {SuperIoFamily::IteIt87xx, L"IT8686E", 5, 5, 0x04, false, true};
    case 0x8688U:
        return {SuperIoFamily::IteIt87xx, L"IT8688E", 5, 5, 0x04, false, true};
    case 0x8689U:
        return {SuperIoFamily::IteIt87xx, L"IT8689E", 6, 5, 0x04, false, true};
    case 0x8721U:
        return {SuperIoFamily::IteIt87xx, L"IT8721F", 5, 3, 0x04, false, true};
    case 0x8728U:
        return {SuperIoFamily::IteIt87xx, L"IT8728F", 5, 3, 0x04, false, true};
    case 0x8771U:
        return {SuperIoFamily::IteIt87xx, L"IT8771E", 3, 3, 0x04, false, true};
    case 0x8772U:
        return {SuperIoFamily::IteIt87xx, L"IT8772E", 3, 3, 0x04, false, true};
    default:
        return {};
    }
}

[[nodiscard]] inline SuperIoChipSpec IdentifyFintekChip(uint16_t chipId, uint16_t vendorId) noexcept {
    if (vendorId != 0x1934U) {
        return {};
    }
    switch (chipId) {
    case 0x0507U:
        return {SuperIoFamily::FintekF718xx, L"F71858", 3, 3, 0x02, false, false};
    case 0x0601U:
        return {SuperIoFamily::FintekF718xx, L"F71862", 3, 3, 0x04, false, false};
    case 0x0814U:
    case 0x1007U:
        return {SuperIoFamily::FintekF718xx, L"F71869", 3, 3, 0x04, false, false};
    case 0x0541U:
        return {SuperIoFamily::FintekF718xx, L"F71882", 4, 4, 0x04, false, false};
    case 0x0723U:
    case 0x1005U:
        return {SuperIoFamily::FintekF718xx, L"F71889", 3, 3, 0x04, false, false};
    default:
        return {};
    }
}

// Nuvoton NCT679x banked register coordinates (bank << 8 | reg).
struct NuvotonFanRegisters {
    uint16_t rpmHigh = 0;
    uint16_t rpmLow = 0;
    uint16_t pwmRead = 0;
    uint16_t pwmWrite = 0;
    uint16_t pwmMode = 0;
    uint8_t pwmModeBit = 0;
};

[[nodiscard]] inline NuvotonFanRegisters NuvotonRegistersForChannel(int channel,
    bool nct679xLayout) noexcept {
    if (nct679xLayout) {
        static constexpr std::array<NuvotonFanRegisters, 7> kTable = {{
            {0x04C0U, 0x04C1U, 0x0001U, 0x0109U, 0x0102U, 0U},  // Fan 1 (Sys)
            {0x04C2U, 0x04C3U, 0x0003U, 0x0209U, 0x0202U, 0U},  // Fan 2 (CPU)
            {0x04C4U, 0x04C5U, 0x0011U, 0x0309U, 0x0302U, 0U},  // Fan 3 (Aux0)
            {0x04C6U, 0x04C7U, 0x0013U, 0x0809U, 0x0802U, 0U},  // Fan 4 (Aux1)
            {0x04C8U, 0x04C9U, 0x0015U, 0x0909U, 0x0902U, 0U},  // Fan 5 (Aux2)
            {0x04CAU, 0x04CBU, 0x0017U, 0x0A09U, 0x0A02U, 0U},  // Fan 6 (Aux3)
            {0x04CEU, 0x04CFU, 0x0029U, 0x0B09U, 0x0B02U, 0U},  // Fan 7 (Aux4)
        }};
        if (channel >= 0 && static_cast<size_t>(channel) < kTable.size()) {
            return kTable[static_cast<size_t>(channel)];
        }
        return {};
    }
    static constexpr std::array<NuvotonFanRegisters, 5> kLegacy = {{
        {0x0656U, 0x0657U, 0x0001U, 0x0109U, 0x0102U, 0U},
        {0x0658U, 0x0659U, 0x0003U, 0x0209U, 0x0202U, 0U},
        {0x065AU, 0x065BU, 0x0011U, 0x0309U, 0x0302U, 0U},
        {0x065CU, 0x065DU, 0x0000U, 0x0000U, 0x0000U, 0U},
        {0x065EU, 0x065FU, 0x0000U, 0x0000U, 0x0000U, 0U},
    }};
    if (channel >= 0 && static_cast<size_t>(channel) < kLegacy.size()) {
        return kLegacy[static_cast<size_t>(channel)];
    }
    return {};
}

[[nodiscard]] inline int DecodeNuvotonRpm(uint8_t highByte, uint8_t lowByte) noexcept {
    const uint16_t raw = static_cast<uint16_t>((static_cast<uint16_t>(highByte) << 8U) | lowByte);
    if (raw == 0U || raw == 0xFFFFU || raw == 0xFFU) {
        return 0;
    }
    // Modern NCT679x reports direct RPM in 0x4C0..0x4CF; reject bogus spikes > 15000 RPM.
    return (raw >= 100U && raw <= 15000U) ? static_cast<int>(raw) : 0;
}

[[nodiscard]] inline int DecodeIte16BitRpm(uint8_t lowByte, uint8_t highByte) noexcept {
    const uint32_t raw = (static_cast<uint32_t>(highByte) << 8U) | static_cast<uint32_t>(lowByte);
    if (raw == 0U || raw >= 0xFFF0U || raw == 0x03FFU) {
        return 0;
    }
    const uint32_t rpm = 1350000U / (raw * 2U);
    return (rpm >= 100U && rpm <= 15000U) ? static_cast<int>(rpm) : 0;
}

[[nodiscard]] inline int DecodeFintekRpm(uint8_t highByte, uint8_t lowByte) noexcept {
    const uint32_t raw = ((static_cast<uint32_t>(highByte) & 0x0FU) << 8U) | static_cast<uint32_t>(lowByte);
    if (raw == 0U || raw >= 0x0FFFU) {
        return 0;
    }
    const uint32_t rpm = 1500000U / raw;
    return (rpm >= 100U && rpm <= 15000U) ? static_cast<int>(rpm) : 0;
}

[[nodiscard]] inline uint8_t PercentToPwmByte(int percent) noexcept {
    const int clamped = ClampPercent(percent);
    return static_cast<uint8_t>(std::lround(static_cast<double>(clamped) * 255.0 / 100.0));
}

[[nodiscard]] inline int PwmByteToPercent(uint8_t value) noexcept {
    return ClampPercent(static_cast<int>(std::lround(static_cast<double>(value) * 100.0 / 255.0)));
}

// ---- Laptop ACPI EC safe allowlist profiles -------------------------------
// Never probe or write arbitrary EC registers: only match verified vendor +
// model signatures with well-documented fan telemetry/control register maps.
enum class LaptopEcProfileKind : uint8_t {
    None = 0,
    ThinkPad,
    MsiModernGaming,
};

struct LaptopEcProfile {
    LaptopEcProfileKind kind = LaptopEcProfileKind::None;
    const wchar_t* label = L"";
    int fanCount = 0;
    // ThinkPad: reg 0x2F bit 7 = auto (0x80), levels 0..7, 0x40 = full speed;
    // RPM at 0x84 (lo) / 0x85 (hi).
    // MSI: CPU RPM = 478000 / word(0xCC, 0xCD), GPU RPM = 478000 / word(0xCA, 0xCB),
    // Cooler Boost bit 7 of 0x98.
    uint8_t controlReg = 0;
    uint8_t rpmReg0Lo = 0;
    uint8_t rpmReg0Hi = 0;
    uint8_t rpmReg1Lo = 0;
    uint8_t rpmReg1Hi = 0;
    bool rpmBigEndian = false;
    bool rpmIsPeriod = false;
};

[[nodiscard]] inline std::wstring LowerAscii(std::wstring_view input) {
    std::wstring out;
    out.reserve(input.size());
    for (wchar_t ch : input) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

[[nodiscard]] inline LaptopEcProfile MatchLaptopEcProfile(std::wstring_view manufacturer,
    std::wstring_view product, std::wstring_view family) noexcept {
    const std::wstring mfg = LowerAscii(manufacturer);
    const std::wstring prod = LowerAscii(product);
    const std::wstring fam = LowerAscii(family);

    if (mfg.find(L"lenovo") != std::wstring::npos &&
        (prod.find(L"thinkpad") != std::wstring::npos || fam.find(L"thinkpad") != std::wstring::npos)) {
        return {LaptopEcProfileKind::ThinkPad, L"ThinkPad EC", 1, 0x2F, 0x84, 0x85, 0, 0, false, false};
    }
    if (mfg.find(L"micro-star") != std::wstring::npos || mfg == L"msi") {
        // Only laptops (MSI notebooks use MS-1xxx / Stealth / Raider / Katana / Prestige / Modern / Summit / Vector / Pulse / Sword / Cyborg / Titan / GF / GS / GE / GP / GL / Bravo / Alpha / Delta / Thin / Creator).
        const bool isMsiNotebook =
            prod.find(L"ms-1") != std::wstring::npos ||
            prod.find(L"stealth") != std::wstring::npos ||
            prod.find(L"raider") != std::wstring::npos ||
            prod.find(L"katana") != std::wstring::npos ||
            prod.find(L"prestige") != std::wstring::npos ||
            prod.find(L"modern") != std::wstring::npos ||
            prod.find(L"summit") != std::wstring::npos ||
            prod.find(L"vector") != std::wstring::npos ||
            prod.find(L"pulse") != std::wstring::npos ||
            prod.find(L"sword") != std::wstring::npos ||
            prod.find(L"cyborg") != std::wstring::npos ||
            prod.find(L"titan") != std::wstring::npos ||
            prod.find(L"creator") != std::wstring::npos ||
            prod.find(L"thin") != std::wstring::npos ||
            fam.find(L"notebook") != std::wstring::npos;
        if (isMsiNotebook) {
            return {LaptopEcProfileKind::MsiModernGaming, L"MSI EC", 2, 0x98, 0xCC, 0xCD, 0xCA, 0xCB, true, true};
        }
    }
    return {};
}

// ThinkPad EC level mapping: percent 0..100 -> EC register 0x2F byte.
// 0% -> 0, 1..94% -> levels 1..7, 95..100% -> 0x40 (disengaged / full speed).
[[nodiscard]] inline uint8_t ThinkPadPercentToEcByte(int percent) noexcept {
    const int p = ClampPercent(percent);
    if (p == 0) {
        return 0x00U;
    }
    if (p >= 95) {
        return 0x40U;
    }
    const int level = 1 + (p * 6 + 47) / 94;
    return static_cast<uint8_t>(std::clamp(level, 1, 7));
}

[[nodiscard]] inline int DecodeMsiEcPeriodRpm(uint8_t highByte, uint8_t lowByte) noexcept {
    const uint32_t raw = (static_cast<uint32_t>(highByte) << 8U) | static_cast<uint32_t>(lowByte);
    if (raw == 0U || raw >= 0xFFFFU) {
        return 0;
    }
    const uint32_t rpm = 478000U / raw;
    return (rpm >= 100U && rpm <= 12000U) ? static_cast<int>(rpm) : 0;
}

// ---- Persisted fan configuration (dock.ini key: FanSettings) ---------------
// Format: "id=mode[:manualPct][~t0:p0,t1:p1,t2:p2,t3:p3,t4:p4][@pairedTach];id2=..."
// Example: "nvapi:0:0=balanced~35:25,50:40,68:65,80:88,88:100;sio:1=manual:60@2"
struct SavedFanRule {
    std::wstring id;
    FanControlMode mode = FanControlMode::Auto;
    int manualPercent = 50;
    int pairedTach = -1;
    bool hasCustomCurve = false;
    FanCurveArray customCurve = kCurveBalanced;

    bool operator==(const SavedFanRule&) const = default;
};

[[nodiscard]] inline bool IsValidFanIdChar(wchar_t ch) noexcept {
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
        (ch >= L'0' && ch <= L'9') || ch == L':' || ch == L'_' || ch == L'-' || ch == L'.';
}

inline void AppendSanitizedFanId(std::wstring& dst, std::wstring_view raw) {
    for (const wchar_t ch : raw) {
        if (IsValidFanIdChar(ch)) {
            dst.push_back(ch);
        }
    }
}

[[nodiscard]] inline std::wstring SanitizeFanId(std::wstring_view raw) {
    std::wstring clean;
    clean.reserve(raw.size());
    AppendSanitizedFanId(clean, raw);
    return clean;
}

inline void AppendSmallUnsigned(std::wstring& dst, int value) {
    if (value < 0) {
        return;
    }
    wchar_t buf[16];
    int len = 0;
    int v = value;
    do {
        buf[len++] = static_cast<wchar_t>(L'0' + (v % 10));
        v /= 10;
    } while (v > 0 && len < 16);
    while (len > 0) {
        dst.push_back(buf[--len]);
    }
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

[[nodiscard]] inline bool AsciiStartsWithI(std::wstring_view text, std::wstring_view prefix) noexcept {
    return text.size() >= prefix.size() && AsciiEqualsI(text.substr(0, prefix.size()), prefix);
}

[[nodiscard]] inline std::wstring FormatFanRules(const std::vector<SavedFanRule>& rules) {
    std::wstring out;
    out.reserve(rules.size() * 24U);
    for (const SavedFanRule& rule : rules) {
        if (rule.id.empty()) {
            continue;
        }
        // Omit default auto entries with no custom curve or tachometer pairing
        // so dock.ini stays clean and empty when everything is Auto.
        if (rule.mode == FanControlMode::Auto && rule.pairedTach < 0 && !rule.hasCustomCurve) {
            continue;
        }
        const size_t beforeSep = out.size();
        if (!out.empty()) {
            out.push_back(L';');
        }
        const size_t idStart = out.size();
        AppendSanitizedFanId(out, rule.id);
        if (out.size() == idStart) {
            out.resize(beforeSep);
            continue;
        }
        out.push_back(L'=');
        switch (rule.mode) {
        case FanControlMode::Auto:
            out.append(L"auto");
            break;
        case FanControlMode::Quiet:
            out.append(L"quiet");
            break;
        case FanControlMode::Balanced:
            out.append(L"balanced");
            break;
        case FanControlMode::Performance:
            out.append(L"perf");
            break;
        case FanControlMode::Manual:
            out.append(L"manual:");
            AppendSmallUnsigned(out, ClampPercent(rule.manualPercent));
            break;
        }
        if (rule.hasCustomCurve) {
            FanCurveArray normalized = rule.customCurve;
            NormalizeFanCurve(normalized);
            out.push_back(L'~');
            for (size_t i = 0; i < normalized.size(); ++i) {
                if (i > 0) {
                    out.push_back(L',');
                }
                AppendSmallUnsigned(out, normalized[i].tempC);
                out.push_back(L':');
                AppendSmallUnsigned(out, normalized[i].percent);
            }
        }
        if (rule.pairedTach >= 0) {
            out.push_back(L'@');
            AppendSmallUnsigned(out, rule.pairedTach);
        }
    }
    return out;
}

[[nodiscard]] inline bool ParseCurveSpec(std::wstring_view spec, FanCurveArray& outCurve) noexcept {
    FanCurveArray parsed{};
    size_t idx = 0;
    size_t pos = 0;
    while (pos < spec.size() && idx < kCustomCurvePoints) {
        size_t comma = spec.find(L',', pos);
        if (comma == std::wstring_view::npos) {
            comma = spec.size();
        }
        const std::wstring_view token = spec.substr(pos, comma - pos);
        pos = comma + 1;
        const size_t colon = token.find(L':');
        if (colon == std::wstring_view::npos || colon == 0 || colon + 1 >= token.size()) {
            return false;
        }
        auto parseUint = [](std::wstring_view s, int& outVal) noexcept -> bool {
            if (s.empty()) {
                return false;
            }
            int v = 0;
            for (const wchar_t ch : s) {
                if (ch < L'0' || ch > L'9') {
                    return false;
                }
                v = v * 10 + (ch - L'0');
                if (v > 1000) {
                    return false;
                }
            }
            outVal = v;
            return true;
        };
        int tempC = 0;
        int pct = 0;
        if (!parseUint(token.substr(0, colon), tempC) || !parseUint(token.substr(colon + 1), pct)) {
            return false;
        }
        parsed[idx++] = {tempC, pct};
    }
    if (idx != kCustomCurvePoints || pos < spec.size()) {
        return false;
    }
    NormalizeFanCurve(parsed);
    outCurve = parsed;
    return true;
}

[[nodiscard]] inline std::vector<SavedFanRule> ParseFanRules(std::wstring_view text) {
    std::vector<SavedFanRule> out;
    if (text.empty()) {
        return out;
    }
    size_t estimated = 1U;
    for (const wchar_t ch : text) {
        if (ch == L';') {
            ++estimated;
        }
    }
    out.reserve(std::min(estimated, static_cast<size_t>(kMaxFans)));
    size_t pos = 0;
    while (pos < text.size()) {
        size_t sep = text.find(L';', pos);
        if (sep == std::wstring_view::npos) {
            sep = text.size();
        }
        const std::wstring_view entry = text.substr(pos, sep - pos);
        pos = sep + 1;
        const size_t eq = entry.find(L'=');
        if (eq == std::wstring_view::npos || eq == 0 || eq + 1 >= entry.size()) {
            continue;
        }
        const std::wstring_view rawId = entry.substr(0, eq);
        std::wstring_view rhs = entry.substr(eq + 1);
        int pairedTach = -1;
        const size_t at = rhs.find(L'@');
        if (at != std::wstring_view::npos) {
            const std::wstring_view tachStr = rhs.substr(at + 1);
            rhs = rhs.substr(0, at);
            if (!tachStr.empty()) {
                int val = 0;
                bool ok = true;
                for (const wchar_t ch : tachStr) {
                    if (ch < L'0' || ch > L'9') {
                        ok = false;
                        break;
                    }
                    val = val * 10 + (ch - L'0');
                    if (val > 64) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    pairedTach = val;
                }
            }
        }
        bool hasCustomCurve = false;
        FanCurveArray customCurve = kCurveBalanced;
        const size_t tilde = rhs.find(L'~');
        if (tilde != std::wstring_view::npos) {
            const std::wstring_view curveStr = rhs.substr(tilde + 1);
            rhs = rhs.substr(0, tilde);
            if (ParseCurveSpec(curveStr, customCurve)) {
                hasCustomCurve = true;
            }
        }
        FanControlMode mode = FanControlMode::Auto;
        int manualPercent = 50;
        if (AsciiEqualsI(rhs, L"auto")) {
            mode = FanControlMode::Auto;
        } else if (AsciiEqualsI(rhs, L"quiet")) {
            mode = FanControlMode::Quiet;
        } else if (AsciiEqualsI(rhs, L"balanced")) {
            mode = FanControlMode::Balanced;
        } else if (AsciiEqualsI(rhs, L"perf") || AsciiEqualsI(rhs, L"performance") ||
                   AsciiEqualsI(rhs, L"cool")) {
            mode = FanControlMode::Performance;
        } else if (AsciiStartsWithI(rhs, L"manual:")) {
            mode = FanControlMode::Manual;
            const std::wstring_view pctStr = rhs.substr(7);
            if (!pctStr.empty()) {
                int parsed = 0;
                bool ok = true;
                for (const wchar_t ch : pctStr) {
                    if (ch < L'0' || ch > L'9') {
                        ok = false;
                        break;
                    }
                    parsed = parsed * 10 + (ch - L'0');
                    if (parsed > 1000) {
                        break;
                    }
                }
                if (ok) {
                    manualPercent = ClampPercent(parsed);
                }
            }
        } else {
            continue;
        }
        // Check if rawId is already clean (common path: avoid scanning twice).
        bool alreadyClean = true;
        for (const wchar_t ch : rawId) {
            if (!IsValidFanIdChar(ch)) {
                alreadyClean = false;
                break;
            }
        }
        auto existing = std::find_if(out.begin(), out.end(), [&](const SavedFanRule& item) {
            if (alreadyClean) {
                return item.id == rawId;
            }
            return item.id == SanitizeFanId(rawId);
        });
        if (existing != out.end()) {
            existing->mode = mode;
            existing->manualPercent = manualPercent;
            existing->pairedTach = pairedTach;
            existing->hasCustomCurve = hasCustomCurve;
            existing->customCurve = customCurve;
        } else {
            SavedFanRule& added = out.emplace_back();
            if (alreadyClean) {
                added.id.assign(rawId.data(), rawId.size());
            } else {
                added.id.reserve(rawId.size());
                AppendSanitizedFanId(added.id, rawId);
                if (added.id.empty()) {
                    out.pop_back();
                    continue;
                }
            }
            added.mode = mode;
            added.manualPercent = manualPercent;
            added.pairedTach = pairedTach;
            added.hasCustomCurve = hasCustomCurve;
            added.customCurve = customCurve;
        }
    }
    return out;
}

// True when Boost should temporarily shift a fan channel to the Performance
// curve: never overrides non-controllable fans, Manual fixed speeds, channels
// already on Performance, or channels where the user configured a custom curve.
[[nodiscard]] constexpr bool ShouldBoostFanChannel(FanControlMode mode, bool controllable,
    bool hasCustomCurve) noexcept {
    if (!controllable || hasCustomCurve) {
        return false;
    }
    return mode != FanControlMode::Performance && mode != FanControlMode::Manual;
}

}  // namespace fan_policy
