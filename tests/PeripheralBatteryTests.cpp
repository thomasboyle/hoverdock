// Portable unit tests for PeripheralBatteryPolicy, BatteryGlyph, and
// Battery module QsLayoutPolicy integration (builds on both macOS/Linux clang++
// and Windows MSVC with -DDOCK_BUILD_TESTS=ON).

#include "BatteryGlyph.h"
#include "PeripheralBatteryPolicy.h"
#include "QsLayoutPolicy.h"

#include <array>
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

void TestAirPodsModelCatalogAndHardwareIds() {
    using namespace peripheral_battery;

    const AirPodsModelSpec* pro2 = LookupAppleAudioModel(0x2024U);
    EXPECT(pro2 != nullptr && pro2->kind == PeripheralKind::AirPods && pro2->hasSplitPods);

    const AirPodsModelSpec* airpods4Anc = LookupAppleAudioModel(0x201BU);
    EXPECT(airpods4Anc != nullptr && airpods4Anc->kind == PeripheralKind::AirPods && airpods4Anc->hasSplitPods);

    const AirPodsModelSpec* maxUsbC = LookupAppleAudioModel(0x201FU);
    EXPECT(maxUsbC != nullptr && maxUsbC->kind == PeripheralKind::AirPodsMax && !maxUsbC->hasSplitPods);

    const AirPodsModelSpec* fitPro = LookupAppleAudioModel(0x2012U);
    EXPECT(fitPro != nullptr && fitPro->kind == PeripheralKind::BeatsEarbuds && fitPro->hasSplitPods);

    EXPECT(LookupAppleAudioModel(0x9999U) == nullptr);

    // Windows Bluetooth PNP HardwareId with 8-digit VID prefix (0001 = BT SIG, 004C = Apple).
    uint16_t vid = 0;
    uint16_t pid = 0;
    EXPECT(ParseVidPidFromHardwareId(L"BTHENUM\\{0000111e-0000-1000-8000-00805f9b34fb}_VID&0001004C_PID&2024",
        vid, pid));
    EXPECT(vid == kAppleVendorId && pid == 0x2024U);
    EXPECT(IsAppleAirPodsOrBeats(vid, pid, L"Headset"));

    // USB/HID style VID_xxxx&PID_xxxx.
    EXPECT(ParseVidPidFromHardwareId(L"HID\\VID_046D&PID_B034&MI_00", vid, pid));
    EXPECT(vid == 0x046DU && pid == 0xB034U);
    EXPECT(!IsAppleAirPodsOrBeats(vid, pid, L"MX Master 3S"));

    // Peripheral classification across wireless device types.
    EXPECT(ClassifyPeripheral(kAppleVendorId, 0x2014U, 0U, L"Thomas's AirPods") == PeripheralKind::AirPods);
    EXPECT(ClassifyPeripheral(0U, 0U, 0U, L"AirPods Max") == PeripheralKind::AirPodsMax);
    EXPECT(ClassifyPeripheral(0U, 0U, 0U, L"MX Master 3S") == PeripheralKind::Mouse);
    EXPECT(ClassifyPeripheral(0U, 0U, 0U, L"Keychron Q1 Pro") == PeripheralKind::Keyboard);
    EXPECT(ClassifyPeripheral(0U, 0U, 0U, L"DualSense Wireless Controller") == PeripheralKind::Gamepad);
    EXPECT(ClassifyPeripheral(0U, 0U, 0U, L"Sony WH-1000XM5") == PeripheralKind::Headphones);
    EXPECT(ClassifyPeripheral(0U, 0U, 0x002580U, L"Generic BT") == PeripheralKind::Mouse);
}

void TestAppleBleContinuityProximityDecoding() {
    using namespace peripheral_battery;

    // AirPods Pro 2 USB-C (0x2024 little-endian = 0x24, 0x20), flipped=true (byte[5] bit 5 == 0):
    //   Left = high nibble (0x08 -> 80%), Right = low nibble (0x07 -> 70%)
    //   Case = low nibble of byte[7] (0x06 -> 60%)
    //   Charging flags = high nibble of byte[7] (0x06 = 0b0110 -> Left charging + Case charging)
    //   Lid open: byte[8] bit 3 == 0 (0x01)
    std::array<uint8_t, 27> flippedPkt{};
    flippedPkt[0] = 0x07U;
    flippedPkt[1] = 0x19U;
    flippedPkt[2] = 0x01U;
    flippedPkt[3] = 0x24U;
    flippedPkt[4] = 0x20U;
    flippedPkt[5] = 0x02U;  // bit 5 == 0 (flipped), bit 1 == 1 (Left in ear)
    flippedPkt[6] = 0x87U;  // high=8 (Left 80%), low=7 (Right 70%)
    flippedPkt[7] = 0x66U;  // high=0b0110 (Left + Case charging), low=6 (Case 60%)
    flippedPkt[8] = 0x01U;  // bit 3 == 0 (lid open)

    AppleProximityBattery decoded{};
    EXPECT(ParseAppleProximityBattery(flippedPkt.data(), flippedPkt.size(), decoded));
    EXPECT(decoded.productId == 0x2024U);
    EXPECT(decoded.kind == PeripheralKind::AirPods);
    EXPECT(decoded.hasSplitPods);
    EXPECT(decoded.leftPercent == 80);
    EXPECT(decoded.rightPercent == 70);
    EXPECT(decoded.casePercent == 60);
    EXPECT(decoded.leftCharging);
    EXPECT(!decoded.rightCharging);
    EXPECT(decoded.caseCharging);
    EXPECT(decoded.leftInEar);
    EXPECT(!decoded.rightInEar);
    EXPECT(decoded.lidOpen);

    // 18-byte (len=0x12) AirPods Pro 1 packet (little-endian 0x0E, 0x20 = 0x200E).
    std::array<uint8_t, 20> shortAirPodsPkt{};
    shortAirPodsPkt[0] = 0x07U;
    shortAirPodsPkt[1] = 0x12U;
    shortAirPodsPkt[2] = 0x01U;
    shortAirPodsPkt[3] = 0x0EU;
    shortAirPodsPkt[4] = 0x20U;
    shortAirPodsPkt[5] = 0x62U;
    shortAirPodsPkt[6] = 0xA7U;  // unflipped (bit 5 == 1): Right=100%, Left=70%
    shortAirPodsPkt[7] = 0x05U;  // Case=50%
    shortAirPodsPkt[8] = 0x08U;  // lid closed
    EXPECT(ParseAppleProximityBattery(shortAirPodsPkt.data(), shortAirPodsPkt.size(), decoded));
    EXPECT(decoded.productId == 0x200EU && decoded.leftPercent == 70 && decoded.rightPercent == 100 && decoded.casePercent == 50);

    // Unflipped packet (byte[5] bit 5 == 1): AirPods 3 (0x13, 0x20 = 0x2013).
    std::array<uint8_t, 27> unflippedPkt{};
    unflippedPkt[0] = 0x07U;
    unflippedPkt[1] = 0x19U;
    unflippedPkt[2] = 0x01U;
    unflippedPkt[3] = 0x13U;
    unflippedPkt[4] = 0x20U;
    unflippedPkt[5] = 0x20U;  // bit 5 == 1 (unflipped)
    unflippedPkt[6] = 0xAFU;  // high=10 (Right 100%), low=15 (Left unavailable)
    unflippedPkt[7] = 0x2FU;  // high=0b0010 (Right charging), low=15 (Case unavailable)
    unflippedPkt[8] = 0x08U;  // bit 3 == 1 (lid closed)

    EXPECT(ParseAppleProximityBattery(unflippedPkt.data(), unflippedPkt.size(), decoded));
    EXPECT(decoded.productId == 0x2013U);
    EXPECT(decoded.leftPercent == -1);
    EXPECT(decoded.rightPercent == 100);
    EXPECT(decoded.casePercent == -1);
    EXPECT(!decoded.leftCharging && decoded.rightCharging && !decoded.caseCharging);
    EXPECT(!decoded.lidOpen);

    // AirPods Max USB-C (0x1F, 0x20 = 0x201F): single battery without case.
    std::array<uint8_t, 27> maxPkt{};
    maxPkt[0] = 0x07U;
    maxPkt[1] = 0x19U;
    maxPkt[2] = 0x01U;
    maxPkt[3] = 0x1FU;
    maxPkt[4] = 0x20U;
    maxPkt[5] = 0x00U;
    maxPkt[6] = 0x9FU;  // 90%
    maxPkt[7] = 0x0FU;
    EXPECT(ParseAppleProximityBattery(maxPkt.data(), maxPkt.size(), decoded));
    EXPECT(decoded.kind == PeripheralKind::AirPodsMax);
    EXPECT(!decoded.hasSplitPods);
    EXPECT(decoded.leftPercent == 90);
    EXPECT(decoded.rightPercent == -1 && decoded.casePercent == -1);

    // Non-zero even mode byte (p[2]=0x02) must still decode (only 0x00 pairing mode is rejected).
    std::array<uint8_t, 27> mode2Pkt = flippedPkt;
    mode2Pkt[2] = 0x02U;
    EXPECT(ParseAppleProximityBattery(mode2Pkt.data(), mode2Pkt.size(), decoded) && decoded.casePercent == 60);
    mode2Pkt[2] = 0x00U;
    EXPECT(!ParseAppleProximityBattery(mode2Pkt.data(), mode2Pkt.size(), decoded));

    // 15-byte 0x07/0x0F MAC-address frame and non-Proximity packets rejected cleanly.
    std::array<uint8_t, 17> macOnlyPkt{};
    macOnlyPkt[0] = 0x07U;
    macOnlyPkt[1] = 0x0FU;
    macOnlyPkt[2] = 0x01U;
    macOnlyPkt[3] = 0x24U;
    macOnlyPkt[4] = 0x20U;
    EXPECT(!ParseAppleProximityBattery(macOnlyPkt.data(), macOnlyPkt.size(), decoded));
    const std::array<uint8_t, 12> badPkt = {0x10, 0x05, 0x01, 0x24, 0x20, 0x00, 0x88, 0x08, 0, 0, 0, 0};
    EXPECT(!ParseAppleProximityBattery(badPkt.data(), badPkt.size(), decoded));
    EXPECT(!ParseAppleProximityBattery(flippedPkt.data(), 10U, decoded));
}

void TestLogitechHidpp20Decoders() {
    using namespace peripheral_battery;

    HidppBatteryReading r{};
    // 0x1004 Unified Battery: exact percentage + discharging.
    const uint8_t uExact[3] = {78, 4, 0};
    EXPECT(ParseHidppUnifiedBattery(uExact, 3, r) && r.percent == 78 && !r.charging);

    // 0x1004 Unified Battery: coarse level fallback (pct=0, level=2=Low, charging).
    const uint8_t uCoarse[3] = {0, 2, 1};
    EXPECT(ParseHidppUnifiedBattery(uCoarse, 3, r) && r.percent == 20 && r.charging);

    // 0x1000 Battery Status: 55% discharging and full charging.
    const uint8_t s55[3] = {55, 20, 0};
    EXPECT(ParseHidppBatteryStatus(s55, 3, r) && r.percent == 55 && !r.charging);
    const uint8_t sFull[3] = {0, 0, 3};
    EXPECT(ParseHidppBatteryStatus(sFull, 3, r) && r.percent == 100 && r.charging);

    // 0x1001 Battery Voltage (G-series Lightspeed): 3950 mV discharging -> 80%; external power + full -> 100% charging.
    const uint8_t v80[3] = {0x0F, 0x6E, 0x00};  // 3950 mV
    EXPECT(ParseHidppBatteryVoltage(v80, 3, r) && r.percent == 80 && !r.charging);
    const uint8_t vFull[3] = {0x10, 0x40, 0x81};  // 4160 mV, extPower + Full
    EXPECT(ParseHidppBatteryVoltage(vFull, 3, r) && r.percent == 100 && r.charging);
    const uint8_t vChg[3] = {0x0E, 0xEC, 0x80};  // 3820 mV -> 50%, extPower + Charging
    EXPECT(ParseHidppBatteryVoltage(vChg, 3, r) && r.percent == 50 && r.charging);

    EXPECT(HidppDeviceTypeToKind(3U) == PeripheralKind::Mouse);
    EXPECT(HidppDeviceTypeToKind(0U) == PeripheralKind::Keyboard);
}

void TestAppleAapBatteryPacketDecoding() {
    using namespace peripheral_battery;

    // 3 components: Left=84% discharging, Right=79% discharging, Case=53% charging.
    const std::array<uint8_t, 22> pkt = {
        0x04, 0x00, 0x04, 0x00, 0x04, 0x00,  // AAP battery notification header
        0x03,                                // 3 components
        0x04, 0x01, 84, 0x02, 0x01,          // Left: 84%, discharging
        0x02, 0x01, 79, 0x02, 0x01,          // Right: 79%, discharging
        0x08, 0x01, 53, 0x01, 0x01,          // Case: 53%, charging
    };
    AppleAapBattery aap{};
    EXPECT(ParseAppleAapBatteryPacket(pkt.data(), pkt.size(), aap));
    EXPECT(aap.hasLeft && aap.leftPercent == 84 && !aap.leftCharging);
    EXPECT(aap.hasRight && aap.rightPercent == 79 && !aap.rightCharging);
    EXPECT(aap.hasCase && aap.casePercent == 53 && aap.caseCharging);

    // Single over-ear AirPods Max: 67% charging.
    const std::array<uint8_t, 12> maxPkt = {
        0x04, 0x00, 0x04, 0x00, 0x04, 0x00,
        0x01,
        0x01, 0x01, 67, 0x01, 0x01,
    };
    EXPECT(ParseAppleAapBatteryPacket(maxPkt.data(), maxPkt.size(), aap));
    EXPECT(aap.hasSingle && aap.singlePercent == 67 && aap.singleCharging);

    // Disconnected component (status=0x04) reports -1 rather than stale %.
    const std::array<uint8_t, 17> partialPkt = {
        0x04, 0x00, 0x04, 0x00, 0x04, 0x00,
        0x02,
        0x04, 0x01, 91, 0x02, 0x01,
        0x08, 0x01, 50, 0x04, 0x01,  // Case disconnected
    };
    EXPECT(ParseAppleAapBatteryPacket(partialPkt.data(), partialPkt.size(), aap));
    EXPECT(aap.leftPercent == 91 && aap.hasCase && aap.casePercent == -1);

    // Non-battery AAP packet ignored.
    const std::array<uint8_t, 12> otherPkt = {
        0x04, 0x00, 0x04, 0x00, 0x09, 0x00, 0x01, 0x01, 0x01, 50, 0x02, 0x01};
    EXPECT(!ParseAppleAapBatteryPacket(otherPkt.data(), otherPkt.size(), aap));
}

void TestMergeDeduplicationAndTileFormatting() {
    using namespace peripheral_battery;

    // Connected AirPods with PnP aggregate (80%) + AAP (84% L / 79% R, case unknown)
    // + BLE beacon (80% L / 80% R / 60% Case): AAP 1% must win for L/R while BLE fills Case!
    PeripheralBatteryDevice airpods;
    airpods.id = L"bt:AABBCCDDEEFF";
    airpods.name = L"Alex's AirPods Pro";
    airpods.bluetoothAddress = 0xAABBCCDDEEFFULL;
    airpods.vendorId = kAppleVendorId;
    airpods.productId = 0x2024U;
    airpods.kind = PeripheralKind::AirPods;
    airpods.source = BatterySource::BluetoothPnp;
    airpods.batteryPercent = 80;

    AppleAapBattery aap{};
    aap.hasLeft = true;
    aap.leftPercent = 84;
    aap.hasRight = true;
    aap.rightPercent = 79;
    ApplyAapBattery(airpods, aap);

    AppleProximityBattery ble{};
    ble.productId = 0x2024U;
    ble.modelName = L"AirPods Pro 2";
    ble.kind = PeripheralKind::AirPods;
    ble.hasSplitPods = true;
    ble.leftPercent = 80;
    ble.rightPercent = 80;
    ble.casePercent = 60;
    ble.caseCharging = true;
    ble.lidOpen = true;

    // Mouse with low battery (15%) should sort above healthy devices.
    PeripheralBatteryDevice mouse;
    mouse.id = L"bt:112233445566";
    mouse.name = L"MX Master 3S";
    mouse.bluetoothAddress = 0x112233445566ULL;
    mouse.kind = PeripheralKind::Mouse;
    mouse.source = BatterySource::BluetoothPnp;
    mouse.batteryPercent = 15;

    // Bluetooth gamepad (exact 73%) should suppress coarse XInput duplicate.
    PeripheralBatteryDevice btPad;
    btPad.id = L"bt:778899AABBCC";
    btPad.name = L"Xbox Wireless Controller";
    btPad.bluetoothAddress = 0x778899AABBCCULL;
    btPad.kind = PeripheralKind::Gamepad;
    btPad.source = BatterySource::BluetoothPnp;
    btPad.batteryPercent = 73;

    PeripheralBatteryDevice xinputDup;
    xinputDup.id = L"xinput:0";
    xinputDup.name = L"Xbox Wireless Controller";
    xinputDup.kind = PeripheralKind::Gamepad;
    xinputDup.source = BatterySource::WirelessXInput;
    xinputDup.batteryPercent = 65;

    const std::vector<PeripheralBatteryDevice> merged = MergePeripheralDevices(
        {airpods, mouse, btPad, xinputDup}, {ble});

    EXPECT(merged.size() == 3U);
    // Low-battery mouse rises first.
    EXPECT(merged[0].name == L"MX Master 3S" && merged[0].batteryPercent == 15);
    // AirPods kept AAP 1% L/R and picked up BLE 60% Case!
    EXPECT(merged[1].name == L"Alex's AirPods Pro");
    EXPECT(merged[1].leftPercent == 84 && merged[1].rightPercent == 79);
    EXPECT(merged[1].casePercent == 60 && merged[1].caseCharging);
    EXPECT(merged[1].SummaryPercent() == 79);
    // XInput duplicate was dropped in favor of exact Bluetooth PnP gamepad.
    EXPECT(merged[2].name == L"Xbox Wireless Controller" && merged[2].batteryPercent == 73);

    // Home tile formatting highlights low battery when multiple devices are connected.
    PeripheralBatterySnapshot snap;
    snap.initialized = true;
    snap.devices = merged;
    EXPECT(FormatBatteryTileStatus(snap) == L"3 devices \u00B7 15%");

    // macOS BatteryCenterUI thresholds: <=20% not charging -> red; charging or >20% -> green.
    EXPECT(ClassifyBatteryBand(20, false) == BatteryLevelBand::Low);
    EXPECT(ClassifyBatteryBand(20, true) == BatteryLevelBand::Charging);
    EXPECT(ClassifyBatteryBand(21, false) == BatteryLevelBand::Normal);
    const BatteryColorRgb redDark = ResolveBatteryColor(15, false, false);
    const BatteryColorRgb greenDark = ResolveBatteryColor(85, false, false);
    EXPECT(redDark.r == 255 && redDark.g == 69 && redDark.b == 58);
    EXPECT(greenDark.r == 48 && greenDark.g == 209 && greenDark.b == 88);

    // Zero idle poll interval when Quick Settings is closed.
    EXPECT(DesiredBatteryPollIntervalMs(false, false) == 0U);
    EXPECT(DesiredBatteryPollIntervalMs(true, false) == 5000U);
    EXPECT(DesiredBatteryPollIntervalMs(false, true) == 3000U);
}

void TestBatteryModuleLayoutAndGlyphs() {
    // Battery is enabled by default in Quick Settings Home grid and round-trips in dock.ini.
    const QsModuleOrder def = qs_layout::DefaultOrder();
    EXPECT(qs_layout::ContainsModule(def, QsModule::Battery));
    const std::wstring ini = qs_layout::FormatOrder(def);
    EXPECT(ini.find(L"battery") != std::wstring::npos);

    QsModuleOrder parsed;
    EXPECT(qs_layout::ParseOrder(ini, parsed));
    EXPECT(parsed == def);

    // Removing Battery moves it to Edit Controls Add Controls gallery; re-adding restores it.
    QsModuleOrder edited = def;
    EXPECT(qs_layout::RemoveModule(edited, QsModule::Battery));
    EXPECT(!qs_layout::ContainsModule(edited, QsModule::Battery));
    const QsModuleOrder avail = qs_layout::AvailableModules(edited);
    EXPECT(qs_layout::ContainsModule(avail, QsModule::Battery));
    EXPECT(qs_layout::AddModule(edited, QsModule::Battery));
    EXPECT(qs_layout::ContainsModule(edited, QsModule::Battery));

    // Analytic BatteryGlyph rasterizers produce non-empty AA output inside bounds.
    std::vector<uint8_t> ringBuf(64 * 64 * 4, 0);
    battery_glyph::PaintBatteryRing(ringBuf.data(), 64, 64, 32.0F, 32.0F, 18.0F, 3.0F, 75,
        48, 209, 88, 0.98F, 255, 255, 255, 0.22F);
    // Top of ring (12 o'clock: x=32, y=14) must be lit green.
    const size_t topIdx = (14U * 64U + 32U) * 4U;
    EXPECT(ringBuf[topIdx + 3] > 180U && ringBuf[topIdx + 1] > ringBuf[topIdx + 2]);
    // Far corner stays transparent.
    EXPECT(ringBuf[3] == 0U);

    std::vector<uint8_t> iconBuf(48 * 32 * 4, 0);
    battery_glyph::PaintBatteryIcon(iconBuf.data(), 48, 32, 24.0F, 16.0F, 22.0F, 11.0F,
        60, true, 255, 255, 255, 0.95F, 48, 209, 88, 0.96F);
    size_t litIconPx = 0;
    for (size_t i = 3; i < iconBuf.size(); i += 4U) {
        if (iconBuf[i] > 64U) ++litIconPx;
    }
    EXPECT(litIconPx > 60U);

    std::vector<uint8_t> podsBuf(48 * 48 * 4, 0);
    battery_glyph::PaintAirPodsPairGlyph(podsBuf.data(), 48, 48, 24.0F, 24.0F, 10.0F, 255, 255, 255);
    size_t litPodsPx = 0;
    for (size_t i = 3; i < podsBuf.size(); i += 4U) {
        if (podsBuf[i] > 64U) ++litPodsPx;
    }
    EXPECT(litPodsPx > 40U);

    std::vector<uint8_t> caseBuf(48 * 48 * 4, 0);
    battery_glyph::PaintAirPodsCaseGlyph(caseBuf.data(), 48, 48, 24.0F, 24.0F, 10.0F, 255, 255, 255);
    size_t litCasePx = 0;
    for (size_t i = 3; i < caseBuf.size(); i += 4U) {
        if (caseBuf[i] > 64U) ++litCasePx;
    }
    EXPECT(litCasePx > 40U);

    std::vector<uint8_t> maxBuf(48 * 48 * 4, 0);
    battery_glyph::PaintAirPodsMaxGlyph(maxBuf.data(), 48, 48, 24.0F, 24.0F, 10.0F, 255, 255, 255);
    size_t litMaxPx = 0;
    for (size_t i = 3; i < maxBuf.size(); i += 4U) {
        if (maxBuf[i] > 64U) ++litMaxPx;
    }
    EXPECT(litMaxPx > 40U);

    // Connected AirPods without PnP productId still match a lid-closed in-ear BLE beacon.
    using namespace peripheral_battery;
    PeripheralBatteryDevice classicAirPods;
    classicAirPods.id = L"bt:1234567890AB";
    classicAirPods.name = L"Thomas's AirPods";
    classicAirPods.bluetoothAddress = 0x1234567890ABULL;
    classicAirPods.kind = PeripheralKind::AirPods;
    classicAirPods.hasSplitPods = true;
    classicAirPods.connected = true;

    AppleProximityBattery inEarBeacon{};
    inEarBeacon.productId = 0x2024U;
    inEarBeacon.modelName = L"AirPods Pro 2";
    inEarBeacon.kind = PeripheralKind::AirPods;
    inEarBeacon.hasSplitPods = true;
    inEarBeacon.leftPercent = 90;
    inEarBeacon.rightPercent = 80;
    inEarBeacon.casePercent = 70;
    inEarBeacon.lidOpen = false;
    inEarBeacon.rssi = -72;

    const auto inEarMerged = MergePeripheralDevices({classicAirPods}, {inEarBeacon});
    EXPECT(inEarMerged.size() == 1U && inEarMerged[0].connected &&
        inEarMerged[0].name == L"Thomas's AirPods" &&
        inEarMerged[0].leftPercent == 90 && inEarMerged[0].rightPercent == 80 &&
        inEarMerged[0].casePercent == 70);

    // Nearby AirPods with lid closed (in-ear, strong RSSI) also surface even with no PnP entry.
    const auto nearbyOnly = MergePeripheralDevices({}, {inEarBeacon});
    EXPECT(nearbyOnly.size() == 1U && nearbyOnly[0].leftPercent == 90 && nearbyOnly[0].casePercent == 70);

    // Per-component BLE accumulation: AirPods Pro 2 case beacon followed by bud-only beacon
    // (case=-1) must preserve the case battery instead of wiping it out.
    AccumulatedAppleBeacon acc{};
    AppleProximityBattery caseBeacon{};
    caseBeacon.productId = 0x2024U;
    caseBeacon.modelName = L"AirPods Pro 2";
    caseBeacon.kind = PeripheralKind::AirPods;
    caseBeacon.hasSplitPods = true;
    caseBeacon.casePercent = 70;
    caseBeacon.caseCharging = true;
    caseBeacon.rssi = -65;

    AppleProximityBattery budsOnlyBeacon{};
    budsOnlyBeacon.productId = 0x2024U;
    budsOnlyBeacon.modelName = L"AirPods Pro 2";
    budsOnlyBeacon.kind = PeripheralKind::AirPods;
    budsOnlyBeacon.hasSplitPods = true;
    budsOnlyBeacon.leftPercent = 90;
    budsOnlyBeacon.rightPercent = 80;
    budsOnlyBeacon.casePercent = -1;
    budsOnlyBeacon.rssi = -68;

    EXPECT(MergeAppleProximityBeacon(acc, caseBeacon, 1000ULL));
    EXPECT(MergeAppleProximityBeacon(acc, budsOnlyBeacon, 1500ULL));
    EXPECT(acc.data.leftPercent == 90 && acc.data.rightPercent == 80 &&
        acc.data.casePercent == 70 && acc.data.caseCharging);
    // After 70 s with no bud packets, buds expire while case stays valid for 10 min.
    EXPECT(PruneAppleBeacon(acc, 72000ULL));
    EXPECT(acc.data.leftPercent == -1 && acc.data.rightPercent == -1 && acc.data.casePercent == 70);

    // AirPods model style detection (Normal / Gen3 / Pro / Max) by PID and by name.
    EXPECT(ResolveAirPodsStyle(kAppleVendorId, 0x200FU, PeripheralKind::AirPods, L"My Buds") == AirPodsStyle::Normal);
    EXPECT(ResolveAirPodsStyle(kAppleVendorId, 0x2013U, PeripheralKind::AirPods, L"My Buds") == AirPodsStyle::Gen3);
    EXPECT(ResolveAirPodsStyle(kAppleVendorId, 0x2024U, PeripheralKind::AirPods, L"My Buds") == AirPodsStyle::Pro);
    EXPECT(ResolveAirPodsStyle(kAppleVendorId, 0x201FU, PeripheralKind::AirPodsMax, L"My Cans") == AirPodsStyle::Max);
    EXPECT(ResolveAirPodsStyle(0U, 0U, PeripheralKind::AirPods, L"Thomas's AirPods Pro") == AirPodsStyle::Pro);
    EXPECT(ResolveAirPodsStyle(0U, 0U, PeripheralKind::AirPods, L"AirPods 4") == AirPodsStyle::Gen3);
    EXPECT(ResolveAirPodsStyle(0U, 0U, PeripheralKind::AirPods, L"AirPods") == AirPodsStyle::Normal);

    // Left vs Right AirPods bud orientation: Left bud's ear tip extends LEFT (x < cx),
    // Right bud's ear tip extends RIGHT (x > cx).
    std::vector<uint8_t> leftBud(48 * 48 * 4, 0);
    std::vector<uint8_t> rightBud(48 * 48 * 4, 0);
    battery_glyph::PaintAirPodBudGlyph(leftBud.data(), 48, 48, 24.0F, 24.0F, 14.0F, true,
        255, 255, 255, 1.0F, battery_glyph::AirPodsGlyphStyle::Pro);
    battery_glyph::PaintAirPodBudGlyph(rightBud.data(), 48, 48, 24.0F, 24.0F, 14.0F, false,
        255, 255, 255, 1.0F, battery_glyph::AirPodsGlyphStyle::Pro);
    // Check mid-tone silicone ear tip pixels (alpha between 40 and 180) sit on the outward side.
    double leftTipSumX = 0.0, leftTipW = 0.0, rightTipSumX = 0.0, rightTipW = 0.0;
    for (int y = 0; y < 48; ++y) {
        for (int x = 0; x < 48; ++x) {
            const uint8_t la = leftBud[(y * 48 + x) * 4 + 3];
            const uint8_t ra = rightBud[(y * 48 + x) * 4 + 3];
            if (la > 60U && la < 170U) { leftTipSumX += static_cast<double>(x) * la; leftTipW += la; }
            if (ra > 60U && ra < 170U) { rightTipSumX += static_cast<double>(x) * ra; rightTipW += ra; }
        }
    }
    EXPECT(leftTipW > 0.0 && (leftTipSumX / leftTipW) < 24.0);
    EXPECT(rightTipW > 0.0 && (rightTipSumX / rightTipW) > 24.0);
}

}  // namespace

int main() {
    TestAirPodsModelCatalogAndHardwareIds();
    TestAppleBleContinuityProximityDecoding();
    TestLogitechHidpp20Decoders();
    TestAppleAapBatteryPacketDecoding();
    TestMergeDeduplicationAndTileFormatting();
    TestBatteryModuleLayoutAndGlyphs();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d PeripheralBattery test assertion(s) failed.\n", g_failures);
        return 1;
    }
    std::printf("PeripheralBatteryTests: all passed.\n");
    return 0;
}
