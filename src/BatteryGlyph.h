#pragma once

// Portable analytic BGRA premultiplied vector glyphs for the Battery tile & page:
// circular progress ring (scanline annulus chords + zero-atan2 arc test),
// horizontal battery icon with charging bolt, and AirPods pair/bud/case/Max.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace battery_glyph {

enum class AirPodsGlyphStyle : uint8_t {
    Normal = 0, // AirPods 1 / 2 (slender long stem)
    Gen3,       // AirPods 3 / 4 (short stem, contoured head, no silicone tip)
    Pro,        // AirPods Pro 1 / 2 / 3 (two-tone tilted housing + silicone ear tip + short stem)
    Max,        // AirPods Max (over-ear arch + tall rounded earcups)
};

namespace detail {

inline constexpr float kPi = 3.14159265F;
inline constexpr float kTwoPi = 6.28318531F;
inline constexpr float kInvAa = 1.0F / 0.65F;

[[nodiscard]] inline uint8_t Div255Round(uint32_t v) noexcept {
    const uint32_t t = v + 128U;
    return static_cast<uint8_t>((t + (t >> 8U)) >> 8U);
}

struct PremulColor {
    uint32_t brAdd = 0;
    uint32_t gAdd = 0;
    uint32_t inv = 255U;
    uint32_t aShift = 0;
    uint32_t opaque = 0;
    uint32_t a = 0;

    [[nodiscard]] static PremulColor Make(uint32_t r, uint32_t g, uint32_t b, uint32_t a) noexcept {
        return {
            ((r * a) << 16U) + (b * a) + 0x00800080U,
            (g * a) + 0x00800080U,
            255U - a,
            a << 24U,
            b | (g << 8U) | (r << 16U) | 0xFF000000U,
            a,
        };
    }

    inline void BlendOver(uint8_t* px) const noexcept {
        if (a == 255U) {
            std::memcpy(px, &opaque, 4U);
            return;
        }
        uint32_t dst32 = 0;
        std::memcpy(&dst32, px, 4U);
        uint32_t br = (dst32 & 0x00FF00FFU) * inv + brAdd;
        br = ((br + ((br >> 8U) & 0x00FF00FFU)) >> 8U) & 0x00FF00FFU;
        uint32_t ga = ((dst32 >> 8U) & 0x00FF00FFU) * inv + gAdd;
        ga = ((ga + ((ga >> 8U) & 0x00FF00FFU)) & 0xFF00FF00U) + aShift;
        const uint32_t out = br | ga;
        std::memcpy(px, &out, 4U);
    }
};

inline void BlendPremulByte(uint8_t* px, uint32_t r, uint32_t g, uint32_t b, uint32_t a) noexcept {
    if (a == 0U) return;
    if (a == 255U) {
        const uint32_t out = b | (g << 8U) | (r << 16U) | 0xFF000000U;
        std::memcpy(px, &out, 4U);
        return;
    }
    uint32_t dst32 = 0;
    std::memcpy(&dst32, px, 4U);
    const uint32_t inv = 255U - a;
    uint32_t br = (dst32 & 0x00FF00FFU) * inv + ((r * a) << 16U) + (b * a) + 0x00800080U;
    br = ((br + ((br >> 8U) & 0x00FF00FFU)) >> 8U) & 0x00FF00FFU;
    uint32_t ga = ((dst32 >> 8U) & 0x00FF00FFU) * inv + (g * a) + 0x00800080U;
    ga = ((ga + ((ga >> 8U) & 0x00FF00FFU)) & 0xFF00FF00U) + (a << 24U);
    const uint32_t out = br | ga;
    std::memcpy(px, &out, 4U);
}

[[nodiscard]] inline uint32_t AlphaToByte(float a) noexcept {
    return static_cast<uint32_t>(std::clamp(std::lround(a * 255.0F), 0L, 255L));
}

[[nodiscard]] inline uint8_t CovToByte(float cov) noexcept {
    return cov <= 0.002F ? 0U : (cov >= 0.998F ? 255U : static_cast<uint8_t>(cov * 255.0F + 0.5F));
}

[[nodiscard]] inline float SdfCoverage(float sd) noexcept {
    return std::clamp(0.5F - sd * kInvAa, 0.0F, 1.0F);
}

[[nodiscard]] inline float SdRoundedBox(float px, float py, float bx, float by, float r) noexcept {
    const float qx = std::abs(px) - bx + r;
    const float qy = std::abs(py) - by + r;
    const float ox = std::max(qx, 0.0F);
    const float oy = std::max(qy, 0.0F);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0F) - r;
}

[[nodiscard]] inline float SdSegment(float px, float py, float ax, float ay, float bx, float by) noexcept {
    const float pax = px - ax, pay = py - ay;
    const float bax = bx - ax, bay = by - ay;
    const float denom = bax * bax + bay * bay;
    const float h = denom > 1e-6F ? std::clamp((pax * bax + pay * bay) / denom, 0.0F, 1.0F) : 0.0F;
    const float dx = pax - bax * h, dy = pay - bay * h;
    return std::sqrt(dx * dx + dy * dy);
}

[[nodiscard]] inline float SdSegmentInv(float px, float py, float ax, float ay,
    float bax, float bay, float invDenom) noexcept {
    const float pax = px - ax, pay = py - ay;
    const float h = std::clamp((pax * bax + pay * bay) * invDenom, 0.0F, 1.0F);
    const float dx = pax - bax * h, dy = pay - bay * h;
    return std::sqrt(dx * dx + dy * dy);
}

[[nodiscard]] inline float SdVerticalSegment(float px, float py, float x, float y0, float y1) noexcept {
    const float dx = px - x;
    const float dy = py - std::clamp(py, y0, y1);
    return std::sqrt(dx * dx + dy * dy);
}

[[nodiscard]] inline float SdHorizontalSegment(float px, float py, float x0, float x1, float y) noexcept {
    const float dx = px - std::clamp(px, x0, x1);
    const float dy = py - y;
    return std::sqrt(dx * dx + dy * dy);
}

[[nodiscard]] inline float SdCircle(float px, float py, float cx, float cy, float r) noexcept {
    const float dx = px - cx, dy = py - cy;
    return std::sqrt(dx * dx + dy * dy) - r;
}

[[nodiscard]] inline float SdEllipse(float px, float py, float cx, float cy, float rx, float ry) noexcept {
    const float nx = (px - cx) / std::max(0.001F, rx);
    const float ny = (py - cy) / std::max(0.001F, ry);
    return (std::sqrt(nx * nx + ny * ny) - 1.0F) * std::min(rx, ry);
}

[[nodiscard]] inline float SdBolt(float px, float py, float h) noexcept {
    const float s = std::max(1.0F, h);
    const float invS = 1.0F / s;
    const float x = px * invS, y = py * invS;
    if (std::abs(x) > 0.60F || std::abs(y) > 1.15F) return 1e6F;
    constexpr float kInv1 = 1.0F / ((-0.42F) * (-0.42F) + 0.86F * 0.86F);
    constexpr float kInv2 = 1.0F / (0.56F * 0.56F + (-0.08F) * (-0.08F));
    constexpr float kInv3 = 1.0F / ((-0.42F) * (-0.42F) + 0.86F * 0.86F);
    const float d1 = SdSegmentInv(x, y, 0.14F, -0.82F, -0.42F, 0.86F, kInv1) - 0.15F;
    const float d2 = SdSegmentInv(x, y, -0.28F, 0.04F, 0.56F, -0.08F, kInv2) - 0.13F;
    const float d3 = SdSegmentInv(x, y, 0.28F, -0.04F, -0.42F, 0.86F, kInv3) - 0.15F;
    return std::min(d1, std::min(d2, d3)) * s;
}

// Canonical LEFT-bud SDFs (sign = +1 -> ear tip points LEFT (-X), stem on RIGHT (+X);
// sign = -1 mirrors for RIGHT bud -> ear tip points RIGHT (+X), stem on LEFT (-X)).
struct TwoToneSdf {
    float primary = 1e6F;    // Full-ink body + stem
    float secondary = 1e6F;  // Mid-tone accent (silicone ear tip on Pro / cushion on Max)
};

[[nodiscard]] inline TwoToneSdf EvalAirPodBud(float px, float py, float r, float invR,
    float sign, AirPodsGlyphStyle style) noexcept {
    const float nx = (px * invR) * sign;
    const float ny = py * invR;
    const float pad = 1.5F * invR;
    if (nx < -0.75F - pad || nx > 0.55F + pad || ny < -0.75F - pad || ny > 0.92F + pad) {
        return {1e6F, 1e6F};
    }
    if (style == AirPodsGlyphStyle::Pro) {
        // Matches macOS SF Symbols `airpodspro`: tilted oval housing + vent cutout +
        // short vertical inner stem + separated two-tone silicone ear tip pointing down-outward.
        constexpr float kInvH = 1.0F / (0.32F * 0.32F + (-0.28F) * (-0.28F));
        constexpr float kInvV = 1.0F / (0.16F * 0.16F + (-0.12F) * (-0.12F));
        constexpr float kInvT = 1.0F / ((-0.10F) * (-0.10F) + 0.06F * 0.06F);
        const float housing = SdSegmentInv(nx, ny, -0.10F, -0.06F, 0.32F, -0.28F, kInvH) - 0.30F;
        const float vent = SdSegmentInv(nx, ny, 0.08F, -0.26F, 0.16F, -0.12F, kInvV) - 0.048F;
        const float stem = SdVerticalSegment(nx, ny, 0.20F, 0.06F, 0.64F) - 0.135F;
        const float body = std::min(std::max(housing, -vent), stem);
        // Silicone ear tip protruding down-left with a clean separation gap from housing.
        const float tipRaw = SdSegmentInv(nx, ny, -0.34F, 0.04F, -0.10F, 0.06F, kInvT) - 0.235F;
        const float tip = std::max(tipRaw, -(housing - 0.075F));
        return {body * r, tip * r};
    }
    if (style == AirPodsGlyphStyle::Gen3) {
        // AirPods 3 / 4: shorter contoured housing facing outward + short stem (no silicone tip).
        constexpr float kInvH = 1.0F / (0.38F * 0.38F + (-0.18F) * (-0.18F));
        constexpr float kInvV = 1.0F / (0.14F * 0.14F + (-0.08F) * (-0.08F));
        const float head = SdSegmentInv(nx, ny, -0.24F, -0.16F, 0.38F, -0.18F, kInvH) - 0.27F;
        const float vent = SdSegmentInv(nx, ny, 0.02F, -0.28F, 0.14F, -0.08F, kInvV) - 0.042F;
        const float stem = SdVerticalSegment(nx, ny, 0.18F, -0.04F, 0.62F) - 0.12F;
        return {std::min(std::max(head, -vent), stem) * r, 1e6F};
    }
    // AirPods 1 / 2 (Normal): upright rounded head facing outward + long slender stem.
    constexpr float kInvRx = 1.0F / 0.36F;
    constexpr float kInvRy = 1.0F / 0.32F;
    const float ex = (nx + 0.08F) * kInvRx;
    const float ey = (ny + 0.34F) * kInvRy;
    const float head = (std::sqrt(ex * ex + ey * ey) - 1.0F) * 0.32F;
    const float nozzle = SdCircle(nx, ny, -0.34F, -0.32F, 0.19F);
    const float vent = SdHorizontalSegment(nx, ny, -0.04F, 0.08F, -0.34F) - 0.038F;
    const float stem = SdVerticalSegment(nx, ny, 0.16F, -0.18F, 0.76F) - 0.105F;
    return {std::min(std::max(std::min(head, nozzle), -vent), stem) * r, 1e6F};
}

template <typename EvalFn>
inline void RasterizeTwoToneSdf(uint8_t* dest, int width, int height,
    float cx, float cy, float span, uint8_t r, uint8_t g, uint8_t b, float alpha,
    EvalFn&& eval) noexcept {
    if (dest == nullptr || width <= 0 || height <= 0 || span <= 1.0F) return;
    const uint32_t alphaPrimary = AlphaToByte(alpha);
    const uint32_t alphaSecondary = AlphaToByte(alpha * 0.56F);
    if (alphaPrimary == 0U) return;
    const int minX = std::max(0, static_cast<int>(std::floor(cx - span)));
    const int maxX = std::min(width - 1, static_cast<int>(std::ceil(cx + span)));
    const int minY = std::max(0, static_cast<int>(std::floor(cy - span)));
    const int maxY = std::min(height - 1, static_cast<int>(std::ceil(cy + span)));
    for (int y = minY; y <= maxY; ++y) {
        const float py = static_cast<float>(y) + 0.5F - cy;
        uint8_t* row = dest + static_cast<size_t>(y) * static_cast<size_t>(width) * 4U;
        for (int x = minX; x <= maxX; ++x) {
            const TwoToneSdf sd = eval(static_cast<float>(x) + 0.5F - cx, py);
            const uint32_t c1 = CovToByte(SdfCoverage(sd.primary));
            const uint32_t c2 = sd.secondary < 1e4F ? CovToByte(SdfCoverage(sd.secondary)) : 0U;
            uint8_t* dst = row + static_cast<size_t>(x) * 4U;
            if (c2 != 0U && alphaSecondary != 0U) {
                BlendPremulByte(dst, r, g, b, Div255Round(c2 * alphaSecondary));
            }
            if (c1 != 0U) {
                BlendPremulByte(dst, r, g, b, alphaPrimary == 255U ? c1 : Div255Round(c1 * alphaPrimary));
            }
        }
    }
}

struct CachedGlyphPixel {
    int8_t dx = 0;
    int8_t dy = 0;
    uint8_t c1 = 0;
    uint8_t c2 = 0;
};

struct TwoToneGlyphCacheSlot {
    static constexpr size_t kMaxPixels = 2048U;
    uint8_t kind = 0;
    uint8_t variant = 0;
    float radius = 0.0F;
    float fracX = 0.0F;
    float fracY = 0.0F;
    uint32_t stamp = 0;
    uint16_t count = 0;
    int8_t minDx = 0;
    int8_t maxDx = 0;
    int8_t minDy = 0;
    int8_t maxDy = 0;
    bool valid = false;
    CachedGlyphPixel pixels[kMaxPixels]{};
};

struct TwoToneGlyphCache {
    static constexpr size_t kSlots = 16U;
    uint32_t clock = 0;
    TwoToneGlyphCacheSlot slots[kSlots]{};
};

inline TwoToneGlyphCache& GlyphCache() noexcept {
    static thread_local TwoToneGlyphCache cache{};
    return cache;
}

template <typename EvalFn>
inline void RasterizeCachedTwoToneSdf(uint8_t kind, uint8_t variant,
    uint8_t* dest, int width, int height,
    float cx, float cy, float radius, float span,
    uint8_t r, uint8_t g, uint8_t b, float alpha, EvalFn&& eval) noexcept {
    if (dest == nullptr || width <= 0 || height <= 0 || span <= 1.0F) return;
    const uint32_t alphaPrimary = AlphaToByte(alpha);
    const uint32_t alphaSecondary = AlphaToByte(alpha * 0.56F);
    if (alphaPrimary == 0U) return;

    const int ox = static_cast<int>(std::floor(cx));
    const int oy = static_cast<int>(std::floor(cy));
    const float fracX = cx - static_cast<float>(ox);
    const float fracY = cy - static_cast<float>(oy);
    const int spanI = static_cast<int>(std::ceil(span)) + 1;
    if (spanI > 120) {
        RasterizeTwoToneSdf(dest, width, height, cx, cy, span, r, g, b, alpha,
            static_cast<EvalFn&&>(eval));
        return;
    }

    TwoToneGlyphCache& cache = GlyphCache();
    TwoToneGlyphCacheSlot* hit = nullptr;
    TwoToneGlyphCacheSlot* victim = &cache.slots[0];
    for (size_t i = 0; i < TwoToneGlyphCache::kSlots; ++i) {
        TwoToneGlyphCacheSlot& s = cache.slots[i];
        if (s.valid && s.kind == kind && s.variant == variant &&
            s.radius == radius && s.fracX == fracX && s.fracY == fracY) {
            hit = &s;
            break;
        }
        if (!s.valid) {
            victim = &s;
        } else if (victim->valid && s.stamp < victim->stamp) {
            victim = &s;
        }
    }

    if (hit == nullptr) {
        const int minDx = static_cast<int>(std::floor(fracX - span));
        const int maxDx = static_cast<int>(std::ceil(fracX + span));
        const int minDy = static_cast<int>(std::floor(fracY - span));
        const int maxDy = static_cast<int>(std::ceil(fracY + span));
        uint16_t count = 0;
        bool overflow = false;
        int8_t loX = 127, hiX = -128, loY = 127, hiY = -128;
        for (int dy = minDy; dy <= maxDy && !overflow; ++dy) {
            const float py = static_cast<float>(dy) + 0.5F - fracY;
            for (int dx = minDx; dx <= maxDx; ++dx) {
                const TwoToneSdf sd = eval(static_cast<float>(dx) + 0.5F - fracX, py);
                const uint8_t c1 = CovToByte(SdfCoverage(sd.primary));
                const uint8_t c2 = sd.secondary < 1e4F ? CovToByte(SdfCoverage(sd.secondary)) : 0U;
                if (c1 == 0U && c2 == 0U) continue;
                if (count >= TwoToneGlyphCacheSlot::kMaxPixels) {
                    overflow = true;
                    break;
                }
                const int8_t dx8 = static_cast<int8_t>(dx);
                const int8_t dy8 = static_cast<int8_t>(dy);
                if (dx8 < loX) loX = dx8;
                if (dx8 > hiX) hiX = dx8;
                if (dy8 < loY) loY = dy8;
                if (dy8 > hiY) hiY = dy8;
                victim->pixels[count++] = {dx8, dy8, c1, c2};
            }
        }
        if (overflow) {
            victim->valid = false;
            RasterizeTwoToneSdf(dest, width, height, cx, cy, span, r, g, b, alpha,
                static_cast<EvalFn&&>(eval));
            return;
        }
        victim->kind = kind;
        victim->variant = variant;
        victim->radius = radius;
        victim->fracX = fracX;
        victim->fracY = fracY;
        victim->count = count;
        victim->minDx = count > 0 ? loX : 0;
        victim->maxDx = count > 0 ? hiX : 0;
        victim->minDy = count > 0 ? loY : 0;
        victim->maxDy = count > 0 ? hiY : 0;
        victim->valid = true;
        hit = victim;
    }
    hit->stamp = ++cache.clock;

    const std::ptrdiff_t rowStride = static_cast<std::ptrdiff_t>(width) * 4;
    const CachedGlyphPixel* px = hit->pixels;
    const uint16_t n = hit->count;
    const bool opaquePrimary = (alphaPrimary == 255U);
    const bool insideBounds = ox + hit->minDx >= 0 && ox + hit->maxDx < width &&
        oy + hit->minDy >= 0 && oy + hit->maxDy < height;
    const PremulColor primaryFull = PremulColor::Make(r, g, b, alphaPrimary);
    if (insideBounds) {
        uint8_t* const origin = dest + static_cast<std::ptrdiff_t>(oy) * rowStride +
            static_cast<std::ptrdiff_t>(ox) * 4;
        for (uint16_t i = 0; i < n; ++i) {
            uint8_t* dst = origin + static_cast<std::ptrdiff_t>(px[i].dy) * rowStride +
                static_cast<std::ptrdiff_t>(px[i].dx) * 4;
            if (px[i].c2 != 0U && alphaSecondary != 0U) {
                BlendPremulByte(dst, r, g, b, Div255Round(static_cast<uint32_t>(px[i].c2) * alphaSecondary));
            }
            if (px[i].c1 == 255U) {
                primaryFull.BlendOver(dst);
            } else if (px[i].c1 != 0U) {
                const uint32_t a1 = opaquePrimary
                    ? static_cast<uint32_t>(px[i].c1)
                    : Div255Round(static_cast<uint32_t>(px[i].c1) * alphaPrimary);
                BlendPremulByte(dst, r, g, b, a1);
            }
        }
        return;
    }
    for (uint16_t i = 0; i < n; ++i) {
        const int x = ox + static_cast<int>(px[i].dx);
        const int y = oy + static_cast<int>(px[i].dy);
        if (static_cast<unsigned>(x) >= static_cast<unsigned>(width) ||
            static_cast<unsigned>(y) >= static_cast<unsigned>(height)) {
            continue;
        }
        uint8_t* dst = dest + static_cast<std::ptrdiff_t>(y) * rowStride + static_cast<std::ptrdiff_t>(x) * 4;
        if (px[i].c2 != 0U && alphaSecondary != 0U) {
            BlendPremulByte(dst, r, g, b, Div255Round(static_cast<uint32_t>(px[i].c2) * alphaSecondary));
        }
        if (px[i].c1 != 0U) {
            const uint32_t a1 = opaquePrimary
                ? static_cast<uint32_t>(px[i].c1)
                : Div255Round(static_cast<uint32_t>(px[i].c1) * alphaPrimary);
            BlendPremulByte(dst, r, g, b, a1);
        }
    }
}

struct CachedRingPixel {
    int8_t dx = 0;
    int8_t dy = 0;
    uint8_t trackCovB = 0;
    uint8_t sweepTrackRemB = 0;
};

struct RingCacheSlot {
    static constexpr size_t kMaxPixels = 2048U;
    float radius = 0.0F;
    float halfStroke = 0.0F;
    float fracX = 0.0F;
    float fracY = 0.0F;
    uint32_t stamp = 0;
    uint16_t count = 0;
    int8_t minDx = 0;
    int8_t maxDx = 0;
    int8_t minDy = 0;
    int8_t maxDy = 0;
    bool valid = false;
    CachedRingPixel pixels[kMaxPixels]{};
};

struct RingGeometryCache {
    static constexpr size_t kSlots = 6U;
    uint32_t clock = 0;
    RingCacheSlot slots[kSlots]{};
};

inline RingGeometryCache& RingCache() noexcept {
    static thread_local RingGeometryCache cache{};
    return cache;
}

struct CachedBatteryMaskPixel {
    int8_t dx = 0;
    int8_t dy = 0;
    uint8_t frameEffB = 0;
    uint8_t boltB = 0;
};

struct BatteryIconCacheSlot {
    static constexpr size_t kMaxPixels = 1536U;
    float bodyW = 0.0F;
    float bodyH = 0.0F;
    float fracX = 0.0F;
    float fracY = 0.0F;
    bool charging = false;
    uint32_t stamp = 0;
    uint16_t count = 0;
    bool valid = false;
    CachedBatteryMaskPixel pixels[kMaxPixels]{};
};

struct BatteryIconMaskCache {
    static constexpr size_t kSlots = 8U;
    uint32_t clock = 0;
    BatteryIconCacheSlot slots[kSlots]{};
};

inline BatteryIconMaskCache& BatteryMaskCache() noexcept {
    static thread_local BatteryIconMaskCache cache{};
    return cache;
}

template <typename SdfFn>
inline void RasterizeMonoSdf(uint8_t* dest, int width, int height,
    float cx, float cy, float span, uint8_t r, uint8_t g, uint8_t b, float alpha,
    SdfFn&& evalSdf) noexcept {
    RasterizeTwoToneSdf(dest, width, height, cx, cy, span, r, g, b, alpha,
        [&](float px, float py) noexcept { return TwoToneSdf{evalSdf(px, py), 1e6F}; });
}

}  // namespace detail

// macOS BatteryCenterUI circular progress ring: translucent base + clockwise
// arc from 12 o'clock with rounded endcaps (zero-atan2 + percent-independent
// compact annulus cache).
inline void PaintBatteryRing(uint8_t* dest, int width, int height,
    float cx, float cy, float radius, float strokeWidth, int percent,
    uint8_t arcR, uint8_t arcG, uint8_t arcB, float arcAlpha,
    uint8_t trackR, uint8_t trackG, uint8_t trackB, float trackAlpha) noexcept {
    if (dest == nullptr || width <= 0 || height <= 0 || radius <= 1.0F) return;
    const uint32_t arcAlphaB = detail::AlphaToByte(arcAlpha);
    const uint32_t trkAlphaB = detail::AlphaToByte(trackAlpha);
    const float halfStroke = std::max(0.85F, strokeWidth * 0.5F);
    const float rOuter = radius + halfStroke + 1.0F;
    const float rInner = std::max(0.0F, radius - halfStroke - 1.0F);
    const float rOuter2 = rOuter * rOuter;
    const float rInner2 = rInner * rInner;

    const bool hasArc = percent >= 0;
    const float frac = hasArc ? std::clamp(static_cast<float>(percent) / 100.0F, 0.0F, 1.0F) : 0.0F;
    const float sweep = frac * detail::kTwoPi;
    const bool fullCircle = hasArc && frac >= 0.995F;
    const bool drawArc = hasArc && frac > 0.001F;
    const bool halfOrLess = sweep <= detail::kPi;
    const float endUx = std::sin(sweep), endUy = -std::cos(sweep);
    const float endX = endUx * radius, endY = endUy * radius;
    const float capR2 = (halfStroke + 1.0F) * (halfStroke + 1.0F);

    const int ox = static_cast<int>(std::floor(cx));
    const int oy = static_cast<int>(std::floor(cy));
    const float fracX = cx - static_cast<float>(ox);
    const float fracY = cy - static_cast<float>(oy);
    const float subX = 0.5F - fracX;
    const float subY = 0.5F - fracY;
    const int spanI = static_cast<int>(std::ceil(rOuter)) + 1;

    if (spanI <= 120) {
        detail::RingGeometryCache& cache = detail::RingCache();
        detail::RingCacheSlot* hit = nullptr;
        detail::RingCacheSlot* victim = &cache.slots[0];
        for (size_t i = 0; i < detail::RingGeometryCache::kSlots; ++i) {
            detail::RingCacheSlot& s = cache.slots[i];
            if (s.valid && s.radius == radius && s.halfStroke == halfStroke &&
                s.fracX == fracX && s.fracY == fracY) {
                hit = &s;
                break;
            }
            if (!s.valid) {
                victim = &s;
            } else if (victim->valid && s.stamp < victim->stamp) {
                victim = &s;
            }
        }
        if (hit == nullptr) {
            const int minDy = static_cast<int>(std::floor(fracY - rOuter));
            const int maxDy = static_cast<int>(std::ceil(fracY + rOuter));
            uint16_t count = 0;
            bool overflow = false;
            int8_t loX = 127, hiX = -128, loY = 127, hiY = -128;
            auto recordPx = [&](int dx, int dy, float px, float py2) noexcept {
                const float r2 = px * px + py2;
                if (r2 > rOuter2 || r2 < rInner2) return;
                const float trackCov = detail::SdfCoverage(std::abs(std::sqrt(r2) - radius) - halfStroke);
                if (trackCov <= 0.002F) return;
                if (count >= detail::RingCacheSlot::kMaxPixels) {
                    overflow = true;
                    return;
                }
                const int8_t dx8 = static_cast<int8_t>(dx);
                const int8_t dy8 = static_cast<int8_t>(dy);
                if (dx8 < loX) loX = dx8;
                if (dx8 > hiX) hiX = dx8;
                if (dy8 < loY) loY = dy8;
                if (dy8 > hiY) hiY = dy8;
                victim->pixels[count++] = {
                    dx8, dy8,
                    detail::CovToByte(trackCov),
                    detail::CovToByte(trackCov * (1.0F - trackCov)),
                };
            };
            for (int dy = minDy; dy <= maxDy && !overflow; ++dy) {
                const float py = static_cast<float>(dy) + subY;
                const float py2 = py * py;
                if (py2 >= rOuter2) continue;
                const float dxOut = std::sqrt(rOuter2 - py2);
                const int xOut0 = static_cast<int>(std::floor(fracX - dxOut));
                const int xOut1 = static_cast<int>(std::ceil(fracX + dxOut));
                if (rInner > 1.0F && py2 < rInner2) {
                    const float dxIn = std::sqrt(rInner2 - py2);
                    const int xIn0 = std::min(xOut1, static_cast<int>(std::ceil(fracX - dxIn)));
                    const int xIn1 = std::max(xOut0, static_cast<int>(std::floor(fracX + dxIn)));
                    for (int dx = xOut0; dx <= xIn0 && !overflow; ++dx) recordPx(dx, dy, static_cast<float>(dx) + subX, py2);
                    for (int dx = std::max(xIn1, xIn0 + 1); dx <= xOut1 && !overflow; ++dx) recordPx(dx, dy, static_cast<float>(dx) + subX, py2);
                } else {
                    for (int dx = xOut0; dx <= xOut1 && !overflow; ++dx) recordPx(dx, dy, static_cast<float>(dx) + subX, py2);
                }
            }
            if (!overflow) {
                victim->radius = radius;
                victim->halfStroke = halfStroke;
                victim->fracX = fracX;
                victim->fracY = fracY;
                victim->count = count;
                victim->minDx = count > 0 ? loX : 0;
                victim->maxDx = count > 0 ? hiX : 0;
                victim->minDy = count > 0 ? loY : 0;
                victim->maxDy = count > 0 ? hiY : 0;
                victim->valid = true;
                hit = victim;
            } else {
                victim->valid = false;
            }
        }
        if (hit != nullptr) {
            hit->stamp = ++cache.clock;
            const std::ptrdiff_t rowStride = static_cast<std::ptrdiff_t>(width) * 4;
            const detail::CachedRingPixel* const p = hit->pixels;
            const uint16_t n = hit->count;
            const bool insideBounds = ox + hit->minDx >= 0 && ox + hit->maxDx < width &&
                oy + hit->minDy >= 0 && oy + hit->maxDy < height;
            const detail::PremulColor arcFull = detail::PremulColor::Make(arcR, arcG, arcB, arcAlphaB);
            const detail::PremulColor trkFull = detail::PremulColor::Make(trackR, trackG, trackB, trkAlphaB);

            if (!drawArc) {
                if (trkAlphaB == 0U) return;
                if (insideBounds) {
                    uint8_t* const origin = dest + static_cast<std::ptrdiff_t>(oy) * rowStride +
                        static_cast<std::ptrdiff_t>(ox) * 4;
                    for (uint16_t i = 0; i < n; ++i) {
                        uint8_t* dst = origin + static_cast<std::ptrdiff_t>(p[i].dy) * rowStride +
                            static_cast<std::ptrdiff_t>(p[i].dx) * 4;
                        if (p[i].trackCovB == 255U) {
                            trkFull.BlendOver(dst);
                        } else {
                            detail::BlendPremulByte(dst, trackR, trackG, trackB,
                                detail::Div255Round(static_cast<uint32_t>(p[i].trackCovB) * trkAlphaB));
                        }
                    }
                } else {
                    for (uint16_t i = 0; i < n; ++i) {
                        const int x = ox + static_cast<int>(p[i].dx);
                        const int y = oy + static_cast<int>(p[i].dy);
                        if (static_cast<unsigned>(x) >= static_cast<unsigned>(width) ||
                            static_cast<unsigned>(y) >= static_cast<unsigned>(height)) continue;
                        uint8_t* dst = dest + static_cast<std::ptrdiff_t>(y) * rowStride + static_cast<std::ptrdiff_t>(x) * 4;
                        detail::BlendPremulByte(dst, trackR, trackG, trackB,
                            detail::Div255Round(static_cast<uint32_t>(p[i].trackCovB) * trkAlphaB));
                    }
                }
                return;
            }
            if (fullCircle) {
                if (insideBounds) {
                    uint8_t* const origin = dest + static_cast<std::ptrdiff_t>(oy) * rowStride +
                        static_cast<std::ptrdiff_t>(ox) * 4;
                    for (uint16_t i = 0; i < n; ++i) {
                        uint8_t* dst = origin + static_cast<std::ptrdiff_t>(p[i].dy) * rowStride +
                            static_cast<std::ptrdiff_t>(p[i].dx) * 4;
                        if (p[i].trackCovB == 255U) {
                            if (arcAlphaB != 0U) arcFull.BlendOver(dst);
                        } else {
                            if (p[i].sweepTrackRemB != 0U && trkAlphaB != 0U) {
                                detail::BlendPremulByte(dst, trackR, trackG, trackB,
                                    detail::Div255Round(static_cast<uint32_t>(p[i].sweepTrackRemB) * trkAlphaB));
                            }
                            if (arcAlphaB != 0U) {
                                detail::BlendPremulByte(dst, arcR, arcG, arcB,
                                    detail::Div255Round(static_cast<uint32_t>(p[i].trackCovB) * arcAlphaB));
                            }
                        }
                    }
                } else {
                    for (uint16_t i = 0; i < n; ++i) {
                        const int x = ox + static_cast<int>(p[i].dx);
                        const int y = oy + static_cast<int>(p[i].dy);
                        if (static_cast<unsigned>(x) >= static_cast<unsigned>(width) ||
                            static_cast<unsigned>(y) >= static_cast<unsigned>(height)) continue;
                        uint8_t* dst = dest + static_cast<std::ptrdiff_t>(y) * rowStride + static_cast<std::ptrdiff_t>(x) * 4;
                        if (p[i].sweepTrackRemB != 0U && trkAlphaB != 0U) {
                            detail::BlendPremulByte(dst, trackR, trackG, trackB,
                                detail::Div255Round(static_cast<uint32_t>(p[i].sweepTrackRemB) * trkAlphaB));
                        }
                        if (arcAlphaB != 0U) {
                            detail::BlendPremulByte(dst, arcR, arcG, arcB,
                                detail::Div255Round(static_cast<uint32_t>(p[i].trackCovB) * arcAlphaB));
                        }
                    }
                }
                return;
            }

            // Scanline-ordered partial-arc loop: keeps sequential L1 cache-line
            // writes while hoisting bounds check and halfOrLess outside the loop.
            auto runPartial = [&]<bool HalfOrLess, bool Bounded>() noexcept {
                uint8_t* const origin = Bounded
                    ? (dest + static_cast<std::ptrdiff_t>(oy) * rowStride + static_cast<std::ptrdiff_t>(ox) * 4)
                    : nullptr;
                for (uint16_t i = 0; i < n; ++i) {
                    uint8_t* dst = nullptr;
                    if constexpr (Bounded) {
                        dst = origin + static_cast<std::ptrdiff_t>(p[i].dy) * rowStride +
                            static_cast<std::ptrdiff_t>(p[i].dx) * 4;
                    } else {
                        const int x = ox + static_cast<int>(p[i].dx);
                        const int y = oy + static_cast<int>(p[i].dy);
                        if (static_cast<unsigned>(x) >= static_cast<unsigned>(width) ||
                            static_cast<unsigned>(y) >= static_cast<unsigned>(height)) continue;
                        dst = dest + static_cast<std::ptrdiff_t>(y) * rowStride + static_cast<std::ptrdiff_t>(x) * 4;
                    }
                    const float px = static_cast<float>(p[i].dx) + subX;
                    const float py = static_cast<float>(p[i].dy) + subY;
                    const float det = px * endUy - py * endUx;
                    const bool inSweep = HalfOrLess ? (px >= 0.0F && det >= 0.0F)
                                                    : (px >= 0.0F || det >= 0.0F);
                    if (inSweep) {
                        if (p[i].trackCovB == 255U) {
                            if (arcAlphaB != 0U) arcFull.BlendOver(dst);
                        } else {
                            if (p[i].sweepTrackRemB != 0U && trkAlphaB != 0U) {
                                detail::BlendPremulByte(dst, trackR, trackG, trackB,
                                    detail::Div255Round(static_cast<uint32_t>(p[i].sweepTrackRemB) * trkAlphaB));
                            }
                            if (arcAlphaB != 0U) {
                                detail::BlendPremulByte(dst, arcR, arcG, arcB,
                                    detail::Div255Round(static_cast<uint32_t>(p[i].trackCovB) * arcAlphaB));
                            }
                        }
                    } else {
                        const float dStart2 = px * px + (py + radius) * (py + radius);
                        const float dEnd2 = (px - endX) * (px - endX) + (py - endY) * (py - endY);
                        const float minCap2 = std::min(dStart2, dEnd2);
                        if (minCap2 < capR2) {
                            const float arcCov = detail::SdfCoverage(std::sqrt(minCap2) - halfStroke);
                            if (arcCov > 0.0F) {
                                const float trackCov = detail::SdfCoverage(
                                    std::abs(std::sqrt(px * px + py * py) - radius) - halfStroke);
                                const uint32_t trkCovB = detail::CovToByte(trackCov * (1.0F - arcCov));
                                const uint32_t arcCovB = detail::CovToByte(arcCov);
                                if (trkCovB != 0U && trkAlphaB != 0U) {
                                    detail::BlendPremulByte(dst, trackR, trackG, trackB,
                                        detail::Div255Round(trkCovB * trkAlphaB));
                                }
                                if (arcCovB != 0U && arcAlphaB != 0U) {
                                    detail::BlendPremulByte(dst, arcR, arcG, arcB,
                                        detail::Div255Round(arcCovB * arcAlphaB));
                                }
                                continue;
                            }
                        }
                        if (trkAlphaB != 0U) {
                            if (p[i].trackCovB == 255U) {
                                trkFull.BlendOver(dst);
                            } else {
                                detail::BlendPremulByte(dst, trackR, trackG, trackB,
                                    detail::Div255Round(static_cast<uint32_t>(p[i].trackCovB) * trkAlphaB));
                            }
                        }
                    }
                }
            };
            if (insideBounds) {
                if (halfOrLess) runPartial.template operator()<true, true>();
                else runPartial.template operator()<false, true>();
            } else {
                if (halfOrLess) runPartial.template operator()<true, false>();
                else runPartial.template operator()<false, false>();
            }
            return;
        }
    }

    const int minY = std::max(0, static_cast<int>(std::floor(cy - rOuter)));
    const int maxY = std::min(height - 1, static_cast<int>(std::ceil(cy + rOuter)));

    auto paintPx = [&](uint8_t* row, int x, float px, float py, float py2) noexcept {
        const float r2 = px * px + py2;
        if (r2 > rOuter2 || r2 < rInner2) return;
        const float trackCov = detail::SdfCoverage(std::abs(std::sqrt(r2) - radius) - halfStroke);
        if (trackCov <= 0.002F) return;
        float arcCov = 0.0F;
        if (drawArc) {
            if (fullCircle) {
                arcCov = trackCov;
            } else {
                const float det = px * endUy - py * endUx;
                const bool inSweep = halfOrLess ? (px >= 0.0F && det >= 0.0F)
                                                : (px >= 0.0F || det >= 0.0F);
                if (inSweep) {
                    arcCov = trackCov;
                } else {
                    const float dStart2 = px * px + (py + radius) * (py + radius);
                    const float dEnd2 = (px - endX) * (px - endX) + (py - endY) * (py - endY);
                    const float minCap2 = std::min(dStart2, dEnd2);
                    if (minCap2 < capR2) {
                        arcCov = detail::SdfCoverage(std::sqrt(minCap2) - halfStroke);
                    }
                }
            }
        }
        uint8_t* dst = row + static_cast<size_t>(x) * 4U;
        const uint32_t trkCovB = detail::CovToByte(trackCov * (1.0F - arcCov));
        if (trkCovB != 0U && trkAlphaB != 0U) {
            detail::BlendPremulByte(dst, trackR, trackG, trackB, detail::Div255Round(trkCovB * trkAlphaB));
        }
        const uint32_t arcCovB = detail::CovToByte(arcCov);
        if (arcCovB != 0U && arcAlphaB != 0U) {
            detail::BlendPremulByte(dst, arcR, arcG, arcB, detail::Div255Round(arcCovB * arcAlphaB));
        }
    };

    for (int y = minY; y <= maxY; ++y) {
        const float py = static_cast<float>(y) + 0.5F - cy;
        const float py2 = py * py;
        if (py2 >= rOuter2) continue;
        const float dxOut = std::sqrt(rOuter2 - py2);
        const int xOut0 = std::max(0, static_cast<int>(std::floor(cx - dxOut)));
        const int xOut1 = std::min(width - 1, static_cast<int>(std::ceil(cx + dxOut)));
        uint8_t* row = dest + static_cast<size_t>(y) * static_cast<size_t>(width) * 4U;
        if (rInner > 1.0F && py2 < rInner2) {
            const float dxIn = std::sqrt(rInner2 - py2);
            const int xIn0 = std::min(xOut1, static_cast<int>(std::ceil(cx - dxIn)));
            const int xIn1 = std::max(xOut0, static_cast<int>(std::floor(cx + dxIn)));
            for (int x = xOut0; x <= xIn0; ++x) paintPx(row, x, static_cast<float>(x) + 0.5F - cx, py, py2);
            for (int x = std::max(xIn1, xIn0 + 1); x <= xOut1; ++x) paintPx(row, x, static_cast<float>(x) + 0.5F - cx, py, py2);
        } else {
            for (int x = xOut0; x <= xOut1; ++x) paintPx(row, x, static_cast<float>(x) + 0.5F - cx, py, py2);
        }
    }
}

// Horizontal macOS battery capsule: percent-independent cached outline+bolt
// mask + fast interior-span level fill.
inline void PaintBatteryIcon(uint8_t* dest, int width, int height,
    float cx, float cy, float bodyW, float bodyH, int percent, bool charging,
    uint8_t outlineR, uint8_t outlineG, uint8_t outlineB, float outlineAlpha,
    uint8_t fillR, uint8_t fillG, uint8_t fillB, float fillAlpha = 0.96F) noexcept {
    if (dest == nullptr || width <= 0 || height <= 0 || bodyW <= 4.0F || bodyH <= 3.0F) return;
    const uint32_t outAlphaB = detail::AlphaToByte(outlineAlpha);
    const uint32_t fillAlphaB = detail::AlphaToByte(fillAlpha);
    const float stroke = std::max(1.0F, bodyH * 0.115F);
    const float cornerR = std::max(1.8F, bodyH * 0.28F);
    const float capW = std::max(1.4F, bodyH * 0.14F);
    const float capH = bodyH * 0.38F;
    const float capGap = std::max(0.9F, stroke * 0.75F);
    const float bodyCx = cx - (capW + capGap) * 0.45F;
    const float halfW = bodyW * 0.5F, halfH = bodyH * 0.5F;
    const float capCx = bodyCx + halfW + capGap + capW * 0.4F;
    const float pad = stroke + std::max(1.1F, bodyH * 0.12F);
    const float innerLeft = bodyCx - halfW + pad;
    const float innerW = std::max(1.0F, bodyW - pad * 2.0F);
    const float innerH = std::max(1.0F, bodyH - pad * 2.0F);
    const float frac = percent >= 0 ? std::clamp(static_cast<float>(percent) / 100.0F, 0.0F, 1.0F) : 0.0F;
    const float fillW = std::max(frac > 0.0F ? std::min(innerW, std::max(1.6F, innerH * 0.5F)) : 0.0F, innerW * frac);
    const float fillCx = innerLeft + fillW * 0.5F;
    const float fillCorner = std::max(0.8F, std::min(innerH * 0.35F, fillW * 0.45F));
    const float boltH = bodyH * 0.52F;

    const float spanX = halfW + capGap + capW + 2.5F, spanY = halfH + 2.5F;
    const int ox = static_cast<int>(std::floor(cx));
    const int oy = static_cast<int>(std::floor(cy));
    const float fracX = cx - static_cast<float>(ox);
    const float fracY = cy - static_cast<float>(oy);
    const int spanI = static_cast<int>(std::ceil(std::max(spanX, spanY))) + 1;

    if (spanI <= 120) {
        detail::BatteryIconMaskCache& cache = detail::BatteryMaskCache();
        detail::BatteryIconCacheSlot* hit = nullptr;
        detail::BatteryIconCacheSlot* victim = &cache.slots[0];
        for (size_t i = 0; i < detail::BatteryIconMaskCache::kSlots; ++i) {
            detail::BatteryIconCacheSlot& s = cache.slots[i];
            if (s.valid && s.bodyW == bodyW && s.bodyH == bodyH &&
                s.charging == charging && s.fracX == fracX && s.fracY == fracY) {
                hit = &s;
                break;
            }
            if (!s.valid) {
                victim = &s;
            } else if (victim->valid && s.stamp < victim->stamp) {
                victim = &s;
            }
        }
        if (hit == nullptr) {
            const float localBodyCx = fracX - (capW + capGap) * 0.45F;
            const float localCapCx = localBodyCx + halfW + capGap + capW * 0.4F;
            const int minDx = static_cast<int>(std::floor(fracX - spanX));
            const int maxDx = static_cast<int>(std::ceil(fracX + spanX));
            const int minDy = static_cast<int>(std::floor(fracY - spanY));
            const int maxDy = static_cast<int>(std::ceil(fracY + spanY));
            uint16_t count = 0;
            bool overflow = false;
            for (int dy = minDy; dy <= maxDy && !overflow; ++dy) {
                const float py = static_cast<float>(dy) + 0.5F - fracY;
                for (int dx = minDx; dx <= maxDx; ++dx) {
                    const float px = static_cast<float>(dx) + 0.5F;
                    const float dxBody = px - localBodyCx;
                    const float outerBox = detail::SdRoundedBox(dxBody, py, halfW, halfH, cornerR);
                    float frameDist = std::abs(outerBox + stroke * 0.5F) - stroke * 0.5F;
                    if (px >= localCapCx - capW && std::abs(py) <= capH * 0.5F + 1.5F) {
                        frameDist = std::min(frameDist, detail::SdRoundedBox(
                            px - localCapCx, py, capW * 0.55F, capH * 0.5F, capW * 0.45F));
                    }
                    const float frameCov = detail::SdfCoverage(frameDist);
                    const float boltCov = (charging && std::abs(dxBody) <= boltH * 0.72F + 1.5F)
                        ? detail::SdfCoverage(detail::SdBolt(dxBody, py, boltH))
                        : 0.0F;
                    const uint8_t fB = detail::CovToByte(frameCov * (1.0F - boltCov * 0.7F));
                    const uint8_t bB = detail::CovToByte(boltCov);
                    if (fB == 0U && bB == 0U) continue;
                    if (count >= detail::BatteryIconCacheSlot::kMaxPixels) {
                        overflow = true;
                        break;
                    }
                    victim->pixels[count++] = {static_cast<int8_t>(dx), static_cast<int8_t>(dy), fB, bB};
                }
            }
            if (!overflow) {
                victim->bodyW = bodyW;
                victim->bodyH = bodyH;
                victim->fracX = fracX;
                victim->fracY = fracY;
                victim->charging = charging;
                victim->count = count;
                victim->valid = true;
                hit = victim;
            } else {
                victim->valid = false;
            }
        }
        if (hit != nullptr) {
            hit->stamp = ++cache.clock;
            const size_t rowStride = static_cast<size_t>(width) * 4U;
            const detail::CachedBatteryMaskPixel* mp = hit->pixels;
            const uint16_t n = hit->count;
            // Pass 1: cached outline + terminal cap (non-overlapping with inner fill).
            if (outAlphaB != 0U) {
                for (uint16_t i = 0; i < n; ++i) {
                    if (mp[i].frameEffB == 0U) continue;
                    const int x = ox + static_cast<int>(mp[i].dx);
                    const int y = oy + static_cast<int>(mp[i].dy);
                    if (static_cast<unsigned>(x) >= static_cast<unsigned>(width) ||
                        static_cast<unsigned>(y) >= static_cast<unsigned>(height)) {
                        continue;
                    }
                    uint8_t* dst = dest + static_cast<size_t>(y) * rowStride + static_cast<size_t>(x) * 4U;
                    detail::BlendPremulByte(dst, outlineR, outlineG, outlineB,
                        detail::Div255Round(static_cast<uint32_t>(mp[i].frameEffB) * outAlphaB));
                }
            }
            // Pass 2: inner level fill box (fast interior skip, bolt attenuation only inside bolt strip).
            if (percent >= 0 && fillW > 0.5F && fillAlphaB != 0U) {
                const float fillHalfW = fillW * 0.5F;
                const float fillHalfH = innerH * 0.5F;
                const float boltLimit = boltH * 0.72F + 1.5F;
                const int fMinX = std::max(0, static_cast<int>(std::floor(innerLeft - 1.5F)));
                const int fMaxX = std::min(width - 1, static_cast<int>(std::ceil(innerLeft + fillW + 1.5F)));
                const int fMinY = std::max(0, static_cast<int>(std::floor(cy - fillHalfH - 1.5F)));
                const int fMaxY = std::min(height - 1, static_cast<int>(std::ceil(cy + fillHalfH + 1.5F)));
                for (int y = fMinY; y <= fMaxY; ++y) {
                    const float dy = static_cast<float>(y) + 0.5F - cy;
                    const float qy = std::abs(dy) - fillHalfH + fillCorner;
                    const float oyFill = std::max(qy, 0.0F);
                    const float oyFill2 = oyFill * oyFill;
                    uint8_t* row = dest + static_cast<size_t>(y) * rowStride;
                    for (int x = fMinX; x <= fMaxX; ++x) {
                        const float px = static_cast<float>(x) + 0.5F;
                        const float qx = std::abs(px - fillCx) - fillHalfW + fillCorner;
                        const float oxFill = std::max(qx, 0.0F);
                        const float sd = (oxFill > 0.0F || oyFill > 0.0F)
                            ? (std::sqrt(oxFill * oxFill + oyFill2) + std::min(std::max(qx, qy), 0.0F) - fillCorner)
                            : (std::max(qx, qy) - fillCorner);
                        const float fillCov = detail::SdfCoverage(sd);
                        if (fillCov <= 0.002F) continue;
                        float effFill = fillCov;
                        if (charging) {
                            const float dxBody = px - bodyCx;
                            if (std::abs(dxBody) <= boltLimit) {
                                const float boltCov = detail::SdfCoverage(detail::SdBolt(dxBody, dy, boltH));
                                effFill *= (1.0F - boltCov * 0.75F);
                            }
                        }
                        const uint32_t flB = detail::CovToByte(effFill);
                        if (flB != 0U) {
                            detail::BlendPremulByte(row + static_cast<size_t>(x) * 4U,
                                fillR, fillG, fillB, detail::Div255Round(flB * fillAlphaB));
                        }
                    }
                }
            }
            // Pass 3: cached charging bolt overlaid on top.
            if (charging) {
                for (uint16_t i = 0; i < n; ++i) {
                    if (mp[i].boltB == 0U) continue;
                    const int x = ox + static_cast<int>(mp[i].dx);
                    const int y = oy + static_cast<int>(mp[i].dy);
                    if (static_cast<unsigned>(x) >= static_cast<unsigned>(width) ||
                        static_cast<unsigned>(y) >= static_cast<unsigned>(height)) {
                        continue;
                    }
                    uint8_t* dst = dest + static_cast<size_t>(y) * rowStride + static_cast<size_t>(x) * 4U;
                    detail::BlendPremulByte(dst, outlineR, outlineG, outlineB,
                        detail::Div255Round(static_cast<uint32_t>(mp[i].boltB) * 250U));
                }
            }
            return;
        }
    }

    const int minX = std::max(0, static_cast<int>(std::floor(cx - spanX)));
    const int maxX = std::min(width - 1, static_cast<int>(std::ceil(cx + spanX)));
    const int minY = std::max(0, static_cast<int>(std::floor(cy - spanY)));
    const int maxY = std::min(height - 1, static_cast<int>(std::ceil(cy + spanY)));

    for (int y = minY; y <= maxY; ++y) {
        const float dy = static_cast<float>(y) + 0.5F - cy;
        uint8_t* row = dest + static_cast<size_t>(y) * static_cast<size_t>(width) * 4U;
        for (int x = minX; x <= maxX; ++x) {
            const float px = static_cast<float>(x) + 0.5F;
            const float dxBody = px - bodyCx;
            const float outerBox = detail::SdRoundedBox(dxBody, dy, halfW, halfH, cornerR);
            float frameDist = std::abs(outerBox + stroke * 0.5F) - stroke * 0.5F;
            if (px >= capCx - capW && std::abs(dy) <= capH * 0.5F + 1.5F) {
                frameDist = std::min(frameDist, detail::SdRoundedBox(px - capCx, dy, capW * 0.55F, capH * 0.5F, capW * 0.45F));
            }
            const float frameCov = detail::SdfCoverage(frameDist);
            const float fillCov = (percent >= 0 && fillW > 0.5F && px >= innerLeft - 1.5F && px <= innerLeft + fillW + 1.5F)
                ? detail::SdfCoverage(detail::SdRoundedBox(px - fillCx, dy, fillW * 0.5F, innerH * 0.5F, fillCorner))
                : 0.0F;
            const float boltCov = (charging && std::abs(dxBody) <= boltH * 0.72F + 1.5F)
                ? detail::SdfCoverage(detail::SdBolt(dxBody, dy, boltH))
                : 0.0F;
            uint8_t* dst = row + static_cast<size_t>(x) * 4U;
            const uint32_t fB = detail::CovToByte(frameCov * (1.0F - boltCov * 0.7F));
            if (fB != 0U && outAlphaB != 0U) detail::BlendPremulByte(dst, outlineR, outlineG, outlineB, detail::Div255Round(fB * outAlphaB));
            const uint32_t flB = detail::CovToByte(fillCov * (1.0F - boltCov * 0.75F));
            if (flB != 0U && fillAlphaB != 0U) detail::BlendPremulByte(dst, fillR, fillG, fillB, detail::Div255Round(flB * fillAlphaB));
            const uint32_t bB = detail::CovToByte(boltCov);
            if (bB != 0U) detail::BlendPremulByte(dst, outlineR, outlineG, outlineB, detail::Div255Round(bB * 250U));
        }
    }
}

inline void PaintChargingBolt(uint8_t* dest, int width, int height,
    float cx, float cy, float halfHeight, uint8_t r, uint8_t g, uint8_t b, float alpha = 0.98F) noexcept {
    detail::RasterizeCachedTwoToneSdf(1U, 0U, dest, width, height, cx, cy, halfHeight,
        halfHeight * 1.2F + 2.0F, r, g, b, alpha,
        [&](float px, float py) noexcept { return detail::TwoToneSdf{detail::SdBolt(px, py, halfHeight), 1e6F}; });
}

inline void PaintAirPodBudGlyph(uint8_t* dest, int width, int height,
    float cx, float cy, float radius, bool leftSide,
    uint8_t r, uint8_t g, uint8_t b, float alpha = 0.95F,
    AirPodsGlyphStyle style = AirPodsGlyphStyle::Pro) noexcept {
    if (radius <= 2.0F) return;
    const float invR = 1.0F / radius, sign = leftSide ? 1.0F : -1.0F;
    const uint8_t variant = static_cast<uint8_t>((static_cast<uint8_t>(style) << 1U) | (leftSide ? 1U : 0U));
    detail::RasterizeCachedTwoToneSdf(2U, variant, dest, width, height, cx, cy, radius,
        radius + 2.0F, r, g, b, alpha,
        [&](float px, float py) noexcept { return detail::EvalAirPodBud(px, py, radius, invR, sign, style); });
}

inline void PaintAirPodsPairGlyph(uint8_t* dest, int width, int height,
    float cx, float cy, float radius, uint8_t r, uint8_t g, uint8_t b, float alpha = 0.95F,
    AirPodsGlyphStyle style = AirPodsGlyphStyle::Pro) noexcept {
    if (radius <= 2.0F) return;
    const float off = radius * (style == AirPodsGlyphStyle::Pro ? 0.50F : 0.46F);
    const float subR = radius * 0.78F, invSubR = 1.0F / subR;
    // Left and right buds sit symmetrically across x = 0 with a wide center gap,
    // so each half-plane only needs to evaluate its own bud SDF (2x fewer evals).
    detail::RasterizeCachedTwoToneSdf(3U, static_cast<uint8_t>(style), dest, width, height,
        cx, cy, radius, radius * 1.15F + 2.0F, r, g, b, alpha,
        [&](float px, float py) noexcept {
            if (px <= 0.0F) {
                return detail::EvalAirPodBud(px + off, py, subR, invSubR, 1.0F, style);
            }
            return detail::EvalAirPodBud(px - off, py, subR, invSubR, -1.0F, style);
        });
}

inline void PaintAirPodsCaseGlyph(uint8_t* dest, int width, int height,
    float cx, float cy, float radius, uint8_t r, uint8_t g, uint8_t b, float alpha = 0.95F,
    AirPodsGlyphStyle style = AirPodsGlyphStyle::Pro) noexcept {
    if (radius <= 2.0F) return;
    const bool tallNormalCase = (style == AirPodsGlyphStyle::Normal);
    const float stroke = std::max(1.1F, radius * 0.14F);
    const float halfW = radius * (tallNormalCase ? 0.56F : 0.80F);
    const float halfH = radius * (tallNormalCase ? 0.76F : 0.58F);
    const float cornerR = radius * 0.27F;
    const float seamY = -halfH * (tallNormalCase ? 0.34F : 0.24F);
    const float ledY = halfH * 0.22F;
    const float ledR = std::max(1.0F, radius * 0.105F);
    const float seamX0 = -halfW + stroke * 0.6F;
    const float seamX1 = halfW - stroke * 0.6F;
    detail::RasterizeCachedTwoToneSdf(4U, tallNormalCase ? 1U : 0U, dest, width, height,
        cx, cy, radius, radius + 2.0F, r, g, b, alpha,
        [&](float px, float py) noexcept {
            const float frame = std::abs(detail::SdRoundedBox(px, py, halfW, halfH, cornerR) + stroke * 0.5F) - stroke * 0.5F;
            const float seam = detail::SdHorizontalSegment(px, py, seamX0, seamX1, seamY) - stroke * 0.42F;
            return detail::TwoToneSdf{std::min(frame, std::min(seam, detail::SdCircle(px, py, 0.0F, ledY, ledR))), 1e6F};
        });
}

inline void PaintAirPodsMaxGlyph(uint8_t* dest, int width, int height,
    float cx, float cy, float radius, uint8_t r, uint8_t g, uint8_t b, float alpha = 0.95F) noexcept {
    if (radius <= 2.0F) return;
    const float stroke = std::max(1.15F, radius * 0.14F), bandR = radius * 0.68F;
    const float cupW = radius * 0.24F, cupH = radius * 0.40F, cupR = radius * 0.16F;
    const float cupX = bandR - cupW * 0.25F, cupY = radius * 0.28F;
    detail::RasterizeCachedTwoToneSdf(5U, 0U, dest, width, height,
        cx, cy, radius, radius + 2.0F, r, g, b, alpha,
        [&](float px, float py) noexcept {
            const float bandY = py + radius * 0.06F;
            const float arch = py <= radius * 0.06F
                ? (std::abs(std::sqrt(px * px + bandY * bandY) - bandR) - stroke * 0.5F) : 1e6F;
            const float lCup = detail::SdRoundedBox(px + cupX, py - cupY, cupW, cupH, cupR);
            const float rCup = detail::SdRoundedBox(px - cupX, py - cupY, cupW, cupH, cupR);
            const float lPad = detail::SdRoundedBox(px + cupX - cupW * 0.55F, py - cupY, cupW * 0.45F, cupH * 0.78F, cupR * 0.6F);
            const float rPad = detail::SdRoundedBox(px - cupX + cupW * 0.55F, py - cupY, cupW * 0.45F, cupH * 0.78F, cupR * 0.6F);
            return detail::TwoToneSdf{std::min(arch, std::min(lCup, rCup)), std::min(lPad, rPad)};
        });
}

}  // namespace battery_glyph
