// Frozen benchmark harness for Hoverdock Fan Control + Quick Settings Edit Controls.
// Measures wall-clock latency, throughput, and heap allocations across the primary
// portable workloads:
//   W1a: QsLayout 12-module drag-reorder candidate packing (100k frames x 12 tries)
//   W1b: QsLayout dock.ini ParseOrder + FormatOrder (100k round-trips)
//   W2a: FanControlPolicy curve + hysteresis/slew control tick (1M fan evals)
//   W2b: FanControlPolicy ParseFanRules + FormatFanRules (100k round-trips)
//   W3a: PaintFanGlyph warm repeat paints at 100% DPI (r=9.5, 20k paints)
//   W3b: PaintFanGlyph warm repeat paints at 200% HiDPI (r=19.0, 20k paints)
//   W3c: PaintFanGlyph cold distinct-radius rasterization (2k paints, r=6..26)

#include "FanControlPolicy.h"
#include "FanGlyph.h"
#include "QsLayoutPolicy.h"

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
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        times.push_back(ms);
    }
    std::sort(times.begin(), times.end());
    return {times[times.size() / 2], lastAllocs, lastBytes, sink};
}

}  // namespace

int main() {
    // W1a: 100k drag-reorder candidate evaluations (12 modules including Fans).
    QsModuleOrder order12 = qs_layout::DefaultOrder();
    qs_layout::AddModule(order12, QsModule::Fans);
    const auto w1a = RunBench(2, 7, [&]() -> uint64_t {
        uint64_t acc = 0;
        const uint8_t dragged = static_cast<uint8_t>(QsModule::Fans);
        for (int frame = 0; frame < 20000; ++frame) {
            std::vector<uint8_t> rest;
            rest.reserve(order12.size());
            for (uint8_t m : order12) {
                if (m != dragged) {
                    rest.push_back(m);
                }
            }
            for (size_t ins = 0; ins <= rest.size(); ++ins) {
                QsModuleOrder cand;
                cand.reserve(rest.size() + 1U);
                for (size_t i = 0; i < rest.size(); ++i) {
                    if (i == ins) {
                        cand.push_back(dragged);
                    }
                    cand.push_back(rest[i]);
                }
                if (ins == rest.size()) {
                    cand.push_back(dragged);
                }
                QsGridCell cells[kQsModuleCount]{};
                int rows = 0;
                if (qs_layout::Pack(cand, cells, rows)) {
                    acc += static_cast<uint64_t>(rows + cells[dragged].row * 4 + cells[dragged].col);
                }
            }
        }
        return acc;
    });

    // W1b: 100k QsLayout ParseOrder + FormatOrder round-trips.
    const std::wstring layoutStr = L"wifi,bluetooth,boost,power,tray,mic,sound,display,temps,media,gpu,fans";
    const auto w1b = RunBench(2, 7, [&]() -> uint64_t {
        uint64_t acc = 0;
        QsModuleOrder parsed;
        for (int i = 0; i < 100000; ++i) {
            if (qs_layout::ParseOrder(layoutStr, parsed)) {
                const std::wstring fmt = qs_layout::FormatOrder(parsed);
                acc += fmt.size();
            }
        }
        return acc;
    });

    // W2a: 1M FanControlPolicy control-loop evaluations across 8 fans.
    const auto w2a = RunBench(2, 7, [&]() -> uint64_t {
        uint64_t acc = 0;
        fan_policy::FanSlewState states[8]{};
        for (int tick = 0; tick < 125000; ++tick) {
            const int cpuC = 38 + (tick % 56);
            const int gpuC = 35 + ((tick * 3) % 54);
            for (int f = 0; f < 8; ++f) {
                const auto src = static_cast<fan_policy::FanTempSource>(f % 3);
                const auto mode = static_cast<fan_policy::FanControlMode>(1 + (f % 3));
                const int temp = fan_policy::SelectControlTempC(src, cpuC, gpuC);
                const bool em = fan_policy::IsThermalEmergency(src, cpuC, gpuC);
                const int desired = fan_policy::EvaluatePresetCurve(mode, temp, 20, 100);
                int out = 0;
                const bool wr = fan_policy::ComputeNextFanPercent(desired, em, 20, 100, 2, 15, 8,
                    states[f], out);
                acc += static_cast<uint64_t>(out + (wr ? 1 : 0));
            }
        }
        return acc;
    });

    // W2b: 100k ParseFanRules + FormatFanRules round-trips (6 fans).
    const std::wstring fanRulesStr =
        L"nvapi:0:0=balanced;nvapi:0:1=quiet;sio:0=perf;sio:1=manual:65@2;sio:2=manual:40@3;asus:cpu=balanced";
    const auto w2b = RunBench(2, 7, [&]() -> uint64_t {
        uint64_t acc = 0;
        for (int i = 0; i < 100000; ++i) {
            const auto rules = fan_policy::ParseFanRules(fanRulesStr);
            const std::wstring fmt = fan_policy::FormatFanRules(rules);
            acc += fmt.size() + rules.size();
        }
        return acc;
    });

    // W3a: 20k warm PaintFanGlyph calls at 100% DPI (r = 9.5 px).
    std::vector<uint8_t> canvas(64 * 64 * 4, 0);
    const auto w3a = RunBench(2, 7, [&]() -> uint64_t {
        for (int i = 0; i < 20000; ++i) {
            fan_glyph::PaintFanGlyph(canvas.data(), 64, 64, 32.0F, 32.0F, 9.5F, 245, 245, 247, 1.0F);
        }
        return canvas[(32 * 64 + 32) * 4 + 3];
    });

    // W3b: 20k warm PaintFanGlyph calls at 200% HiDPI (r = 19.0 px).
    const auto w3b = RunBench(2, 7, [&]() -> uint64_t {
        for (int i = 0; i < 20000; ++i) {
            fan_glyph::PaintFanGlyph(canvas.data(), 64, 64, 32.0F, 32.0F, 19.0F, 245, 245, 247, 1.0F);
        }
        return canvas[(32 * 64 + 32) * 4 + 3];
    });

    // W3c: 2k cold distinct-radius PaintFanGlyph calls (defeats single-size cache).
    const auto w3c = RunBench(2, 7, [&]() -> uint64_t {
        uint64_t acc = 0;
        for (int i = 0; i < 2000; ++i) {
            const float r = 6.0F + static_cast<float>(i % 200) * 0.1F;
            fan_glyph::PaintFanGlyph(canvas.data(), 64, 64, 32.0F, 32.0F, r, 245, 245, 247, 1.0F);
            acc += canvas[(32 * 64 + 32) * 4 + 3];
        }
        return acc;
    });

    std::printf("W1a_QsReorder20k:   %7.3f ms | allocs=%llu bytes=%llu | chk=%llu\n",
        w1a.medianMs, static_cast<unsigned long long>(w1a.allocs),
        static_cast<unsigned long long>(w1a.allocBytes), static_cast<unsigned long long>(w1a.checksum));
    std::printf("W1b_QsIni100k:      %7.3f ms | allocs=%llu bytes=%llu | chk=%llu\n",
        w1b.medianMs, static_cast<unsigned long long>(w1b.allocs),
        static_cast<unsigned long long>(w1b.allocBytes), static_cast<unsigned long long>(w1b.checksum));
    std::printf("W2a_FanLoop1M:      %7.3f ms | allocs=%llu bytes=%llu | chk=%llu\n",
        w2a.medianMs, static_cast<unsigned long long>(w2a.allocs),
        static_cast<unsigned long long>(w2a.allocBytes), static_cast<unsigned long long>(w2a.checksum));
    std::printf("W2b_FanIni100k:     %7.3f ms | allocs=%llu bytes=%llu | chk=%llu\n",
        w2b.medianMs, static_cast<unsigned long long>(w2b.allocs),
        static_cast<unsigned long long>(w2b.allocBytes), static_cast<unsigned long long>(w2b.checksum));
    std::printf("W3a_FanGlyph1x20k:  %7.3f ms | allocs=%llu bytes=%llu | chk=%llu\n",
        w3a.medianMs, static_cast<unsigned long long>(w3a.allocs),
        static_cast<unsigned long long>(w3a.allocBytes), static_cast<unsigned long long>(w3a.checksum));
    std::printf("W3b_FanGlyph2x20k:  %7.3f ms | allocs=%llu bytes=%llu | chk=%llu\n",
        w3b.medianMs, static_cast<unsigned long long>(w3b.allocs),
        static_cast<unsigned long long>(w3b.allocBytes), static_cast<unsigned long long>(w3b.checksum));
    std::printf("W3c_FanGlyphCold2k: %7.3f ms | allocs=%llu bytes=%llu | chk=%llu\n",
        w3c.medianMs, static_cast<unsigned long long>(w3c.allocs),
        static_cast<unsigned long long>(w3c.allocBytes), static_cast<unsigned long long>(w3c.checksum));
    return 0;
}
