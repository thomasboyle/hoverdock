// BluetoothPolicy unit & characterization tests (portable; also built on Windows with -DDOCK_BUILD_TESTS=ON).

#define DOCK_AUDIO_POLICY_NO_WIN32
#include "AudioPolicy.h"
#include "BluetoothPolicy.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                   \
    do {                                                                                    \
        if (!(condition)) {                                                                 \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (false)

void TestAddressParsingAndFormatting() {
    using namespace bluetooth_policy;

    constexpr uint64_t kAddr = 0x0000A4C1389012EFULL;
    // Colon-separated (last occurrence wins, matching Bluetooth#Host-Device IDs).
    EXPECT(ParseBluetoothAddress(L"a4:c1:38:90:12:ef") == kAddr);
    EXPECT(ParseBluetoothAddress(L"Bluetooth#Bluetooth00:11:22:33:44:55-A4:C1:38:90:12:EF") == kAddr);
    EXPECT(ParseBluetoothAddress(L"short") == 0);
    EXPECT(ParseBluetoothAddress(L"zz:c1:38:90:12:ef") == 0);

    // 12-hex tagged device IDs.
    EXPECT(AddressFromTwelveHex(L"A4C1389012EF") == kAddr);
    EXPECT(AddressFromTwelveHex(L"a4c1389012ef") == kAddr);
    EXPECT(AddressFromTwelveHex(L"A4C1389012EG") == 0);
    EXPECT(AddressFromTaggedId(L"\\\\?\\BTHENUM#Dev_A4C1389012EF#8&12ab") == kAddr);
    EXPECT(AddressFromTaggedId(L"\\\\?\\BTHLE#BLUETOOTHDEVICE_a4c1389012ef#8&12ab") == kAddr);
    EXPECT(AddressFromTaggedId(L"USB#VID_046D&PID_C52B") == 0);

    EXPECT(ResolveAddress(0, L"Bluetooth#Bluetooth00:11:22:33:44:55-a4:c1:38:90:12:ef") == kAddr);
    EXPECT(ResolveAddress(0, L"\\\\?\\BTHENUM#Dev_A4C1389012EF#8&12ab") == kAddr);
    EXPECT(ResolveAddress(0x112233445566ULL, L"Bluetooth#Bluetooth00:11:22:33:44:55-a4:c1:38:90:12:ef") ==
        0x112233445566ULL);

    EXPECT(LooksLikeAddress(L"A4:C1:38:90:12:EF"));
    EXPECT(!LooksLikeAddress(L"AirPods Pro"));
    EXPECT(!LooksLikeAddress(L"A4:C1:38:90:12:EF "));
}

void TestProfileSuffixAndDeviceDedup() {
    using namespace bluetooth_policy;

    EXPECT(IsProfileName(L"AirPods Pro Hands-Free"));
    EXPECT(IsProfileName(L"WH-1000XM5 Avrcp Transport"));
    EXPECT(!IsProfileName(L"AirPods Pro"));

    EXPECT(StripProfileSuffix(L"AirPods Pro Hands-Free") == L"AirPods Pro");
    EXPECT(StripProfileSuffix(L"AirPods Pro Hands-Free Avrcp Transport") == L"AirPods Pro");
    EXPECT(StripProfileSuffix(L"Bose QC Hands Free") == L"Bose QC");
    EXPECT(StripProfileSuffix(L"Hands-Free") == L"Hands-Free");

    // Dedup / Upsert merges Classic + LE representations of the same BT address,
    // preferring connected, named, non-profile, classic entry while preserving connected=true.
    std::vector<RadioDevice> list;
    RadioDevice le;
    le.id = L"BluetoothLE#dev1";
    le.name = L"A4:C1:38:90:12:EF";
    le.address = 0x0000A4C1389012EFULL;
    le.lowEnergy = true;
    le.connected = true;
    UpsertDevice(list, le);

    RadioDevice classic;
    classic.id = L"Bluetooth#dev1";
    classic.name = L"AirPods Pro";
    classic.address = 0x0000A4C1389012EFULL;
    classic.lowEnergy = false;
    classic.connected = false;
    UpsertDevice(list, classic);

    EXPECT(list.size() == 1);
    EXPECT(list[0].connected == true);
    EXPECT(list[0].address == 0x0000A4C1389012EFULL);
}

void TestBaselineQueueCoalescingAndSupersede() {
    using namespace bluetooth_policy;
    std::vector<Job> q;
    const std::wstring airpods = L"Bluetooth#AirPods";

    // Coalescing Refresh merges forcePaired.
    auto r1 = EnqueueJob(q, false, JobKind::Refresh, {}, false, Job{JobKind::Refresh, false, {}, false});
    auto r2 = EnqueueJob(q, false, JobKind::Refresh, {}, false, Job{JobKind::Refresh, false, {}, true});
    EXPECT(!r1.coalesced);
    EXPECT(r2.coalesced);
    EXPECT(q.size() == 1 && q[0].forcePaired);

    // Connect queues ahead of Refresh and preempts an in-flight Refresh.
    auto c1 = EnqueueJob(q, true, JobKind::Refresh, {}, false, Job{JobKind::Connect, false, airpods, false});
    EXPECT(c1.preemptedRefresh);
    EXPECT(c1.prioritizedAheadOfRefresh);
    EXPECT(q.size() == 2 && q[0].kind == JobKind::Connect && q[1].kind == JobKind::Refresh);

    // Opposite Disconnect drops queued Connect for same id and cancels in-flight Connect.
    auto d1 = EnqueueJob(q, true, JobKind::Connect, airpods, false, Job{JobKind::Disconnect, false, airpods, false});
    EXPECT(d1.supersededQueued);
    EXPECT(d1.cancelInFlight);
    EXPECT(q.size() == 2 && q[0].kind == JobKind::Disconnect);
}

void TestPass1SchedulingAndConnectionPolicies() {
    using namespace bluetooth_policy;
    const std::wstring airpods = L"Bluetooth#AirPods";
    const std::wstring mouse = L"BluetoothLE#Mouse";

    // PostConnect must jump ahead of a queued Refresh so audio routing runs
    // immediately after ACL link-up without contending with FindAllAsync.
    {
        std::vector<Job> q;
        EnqueueJob(q, false, JobKind::Refresh, {}, false, Job{JobKind::Refresh, false, {}, false});
        auto p = EnqueueJob(q, true, JobKind::Connect, airpods, false, Job{JobKind::PostConnect, false, airpods, false});
        EXPECT(p.prioritizedAheadOfRefresh);
        EXPECT(q.size() == 2 && q[0].kind == JobKind::PostConnect && q[1].kind == JobKind::Refresh);
    }

    // Any user action (SetRadio, StartDiscovery, Connect other device) must
    // preempt an in-flight DisconnectGuard or PostConnect immediately.
    {
        std::vector<Job> q;
        auto radio = EnqueueJob(q, true, JobKind::Disconnect, airpods, true, Job{JobKind::SetRadio, false, {}, false});
        EXPECT(radio.endedGuard);
        EXPECT(radio.cancelInFlight);

        auto otherConn = EnqueueJob(q, true, JobKind::PostConnect, airpods, false, Job{JobKind::Connect, false, mouse, false});
        EXPECT(otherConn.cancelInFlight);
    }

    // BLE-only devices route directly to LE without 5.5 s Classic wait;
    // unknown non-LE devices fail fast; classic audio/general route cleanly.
    EXPECT(ChooseConnectRoute(true, false, false, false) == ConnectRoute::LowEnergyDirect);
    EXPECT(ChooseConnectRoute(false, false, false, false) == ConnectRoute::FailFastUnknown);
    EXPECT(ChooseConnectRoute(false, true, true, true) == ConnectRoute::AlreadyConnected);
    EXPECT(ChooseConnectRoute(false, true, false, true) == ConnectRoute::ClassicAudio);
    EXPECT(ChooseConnectRoute(false, true, false, false) == ConnectRoute::ClassicGeneral);

    // Audio page plan: 2 KS pulses (mid-window nudge) + EnableA2dpOnly when 110B is disabled.
    const AudioPagePlan healthy = ComputeAudioPagePlan(false, true, true);
    EXPECT(healthy.maxKsAttempts == 2 && healthy.nudgeRetryAtMs > 0 && healthy.nudgeRetryAtMs < healthy.totalBudgetMs);
    EXPECT(healthy.fallbackIfNotRequested == AudioFallbackMode::ToggleA2dp);

    const AudioPagePlan extDisabled = ComputeAudioPagePlan(false, true, false);
    EXPECT(extDisabled.fallbackIfNotRequested == AudioFallbackMode::EnableA2dpOnly);

    // PostConnect fallback must trigger when HFP filter exists (hasAnyAudioFilter=true)
    // but A2DP filter/endpoint is missing (fixes silent stereo bug).
    EXPECT(ShouldRunPostConnectServiceFallback(true, false, false));
    EXPECT(ShouldRunPostConnectServiceFallback(false, false, false));
    EXPECT(!ShouldRunPostConnectServiceFallback(true, true, true));

    // Disconnect guard: audio headsets use graceful KS first and allow up to 2 redrops.
    const DisconnectGuardPlan audioGuard = ComputeDisconnectGuardPlan(true);
    EXPECT(audioGuard.audioRedropMode == GuardRedropMode::GracefulKsThenAcl);
    EXPECT(audioGuard.maxRedrops >= 2);
    const DisconnectGuardPlan nonAudioGuard = ComputeDisconnectGuardPlan(false);
    EXPECT(nonAudioGuard.audioRedropMode == GuardRedropMode::ForceAclOnly);

    // Skip heavy WinRT paired refresh right after Connect/Disconnect, keep after Pair/StopDiscovery.
    EXPECT(!ShouldForceWinRtRefreshAfter(JobKind::Connect));
    EXPECT(!ShouldForceWinRtRefreshAfter(JobKind::Disconnect));
    EXPECT(ShouldForceWinRtRefreshAfter(JobKind::Pair));
    EXPECT(ShouldForceWinRtRefreshAfter(JobKind::StopDiscovery));
}

void TestPass2SimdAndEdgeCases() {
    using audio_policy::BtAudioProfile;
    using audio_policy::ClassifyBtAudioFilter;
    using audio_policy::FilterMatchesBtAddress;
    using namespace bluetooth_policy;

    // Adaptive link wait poll slice relaxes once ConnectionStatusChanged is registered.
    EXPECT(LinkWaitPollSliceMs(0, false) < LinkWaitPollSliceMs(0, true));
    EXPECT(LinkWaitPollSliceMs(10, false) == kLinkPollUnregisteredMs);
    EXPECT(LinkWaitPollSliceMs(500, true) == kLinkPollRegisteredMs);

    // SIMD boundary test: match compact & colon addresses at every offset 0..24.
    constexpr uint64_t kAddr = 0x000001A2B3C4D5E6ULL;
    for (size_t pad = 0; pad <= 24; ++pad) {
        std::wstring compact(pad, L'x');
        compact += L"01a2b3c4d5e6";
        compact += L"#tail";
        EXPECT(FilterMatchesBtAddress(compact, kAddr));

        std::wstring colon(pad, L'x');
        colon += L"01:A2:b3:C4:d5:E6";
        colon += L"#tail";
        EXPECT(FilterMatchesBtAddress(colon, kAddr));
    }

    // Control chars 0x10..0x19 must NEVER false-match digits '0'..'9' despite (ch | 0x20).
    std::wstring ctrl(12, L'\x10');
    ctrl[1] = L'\x11';
    EXPECT(!FilterMatchesBtAddress(ctrl, 0x0000010000000000ULL));

    // HFP detection across SIMD vector boundaries for every HFP token variant.
    for (size_t pad = 0; pad <= 20; ++pad) {
        std::wstring p(pad, L'z');
        EXPECT(ClassifyBtAudioFilter(p + L"btha2dp#service_{0000110b-0000-1000-8000-00805f9b34fb}", true) ==
            BtAudioProfile::A2dpStereo);
        EXPECT(ClassifyBtAudioFilter(p + L"bthenum#{00001108-0000-1000-8000-00805f9b34fb}", true) ==
            BtAudioProfile::HandsFree);
        EXPECT(ClassifyBtAudioFilter(p + L"bthenum#{0000111e-0000-1000-8000-00805f9b34fb}", true) ==
            BtAudioProfile::HandsFree);
        EXPECT(ClassifyBtAudioFilter(p + L"bthenum#my_hands-free_unit", true) ==
            BtAudioProfile::HandsFree);
        EXPECT(ClassifyBtAudioFilter(p + L"bthenum#bthhfpaudio_dev", true) ==
            BtAudioProfile::HandsFree);
        EXPECT(ClassifyBtAudioFilter(p + L"hdaudio#func_01&ven_10ec&dev_0256", true) ==
            BtAudioProfile::None);
    }

    // BLUETOOTHDEVICE_ retains priority over DEV_ if both appear in one ID.
    EXPECT(AddressFromTaggedId(L"DEV_112233445566#BLUETOOTHDEVICE_AABBCCDDEEFF") ==
        0x0000AABBCCDDEEFFULL);
}

}  // namespace

int main() {
    TestAddressParsingAndFormatting();
    TestProfileSuffixAndDeviceDedup();
    TestBaselineQueueCoalescingAndSupersede();
    TestPass1SchedulingAndConnectionPolicies();
    TestPass2SimdAndEdgeCases();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d BluetoothPolicy test assertion(s) failed.\n", g_failures);
        return 1;
    }
    std::printf("BluetoothPolicyTests: all passed.\n");
    return 0;
}
