// Frozen benchmark harness for Hoverdock Screenshot & Markup (Cycle 11).
// Measures wall-clock latency, heap allocations, and memory traffic across the
// primary portable pixel & geometry workloads:
//   W1: 1080p DimBgra + 10 overlay drag/window-highlight chrome frames
//   W2: 4K (3840x2160) CropBgra + ScaleBgra downscales (editor 1440x810 + preview 248x140)
//   W3: Freehand Pencil stroke rasterization (live 120-pt stroke + 5 full-res exports)
//   W4: Full-res 1080p RenderAnnotatedImage (4 Solid + 4 Mosaic redacts + 2 Pencil strokes, 5x)

#include "ScreenshotModel.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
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

using namespace screenshot;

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

uint64_t SampleChecksum(const std::vector<uint8_t>& buf) noexcept {
    uint64_t h = 1469598103934665603ULL;
    const size_t step = std::max<size_t>(4U, buf.size() / 4096U) & ~size_t{3U};
    for (size_t i = 0; i + 3U < buf.size(); i += step) {
        const uint32_t v = static_cast<uint32_t>(buf[i]) |
            (static_cast<uint32_t>(buf[i + 1]) << 8U) |
            (static_cast<uint32_t>(buf[i + 2]) << 16U) |
            (static_cast<uint32_t>(buf[i + 3]) << 24U);
        h = (h ^ v) * 1099511628211ULL;
    }
    return h;
}

std::vector<uint8_t> BuildSyntheticDesktop(int w, int h) {
    std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4U);
    for (int y = 0; y < h; ++y) {
        uint8_t* row = buf.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
            const size_t o = static_cast<size_t>(x) * 4U;
            row[o + 0] = static_cast<uint8_t>((x * 3 + y) & 0xFF);
            row[o + 1] = static_cast<uint8_t>((x + y * 5) & 0xFF);
            row[o + 2] = static_cast<uint8_t>(((x ^ y) * 7) & 0xFF);
            row[o + 3] = 255;
        }
    }
    return buf;
}

PencilStroke BuildCurvedStroke(int count, float startX, float startY, float radius) {
    PencilStroke s;
    s.color = kUiPalette[0];
    s.radius = radius;
    s.points.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(std::max(1, count - 1));
        const float x = startX + t * 920.0F;
        const float y = startY + std::sin(t * 9.424778F) * 140.0F;
        s.points.push_back({x, y});
    }
    return s;
}

}  // namespace

int main() {
    constexpr int kFhdW = 1920;
    constexpr int kFhdH = 1080;
    constexpr int k4kW = 3840;
    constexpr int k4kH = 2160;

    const std::vector<uint8_t> fhd = BuildSyntheticDesktop(kFhdW, kFhdH);
    const std::vector<uint8_t> uhd = BuildSyntheticDesktop(k4kW, k4kH);
    std::vector<uint8_t> workFhd(fhd.size(), 0);
    std::vector<uint8_t> editorDst(static_cast<size_t>(1440) * 810U * 4U, 0);
    std::vector<uint8_t> previewDst(static_cast<size_t>(248) * 140U * 4U, 0);

    // W1: 1080p DimBgra + 10 overlay selection/window chrome frames.
    const BenchResult w1 = RunBench(2, 7, [&]() -> uint64_t {
        DimBgra(fhd.data(), workFhd.data(), static_cast<size_t>(kFhdW) * kFhdH, 0.54F);
        for (int f = 0; f < 10; ++f) {
            const RectI sel{220 + f * 6, 140 + f * 4, 1420 + f * 6, 900 + f * 4};
            const RectI outer{sel.left - 1, sel.top - 1, sel.right + 1, sel.bottom + 1};
            StrokeRoundedRectBgra(workFhd.data(), kFhdW, kFhdH, outer, 0.0F, 1.0F, {0, 0, 0, 140});
            StrokeRoundedRectBgra(workFhd.data(), kFhdW, kFhdH, sel, 0.0F, 1.0F, {255, 255, 255, 235});
            // Window highlight + rounded toolbar pill + dimension pill + crosshair.
            FillRoundedRectBgra(workFhd.data(), kFhdW, kFhdH, {120, 80, 1520, 920}, 0.0F, {10, 132, 255, 48});
            FillRoundedRectBgra(workFhd.data(), kFhdW, kFhdH, {856, 1000, 1064, 1046}, 15.0F, {26, 28, 34, 232});
            StrokeRoundedRectBgra(workFhd.data(), kFhdW, kFhdH, {856, 1000, 1064, 1046}, 15.0F, 1.0F, {255, 255, 255, 58});
            FillRoundedRectBgra(workFhd.data(), kFhdW, kFhdH, {1440, 918, 1524, 942}, 8.0F, {18, 20, 25, 224});
            const float cx = static_cast<float>(sel.right) + 0.5F;
            const float cy = static_cast<float>(sel.bottom) + 0.5F;
            StrokeCircleBgra(workFhd.data(), kFhdW, kFhdH, cx, cy, 5.5F, 2.4F, {0, 0, 0, 165});
            StrokeCircleBgra(workFhd.data(), kFhdW, kFhdH, cx, cy, 5.5F, 1.2F, {255, 255, 255, 245});
            DrawCapsuleBgra(workFhd.data(), kFhdW, kFhdH, {cx - 13.0F, cy}, {cx + 13.0F, cy}, 0.55F, {255, 255, 255, 240});
            DrawCapsuleBgra(workFhd.data(), kFhdW, kFhdH, {cx, cy - 13.0F}, {cx, cy + 13.0F}, 0.55F, {255, 255, 255, 240});
        }
        return SampleChecksum(workFhd);
    });

    // W2: 4K CropBgra (2560x1440) + 4K -> 1440x810 editor + 4K -> 248x140 preview downscale.
    const BenchResult w2 = RunBench(2, 7, [&]() -> uint64_t {
        const std::vector<uint8_t> cropped = CropBgra(uhd.data(), k4kW, k4kH, {320, 180, 2880, 1620});
        ScaleBgra(uhd.data(), k4kW, k4kH, editorDst.data(), 1440, 810);
        ScaleBgra(uhd.data(), k4kW, k4kH, previewDst.data(), 248, 140);
        return SampleChecksum(cropped) ^ SampleChecksum(editorDst) ^ SampleChecksum(previewDst);
    });

    // W3: Pencil stroke rasterization (120-pt smooth curve, 10x).
    const PencilStroke curvedStroke = BuildCurvedStroke(120, 200.0F, 520.0F, 4.5F);
    const BenchResult w3 = RunBench(2, 7, [&]() -> uint64_t {
        std::memcpy(workFhd.data(), fhd.data(), fhd.size());
        for (int i = 0; i < 10; ++i) {
            RasterizePencilStroke(workFhd.data(), kFhdW, kFhdH, curvedStroke);
        }
        return SampleChecksum(workFhd);
    });

    // W4: Full-res 1080p RenderAnnotatedImage (4 Solid + 4 Mosaic + 2 Pencil strokes, 5x).
    AnnotationDocument doc;
    doc.Reset();
    doc.SetTool(AnnotationTool::Redact);
    doc.SetRedactStyle(RedactStyle::Solid);
    doc.SelectColorIndex(5);
    for (int i = 0; i < 4; ++i) {
        doc.BeginRedact({160, 100 + i * 110}, {kFhdW, kFhdH});
        doc.UpdateRedact({580, 160 + i * 110}, {kFhdW, kFhdH});
        doc.EndRedact();
    }
    doc.SetRedactStyle(RedactStyle::Mosaic);
    for (int i = 0; i < 4; ++i) {
        doc.BeginRedact({720, 100 + i * 120}, {kFhdW, kFhdH});
        doc.UpdateRedact({1140, 180 + i * 120}, {kFhdW, kFhdH});
        doc.EndRedact();
    }
    doc.SetTool(AnnotationTool::Pencil);
    doc.SelectColorIndex(0);
    for (int s = 0; s < 2; ++s) {
        const PencilStroke st = BuildCurvedStroke(60, 200.0F, 640.0F + static_cast<float>(s) * 140.0F, 3.8F);
        doc.BeginPencilStroke(st.points.front(), st.radius);
        for (size_t i = 1; i < st.points.size(); ++i) {
            doc.ExtendPencilStroke(st.points[i]);
        }
        doc.EndPencilStroke();
    }

    const BenchResult w4 = RunBench(2, 7, [&]() -> uint64_t {
        uint64_t h = 0;
        for (int i = 0; i < 5; ++i) {
            const std::vector<uint8_t> out = RenderAnnotatedImage(fhd, kFhdW, kFhdH, doc, false);
            h ^= SampleChecksum(out);
        }
        return h;
    });

    std::printf("W1_OverlayDimAndBorder    %.3f ms  allocs=%llu  bytes=%llu  chk=%016llx\n",
        w1.medianMs, static_cast<unsigned long long>(w1.allocs),
        static_cast<unsigned long long>(w1.allocBytes), static_cast<unsigned long long>(w1.checksum));
    std::printf("W2_Downscale4KAndCrop     %.3f ms  allocs=%llu  bytes=%llu  chk=%016llx\n",
        w2.medianMs, static_cast<unsigned long long>(w2.allocs),
        static_cast<unsigned long long>(w2.allocBytes), static_cast<unsigned long long>(w2.checksum));
    std::printf("W3_PencilStroke120pt10x   %.3f ms  allocs=%llu  bytes=%llu  chk=%016llx\n",
        w3.medianMs, static_cast<unsigned long long>(w3.allocs),
        static_cast<unsigned long long>(w3.allocBytes), static_cast<unsigned long long>(w3.checksum));
    std::printf("W4_RenderAnnotated1080p5x %.3f ms  allocs=%llu  bytes=%llu  chk=%016llx\n",
        w4.medianMs, static_cast<unsigned long long>(w4.allocs),
        static_cast<unsigned long long>(w4.allocBytes), static_cast<unsigned long long>(w4.checksum));
    return 0;
}
