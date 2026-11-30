// Portable unit tests for FanControlPolicy and QsLayoutPolicy (builds on both
// macOS/Linux clang++ and Windows MSVC with -DDOCK_BUILD_TESTS=ON).

#include "FanControlPolicy.h"
#include "QsLayoutPolicy.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                      \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (false)

void TestCurveEvaluationAndThermalEmergency() {
    using namespace fan_policy;

    // Clamping at endpoints and linear interpolation between control points.
    EXPECT(EvaluatePresetCurve(FanControlMode::Balanced, 20) == 30);
    EXPECT(EvaluatePresetCurve(FanControlMode::Balanced, 35) == 30);
    EXPECT(EvaluatePresetCurve(FanControlMode::Balanced, 45) == 38);  // midpoint 30..45 -> 37.5 -> 38
    EXPECT(EvaluatePresetCurve(FanControlMode::Balanced, 55) == 45);
    EXPECT(EvaluatePresetCurve(FanControlMode::Balanced, 88) == 100);
    EXPECT(EvaluatePresetCurve(FanControlMode::Balanced, 99) == 100);

    // Hardware min/max limits are respected.
    EXPECT(EvaluatePresetCurve(FanControlMode::Quiet, 30, 35, 90) == 35);
    EXPECT(EvaluatePresetCurve(FanControlMode::Performance, 90, 20, 85) == 85);

    // Hysteresis suppresses redundant hardware writes; slew bounds ramp speed;
    // thermal emergency bypasses slew immediately to 100%.
    FanSlewState state{};
    int out = -1;
    EXPECT(ComputeNextFanPercent(40, false, 0, 100, 2, 15, 8, state, out));
    EXPECT(out == 40);

    // Tiny 1% jitter within hysteresis -> no hardware write!
    EXPECT(!ComputeNextFanPercent(41, false, 0, 100, 2, 15, 8, state, out));
    EXPECT(out == 40);

    // Large upward jump capped by maxStepUp (15%).
    EXPECT(ComputeNextFanPercent(80, false, 0, 100, 2, 15, 8, state, out));
    EXPECT(out == 55);

    // Large downward drop capped by maxStepDown (8%).
    EXPECT(ComputeNextFanPercent(20, false, 0, 100, 2, 15, 8, state, out));
    EXPECT(out == 47);

    // Emergency temp jumps directly to 100% bypassing slew.
    EXPECT(IsThermalEmergency(FanTempSource::Cpu, 91, 55));
    EXPECT(IsThermalEmergency(FanTempSource::Gpu, 55, 87));
    EXPECT(!IsThermalEmergency(FanTempSource::MaxCpuGpu, 72, 74));
    EXPECT(ComputeNextFanPercent(40, true, 0, 100, 2, 15, 8, state, out));
    EXPECT(out == 100);
    // Repeated emergency tick at 100% avoids redundant writes.
    EXPECT(!ComputeNextFanPercent(40, true, 0, 100, 2, 15, 8, state, out));
}

void TestLowResourceSleepPolicy() {
    using namespace fan_policy;

    // Panel closed + all Auto + not identifying -> 0 ms (park worker at 0% CPU).
    EXPECT(DesiredFanPollIntervalMs(false, false, false, false) == 0U);
    // Home tile visible (panel open) -> light 2.5 s telemetry cadence.
    EXPECT(DesiredFanPollIntervalMs(false, true, false, false) == 2500U);
    // Background active curve / manual control -> 2.0 s loop.
    EXPECT(DesiredFanPollIntervalMs(false, false, true, false) == 2000U);
    // Fans page open -> 1.0 s live readout.
    EXPECT(DesiredFanPollIntervalMs(true, false, false, false) == 1000U);
    // Active Identify pulse -> 400 ms tachometer capture.
    EXPECT(DesiredFanPollIntervalMs(true, false, true, true) == 400U);
}

void TestFanIdentificationPairing() {
    using namespace fan_policy;

    // PWM channel 0 pulsed; tachometer 2 responds with +950 RPM while others stay flat.
    const std::vector<int> baseline = {1100, 820, 900, 0};
    const std::vector<int> pulsed = {1120, 810, 1850, 0};
    EXPECT(MatchIdentifiedTachometer(baseline, pulsed) == 2);

    // Zero-RPM fan waking up from 0 RPM to 1250 RPM matches cleanly.
    const std::vector<int> zeroBase = {1200, 0};
    const std::vector<int> zeroPulse = {1210, 1250};
    EXPECT(MatchIdentifiedTachometer(zeroBase, zeroPulse) == 1);

    // Noise within +/- 50 RPM must not falsely pair.
    const std::vector<int> flatPulse = {1140, 850, 930, 0};
    EXPECT(MatchIdentifiedTachometer(baseline, flatPulse) == -1);
}

void TestSuperIoAndLaptopEcDecoding() {
    using namespace fan_policy;

    // Desktop Super I/O chip identification.
    const SuperIoChipSpec nct = IdentifyNuvotonChip(0xD592U);
    EXPECT(nct.family == SuperIoFamily::NuvotonNct677x && nct.fanCount == 7 && nct.nct679xLayout);
    EXPECT(IdentifyNuvotonChip(0xD803U).family == SuperIoFamily::NuvotonNct677x);  // NCT6799D
    EXPECT(IdentifyIteChip(0x8688U).family == SuperIoFamily::IteIt87xx);
    EXPECT(IdentifyFintekChip(0x0723U, 0x1934U).family == SuperIoFamily::FintekF718xx);
    EXPECT(IdentifyFintekChip(0x0723U, 0xFFFFU).family == SuperIoFamily::None);

    // Tachometer RPM decoders.
    EXPECT(DecodeNuvotonRpm(0x05U, 0xDCU) == 1500);
    EXPECT(DecodeNuvotonRpm(0xFFU, 0xFFU) == 0);
    EXPECT(DecodeIte16BitRpm(0xC2U, 0x01U) == 1500);  // 1350000 / (2 * 450) = 1500
    EXPECT(DecodeFintekRpm(0x03U, 0xE8U) == 1500);    // 1500000 / 1000 = 1500

    // Duty % <-> 8-bit PWM round trip.
    EXPECT(PercentToPwmByte(0) == 0U);
    EXPECT(PercentToPwmByte(50) == 128U);
    EXPECT(PercentToPwmByte(100) == 255U);
    EXPECT(PwmByteToPercent(255U) == 100);
    EXPECT(PwmByteToPercent(0U) == 0);

    // Laptop EC allowlist matching: only verified laptop models match.
    const LaptopEcProfile tp = MatchLaptopEcProfile(L"LENOVO", L"21BN00B7MX", L"ThinkPad X13 Gen 3");
    EXPECT(tp.kind == LaptopEcProfileKind::ThinkPad && tp.controlReg == 0x2F);
    EXPECT(ThinkPadPercentToEcByte(0) == 0x00U);
    EXPECT(ThinkPadPercentToEcByte(50) == 0x04U);
    EXPECT(ThinkPadPercentToEcByte(100) == 0x40U);

    const LaptopEcProfile msi = MatchLaptopEcProfile(L"Micro-Star International Co., Ltd.",
        L"Stealth 16 Studio A13VG", L"Notebook");
    EXPECT(msi.kind == LaptopEcProfileKind::MsiModernGaming && msi.fanCount == 2);
    EXPECT(DecodeMsiEcPeriodRpm(0x00U, 0xEFU) == 2000);  // 478000 / 239 = 2000

    // Unknown desktop motherboard must NOT match any laptop EC profile.
    EXPECT(MatchLaptopEcProfile(L"ASUSTeK COMPUTER INC.", L"ROG MAXIMUS Z790 HERO", L"Desktop").kind ==
        LaptopEcProfileKind::None);
}

void TestFanRulesIniRoundTrip() {
    using namespace fan_policy;

    const std::vector<SavedFanRule> rules = {
        {L"nvapi:0:0", FanControlMode::Balanced, 50, -1},
        {L"sio:1", FanControlMode::Manual, 65, 2},
        {L"asus:cpu", FanControlMode::Auto, 50, -1},  // default auto omitted
    };
    const std::wstring formatted = FormatFanRules(rules);
    EXPECT(formatted == L"nvapi:0:0=balanced;sio:1=manual:65@2");

    const std::vector<SavedFanRule> parsed = ParseFanRules(formatted);
    EXPECT(parsed.size() == 2U);
    EXPECT(parsed[0].id == L"nvapi:0:0" && parsed[0].mode == FanControlMode::Balanced && parsed[0].pairedTach == -1);
    EXPECT(parsed[1].id == L"sio:1" && parsed[1].mode == FanControlMode::Manual &&
        parsed[1].manualPercent == 65 && parsed[1].pairedTach == 2);
}

void TestQsLayoutOptionalFansAndEditControls() {
    // Default order keeps original 11 modules in 7 rows; Fans is opt-in.
    QsModuleOrder order = qs_layout::DefaultOrder();
    EXPECT(order.size() == 11U);
    EXPECT(!qs_layout::ContainsModule(order, QsModule::Fans));

    QsGridCell cells[kQsModuleCount]{};
    int rows = 0;
    EXPECT(qs_layout::Pack(order, cells, rows));
    EXPECT(rows == 7);
    EXPECT(!cells[static_cast<size_t>(QsModule::Fans)].Placed());

    // Edit Controls exposes Fans as the available control to add.
    const QsModuleOrder avail = qs_layout::AvailableModules(order);
    EXPECT(avail.size() == 1U && avail[0] == static_cast<uint8_t>(QsModule::Fans));

    // Adding Fans packs cleanly into 8 rows and round-trips through dock.ini.
    EXPECT(qs_layout::AddModule(order, QsModule::Fans));
    EXPECT(!qs_layout::AddModule(order, QsModule::Fans));  // duplicate rejected
    EXPECT(qs_layout::Pack(order, cells, rows));
    EXPECT(rows == 8);
    EXPECT(cells[static_cast<size_t>(QsModule::Fans)].Placed());

    const std::wstring saved = qs_layout::FormatOrder(order);
    EXPECT(saved.find(L"fans") != std::wstring::npos);
    QsModuleOrder reloaded;
    EXPECT(qs_layout::ParseOrder(saved, reloaded));
    EXPECT(reloaded == order);

    // Pre-existing 11-module dock.ini layout does NOT unexpectedly auto-add Fans.
    QsModuleOrder legacy;
    EXPECT(qs_layout::ParseOrder(
        L"bluetooth,wifi,boost,power,tray,mic,sound,display,temps,media,gpu", legacy));
    EXPECT(legacy.size() == 11U);
    EXPECT(!qs_layout::ContainsModule(legacy, QsModule::Fans));

    // Removing Fans returns it to AvailableModules.
    EXPECT(qs_layout::RemoveModule(order, QsModule::Fans));
    EXPECT(!qs_layout::ContainsModule(order, QsModule::Fans));
    EXPECT(qs_layout::AvailableModules(order).size() == 1U);

    // Cannot remove the very last remaining module.
    QsModuleOrder singleton = {static_cast<uint8_t>(QsModule::Fans)};
    EXPECT(!qs_layout::RemoveModule(singleton, QsModule::Fans));
    EXPECT(singleton.size() == 1U);
}

}  // namespace

int main() {
    TestCurveEvaluationAndThermalEmergency();
    TestLowResourceSleepPolicy();
    TestFanIdentificationPairing();
    TestSuperIoAndLaptopEcDecoding();
    TestFanRulesIniRoundTrip();
    TestQsLayoutOptionalFansAndEditControls();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d FanControlPolicy test assertion(s) failed.\n", g_failures);
        return 1;
    }
    std::printf("FanControlPolicyTests: all passed.\n");
    return 0;
}
