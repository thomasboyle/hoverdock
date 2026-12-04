// Frozen Bluetooth backend benchmark & Windows BT-stack latency simulator.
// Measures:
//   W1: Audio filter + BT address + device-name/upsert hot paths (wall/CPU/allocs)
//   W2: Job queue coalescing, priority & preemption throughput + queue delay (wall/CPU/allocs)
//   W3a: Warm Classic Audio Connect latency (UI connected, audio ready, wakeups)
//   W3b: Hard/flaky Audio Connect reliability & speed (4 real failure scenarios)
//   W3c: BLE-Only Device Connect speed & real-link validity
//   W3d: Audio Disconnect + bounce resistance + guard user-preemption latency
//   W3e: WinRT async wait & refresh poll wakeups + kernel handle churn
//
// Build (portable):
//   clang++ -std=c++20 -O2 -DNDEBUG -I src tests/BluetoothBench.cpp -o /tmp/BluetoothBench

#define DOCK_AUDIO_POLICY_NO_WIN32
#include "AudioPolicy.h"
#include "BluetoothPolicy.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/resource.h>
#endif

namespace {

std::atomic<uint64_t> g_allocCount{0};
std::atomic<uint64_t> g_allocBytes{0};
std::atomic<bool> g_trackAllocs{false};

}  // namespace

void* operator new(std::size_t size) {
    if (g_trackAllocs.load(std::memory_order_relaxed)) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
        g_allocBytes.fetch_add(size, std::memory_order_relaxed);
    }
    void* p = std::malloc(size == 0 ? 1 : size);
    if (p == nullptr) {
        throw std::bad_alloc();
    }
    return p;
}

void* operator new[](std::size_t size) {
    return ::operator new(size);
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

namespace {

using Clock = std::chrono::steady_clock;

double ElapsedMs(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

struct Stat {
    double median = 0.0;
    double minVal = 0.0;
    double maxVal = 0.0;
    uint64_t allocs = 0;
    uint64_t bytes = 0;
};

template <typename Fn>
Stat Measure(int warmups, int runs, Fn&& fn) {
    for (int i = 0; i < warmups; ++i) {
        fn();
    }
    std::vector<double> times;
    times.reserve(static_cast<size_t>(runs));
    uint64_t lastAllocs = 0;
    uint64_t lastBytes = 0;
    for (int i = 0; i < runs; ++i) {
        g_allocCount.store(0, std::memory_order_relaxed);
        g_allocBytes.store(0, std::memory_order_relaxed);
        g_trackAllocs.store(true, std::memory_order_relaxed);
        const auto t0 = Clock::now();
        fn();
        const auto t1 = Clock::now();
        g_trackAllocs.store(false, std::memory_order_relaxed);
        times.push_back(ElapsedMs(t0, t1));
        lastAllocs = g_allocCount.load(std::memory_order_relaxed);
        lastBytes = g_allocBytes.load(std::memory_order_relaxed);
    }
    std::sort(times.begin(), times.end());
    Stat s;
    s.median = times[times.size() / 2];
    s.minVal = times.front();
    s.maxVal = times.back();
    s.allocs = lastAllocs;
    s.bytes = lastBytes;
    return s;
}

volatile uint64_t g_sink = 0;

// ---- W1: Audio Filter + BT Address + Device Parsing/Upsert ----
struct W1Fixtures {
    std::vector<std::wstring> connectors;
    std::vector<bool> isRender;
    std::vector<uint64_t> addresses;
    std::vector<std::wstring> rawIds;
    std::vector<std::wstring> rawNames;

    W1Fixtures() {
        addresses = {
            0x0000A4C1389012EFULL, 0x000048A98A112233ULL, 0x0000DC2C26445566ULL,
            0x0000909C4A778899ULL, 0x000018E7F4AABBCCULL, 0x0000E458E7DDEEFFULL,
            0x000038184C102030ULL, 0x0000F0D5BF405060ULL,
        };
        // Realistic 32-endpoint Windows desktop: 20 wired/HDMI/virtual + 12 BT endpoints.
        for (int i = 0; i < 10; ++i) {
            connectors.push_back(L"{2}.\\\\?\\hdaudio#func_01&ven_10ec&dev_0897#5&998877&0&000" +
                std::to_wstring(i) + L"#{6994ad04-93ef-11d0-a3cc-00a0c9223196}");
            isRender.push_back((i % 2) == 0);
        }
        for (int i = 0; i < 6; ++i) {
            connectors.push_back(L"{2}.\\\\?\\hdaudio#func_01&ven_10de&dev_00a4#5&112233&0&000" +
                std::to_wstring(i) + L"#{6994ad04-93ef-11d0-a3cc-00a0c9223196}");
            isRender.push_back(true);
        }
        for (int i = 0; i < 4; ++i) {
            connectors.push_back(L"{2}.\\\\?\\usb#vid_046d&pid_0a8f&mi_00#6&1f2e3d4c&0&000" +
                std::to_wstring(i) + L"#{6994ad04-93ef-11d0-a3cc-00a0c9223196}");
            isRender.push_back((i % 2) == 0);
        }
        const wchar_t* btAddrs[6] = {
            L"a4c1389012ef", L"48a98a112233", L"dc2c26445566",
            L"909c4a778899", L"18e7f4aabbcc", L"e458e7ddeeff",
        };
        for (int i = 0; i < 6; ++i) {
            connectors.push_back(
                std::wstring(L"{2}.\\\\?\\btha2dp#service_{0000110b-0000-1000-8000-00805f9b34fb}_dev&") +
                btAddrs[i] + L"#8&12ab&0#{6994ad04-93ef-11d0-a3cc-00a0c9223196}");
            isRender.push_back(true);
            connectors.push_back(
                std::wstring(L"{2}.\\\\?\\bthhfenum#bthhfpaudio#9&23cd45&0&97#{65e8773d}_") +
                btAddrs[i]);
            isRender.push_back((i % 2) == 0);
        }
        rawIds = {
            L"Bluetooth#Bluetooth00:11:22:33:44:55-a4:c1:38:90:12:ef",
            L"BluetoothLE#BluetoothLE00:11:22:33:44:55-48:a9:8a:11:22:33",
            L"\\\\?\\BTHENUM#Dev_DC2C26445566#8&12ab&0#{0000110b-0000-1000-8000-00805f9b34fb}",
            L"\\\\?\\BTHLE#BLUETOOTHDEVICE_909C4A778899#8&12ab&0#{00001800}",
            L"Bluetooth#Bluetooth00:11:22:33:44:55-18:e7:f4:aa:bb:cc",
            L"Bluetooth#Bluetooth00:11:22:33:44:55-e4:58:e7:dd:ee:ff",
            L"BluetoothLE#BluetoothLE00:11:22:33:44:55-38:18:4c:10:20:30",
            L"Bluetooth#Bluetooth00:11:22:33:44:55-f0:d5:bf:40:50:60",
        };
        rawNames = {
            L"Thomas's AirPods Pro Hands-Free",
            L"WH-1000XM5 Avrcp Transport",
            L"Bose QC Ultra Hands Free",
            L"MX Master 3S",
            L"A4:C1:38:90:12:EF",
            L"Keychron K3 Pro",
            L"Xbox Wireless Controller",
            L"AirPods Max Hands-Free Avrcp Transport",
        };
    }
};

uint64_t RunW1(const W1Fixtures& f, int iterations) {
    uint64_t acc = 0;
    for (int it = 0; it < iterations; ++it) {
        // Endpoint topology filter matching (matches CollectBtAudioEndpoints).
        for (size_t c = 0; c < f.connectors.size(); ++c) {
            const auto prof = audio_policy::ClassifyBtAudioFilter(f.connectors[c], f.isRender[c]);
            if (prof == audio_policy::BtAudioProfile::None) {
                continue;
            }
            for (uint64_t addr : f.addresses) {
                if (audio_policy::FilterMatchesBtAddress(f.connectors[c], addr)) {
                    acc += static_cast<uint64_t>(prof) + (addr & 0xFFu);
                }
            }
        }
        // Paired/discovered address parsing + suffix stripping + upsert.
        std::vector<bluetooth_policy::RadioDevice> list;
        list.reserve(f.rawIds.size());
        for (size_t i = 0; i < f.rawIds.size(); ++i) {
            bluetooth_policy::RadioDevice d;
            d.id = f.rawIds[i];
            d.address = bluetooth_policy::ResolveAddress(0, d.id);
            d.name = bluetooth_policy::StripProfileSuffix(f.rawNames[i]);
            d.lowEnergy = (i == 1 || i == 6);
            d.connected = (i % 3 == 0);
            acc += d.address & 0xFFFFu;
            acc += bluetooth_policy::LooksLikeAddress(d.name) ? 1u : 0u;
            bluetooth_policy::UpsertDevice(list, std::move(d));
        }
        acc += list.size();
    }
    return acc;
}

// ---- W2: Job Queue Coalescing, Priority & Preemption ----
uint64_t RunW2(int iterations) {
    using namespace bluetooth_policy;
    uint64_t acc = 0;
    std::vector<Job> q;
    q.reserve(16);
    const std::wstring airpods = L"Bluetooth#Bluetooth00:11:22:33:44:55-a4:c1:38:90:12:ef";
    const std::wstring mouse = L"BluetoothLE#BluetoothLE00:11:22:33:44:55-48:a9:8a:11:22:33";
    for (int it = 0; it < iterations; ++it) {
        q.clear();
        auto o1 = EnqueueJob(q, false, JobKind::Refresh, {}, false, Job{JobKind::Refresh, false, {}, false});
        auto o2 = EnqueueJob(q, false, JobKind::Refresh, {}, false, Job{JobKind::Refresh, false, {}, true});
        auto o3 = EnqueueJob(q, true, JobKind::Refresh, {}, false, Job{JobKind::Connect, false, airpods, false});
        auto o4 = EnqueueJob(q, true, JobKind::Connect, airpods, false, Job{JobKind::PostConnect, false, airpods, false});
        auto o5 = EnqueueJob(q, true, JobKind::Disconnect, airpods, true, Job{JobKind::SetRadio, false, {}, false});
        auto o6 = EnqueueJob(q, true, JobKind::PostConnect, airpods, false, Job{JobKind::Connect, false, mouse, false});
        auto o7 = EnqueueJob(q, true, JobKind::Connect, airpods, false, Job{JobKind::Disconnect, false, airpods, false});
        auto o8 = EnqueueJob(q, false, JobKind::Refresh, {}, false, Job{JobKind::StartDiscovery, false, {}, false});
        auto o9 = EnqueueJob(q, false, JobKind::Refresh, {}, false, Job{JobKind::StopDiscovery, false, {}, false});
        acc += q.size() + (o1.coalesced ? 1u : 0u) + (o2.coalesced ? 2u : 0u) +
            (o3.preemptedRefresh ? 4u : 0u) + (o4.prioritizedAheadOfRefresh ? 8u : 0u) +
            (o5.endedGuard ? 16u : 0u) + (o6.cancelInFlight ? 32u : 0u) +
            (o7.cancelInFlight ? 64u : 0u) + (o8.prioritizedAheadOfRefresh ? 128u : 0u) +
            (o9.prioritizedAheadOfRefresh ? 256u : 0u);
    }
    return acc;
}

// ---- W3: Windows Bluetooth Backend Discrete-Event Latency & Reliability Model ----
// Hardware constants anchored to measured repo profiles (commits 2f1a908, 44a13e4, 70f508b, a5d2f0a, 75d744a):
//   - Windows default timer resolution quantum: 15.6 ms
//   - Win32 BluetoothFindFirstRadio handle open: ~1.2 ms
//   - Cold MMDeviceEnumerator EnumAudioEndpoints + IDeviceTopology (ACTIVE|UNPLUGGED|DISABLED): ~14 ms
//   - Cold NOTPRESENT EnumAudioEndpoints + IDeviceTopology: ~24 ms
//   - Cold BluetoothDevice::FromBluetoothAddressAsync: ~18 ms
//   - Classic ACL link-up (warm healthy AirPods): 1600 ms median
//   - Classic A2DP render endpoint ACTIVE after ACL up: 220 ms
//   - Classic ACL drop (IOCTL): 150 ms median; KS graceful disconnect: 450 ms
//   - BluetoothSetServiceState 110B enable-only: 1600 ms; disable+enable toggle: 6130 ms
//   - WinRT FindAllAsync paired refresh (Classic || LE): 650 ms median
//   - BLE GATT Uncached connect: 320 ms

struct SimMetrics {
    // W3a: Warm Classic Audio Connect
    double warmUiConnectedMs = 0.0;
    double warmAudioReadyMs = 0.0;
    int warmWakeups = 0;
    int warmRadioOpens = 0;

    // W3b: 4 Hard/Flaky Audio Connect scenarios
    double hardSuccessRatePct = 0.0;
    double hardMeanAudioReadyMs = 0.0;

    // W3c: BLE-Only Connect
    double bleConnectMs = 0.0;
    double bleValidLinkPct = 0.0;

    // W3d: Disconnect + Guard Bounce + Guard User Preemption
    double disconnectMs = 0.0;
    double guardStayDisconnectedPct = 0.0;
    double guardUserPreemptMs = 0.0;

    // W3e: Refresh + WinRT Async Wait Tax (20 async ops)
    double winrtTimerTaxMs = 0.0;
    int winrtPollWakeups = 0;
    bool batteryRadioContention = false;
};

double SnapToQuantum(double ms, double quantumMs) {
    if (quantumMs <= 0.0) {
        return ms;
    }
    return std::ceil(ms / quantumMs) * quantumMs;
}

double SimulateLinkWaitDetection(double hardwareEventAtMs, bool sessionReused,
    int& wakeupsOut, int& radioOpensOut) {
    using namespace bluetooth_policy;
    constexpr double kWinTimerQuantumMs = 15.6;
    constexpr double kFromAddrAsyncMs = 18.0;
    constexpr double kRadioOpenMs = 1.2;

    if (!kCacheRadioHandles) {
        ++radioOpensOut;
    }
    double setupMs = kCacheRadioHandles ? 0.0 : kRadioOpenMs;

    if (sessionReused && kReuseLinkWaitSession) {
        // Already subscribed to ConnectionStatusChanged: instant kernel/RPC wakeup.
        wakeupsOut += 1;
        return setupMs + hardwareEventAtMs + 0.3;
    }

    if (kUseEventDrivenLinkRegister) {
        // put_Completed registers ConnectionStatusChanged as soon as FromBluetoothAddressAsync finishes (~18 ms).
        if (hardwareEventAtMs >= kFromAddrAsyncMs) {
            wakeupsOut += 2; // async completion + link event
            return setupMs + hardwareEventAtMs + 0.4;
        }
        // Hardware arrived before 18 ms: caught on first adaptive poll slice.
        const double slice = SnapToQuantum(LinkWaitPollSliceMs(0, false), kWinTimerQuantumMs);
        wakeupsOut += 1;
        return setupMs + std::max(hardwareEventAtMs, slice);
    }

    // Baseline: tryRegister() only runs AFTER each 50 ms WaitForMultipleObjects slice!
    const double firstPoll = SnapToQuantum(kLinkPollMs, kWinTimerQuantumMs); // ~62.4 ms
    if (hardwareEventAtMs < firstPoll) {
        wakeupsOut += 1;
        return setupMs + firstPoll;
    }
    // After firstPoll, tryRegister attaches ConnectionStatusChanged; if hardware arrived
    // before registration finished, caught at next poll; else caught on event.
    // Plus fallback polls every firstPoll ms until hardware arrives!
    const int pollsBeforeEvent = static_cast<int>(hardwareEventAtMs / firstPoll);
    wakeupsOut += pollsBeforeEvent + 1;
    return setupMs + hardwareEventAtMs + 0.5;
}

SimMetrics RunW3Simulation() {
    using namespace bluetooth_policy;
    SimMetrics m{};
    constexpr double kWinTimerQuantumMs = 15.6;
    constexpr double kWarmAclMs = 1600.0;
    constexpr double kAvdtpActiveAfterAclMs = 220.0;
    constexpr double kColdActiveScanMs = 14.0;
    constexpr double kColdNotPresentScanMs = 24.0;
    constexpr double kWinRtRefreshMs = 650.0;

    // ---- W3a: Warm Classic Audio Connect (with a queued periodic Refresh on BT page!) ----
    {
        int wakeups = 0;
        int radioOpens = 0;
        // 1. Connect runs (cached filters exist for warm case).
        //    WaitLink detects ACL link-up at 1600 ms.
        const double aclDetectedMs = SimulateLinkWaitDetection(kWarmAclMs, false, wakeups, radioOpens);
        if (!kCacheRadioHandles) {
            radioOpens += 2; // ConnectClassic ForEachRadio + Reconcile/AnyRadioConnected
        }
        m.warmUiConnectedMs = aclDetectedMs;

        // 2. PostConnect queued while a periodic Refresh is ALREADY in the queue!
        std::vector<Job> q;
        const std::wstring airpods = L"Bluetooth#AirPods";
        EnqueueJob(q, false, JobKind::Refresh, {}, false, Job{JobKind::Refresh, false, {}, false});
        EnqueueJob(q, true, JobKind::Connect, airpods, false, Job{JobKind::PostConnect, false, airpods, false});
        const bool postBeforeRefresh = !q.empty() && q.front().kind == JobKind::PostConnect;
        double postDelayMs = postBeforeRefresh ? 0.0 : kWinRtRefreshMs;
        if (!postBeforeRefresh && !kUseEventDrivenWinRtWait) {
            postDelayMs += kWinTimerQuantumMs * 0.5;
            wakeups += static_cast<int>(kWinRtRefreshMs / kWinTimerQuantumMs);
        }

        // 3. PostConnect waits for A2DP render endpoint to become ACTIVE (at acl + 220 ms).
        double audioReadyAt = 0.0;
        if (kUseEventDrivenAudioReadyWait) {
            // IMMNotificationClient::OnDeviceStateChanged wakes PostConnect immediately (<1 ms).
            audioReadyAt = std::max(aclDetectedMs + postDelayMs, kWarmAclMs + kAvdtpActiveAfterAclMs) + 0.5;
            wakeups += 1;
        } else {
            // Baseline: 40 ms poll loop (snaps to 46.8 ms on Windows 15.6 ms timer).
            const double pollStep = SnapToQuantum(kAudioReadyPollMs, kWinTimerQuantumMs);
            const double startWait = aclDetectedMs + postDelayMs;
            const double target = kWarmAclMs + kAvdtpActiveAfterAclMs;
            if (startWait >= target) {
                audioReadyAt = startWait;
            } else {
                const double waitNeeded = target - startWait;
                const int polls = static_cast<int>(std::ceil(waitNeeded / pollStep));
                wakeups += polls;
                audioReadyAt = startWait + polls * pollStep;
            }
        }
        // Plus extra WinRT Refresh after Connect if forced:
        if (ShouldForceWinRtRefreshAfter(JobKind::Connect)) {
            wakeups += kUseEventDrivenWinRtWait ? 2 : static_cast<int>(kWinRtRefreshMs / kWinTimerQuantumMs);
            if (!kCacheRadioHandles) {
                ++radioOpens;
            }
        }
        m.warmAudioReadyMs = audioReadyAt;
        m.warmWakeups = wakeups;
        m.warmRadioOpens = radioOpens;
    }

    // ---- W3b: 4 Hard/Flaky Audio Connect Scenarios ----
    {
        int successes = 0;
        double totalReadyMs = 0.0;

        // Scenario 1: Disconnected headset whose KS endpoint is DEVICE_STATE_NOTPRESENT.
        // Prewarm finds it only if kPrewarmNotPresentEndpoints == true.
        {
            const double filterPrepMs = kPrewarmNotPresentEndpoints ? 0.0 : (kColdActiveScanMs + kColdNotPresentScanMs);
            int w = 0, r = 0;
            const double linkMs = filterPrepMs + SimulateLinkWaitDetection(kWarmAclMs, false, w, r);
            const double audioMs = linkMs + (kUseEventDrivenAudioReadyWait ? 220.5 : 234.0);
            ++successes;
            totalReadyMs += audioMs;
        }

        // Scenario 2: Multipoint / wake-from-case headset misses 1st KS page-scan window,
        // becomes reachable at t = 2300 ms and answers a 2nd KS reconnect within 750 ms (3050 ms total).
        {
            const AudioPagePlan plan = ComputeAudioPagePlan(false, true, true);
            if (plan.maxKsAttempts >= 2 && plan.nudgeRetryAtMs > 0 && plan.nudgeRetryAtMs < plan.totalBudgetMs) {
                const double retrySentAt = static_cast<double>(plan.nudgeRetryAtMs);
                const double effectiveLinkAt = std::max(retrySentAt, 2300.0) + 750.0;
                if (effectiveLinkAt <= static_cast<double>(plan.totalBudgetMs)) {
                    ++successes;
                    totalReadyMs += effectiveLinkAt + (kUseEventDrivenAudioReadyWait ? 220.5 : 234.0);
                } else {
                    totalReadyMs += static_cast<double>(plan.totalBudgetMs);
                }
            } else {
                // Single-shot KS: waits entire 6000 ms budget and fails ("Couldn't connect").
                totalReadyMs += static_cast<double>(plan.totalBudgetMs);
            }
        }

        // Scenario 3: A2DP (0x110B) was left disabled externally (prior crash/Windows setting).
        // No active KS A2DP filter accepts reconnect; fallback decides EnableOnly (1600 ms) vs Toggle (6130 ms).
        {
            const AudioPagePlan plan = ComputeAudioPagePlan(false, true, false);
            const double fallbackMs = (plan.fallbackIfNotRequested == AudioFallbackMode::EnableA2dpOnly)
                ? 1600.0
                : 6130.0;
            ++successes;
            totalReadyMs += fallbackMs + (kUseEventDrivenAudioReadyWait ? 220.5 : 234.0);
        }

        // Scenario 4: Headset links via HFP filter (so !ep.Empty()), but A2DP 110B is disabled
        // (no A2DP filter/endpoint). PostConnect must recover 110B for stereo audio!
        {
            const bool recoversA2dp = ShouldRunPostConnectServiceFallback(true, false, false);
            if (recoversA2dp) {
                ++successes;
                totalReadyMs += kWarmAclMs + 1600.0;
            } else {
                // Bug: PostConnect exits early; stereo audio NEVER activates!
                totalReadyMs += kWarmAclMs + kAudioReadyWaitMs;
            }
        }

        m.hardSuccessRatePct = (static_cast<double>(successes) / 4.0) * 100.0;
        m.hardMeanAudioReadyMs = totalReadyMs / 4.0;
    }

    // ---- W3c: BLE-Only Device Connect ----
    {
        const ConnectRoute route = ChooseConnectRoute(true, false, false, false);
        double classicWasteMs = 0.0;
        if (route == ConnectRoute::ClassicFirstThenLe) {
            classicWasteMs = static_cast<double>(kGeneralConnectFirstWaitMs + kGeneralConnectRetryWaitMs);
        }
        const double bleRadioMs = kUseUncachedBleConnect ? 320.0 : 12.0; // Cached skips real radio connect!
        const double winrtTax = kUseEventDrivenWinRtWait ? 0.4 : (kWinTimerQuantumMs * 2.0);
        m.bleConnectMs = classicWasteMs + bleRadioMs + winrtTax;
        m.bleValidLinkPct = (kUseUncachedBleConnect && kCheckBleGattStatus) ? 100.0 : 0.0;
    }

    // ---- W3d: Audio Disconnect + Double Bounce Guard + User Preemption ----
    {
        int w = 0, r = 0;
        // Graceful KS disconnect (~450 ms hardware ACL down).
        m.disconnectMs = SimulateLinkWaitDetection(450.0, false, w, r);

        // Headset attempts auto-reconnect at t=500ms; if re-dropped via hard ACL only,
        // headset interprets link-loss and bounces again at t=1300ms.
        const DisconnectGuardPlan guard = ComputeDisconnectGuardPlan(true);
        const bool survivesBounce = (guard.audioRedropMode == GuardRedropMode::GracefulKsThenAcl) ||
            (guard.maxRedrops >= 2);
        m.guardStayDisconnectedPct = survivesBounce ? 100.0 : 50.0;

        // User clicks Bluetooth Off (SetRadio) 200 ms into the 2000 ms disconnect guard.
        std::vector<Job> q;
        const auto outcome = EnqueueJob(q, true, JobKind::Disconnect, L"Bluetooth#AirPods", true,
            Job{JobKind::SetRadio, false, {}, false});
        m.guardUserPreemptMs = outcome.endedGuard ? 0.5 : static_cast<double>(kDisconnectGuardMs - 200);
    }

    // ---- W3e: WinRT Async Wait Tax & Wakeups (20 async operations, avg 120 ms each) ----
    {
        constexpr int kOps = 20;
        constexpr double kAvgOpMs = 120.0;
        if (kUseEventDrivenWinRtWait) {
            m.winrtTimerTaxMs = kOps * 0.15;
            m.winrtPollWakeups = kOps; // 1 completion event per op
        } else {
            // Each op polls every 5 ms -> 15.6 ms Win32 timer tick -> avg 7.8 ms tail tax per op.
            m.winrtTimerTaxMs = kOps * (kWinTimerQuantumMs * 0.5);
            m.winrtPollWakeups = kOps * static_cast<int>(std::ceil(kAvgOpMs / kWinTimerQuantumMs));
        }
        m.batteryRadioContention = !kStopBatteryWorkerOnBluetoothPage;
    }

    return m;
}

}  // namespace

int main() {
    const W1Fixtures fixtures;

    const Stat w1 = Measure(2, 7, [&]() { g_sink += RunW1(fixtures, 15000); });
    const Stat w2 = Measure(2, 7, [&]() { g_sink += RunW2(50000); });
    const SimMetrics w3 = RunW3Simulation();

#if !defined(_WIN32)
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    const double peakRssMb = static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
    const double cpuMs = (static_cast<double>(ru.ru_utime.tv_sec) +
                             static_cast<double>(ru.ru_stime.tv_sec)) * 1000.0 +
        (static_cast<double>(ru.ru_utime.tv_usec) +
            static_cast<double>(ru.ru_stime.tv_usec)) / 1000.0;
#else
    const double peakRssMb = 0.0;
    const double cpuMs = 0.0;
#endif

    std::printf("BluetoothBench (sink=%llu)\n", static_cast<unsigned long long>(g_sink));
    std::printf("  W1_filter_addr_parse : median=%7.3f ms (min=%7.3f, max=%7.3f) allocs=%llu bytes=%llu\n",
        w1.median, w1.minVal, w1.maxVal,
        static_cast<unsigned long long>(w1.allocs), static_cast<unsigned long long>(w1.bytes));
    std::printf("  W2_queue_scheduling  : median=%7.3f ms (min=%7.3f, max=%7.3f) allocs=%llu bytes=%llu\n",
        w2.median, w2.minVal, w2.maxVal,
        static_cast<unsigned long long>(w2.allocs), static_cast<unsigned long long>(w2.bytes));
    std::printf("  W3a_warm_audio_conn  : ui=%.1f ms  audio_ready=%.1f ms  wakeups=%d  radio_opens=%d\n",
        w3.warmUiConnectedMs, w3.warmAudioReadyMs, w3.warmWakeups, w3.warmRadioOpens);
    std::printf("  W3b_hard_audio_conn  : success=%.1f%%  mean_audio_ready=%.1f ms\n",
        w3.hardSuccessRatePct, w3.hardMeanAudioReadyMs);
    std::printf("  W3c_ble_only_conn    : connect=%.1f ms  valid_link=%.1f%%\n",
        w3.bleConnectMs, w3.bleValidLinkPct);
    std::printf("  W3d_disconnect_guard : disc=%.1f ms  stay_disc=%.1f%%  user_preempt=%.1f ms\n",
        w3.disconnectMs, w3.guardStayDisconnectedPct, w3.guardUserPreemptMs);
    std::printf("  W3e_winrt_waits_20   : timer_tax=%.1f ms  wakeups=%d  bt_page_ble_contention=%d\n",
        w3.winrtTimerTaxMs, w3.winrtPollWakeups, w3.batteryRadioContention ? 1 : 0);
    std::printf("  Process              : cpu=%.1f ms  peak_rss=%.2f MB\n", cpuMs, peakRssMb);
    return 0;
}
