#pragma once

// Portable analytic 4-blade swept cooling-fan glyph rasterizer (BGRA premultiplied).
// Shared between QuickSettingsPanel.cpp and portable benchmarks/tests.
//
// Features:
// - macOS Control Centre / SF Symbols-inspired 4 swept aerodynamic blades around
//   a clean floating central hub, staying crisp at 1x (16-19px) and 2x HiDPI.
// - Optional rotation angle (`angleRad`) for live spinning fan animations.
// - 4-fold rotational symmetry avoids trig inside the pixel loop.
// - Quantized coverage-mask cache (0 heap allocs) + pure integer premultiplied
//   BGRA blit on warm repaints.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace fan_glyph {

namespace detail {

inline constexpr float kHalfPi = 1.57079633F;
inline constexpr float kBaseAngleRad = 0.25F;
inline constexpr int kAngleBuckets = 32;  // per quarter-turn (pi/2) -> 128 steps/rev
inline constexpr int kMaxCachedMaskSide = 56;  // Covers up to ~260% DPI (r <= 25.5 px)
inline constexpr size_t kCacheSlots = 8;

struct CachedFanMask {
    int radiusQ = 0;   // lround(radius * 8)
    int phaseX = 0;    // subpixel phase 0..3
    int phaseY = 0;    // subpixel phase 0..3
    int angleQ = -1;   // 0..kAngleBuckets-1 (-1 = empty)
    int halfSpan = 0;
    int side = 0;
    int minY = 0;
    int maxY = 0;
    uint32_t stamp = 0;
    std::array<uint8_t, static_cast<size_t>(kMaxCachedMaskSide)> rowStart{};
    std::array<uint8_t, static_cast<size_t>(kMaxCachedMaskSide)> rowEnd{};
    std::array<uint8_t, static_cast<size_t>(kMaxCachedMaskSide * kMaxCachedMaskSide)> mask{};
};

[[nodiscard]] inline float SmoothMin(float a, float b, float k) noexcept {
    const float h = std::max(k - std::abs(a - b), 0.0F) / k;
    return std::min(a, b) - h * h * k * 0.25F;
}

[[nodiscard]] inline float SmoothMax(float a, float b, float k) noexcept {
    return -SmoothMin(-a, -b, k);
}

[[nodiscard]] inline float EvalFanSdf(float px, float py, float cosA, float sinA,
    float radius, float hubR, float gapR, float addX, float addY, float addR,
    float cutX, float cutY, float cutR, float kBlade, float kOuter, float kGap) noexcept {
    const float r = std::sqrt(px * px + py * py);
    // Rotate into blade-0 frame; the other 3 blades follow via 90-degree swaps.
    float lx = px * cosA + py * sinA;
    float ly = -px * sinA + py * cosA;
    float bestBlade = 1.0e9F;
    for (int i = 0; i < 4; ++i) {
        const float dxA = lx - addX;
        const float dyA = ly - addY;
        const float dAdd = std::sqrt(dxA * dxA + dyA * dyA) - addR;
        const float dxC = lx - cutX;
        const float dyC = ly + cutY;
        const float dCut = cutR - std::sqrt(dxC * dxC + dyC * dyC);
        const float d = SmoothMax(dAdd, dCut, kBlade);
        if (d < bestBlade) {
            bestBlade = d;
        }
        // Rotate 90 degrees CCW for the next blade.
        const float nextX = -ly;
        ly = lx;
        lx = nextX;
    }
    float blades = SmoothMax(bestBlade, r - radius * 0.99F, kOuter);
    blades = SmoothMax(blades, gapR - r, kGap);
    return std::min(r - hubR, blades);
}

inline void RasterizeFanMask(float localCx, float localCy, float radius, float angleRad,
    CachedFanMask& slot) noexcept {
    const int side = slot.side;
    uint8_t* outMask = slot.mask.data();
    const float hubR = radius * 0.20F;
    const float gapR = radius * 0.29F;
    const float addX = radius * 0.56F;
    const float addY = radius * 0.13F;
    const float addR = radius * 0.42F;
    const float cutX = radius * 0.44F;
    const float cutY = radius * 0.46F;
    const float cutR = radius * 0.48F;
    const float kBlade = std::max(0.25F, radius * 0.07F);
    const float kOuter = std::max(0.20F, radius * 0.05F);
    const float kGap = std::max(0.18F, radius * 0.04F);
    const float maxR = radius + 1.5F;
    const float maxR2 = maxR * maxR;
    const float totalAngle = kBaseAngleRad + angleRad;
    const float cosA = std::cos(totalAngle);
    const float sinA = std::sin(totalAngle);

    int minY = side;
    int maxY = 0;
    for (int y = 0; y < side; ++y) {
        const float py = static_cast<float>(y) + 0.5F - localCy;
        const float py2 = py * py;
        uint8_t* row = outMask + static_cast<size_t>(y) * static_cast<size_t>(side);
        int rx0 = side;
        int rx1 = 0;
        for (int x = 0; x < side; ++x) {
            const float px = static_cast<float>(x) + 0.5F - localCx;
            if (px * px + py2 > maxR2) {
                row[x] = 0U;
                continue;
            }
            const float sd = EvalFanSdf(px, py, cosA, sinA, radius, hubR, gapR,
                addX, addY, addR, cutX, cutY, cutR, kBlade, kOuter, kGap);
            const float cov = std::clamp(0.5F - sd, 0.0F, 1.0F);
            const uint8_t alphaByte = cov <= 0.002F ? 0U : static_cast<uint8_t>(cov * 255.0F + 0.5F);
            row[x] = alphaByte;
            if (alphaByte != 0U) {
                if (rx0 == side) {
                    rx0 = x;
                }
                rx1 = x + 1;
            }
        }
        slot.rowStart[static_cast<size_t>(y)] = static_cast<uint8_t>(rx0);
        slot.rowEnd[static_cast<size_t>(y)] = static_cast<uint8_t>(rx1);
        if (rx1 > rx0) {
            if (minY == side) {
                minY = y;
            }
            maxY = y + 1;
        }
    }
    slot.minY = minY;
    slot.maxY = maxY;
}

// Exact integer division by 255 with round-to-nearest for all v in [0, 65025].
[[nodiscard]] inline uint8_t Div255Round(uint32_t v) noexcept {
    const uint32_t t = v + 128U;
    return static_cast<uint8_t>((t + (t >> 8U)) >> 8U);
}

inline void BlitFanMaskPremul(uint8_t* dest, int destWidth, int destHeight, int originX, int originY,
    const CachedFanMask& slot, uint8_t red, uint8_t green, uint8_t blue, uint32_t alphaScale) noexcept {
    const int side = slot.side;
    const int yStart = std::max(slot.minY, -originY);
    const int yEnd = std::min(slot.maxY, destHeight - originY);
    if (yStart >= yEnd) {
        return;
    }
    const int clipX0 = std::max(0, -originX);
    const int clipX1 = std::min(side, destWidth - originX);
    if (clipX0 >= clipX1) {
        return;
    }
    const uint8_t* mask = slot.mask.data();
    const bool fullAlpha = (alphaScale >= 255U);
    const uint32_t b32 = blue;
    const uint32_t g32 = green;
    const uint32_t r32 = red;
    for (int y = yStart; y < yEnd; ++y) {
        const int xStart = std::max(clipX0, static_cast<int>(slot.rowStart[static_cast<size_t>(y)]));
        const int xEnd = std::min(clipX1, static_cast<int>(slot.rowEnd[static_cast<size_t>(y)]));
        if (xStart >= xEnd) {
            continue;
        }
        const uint8_t* mrow = mask + static_cast<size_t>(y) * static_cast<size_t>(side);
        uint8_t* drow = dest + (static_cast<size_t>(originY + y) * static_cast<size_t>(destWidth) +
            static_cast<size_t>(originX)) * 4U;
        for (int x = xStart; x < xEnd; ++x) {
            uint32_t cov = mrow[x];
            if (!fullAlpha) {
                cov = Div255Round(cov * alphaScale);
            }
            const uint32_t inv = 255U - cov;
            uint8_t* dst = drow + static_cast<size_t>(x) * 4U;
            dst[0] = Div255Round(b32 * cov + static_cast<uint32_t>(dst[0]) * inv);
            dst[1] = Div255Round(g32 * cov + static_cast<uint32_t>(dst[1]) * inv);
            dst[2] = Div255Round(r32 * cov + static_cast<uint32_t>(dst[2]) * inv);
            dst[3] = Div255Round(255U * cov + static_cast<uint32_t>(dst[3]) * inv);
        }
    }
}

[[nodiscard]] inline int QuantizeQuarterAngle(float angleRad) noexcept {
    if (angleRad == 0.0F) {
        return 0;
    }
    float wrapped = std::fmod(angleRad, kHalfPi);
    if (wrapped < 0.0F) {
        wrapped += kHalfPi;
    }
    const int bucket = static_cast<int>(std::lround(
        wrapped * (static_cast<float>(kAngleBuckets) / kHalfPi)));
    return bucket % kAngleBuckets;
}

}  // namespace detail

// Crisp anti-aliased 4-blade swept cooling-fan icon drawn analytically (Segoe
// Fluent/MDL2 has no native cooling-fan glyph). Uses an 8-slot coverage-mask
// cache on steady-state radii and optional `angleRad` for live spinning fans.
inline void PaintFanGlyph(uint8_t* dest, int destWidth, int destHeight, float cx, float cy,
    float radius, uint8_t red, uint8_t green, uint8_t blue, float alpha = 1.0F,
    float angleRad = 0.0F) {
    if (dest == nullptr || destWidth <= 0 || destHeight <= 0 || radius < 2.0F || alpha <= 0.0F) {
        return;
    }
    const uint32_t alphaScale = static_cast<uint32_t>(std::clamp(alpha, 0.0F, 1.0F) * 255.0F + 0.5F);
    if (alphaScale == 0U) {
        return;
    }
    const int halfSpan = static_cast<int>(std::ceil(radius + 2.0F));
    const int side = halfSpan * 2 + 1;
    const int baseX = static_cast<int>(std::floor(cx));
    const int baseY = static_cast<int>(std::floor(cy));
    const float fracX = cx - static_cast<float>(baseX);
    const float fracY = cy - static_cast<float>(baseY);

    if (side <= detail::kMaxCachedMaskSide) {
        thread_local std::array<detail::CachedFanMask, detail::kCacheSlots> cache{};
        thread_local uint32_t clock = 0;
        const int radiusQ = static_cast<int>(std::lround(radius * 8.0F));
        const int phaseX = static_cast<int>(std::lround(fracX * 4.0F)) & 3;
        const int phaseY = static_cast<int>(std::lround(fracY * 4.0F)) & 3;
        const int angleQ = detail::QuantizeQuarterAngle(angleRad);
        detail::CachedFanMask* hit = nullptr;
        detail::CachedFanMask* lru = &cache[0];
        for (detail::CachedFanMask& slot : cache) {
            if (slot.angleQ == angleQ && slot.radiusQ == radiusQ && slot.phaseX == phaseX &&
                slot.phaseY == phaseY && slot.side == side) {
                hit = &slot;
                break;
            }
            if (slot.stamp < lru->stamp) {
                lru = &slot;
            }
        }
        if (hit == nullptr) {
            hit = lru;
            hit->radiusQ = radiusQ;
            hit->phaseX = phaseX;
            hit->phaseY = phaseY;
            hit->angleQ = angleQ;
            hit->halfSpan = halfSpan;
            hit->side = side;
            const float localCx = static_cast<float>(halfSpan) + static_cast<float>(phaseX) * 0.25F;
            const float localCy = static_cast<float>(halfSpan) + static_cast<float>(phaseY) * 0.25F;
            const float snappedAngle = static_cast<float>(angleQ) *
                (detail::kHalfPi / static_cast<float>(detail::kAngleBuckets));
            detail::RasterizeFanMask(localCx, localCy, static_cast<float>(radiusQ) * 0.125F,
                snappedAngle, *hit);
        }
        hit->stamp = ++clock;
        detail::BlitFanMaskPremul(dest, destWidth, destHeight, baseX - halfSpan, baseY - halfSpan,
            *hit, red, green, blue, alphaScale);
        return;
    }

    // Fallback for unusually large radii (> 25.5 px): direct 4-blade SDF.
    const int x0 = std::max(0, baseX - halfSpan);
    const int x1 = std::min(destWidth - 1, baseX + halfSpan);
    const int y0 = std::max(0, baseY - halfSpan);
    const int y1 = std::min(destHeight - 1, baseY + halfSpan);
    const float hubR = radius * 0.20F;
    const float gapR = radius * 0.29F;
    const float addX = radius * 0.56F;
    const float addY = radius * 0.13F;
    const float addR = radius * 0.42F;
    const float cutX = radius * 0.44F;
    const float cutY = radius * 0.46F;
    const float cutR = radius * 0.48F;
    const float kBlade = std::max(0.25F, radius * 0.07F);
    const float kOuter = std::max(0.20F, radius * 0.05F);
    const float kGap = std::max(0.18F, radius * 0.04F);
    const float maxR2 = (radius + 1.5F) * (radius + 1.5F);
    const float totalAngle = detail::kBaseAngleRad + angleRad;
    const float cosA = std::cos(totalAngle);
    const float sinA = std::sin(totalAngle);
    for (int y = y0; y <= y1; ++y) {
        const float py = static_cast<float>(y) + 0.5F - cy;
        const float py2 = py * py;
        for (int x = x0; x <= x1; ++x) {
            const float px = static_cast<float>(x) + 0.5F - cx;
            if (px * px + py2 > maxR2) {
                continue;
            }
            const float sd = detail::EvalFanSdf(px, py, cosA, sinA, radius, hubR, gapR,
                addX, addY, addR, cutX, cutY, cutR, kBlade, kOuter, kGap);
            const uint32_t cov = static_cast<uint32_t>(std::clamp(0.5F - sd, 0.0F, 1.0F) *
                static_cast<float>(alphaScale) + 0.5F);
            if (cov == 0U) {
                continue;
            }
            uint8_t* dst = dest + (static_cast<size_t>(y) * static_cast<size_t>(destWidth) +
                static_cast<size_t>(x)) * 4U;
            const uint32_t inv = 255U - cov;
            dst[0] = detail::Div255Round(static_cast<uint32_t>(blue) * cov + static_cast<uint32_t>(dst[0]) * inv);
            dst[1] = detail::Div255Round(static_cast<uint32_t>(green) * cov + static_cast<uint32_t>(dst[1]) * inv);
            dst[2] = detail::Div255Round(static_cast<uint32_t>(red) * cov + static_cast<uint32_t>(dst[2]) * inv);
            dst[3] = detail::Div255Round(255U * cov + static_cast<uint32_t>(dst[3]) * inv);
        }
    }
}

}  // namespace fan_glyph

