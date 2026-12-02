// Frozen benchmark harness for Hoverdock Boost policy (Cycle 9).
// Measures wall-clock latency, throughput, and heap allocations across the
// primary portable workloads:
//   W1: BuildProtectedPidSet over a realistic 250-process desktop tree (5k calls)
//   W2: ClassifyProcessForSession across 250 mixed Windows processes (10k snapshots = 2.5M evals)
//   W3: IsSafeForLocalCleanup + CandidateImpactScore + IsHardProtectedStartupName (10k runs)

#include "PerfBoostPolicy.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

namespace {

std::atomic<uint64_t> g_allocCount{0};
std::atomic<uint64_t> g_allocBytes{0};
thread_local bool g_trackAllocs = false;

}  // namespace

void* operator new(std::size_t size) {
    if (g_trackAllocs) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
        g_allocBytes.fetch_add(size, std::memory_order_relaxed);
    }
    void* ptr = std::malloc(size == 0 ? 1 : size);
    if (ptr == nullptr) {
        throw std::bad_alloc();
    }
    return ptr;
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

namespace {

struct BenchResult {
    double medianMs = 0.0;
    uint64_t allocs = 0;
    uint64_t allocBytes = 0;
    uint64_t checksum = 0;
};

template <typename Fn>
BenchResult RunBench(int warmups, int runs, Fn&& fn) {
    uint64_t sink = 0;
    for (int i = 0; i < warmups; ++i) {
        sink ^= fn();
    }
    std::vector<double> times;
    times.reserve(static_cast<size_t>(runs));
    uint64_t lastAllocs = 0;
    uint64_t lastBytes = 0;
    for (int i = 0; i < runs; ++i) {
        g_allocCount.store(0, std::memory_order_relaxed);
        g_allocBytes.store(0, std::memory_order_relaxed);
        g_trackAllocs = true;
        const auto t0 = std::chrono::steady_clock::now();
        sink ^= fn();
        const auto t1 = std::chrono::steady_clock::now();
        g_trackAllocs = false;
        lastAllocs = g_allocCount.load(std::memory_order_relaxed);
        lastBytes = g_allocBytes.load(std::memory_order_relaxed);
        times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    std::sort(times.begin(), times.end());
    return {times[times.size() / 2], lastAllocs, lastBytes, sink};
}

std::vector<perf_boost_policy::ProcessLink> BuildRealisticTree() {
    using perf_boost_policy::ProcessLink;
    std::vector<ProcessLink> links;
    links.reserve(256);
    // Shell & system roots.
    links.push_back({100, 4, true});    // services.exe
    links.push_back({200, 4, true});    // winlogon.exe
    links.push_back({300, 200, true});  // explorer.exe
    links.push_back({310, 100, true});  // svchost.exe
    links.push_back({320, 300, true});  // Dock.exe
    // Steam -> Game -> Anti-cheat + 8 helpers.
    links.push_back({1000, 300, false});
    links.push_back({1001, 1000, false});
    links.push_back({1002, 1001, false});
    for (uint32_t i = 0; i < 8; ++i) {
        links.push_back({1010 + i, 1000, false});
    }
    // Discord (active audio) + 5 child processes.
    links.push_back({2000, 300, false});
    for (uint32_t i = 0; i < 5; ++i) {
        links.push_back({2001 + i, 2000, false});
    }
    // 18 multi-process apps (browsers, Electron, IDEs, updaters, utilities).
    uint32_t nextPid = 3000;
    for (int app = 0; app < 18; ++app) {
        const uint32_t root = nextPid++;
        links.push_back({root, (app % 3 == 0) ? 310U : 300U, false});
        for (int child = 0; child < 11; ++child) {
            links.push_back({nextPid++, root, false});
        }
    }
    // 15 standalone background processes.
    for (int i = 0; i < 15; ++i) {
        links.push_back({nextPid++, 300, false});
    }
    return links;
}

std::vector<std::wstring> BuildRealisticExeNames() {
    static const wchar_t* const kPool[] = {
        // Common ordinary user/background processes (~60%)
        L"chrome.exe", L"msedge.exe", L"firefox.exe", L"Code.exe", L"notepad.exe",
        L"Spotify.exe", L"Notion.exe", L"Obsidian.exe", L"Photoshop.exe", L"ffmpeg.exe",
        L"python.exe", L"node.exe", L"rustc.exe", L"devenv.exe", L"MSBuild.exe",
        L"Everything64.exe", L"Acrobat.exe", L"WinRAR.exe", L"7zFM.exe", L"vlc.exe",
        L"calc.exe", L"mspaint.exe", L"SnippingTool.exe", L"WeChat.exe", L"Telegram.exe",
        // Background noise (~15%)
        L"OneDrive.exe", L"Dropbox.exe", L"GoogleDriveFS.exe", L"SearchIndexer.exe",
        L"CompatTelRunner.exe", L"CCXProcess.exe", L"AdobeIPCBroker.exe", L"msedgewebview2.exe",
        // UI helpers (~10%)
        L"steamwebhelper.exe", L"crashpad_handler.exe", L"ElectronHelper.exe",
        L"plugin-container.exe", L"cef_subprocess.exe",
        // Gaming / essential (~10%)
        L"steam.exe", L"discord.exe", L"lghub_agent.exe", L"obs64.exe", L"RTSS.exe",
        L"1Password.exe", L"wireguard.exe", L"PowerToys.FancyZones.exe", L"vgc.exe",
        // Critical (~5%)
        L"explorer.exe", L"dwm.exe", L"svchost.exe", L"audiodg.exe", L"Dock.exe",
    };
    std::vector<std::wstring> out;
    out.reserve(250);
    constexpr size_t kPoolCount = sizeof(kPool) / sizeof(kPool[0]);
    for (size_t i = 0; i < 250; ++i) {
        out.emplace_back(kPool[i % kPoolCount]);
    }
    return out;
}

}  // namespace

int main() {
    using namespace perf_boost_policy;

    const std::vector<ProcessLink> links = BuildRealisticTree();
    const std::vector<uint32_t> seeds = {1001, 2000, 3000, 3012, 3024, 3036};

    const std::vector<std::wstring> names = BuildRealisticExeNames();
    std::vector<ProcessBoostSignals> sessionInputs;
    sessionInputs.reserve(names.size());
    std::vector<CleanupCandidateSignals> cleanupInputs;
    cleanupInputs.reserve(names.size());
    for (size_t i = 0; i < names.size(); ++i) {
        ProcessBoostSignals s{};
        s.pid = static_cast<uint32_t>(1000 + i);
        s.exeName = names[i];
        s.isDetectedGame = (i == 0);
        s.inProtectedTree = (i < 15);
        s.isRecentlyFocused = (i >= 15 && i < 25);
        s.hasActiveAudio = (i == 5 || i == 40);
        s.hasWindow = (i % 3 != 0);
        s.hasVisibleWindow = (i % 3 != 0);
        s.isMinimized = (i % 2 == 0);
        s.isOccluded = (i % 5 == 0);
        s.memoryPressureHigh = true;
        s.cpuPercent = (i % 17 == 0) ? 4.5 : 0.1;
        s.privateBytes = (16ULL + (i % 10ULL) * 32ULL) * kMiB;
        sessionInputs.push_back(s);

        CleanupCandidateSignals c{};
        c.pid = s.pid;
        c.exeName = s.exeName;
        c.inProtectedTree = s.inProtectedTree;
        c.hasActiveAudio = s.hasActiveAudio;
        c.hasWindow = s.hasWindow;
        c.hasVisibleWindow = s.hasVisibleWindow;
        c.isMinimized = s.isMinimized;
        c.exeHasAnyVisibleWindow = (i % 4 == 0);
        c.cpuPercent = s.cpuPercent;
        c.ageSeconds = 600;
        cleanupInputs.push_back(c);
    }

    const BenchResult w1 = RunBench(2, 9, [&]() -> uint64_t {
        uint64_t acc = 0;
        for (int iter = 0; iter < 5000; ++iter) {
            const auto set = BuildProtectedPidSet(links, seeds);
            acc += set.size();
        }
        return acc;
    });

    const BenchResult w2 = RunBench(2, 9, [&]() -> uint64_t {
        uint64_t acc = 0;
        for (int iter = 0; iter < 10000; ++iter) {
            for (const ProcessBoostSignals& s : sessionInputs) {
                acc += static_cast<uint64_t>(ClassifyProcessForSession(s));
            }
        }
        return acc;
    });

    const BenchResult w3 = RunBench(2, 9, [&]() -> uint64_t {
        uint64_t acc = 0;
        for (int iter = 0; iter < 10000; ++iter) {
            for (size_t i = 0; i < cleanupInputs.size(); ++i) {
                const bool ok = IsSafeForLocalCleanup(cleanupInputs[i]);
                const double score = CandidateImpactScore(sessionInputs[i].privateBytes,
                    cleanupInputs[i].cpuPercent);
                acc += ok ? static_cast<uint64_t>(score) : 0ULL;
            }
            for (size_t i = 0; i < 40; ++i) {
                acc += IsHardProtectedStartupName(names[i]) ? 1ULL : 0ULL;
            }
        }
        return acc;
    });

    std::printf("W1 BuildProtectedPidSet (5k x 250):  %7.3f ms | allocs=%llu | bytes=%llu | chk=%llu\n",
        w1.medianMs, static_cast<unsigned long long>(w1.allocs),
        static_cast<unsigned long long>(w1.allocBytes), static_cast<unsigned long long>(w1.checksum));
    std::printf("W2 ClassifyProcessForSession (2.5M): %7.3f ms | allocs=%llu | bytes=%llu | chk=%llu\n",
        w2.medianMs, static_cast<unsigned long long>(w2.allocs),
        static_cast<unsigned long long>(w2.allocBytes), static_cast<unsigned long long>(w2.checksum));
    std::printf("W3 Cleanup+StartupPolicy (2.9M):     %7.3f ms | allocs=%llu | bytes=%llu | chk=%llu\n",
        w3.medianMs, static_cast<unsigned long long>(w3.allocs),
        static_cast<unsigned long long>(w3.allocBytes), static_cast<unsigned long long>(w3.checksum));
    return 0;
}
