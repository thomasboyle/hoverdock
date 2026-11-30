#pragma once

// Portable analytic 3-blade cooling-fan glyph rasterizer (BGRA premultiplied).
// Shared between QuickSettingsPanel.cpp and portable benchmarks/tests.
//
// Pass 2 optimizations:
// - Precomputed compile-time trig constants for the 3 fixed blade angles (0 cos/sin).
// - Squared-radius early reject + single sqrt across all 3 blades (min_i sqrt(d2_i) == sqrt(min_i d2_i)).
// - 4-slot quantized coverage-mask cache (<= 8 KB total, 0 heap allocs) + pure
//   integer premultiplied BGRA blit on warm repaints.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace fan_glyph {

namespace detail {

// Precomputed for angles = -0.52 + i * (2*pi/3), sweep = angle + 0.55 (i = 0, 1, 2).
inline constexpr float kAngleCos[3] = {0.86781918F, -0.86480964F, -0.00300954F};
inline constexpr float kAngleSin[3] = {-0.49688014F, -0.50209988F, 0.99999547F};
inline constexpr float kSweepCos[3] = {0.99955003F, -0.52572924F, -0.47382079F};
inline constexpr float kSweepSin[3] = {0.02999550F, 0.85065196F, -0.88062146F};

inline constexpr int kMaxCachedMaskSide = 56;  // Covers up to ~260% DPI (r <= 25.5 px)
inline constexpr size_t kCacheSlots = 4;

struct CachedFanMask {
    int radiusQ = 0;   // lround(radius * 8)
    int phaseX = 0;    // subpixel phase 0..3
    int phaseY = 0;    // subpixel phase 0..3
    int halfSpan = 0;
    int side = 0;
    int minY = 0;
    int maxY = 0;
    uint32_t stamp = 0;
    std::array<uint8_t, static_cast<size_t>(kMaxCachedMaskSide)> rowStart{};
    std::array<uint8_t, static_cast<size_t>(kMaxCachedMaskSide)> rowEnd{};
    std::array<uint8_t, static_cast<size_t>(kMaxCachedMaskSide * kMaxCachedMaskSide)> mask{};
};

inline void RasterizeFanMask(float localCx, float localCy, float radius, CachedFanMask& slot) noexcept {
    const int side = slot.side;
    uint8_t* outMask = slot.mask.data();
    const float hubR = radius * 0.25F;
    const float holeR = hubR * 0.36F;
    const float bladeCenterR = radius * 0.56F;
    const float invRx = 1.0F / (radius * 0.43F);
    const float invRy = 1.0F / (radius * 0.27F);
    const float minR = radius * 0.27F;
    const float maxR = radius + 1.5F;
    const float maxR2 = maxR * maxR;

    float bx[3]{};
    float by[3]{};
    float ax[3]{};
    float ay[3]{};
    float cxm[3]{};
    float cym[3]{};
    for (int i = 0; i < 3; ++i) {
        bx[i] = kAngleCos[i] * bladeCenterR;
        by[i] = kAngleSin[i] * bladeCenterR;
        ax[i] = kSweepCos[i] * invRx;
        ay[i] = kSweepSin[i] * invRx;
        cxm[i] = -kSweepSin[i] * invRy;
        cym[i] = kSweepCos[i] * invRy;
    }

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
            const float dist2 = px * px + py2;
            if (dist2 > maxR2) {
                row[x] = 0U;
                continue;
            }
            const float dist = std::sqrt(dist2);
            float bestELen2 = 1.0e9F;
            for (int i = 0; i < 3; ++i) {
                const float dx = px - bx[i];
                const float dy = py - by[i];
                const float ex = dx * ax[i] + dy * ay[i];
                const float ey = dx * cxm[i] + dy * cym[i];
                const float eLen2 = ex * ex + ey * ey;
                if (eLen2 < bestELen2) {
                    bestELen2 = eLen2;
                }
            }
            const float bladeSd = (std::sqrt(bestELen2) - 1.0F) * minR;
            float sd = std::min(dist - hubR, bladeSd);
            sd = std::max(sd, dist - radius);
            sd = std::max(sd, holeR - dist);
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
        // Branchless premul blend over tight non-zero row span (eliminates per-pixel mispredicts).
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

}  // namespace detail

// Crisp anti-aliased 3-blade fan icon drawn analytically (Segoe Fluent/MDL2
// has no native cooling-fan glyph). Uses a 4-slot coverage-mask cache on
// steady-state radii and a single-sqrt optimized SDF on cold rasterization.
inline void PaintFanGlyph(uint8_t* dest, int destWidth, int destHeight, float cx, float cy,
    float radius, uint8_t red, uint8_t green, uint8_t blue, float alpha = 1.0F) {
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
        detail::CachedFanMask* hit = nullptr;
        detail::CachedFanMask* lru = &cache[0];
        for (detail::CachedFanMask& slot : cache) {
            if (slot.radiusQ == radiusQ && slot.phaseX == phaseX && slot.phaseY == phaseY &&
                slot.side == side) {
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
            hit->halfSpan = halfSpan;
            hit->side = side;
            const float localCx = static_cast<float>(halfSpan) + static_cast<float>(phaseX) * 0.25F;
            const float localCy = static_cast<float>(halfSpan) + static_cast<float>(phaseY) * 0.25F;
            detail::RasterizeFanMask(localCx, localCy, static_cast<float>(radiusQ) * 0.125F, *hit);
        }
        hit->stamp = ++clock;
        detail::BlitFanMaskPremul(dest, destWidth, destHeight, baseX - halfSpan, baseY - halfSpan,
            *hit, red, green, blue, alphaScale);
        return;
    }

    // Fallback for unusually large radii (> 25.5 px): direct single-sqrt SDF.
    const int x0 = std::max(0, baseX - halfSpan);
    const int x1 = std::min(destWidth - 1, baseX + halfSpan);
    const int y0 = std::max(0, baseY - halfSpan);
    const int y1 = std::min(destHeight - 1, baseY + halfSpan);
    const float hubR = radius * 0.25F;
    const float holeR = hubR * 0.36F;
    const float bladeCenterR = radius * 0.56F;
    const float invRx = 1.0F / (radius * 0.43F);
    const float invRy = 1.0F / (radius * 0.27F);
    const float minR = radius * 0.27F;
    const float maxR2 = (radius + 1.5F) * (radius + 1.5F);
    float bx[3]{}, by[3]{}, ax[3]{}, ay[3]{}, cxm[3]{}, cym[3]{};
    for (int i = 0; i < 3; ++i) {
        bx[i] = detail::kAngleCos[i] * bladeCenterR;
        by[i] = detail::kAngleSin[i] * bladeCenterR;
        ax[i] = detail::kSweepCos[i] * invRx;
        ay[i] = detail::kSweepSin[i] * invRx;
        cxm[i] = -detail::kSweepSin[i] * invRy;
        cym[i] = detail::kSweepCos[i] * invRy;
    }
    for (int y = y0; y <= y1; ++y) {
        const float py = static_cast<float>(y) + 0.5F - cy;
        const float py2 = py * py;
        for (int x = x0; x <= x1; ++x) {
            const float px = static_cast<float>(x) + 0.5F - cx;
            const float dist2 = px * px + py2;
            if (dist2 > maxR2) {
                continue;
            }
            const float dist = std::sqrt(dist2);
            float bestELen2 = 1.0e9F;
            for (int i = 0; i < 3; ++i) {
                const float dx = px - bx[i];
                const float dy = py - by[i];
                const float ex = dx * ax[i] + dy * ay[i];
                const float ey = dx * cxm[i] + dy * cym[i];
                const float eLen2 = ex * ex + ey * ey;
                if (eLen2 < bestELen2) {
                    bestELen2 = eLen2;
                }
            }
            float sd = std::min(dist - hubR, (std::sqrt(bestELen2) - 1.0F) * minR);
            sd = std::max(sd, dist - radius);
            sd = std::max(sd, holeR - dist);
            const uint32_t cov = static_cast<uint32_t>(std::clamp(0.5F - sd, 0.0F, 1.0F) *
                static_cast<float>(alphaScale) + 0.5F);
            if (cov == 0U) {
                continue;
            }
            uint8_t* dst = dest + (static_cast<size_t>(y) * static_cast<size_t>(destWidth) +
                static_cast<size_t>(x)) * 4U;
            const uint32_t inv = 255U - cov;
            dst[0] = static_cast<uint8_t>((static_cast<uint32_t>(blue) * cov + static_cast<uint32_t>(dst[0]) * inv + 127U) / 255U);
            dst[1] = static_cast<uint8_t>((static_cast<uint32_t>(green) * cov + static_cast<uint32_t>(dst[1]) * inv + 127U) / 255U);
            dst[2] = static_cast<uint8_t>((static_cast<uint32_t>(red) * cov + static_cast<uint32_t>(dst[2]) * inv + 127U) / 255U);
            dst[3] = static_cast<uint8_t>((255U * cov + static_cast<uint32_t>(dst[3]) * inv + 127U) / 255U);
        }
    }
}

}  // namespace fan_glyph

