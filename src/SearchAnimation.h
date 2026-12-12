// Spotlight reveal and hide animation math (portable; shared with DockSearch.cpp
// and SearchAnimationTests.cpp).
//
// Parameters match macOS 26 Spotlight.app's WindowAnimationCoordinator:
//   * Anchor point: layer centre (0.5, 0.5).
//   * Invocation (reveal):
//       - transform.scale.x : 1.12 -> 1.0, CASpringAnimation(perceptualDuration: 0.28, bounce: 0.32)
//       - transform.scale.y : 0.95 -> 1.0 when collapsed (bar only),
//                             1.12 -> 1.0 when vertically expanded (with results/AI),
//                             CASpringAnimation(perceptualDuration: 0.28,
//                                 bounce: collapsed ? 0.41 : 0.32)
//       - alphaValue        : 0.0  -> 1.0, CASpringAnimation(perceptualDuration: 0.28, bounce: 0.41)
//       - contentBlurRadius : 25.0 -> 0.0, CASpringAnimation(perceptualDuration: 0.51, bounce: 0.05)
//   * Dismissal (hide):
//       - transform.scale.x : 1.0  -> 1.12, CASpringAnimation(perceptualDuration: 0.45, bounce: 0.05)
//       - transform.scale.y : 1.0  -> 0.95 when collapsed, 1.0 -> 1.12 when expanded,
//                             CASpringAnimation(perceptualDuration: 0.45, bounce: 0.05)
//       - alphaValue        : 1.0  -> 0.0,  CASpringAnimation(perceptualDuration: 0.28, bounce: 0.41)
//
// Using velocity-preserving second-order springs (identical to CASpringAnimation:
// omega = 2*pi / perceptualDuration, zeta = 1 - bounce) lets mid-flight toggles
// (e.g. pressing Ctrl+Space or Escape during reveal/hide) reverse smoothly with
// continuous position and velocity instead of snapping.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__ARM_NEON) || defined(_M_ARM64)
#define SEARCHANIM_NEON 1
#include <arm_neon.h>
#elif defined(_M_X64) || defined(_M_AMD64) || defined(__SSE2__)
#define SEARCHANIM_SSE2 1
#include <emmintrin.h>
#endif

namespace searchanim {

enum class Phase : uint8_t { Hidden, Showing, Visible, Hiding };

struct Spring {
    float value = 1.0F;
    float velocity = 0.0F;

    void Reset(float v) noexcept {
        value = v;
        velocity = 0.0F;
    }

    // Exact analytical step of x'' + 2*zeta*omega*x' + omega^2*(x - target) = 0
    // where omega = 2*pi / perceptualDuration and zeta = 1 - bounce (0 < bounce < 1),
    // matching QuartzCore's CASpringAnimation(perceptualDuration:bounce:).
    void Step(float target, float perceptualDuration, float bounce, float dt) noexcept {
        if (dt <= 0.0F) {
            return;
        }
        constexpr float kTwoPi = 6.283185307179586F;
        const float omega = kTwoPi / std::max(perceptualDuration, 0.01F);
        const float zeta = std::clamp(1.0F - bounce, 0.01F, 0.9999F);
        const float wd = omega * std::sqrt(std::max(0.0F, 1.0F - zeta * zeta));
        const float x0 = value - target;
        const float env = std::exp(-zeta * omega * dt);
        const float cosWt = std::cos(wd * dt);
        const float sinWt = std::sin(wd * dt);
        const float b = (velocity + zeta * omega * x0) / wd;
        value = target + env * (x0 * cosWt + b * sinWt);
        velocity = env * ((b * wd - zeta * omega * x0) * cosWt - (x0 * wd + zeta * omega * b) * sinWt);
    }

    [[nodiscard]] bool Settled(float target, float posEps, float velEps) const noexcept {
        return std::fabs(value - target) <= posEps && std::fabs(velocity) <= velEps;
    }
};

struct State {
    static constexpr float kWideScale = 1.12F;
    static constexpr float kCollapsedScaleY = 0.95F;
    static constexpr float kInvokeBlurPt = 25.0F;
    static constexpr float kInvokeDuration = 0.28F;
    static constexpr float kInvokeBounceTight = 0.32F;
    static constexpr float kInvokeBounceLoose = 0.41F;
    static constexpr float kInvokeBlurDuration = 0.51F;
    static constexpr float kInvokeBlurBounce = 0.05F;
    static constexpr float kDismissScaleDuration = 0.45F;
    static constexpr float kDismissScaleBounce = 0.05F;

    Phase phase = Phase::Hidden;
    bool collapsed = true;
    Spring scaleX{1.0F, 0.0F};
    Spring scaleY{1.0F, 0.0F};
    Spring alpha{0.0F, 0.0F};
    Spring blurPt{0.0F, 0.0F};

    [[nodiscard]] bool IsOpen() const noexcept { return phase == Phase::Showing || phase == Phase::Visible; }
    [[nodiscard]] bool IsAnimating() const noexcept { return phase == Phase::Showing || phase == Phase::Hiding; }
    [[nodiscard]] float ClampedAlpha() const noexcept { return std::clamp(alpha.value, 0.0F, 1.0F); }
    [[nodiscard]] float ClampedBlurPt() const noexcept { return std::max(0.0F, blurPt.value); }

    [[nodiscard]] bool IsIdentityTransform() const noexcept {
        return phase == Phase::Visible ||
            (std::fabs(scaleX.value - 1.0F) < 0.0015F && std::fabs(scaleY.value - 1.0F) < 0.0015F &&
                ClampedAlpha() >= 0.998F && ClampedBlurPt() < 0.35F);
    }

    void BeginReveal(bool isCollapsed) noexcept {
        collapsed = isCollapsed;
        if (phase == Phase::Hidden) {
            scaleX.Reset(kWideScale);
            scaleY.Reset(collapsed ? kCollapsedScaleY : kWideScale);
            alpha.Reset(0.0F);
            blurPt.Reset(kInvokeBlurPt);
        }
        phase = Phase::Showing;
    }

    void BeginHide(bool isCollapsed) noexcept {
        if (phase == Phase::Hidden) {
            return;
        }
        collapsed = isCollapsed;
        if (phase == Phase::Visible) {
            scaleX.Reset(1.0F);
            scaleY.Reset(1.0F);
            alpha.Reset(1.0F);
            blurPt.Reset(0.0F);
        }
        phase = Phase::Hiding;
    }

    void ForceHidden() noexcept {
        phase = Phase::Hidden;
        scaleX.Reset(1.0F);
        scaleY.Reset(1.0F);
        alpha.Reset(0.0F);
        blurPt.Reset(0.0F);
    }

    // Advances one frame (`dt` seconds). Returns true while still animating.
    bool Step(float dt, bool isCollapsed) noexcept {
        if (phase == Phase::Showing) {
            collapsed = isCollapsed;
        }
        dt = std::clamp(dt, 0.0F, 0.05F);
        if (phase == Phase::Showing) {
            scaleX.Step(1.0F, kInvokeDuration, kInvokeBounceTight, dt);
            scaleY.Step(1.0F, kInvokeDuration, collapsed ? kInvokeBounceLoose : kInvokeBounceTight, dt);
            alpha.Step(1.0F, kInvokeDuration, kInvokeBounceLoose, dt);
            blurPt.Step(0.0F, kInvokeBlurDuration, kInvokeBlurBounce, dt);

            if (scaleX.Settled(1.0F, 0.0012F, 0.015F) && scaleY.Settled(1.0F, 0.0012F, 0.015F) &&
                alpha.Settled(1.0F, 0.002F, 0.02F) && blurPt.Settled(0.0F, 0.25F, 1.5F)) {
                phase = Phase::Visible;
                scaleX.Reset(1.0F);
                scaleY.Reset(1.0F);
                alpha.Reset(1.0F);
                blurPt.Reset(0.0F);
                return false;
            }
            return true;
        }
        if (phase == Phase::Hiding) {
            scaleX.Step(kWideScale, kDismissScaleDuration, kDismissScaleBounce, dt);
            scaleY.Step(collapsed ? kCollapsedScaleY : kWideScale, kDismissScaleDuration, kDismissScaleBounce, dt);
            alpha.Step(0.0F, kInvokeDuration, kInvokeBounceLoose, dt);
            blurPt.Step(0.0F, kInvokeBlurDuration, kInvokeBlurBounce, dt);

            if (alpha.value <= 0.002F && (alpha.velocity <= 0.0F || alpha.Settled(0.0F, 0.002F, 0.02F))) {
                ForceHidden();
                return false;
            }
            return true;
        }
        return false;
    }
};

// Separable 3-pass box blur on premultiplied BGRA8 (~Gaussian of sigma `sigmaPx`).
inline void BlurPremulBgra(uint8_t* pixels, int width, int height, float sigmaPx,
    uint8_t* scratch) noexcept {
    if (pixels == nullptr || scratch == nullptr || width <= 1 || height <= 1 || sigmaPx < 0.45F) {
        return;
    }
    const int radius = std::clamp(static_cast<int>(std::lround(sigmaPx * 0.85F)), 1, 32);
    const int window = radius * 2 + 1;
    const uint32_t inv = ((1U << 16U) + static_cast<uint32_t>(window / 2)) / static_cast<uint32_t>(window);
    const size_t rowStride = static_cast<size_t>(width) * 4U;

    // Horizontal pass: split into clamp-free left/interior/right zones when width > 2*radius + 1.
    auto blurHorizontal = [&](const uint8_t* src, uint8_t* dst) noexcept {
        if (width <= radius * 2 + 1) {
            for (int y = 0; y < height; ++y) {
                const uint8_t* in = src + static_cast<size_t>(y) * rowStride;
                uint8_t* out = dst + static_cast<size_t>(y) * rowStride;
                uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
                for (int k = -radius; k <= radius; ++k) {
                    const uint8_t* p = in + static_cast<size_t>(std::clamp(k, 0, width - 1)) * 4U;
                    s0 += p[0]; s1 += p[1]; s2 += p[2]; s3 += p[3];
                }
                for (int x = 0; x < width; ++x) {
                    uint8_t* o = out + static_cast<size_t>(x) * 4U;
                    o[0] = static_cast<uint8_t>((s0 * inv + 32768U) >> 16U);
                    o[1] = static_cast<uint8_t>((s1 * inv + 32768U) >> 16U);
                    o[2] = static_cast<uint8_t>((s2 * inv + 32768U) >> 16U);
                    o[3] = static_cast<uint8_t>((s3 * inv + 32768U) >> 16U);
                    const uint8_t* leave = in + static_cast<size_t>(std::clamp(x - radius, 0, width - 1)) * 4U;
                    const uint8_t* enter = in + static_cast<size_t>(std::clamp(x + radius + 1, 0, width - 1)) * 4U;
                    s0 += enter[0] - leave[0];
                    s1 += enter[1] - leave[1];
                    s2 += enter[2] - leave[2];
                    s3 += enter[3] - leave[3];
                }
            }
            return;
        }

        const int midEnd = width - 1 - radius;
        const uint32_t leftRepeat = static_cast<uint32_t>(radius + 1);
#if defined(SEARCHANIM_NEON)
        const uint16_t inv16 = static_cast<uint16_t>(inv);
        auto loadPx = [](const uint8_t* p) noexcept -> uint16x4_t {
            uint32_t v = 0;
            std::memcpy(&v, p, 4);
            return vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(v))));
        };
        auto storePx = [](uint8_t* dstPx, uint16x4_t q) noexcept {
            const uint8x8_t b = vmovn_u16(vcombine_u16(q, q));
            const uint32_t v = vget_lane_u32(vreinterpret_u32_u8(b), 0);
            std::memcpy(dstPx, &v, 4);
        };
        auto initRow = [&](const uint8_t* in) noexcept -> uint16x4_t {
            uint16x4_t s = vmul_n_u16(loadPx(in), static_cast<uint16_t>(leftRepeat));
            for (int k = 1; k <= radius; ++k) {
                s = vadd_u16(s, loadPx(in + static_cast<size_t>(k) * 4U));
            }
            return s;
        };
        auto doLeftBorder = [&](const uint8_t* in, uint8_t* out, uint16x4_t s) noexcept -> uint16x4_t {
            const uint16x4_t first = loadPx(in);
            for (int x = 0; x < radius; ++x) {
                storePx(out + static_cast<size_t>(x) * 4U, vrshrn_n_u32(vmull_n_u16(s, inv16), 16));
                s = vsub_u16(vadd_u16(s, loadPx(in + static_cast<size_t>(x + radius + 1) * 4U)), first);
            }
            return s;
        };
        auto doRightBorder = [&](const uint8_t* in, const uint8_t* leave, uint8_t* o, uint16x4_t s) noexcept {
            const uint16x4_t last = loadPx(in + static_cast<size_t>(width - 1) * 4U);
            for (int x = midEnd; x < width; ++x) {
                storePx(o, vrshrn_n_u32(vmull_n_u16(s, inv16), 16));
                s = vsub_u16(vadd_u16(s, last), loadPx(leave));
                leave += 4;
                o += 4;
            }
        };

        int y = 0;
        const size_t enterOff = static_cast<size_t>(2 * radius + 1) * 4U;
        const size_t midOff = static_cast<size_t>(radius) * 4U;
        // 4 rows simultaneously to saturate NEON pipes across the horizontal recurrence.
        for (; y + 3 < height; y += 4) {
            const uint8_t* in0 = src + static_cast<size_t>(y) * rowStride;
            const uint8_t* in1 = in0 + rowStride;
            const uint8_t* in2 = in1 + rowStride;
            const uint8_t* in3 = in2 + rowStride;
            uint8_t* out0 = dst + static_cast<size_t>(y) * rowStride;
            uint8_t* out1 = out0 + rowStride;
            uint8_t* out2 = out1 + rowStride;
            uint8_t* out3 = out2 + rowStride;

            uint16x4_t s0 = doLeftBorder(in0, out0, initRow(in0));
            uint16x4_t s1 = doLeftBorder(in1, out1, initRow(in1));
            uint16x4_t s2 = doLeftBorder(in2, out2, initRow(in2));
            uint16x4_t s3 = doLeftBorder(in3, out3, initRow(in3));

            const uint8_t* l0 = in0;
            const uint8_t* l1 = in1;
            const uint8_t* l2 = in2;
            const uint8_t* l3 = in3;
            const uint8_t* e0 = in0 + enterOff;
            const uint8_t* e1 = in1 + enterOff;
            const uint8_t* e2 = in2 + enterOff;
            const uint8_t* e3 = in3 + enterOff;
            uint8_t* o0 = out0 + midOff;
            uint8_t* o1 = out1 + midOff;
            uint8_t* o2 = out2 + midOff;
            uint8_t* o3 = out3 + midOff;

            int x = radius;
            for (; x + 3 < midEnd; x += 4) {
                auto step4 = [&](uint16x4_t& s, const uint8_t* l, const uint8_t* e, uint8_t* o) noexcept {
                    const uint8x16_t ev = vld1q_u8(e);
                    const uint8x16_t lv = vld1q_u8(l);
                    const uint16x8_t dLo = vsubq_u16(vmovl_u8(vget_low_u8(ev)), vmovl_u8(vget_low_u8(lv)));
                    const uint16x8_t dHi = vsubq_u16(vmovl_u8(vget_high_u8(ev)), vmovl_u8(vget_high_u8(lv)));
                    const uint16x4_t q0 = vrshrn_n_u32(vmull_n_u16(s, inv16), 16);
                    s = vadd_u16(s, vget_low_u16(dLo));
                    const uint16x4_t q1 = vrshrn_n_u32(vmull_n_u16(s, inv16), 16);
                    s = vadd_u16(s, vget_high_u16(dLo));
                    const uint16x4_t q2 = vrshrn_n_u32(vmull_n_u16(s, inv16), 16);
                    s = vadd_u16(s, vget_low_u16(dHi));
                    const uint16x4_t q3 = vrshrn_n_u32(vmull_n_u16(s, inv16), 16);
                    s = vadd_u16(s, vget_high_u16(dHi));
                    vst1q_u8(o, vcombine_u8(vmovn_u16(vcombine_u16(q0, q1)),
                        vmovn_u16(vcombine_u16(q2, q3))));
                };
                step4(s0, l0, e0, o0);
                step4(s1, l1, e1, o1);
                step4(s2, l2, e2, o2);
                step4(s3, l3, e3, o3);
                l0 += 16; l1 += 16; l2 += 16; l3 += 16;
                e0 += 16; e1 += 16; e2 += 16; e3 += 16;
                o0 += 16; o1 += 16; o2 += 16; o3 += 16;
            }
            for (; x < midEnd; ++x) {
                storePx(o0, vrshrn_n_u32(vmull_n_u16(s0, inv16), 16));
                s0 = vsub_u16(vadd_u16(s0, loadPx(e0)), loadPx(l0));
                storePx(o1, vrshrn_n_u32(vmull_n_u16(s1, inv16), 16));
                s1 = vsub_u16(vadd_u16(s1, loadPx(e1)), loadPx(l1));
                storePx(o2, vrshrn_n_u32(vmull_n_u16(s2, inv16), 16));
                s2 = vsub_u16(vadd_u16(s2, loadPx(e2)), loadPx(l2));
                storePx(o3, vrshrn_n_u32(vmull_n_u16(s3, inv16), 16));
                s3 = vsub_u16(vadd_u16(s3, loadPx(e3)), loadPx(l3));
                l0 += 4; l1 += 4; l2 += 4; l3 += 4;
                e0 += 4; e1 += 4; e2 += 4; e3 += 4;
                o0 += 4; o1 += 4; o2 += 4; o3 += 4;
            }
            doRightBorder(in0, l0, o0, s0);
            doRightBorder(in1, l1, o1, s1);
            doRightBorder(in2, l2, o2, s2);
            doRightBorder(in3, l3, o3, s3);
        }
        for (; y < height; ++y) {
            const uint8_t* in = src + static_cast<size_t>(y) * rowStride;
            uint8_t* out = dst + static_cast<size_t>(y) * rowStride;
            uint16x4_t s = doLeftBorder(in, out, initRow(in));
            const uint8_t* leave = in;
            const uint8_t* enter = in + enterOff;
            uint8_t* o = out + midOff;
            for (int x = radius; x < midEnd; ++x) {
                storePx(o, vrshrn_n_u32(vmull_n_u16(s, inv16), 16));
                s = vsub_u16(vadd_u16(s, loadPx(enter)), loadPx(leave));
                leave += 4;
                enter += 4;
                o += 4;
            }
            doRightBorder(in, leave, o, s);
        }
#else
        for (int y = 0; y < height; ++y) {
            const uint8_t* in = src + static_cast<size_t>(y) * rowStride;
            uint8_t* out = dst + static_cast<size_t>(y) * rowStride;
            const uint8_t* first = in;
            const uint8_t* last = in + static_cast<size_t>(width - 1) * 4U;

            uint32_t s0 = first[0] * leftRepeat;
            uint32_t s1 = first[1] * leftRepeat;
            uint32_t s2 = first[2] * leftRepeat;
            uint32_t s3 = first[3] * leftRepeat;
            for (int k = 1; k <= radius; ++k) {
                const uint8_t* p = in + static_cast<size_t>(k) * 4U;
                s0 += p[0]; s1 += p[1]; s2 += p[2]; s3 += p[3];
            }

            for (int x = 0; x < radius; ++x) {
                uint8_t* o = out + static_cast<size_t>(x) * 4U;
                o[0] = static_cast<uint8_t>((s0 * inv + 32768U) >> 16U);
                o[1] = static_cast<uint8_t>((s1 * inv + 32768U) >> 16U);
                o[2] = static_cast<uint8_t>((s2 * inv + 32768U) >> 16U);
                o[3] = static_cast<uint8_t>((s3 * inv + 32768U) >> 16U);
                const uint8_t* enter = in + static_cast<size_t>(x + radius + 1) * 4U;
                s0 += enter[0] - first[0];
                s1 += enter[1] - first[1];
                s2 += enter[2] - first[2];
                s3 += enter[3] - first[3];
            }

            const uint8_t* leave = in;
            const uint8_t* enter = in + static_cast<size_t>(2 * radius + 1) * 4U;
            uint8_t* o = out + static_cast<size_t>(radius) * 4U;
            for (int x = radius; x < midEnd; ++x) {
                o[0] = static_cast<uint8_t>((s0 * inv + 32768U) >> 16U);
                o[1] = static_cast<uint8_t>((s1 * inv + 32768U) >> 16U);
                o[2] = static_cast<uint8_t>((s2 * inv + 32768U) >> 16U);
                o[3] = static_cast<uint8_t>((s3 * inv + 32768U) >> 16U);
                s0 += enter[0] - leave[0];
                s1 += enter[1] - leave[1];
                s2 += enter[2] - leave[2];
                s3 += enter[3] - leave[3];
                leave += 4;
                enter += 4;
                o += 4;
            }

            for (int x = midEnd; x < width; ++x) {
                o[0] = static_cast<uint8_t>((s0 * inv + 32768U) >> 16U);
                o[1] = static_cast<uint8_t>((s1 * inv + 32768U) >> 16U);
                o[2] = static_cast<uint8_t>((s2 * inv + 32768U) >> 16U);
                o[3] = static_cast<uint8_t>((s3 * inv + 32768U) >> 16U);
                s0 += last[0] - leave[0];
                s1 += last[1] - leave[1];
                s2 += last[2] - leave[2];
                s3 += last[3] - leave[3];
                leave += 4;
                o += 4;
            }
        }
#endif
    };

    // Row-major vertical pass: streaming sequential loads/stores via a running
    // uint16_t column-sum row (max sum = 65 * 255 = 16,575 < 65,535).
    constexpr size_t kStackSumElems = 2048U * 4U;
    uint16_t stackSums[kStackSumElems];
    uint16_t* colSums = stackSums;
    if (rowStride > kStackSumElems) {
        thread_local std::vector<uint16_t> heapSums;
        if (heapSums.size() < rowStride) {
            heapSums.resize(rowStride);
        }
        colSums = heapSums.data();
    }

    auto blurVertical = [&](const uint8_t* src, uint8_t* dst) noexcept {
        const uint16_t topRepeat = static_cast<uint16_t>(radius + 1);
        for (size_t i = 0; i < rowStride; ++i) {
            colSums[i] = static_cast<uint16_t>(src[i] * topRepeat);
        }
        for (int k = 1; k <= radius; ++k) {
            const uint8_t* row = src + static_cast<size_t>(std::min(k, height - 1)) * rowStride;
            for (size_t i = 0; i < rowStride; ++i) {
                colSums[i] = static_cast<uint16_t>(colSums[i] + row[i]);
            }
        }
#if defined(SEARCHANIM_NEON)
        const uint16_t inv16 = static_cast<uint16_t>(inv);
#elif defined(SEARCHANIM_SSE2)
        const __m128i vZero = _mm_setzero_si128();
        const __m128i vInv = _mm_set1_epi16(static_cast<short>(inv));
#endif
        for (int y = 0; y < height; ++y) {
            uint8_t* out = dst + static_cast<size_t>(y) * rowStride;
            const uint8_t* leave = src + static_cast<size_t>(std::clamp(y - radius, 0, height - 1)) * rowStride;
            const uint8_t* enter = src + static_cast<size_t>(std::clamp(y + radius + 1, 0, height - 1)) * rowStride;
            size_t i = 0;
#if defined(SEARCHANIM_NEON)
            for (; i + 16U <= rowStride; i += 16U) {
                const uint16x8_t sLo = vld1q_u16(colSums + i);
                const uint16x8_t sHi = vld1q_u16(colSums + i + 8);
                const uint16x4_t q0 = vrshrn_n_u32(vmull_n_u16(vget_low_u16(sLo), inv16), 16);
                const uint16x4_t q1 = vrshrn_n_u32(vmull_n_u16(vget_high_u16(sLo), inv16), 16);
                const uint16x4_t q2 = vrshrn_n_u32(vmull_n_u16(vget_low_u16(sHi), inv16), 16);
                const uint16x4_t q3 = vrshrn_n_u32(vmull_n_u16(vget_high_u16(sHi), inv16), 16);
                vst1q_u8(out + i, vcombine_u8(
                    vmovn_u16(vcombine_u16(q0, q1)),
                    vmovn_u16(vcombine_u16(q2, q3))));
                const uint8x16_t eV = vld1q_u8(enter + i);
                const uint8x16_t lV = vld1q_u8(leave + i);
                vst1q_u16(colSums + i, vsubq_u16(vaddq_u16(sLo, vmovl_u8(vget_low_u8(eV))),
                    vmovl_u8(vget_low_u8(lV))));
                vst1q_u16(colSums + i + 8, vsubq_u16(vaddq_u16(sHi, vmovl_u8(vget_high_u8(eV))),
                    vmovl_u8(vget_high_u8(lV))));
            }
#elif defined(SEARCHANIM_SSE2)
            for (; i + 16U <= rowStride; i += 16U) {
                const __m128i sLo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(colSums + i));
                const __m128i sHi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(colSums + i + 8));
                // Exact ((uint32_t)s * inv + 32768) >> 16 = mulhi(s, inv) + (mullo(s, inv) >> 15).
                const __m128i qLo = _mm_add_epi16(_mm_mulhi_epu16(sLo, vInv),
                    _mm_srli_epi16(_mm_mullo_epi16(sLo, vInv), 15));
                const __m128i qHi = _mm_add_epi16(_mm_mulhi_epu16(sHi, vInv),
                    _mm_srli_epi16(_mm_mullo_epi16(sHi, vInv), 15));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_packus_epi16(qLo, qHi));
                const __m128i eV = _mm_loadu_si128(reinterpret_cast<const __m128i*>(enter + i));
                const __m128i lV = _mm_loadu_si128(reinterpret_cast<const __m128i*>(leave + i));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(colSums + i),
                    _mm_sub_epi16(_mm_add_epi16(sLo, _mm_unpacklo_epi8(eV, vZero)),
                        _mm_unpacklo_epi8(lV, vZero)));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(colSums + i + 8),
                    _mm_sub_epi16(_mm_add_epi16(sHi, _mm_unpackhi_epi8(eV, vZero)),
                        _mm_unpackhi_epi8(lV, vZero)));
            }
#endif
            for (; i < rowStride; ++i) {
                const uint32_t s = colSums[i];
                out[i] = static_cast<uint8_t>((s * inv + 32768U) >> 16U);
                colSums[i] = static_cast<uint16_t>(s + enter[i] - leave[i]);
            }
        }
    };

    for (int pass = 0; pass < 3; ++pass) {
        blurHorizontal(pixels, scratch);
        blurVertical(scratch, pixels);
    }
}

// Resamples a premultiplied BGRA8 image (`srcW` x `srcH`) into a scaled canvas
// (`dstW` x `dstH`) about the centre using bilinear filtering.
inline void TransformPremulBgra(const uint8_t* src, int srcW, int srcH, float scaleX, float scaleY,
    uint8_t* dst, int dstW, int dstH) noexcept {
    if (src == nullptr || dst == nullptr || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
        return;
    }
    const size_t dstStride = static_cast<size_t>(dstW) * 4U;
    if (scaleX <= 0.01F || scaleY <= 0.01F) {
        std::memset(dst, 0, static_cast<size_t>(dstH) * dstStride);
        return;
    }

    const float dstCx = 0.5F * static_cast<float>(dstW);
    const float dstCy = 0.5F * static_cast<float>(dstH);
    const float srcCx = 0.5F * static_cast<float>(srcW);
    const float srcCy = 0.5F * static_cast<float>(srcH);
    const float invSx = 1.0F / scaleX;
    const float invSy = 1.0F / scaleY;

    const int xStart = std::max(0, static_cast<int>(std::floor(dstCx - srcCx * scaleX - 1.0F)));
    const int xEnd = std::min(dstW, static_cast<int>(std::ceil(dstCx + srcCx * scaleX + 1.0F)));
    const int yStart = std::max(0, static_cast<int>(std::floor(dstCy - srcCy * scaleY - 1.0F)));
    const int yEnd = std::min(dstH, static_cast<int>(std::ceil(dstCy + srcCy * scaleY + 1.0F)));
    if (xStart >= xEnd || yStart >= yEnd) {
        std::memset(dst, 0, static_cast<size_t>(dstH) * dstStride);
        return;
    }

    // Zero only the top and bottom empty border bands; active rows zero only their left/right margins.
    if (yStart > 0) {
        std::memset(dst, 0, static_cast<size_t>(yStart) * dstStride);
    }
    if (yEnd < dstH) {
        std::memset(dst + static_cast<size_t>(yEnd) * dstStride, 0,
            static_cast<size_t>(dstH - yEnd) * dstStride);
    }

    struct Tap {
        int i0;
        uint16_t w0;
        uint16_t w1;
    };
    Tap xTaps[4096];
    const int spanW = std::min(xEnd - xStart, static_cast<int>(sizeof(xTaps) / sizeof(xTaps[0])));
    int innerStart = spanW;
    int innerEnd = 0;
    for (int i = 0; i < spanW; ++i) {
        const float u = (static_cast<float>(xStart + i) + 0.5F - dstCx) * invSx + srcCx - 0.5F;
        const float fu = std::floor(u);
        const int x0 = static_cast<int>(fu);
        const uint16_t wx = static_cast<uint16_t>(std::lround((u - fu) * 256.0F));
        xTaps[i] = {x0, static_cast<uint16_t>(256U - wx), wx};
        if (x0 >= 0 && x0 + 1 < srcW) {
            if (i < innerStart) {
                innerStart = i;
            }
            innerEnd = i + 1;
        }
    }
    if (innerStart > innerEnd) {
        innerStart = 0;
        innerEnd = 0;
    }

    const size_t srcStride = static_cast<size_t>(srcW) * 4U;
    const size_t leftMarginBytes = static_cast<size_t>(xStart) * 4U;
    const int rightMarginStart = xStart + spanW;
    const size_t rightMarginBytes =
        rightMarginStart < dstW ? static_cast<size_t>(dstW - rightMarginStart) * 4U : 0U;
    static constexpr uint8_t kZero[4] = {0, 0, 0, 0};

    // L1-resident vertically-blended row buffer: vertical lerp runs once per
    // source pixel (16-byte SIMD), then horizontal lerp reads a single 16-byte
    // pair from L1 cache per output pixel (~2x fewer loads and multiplies, bit-exact).
    constexpr size_t kStackVRowElems = 2048U * 4U;
    uint16_t stackVRow[kStackVRowElems];
    uint16_t* vRow = stackVRow;
    if (srcStride > kStackVRowElems) {
        thread_local std::vector<uint16_t> heapVRow;
        if (heapVRow.size() < srcStride) {
            heapVRow.resize(srcStride);
        }
        vRow = heapVRow.data();
    }

    auto blendBorderSpan = [&](int begin, int end, const uint8_t* row0, const uint8_t* row1,
                               uint32_t wy0, uint32_t wy1, uint8_t* dstRow) noexcept {
        for (int i = begin; i < end; ++i) {
            const Tap& tap = xTaps[i];
            uint8_t* out = dstRow + static_cast<size_t>(i) * 4U;
            const int i1 = tap.i0 + 1;
            if (i1 < 0 || tap.i0 >= srcW) {
                std::memset(out, 0, 4);
                continue;
            }
            const uint8_t* p00 = (row0 != nullptr && tap.i0 >= 0 && tap.i0 < srcW)
                ? row0 + static_cast<size_t>(tap.i0) * 4U : kZero;
            const uint8_t* p10 = (row0 != nullptr && i1 >= 0 && i1 < srcW)
                ? row0 + static_cast<size_t>(i1) * 4U : kZero;
            const uint8_t* p01 = (row1 != nullptr && tap.i0 >= 0 && tap.i0 < srcW)
                ? row1 + static_cast<size_t>(tap.i0) * 4U : kZero;
            const uint8_t* p11 = (row1 != nullptr && i1 >= 0 && i1 < srcW)
                ? row1 + static_cast<size_t>(i1) * 4U : kZero;
            const uint32_t w00 = static_cast<uint32_t>(tap.w0) * wy0;
            const uint32_t w10 = static_cast<uint32_t>(tap.w1) * wy0;
            const uint32_t w01 = static_cast<uint32_t>(tap.w0) * wy1;
            const uint32_t w11 = static_cast<uint32_t>(tap.w1) * wy1;
            for (int c = 0; c < 4; ++c) {
                out[c] = static_cast<uint8_t>(
                    (p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11 + 32768U) >> 16U);
            }
        }
    };

    for (int dy = yStart; dy < yEnd; ++dy) {
        uint8_t* fullRow = dst + static_cast<size_t>(dy) * dstStride;
        const float v = (static_cast<float>(dy) + 0.5F - dstCy) * invSy + srcCy - 0.5F;
        const float fv = std::floor(v);
        const int y0 = static_cast<int>(fv);
        const int y1 = y0 + 1;
        if (y1 < 0 || y0 >= srcH) {
            std::memset(fullRow, 0, dstStride);
            continue;
        }
        if (leftMarginBytes > 0) {
            std::memset(fullRow, 0, leftMarginBytes);
        }
        if (rightMarginBytes > 0) {
            std::memset(fullRow + static_cast<size_t>(rightMarginStart) * 4U, 0, rightMarginBytes);
        }
        const uint32_t wy1 = static_cast<uint32_t>(std::lround((v - fv) * 256.0F));
        const uint32_t wy0 = 256U - wy1;
        uint8_t* dstRow = fullRow + leftMarginBytes;

        if (y0 >= 0 && y1 < srcH) {
            const uint8_t* row0 = src + static_cast<size_t>(y0) * srcStride;
            const uint8_t* row1 = row0 + srcStride;
            blendBorderSpan(0, innerStart, row0, row1, wy0, wy1, dstRow);

            // Step 1: vertical blend row0 & row1 into L1-resident vRow (max 255*256 = 65280 <= 65535).
            if (innerEnd > innerStart) {
                const size_t xMinElem = static_cast<size_t>(xTaps[innerStart].i0) * 4U;
                const size_t xMaxElem = static_cast<size_t>(xTaps[innerEnd - 1].i0 + 2) * 4U;
                size_t k = xMinElem;
#if defined(SEARCHANIM_NEON)
                const uint16_t wy0_16 = static_cast<uint16_t>(wy0);
                const uint16_t wy1_16 = static_cast<uint16_t>(wy1);
                for (; k + 16U <= xMaxElem; k += 16U) {
                    const uint8x16_t r0v = vld1q_u8(row0 + k);
                    const uint8x16_t r1v = vld1q_u8(row1 + k);
                    vst1q_u16(vRow + k,
                        vmlaq_n_u16(vmulq_n_u16(vmovl_u8(vget_low_u8(r0v)), wy0_16),
                            vmovl_u8(vget_low_u8(r1v)), wy1_16));
                    vst1q_u16(vRow + k + 8,
                        vmlaq_n_u16(vmulq_n_u16(vmovl_u8(vget_high_u8(r0v)), wy0_16),
                            vmovl_u8(vget_high_u8(r1v)), wy1_16));
                }
#elif defined(SEARCHANIM_SSE2)
                const __m128i vZero = _mm_setzero_si128();
                const __m128i vWy0 = _mm_set1_epi16(static_cast<short>(wy0));
                const __m128i vWy1 = _mm_set1_epi16(static_cast<short>(wy1));
                for (; k + 16U <= xMaxElem; k += 16U) {
                    const __m128i r0v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row0 + k));
                    const __m128i r1v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row1 + k));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(vRow + k),
                        _mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(r0v, vZero), vWy0),
                            _mm_mullo_epi16(_mm_unpacklo_epi8(r1v, vZero), vWy1)));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(vRow + k + 8),
                        _mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(r0v, vZero), vWy0),
                            _mm_mullo_epi16(_mm_unpackhi_epi8(r1v, vZero), vWy1)));
                }
#endif
                for (; k < xMaxElem; ++k) {
                    vRow[k] = static_cast<uint16_t>(row0[k] * wy0 + row1[k] * wy1);
                }

                // Step 2: horizontal blend from L1-resident vRow (1 load + 2 muls per pixel).
                int i = innerStart;
#if defined(SEARCHANIM_NEON)
                for (; i + 3 < innerEnd; i += 4) {
                    const Tap& t0 = xTaps[i];
                    const Tap& t1 = xTaps[i + 1];
                    const Tap& t2 = xTaps[i + 2];
                    const Tap& t3 = xTaps[i + 3];
                    const uint16x8_t p0 = vld1q_u16(vRow + static_cast<size_t>(t0.i0) * 4U);
                    const uint16x8_t p1 = vld1q_u16(vRow + static_cast<size_t>(t1.i0) * 4U);
                    const uint16x8_t p2 = vld1q_u16(vRow + static_cast<size_t>(t2.i0) * 4U);
                    const uint16x8_t p3 = vld1q_u16(vRow + static_cast<size_t>(t3.i0) * 4U);
                    const uint16x4_t q0 = vrshrn_n_u32(
                        vmlal_n_u16(vmull_n_u16(vget_low_u16(p0), t0.w0), vget_high_u16(p0), t0.w1), 16);
                    const uint16x4_t q1 = vrshrn_n_u32(
                        vmlal_n_u16(vmull_n_u16(vget_low_u16(p1), t1.w0), vget_high_u16(p1), t1.w1), 16);
                    const uint16x4_t q2 = vrshrn_n_u32(
                        vmlal_n_u16(vmull_n_u16(vget_low_u16(p2), t2.w0), vget_high_u16(p2), t2.w1), 16);
                    const uint16x4_t q3 = vrshrn_n_u32(
                        vmlal_n_u16(vmull_n_u16(vget_low_u16(p3), t3.w0), vget_high_u16(p3), t3.w1), 16);
                    vst1q_u8(dstRow + static_cast<size_t>(i) * 4U,
                        vcombine_u8(vmovn_u16(vcombine_u16(q0, q1)), vmovn_u16(vcombine_u16(q2, q3))));
                }
#elif defined(SEARCHANIM_SSE2)
                const __m128i vHalf = _mm_set1_epi32(32768);
                for (; i < innerEnd; ++i) {
                    const Tap& tap = xTaps[i];
                    const __m128i p = _mm_loadu_si128(
                        reinterpret_cast<const __m128i*>(vRow + static_cast<size_t>(tap.i0) * 4U));
                    const __m128i pHi = _mm_srli_si128(p, 8);
                    const __m128i vWx0 = _mm_set1_epi16(static_cast<short>(tap.w0));
                    const __m128i vWx1 = _mm_set1_epi16(static_cast<short>(tap.w1));
                    const __m128i m0 = _mm_unpacklo_epi16(_mm_mullo_epi16(p, vWx0), _mm_mulhi_epu16(p, vWx0));
                    const __m128i m1 = _mm_unpacklo_epi16(_mm_mullo_epi16(pHi, vWx1), _mm_mulhi_epu16(pHi, vWx1));
                    const __m128i acc = _mm_srli_epi32(_mm_add_epi32(_mm_add_epi32(m0, m1), vHalf), 16);
                    const __m128i packed = _mm_packus_epi16(_mm_packs_epi32(acc, acc), vZero);
                    const uint32_t px = static_cast<uint32_t>(_mm_cvtsi128_si32(packed));
                    std::memcpy(dstRow + static_cast<size_t>(i) * 4U, &px, 4);
                }
#endif
                for (; i < innerEnd; ++i) {
                    const Tap& tap = xTaps[i];
                    const uint16_t* p = vRow + static_cast<size_t>(tap.i0) * 4U;
                    const uint32_t wx0 = tap.w0;
                    const uint32_t wx1 = tap.w1;
                    uint8_t* out = dstRow + static_cast<size_t>(i) * 4U;
                    for (int c = 0; c < 4; ++c) {
                        out[c] = static_cast<uint8_t>((p[c] * wx0 + p[c + 4] * wx1 + 32768U) >> 16U);
                    }
                }
            }
            blendBorderSpan(innerEnd, spanW, row0, row1, wy0, wy1, dstRow);
        } else {
            const uint8_t* row0 = (y0 >= 0 && y0 < srcH) ? src + static_cast<size_t>(y0) * srcStride : nullptr;
            const uint8_t* row1 = (y1 >= 0 && y1 < srcH) ? src + static_cast<size_t>(y1) * srcStride : nullptr;
            blendBorderSpan(0, spanW, row0, row1, wy0, wy1, dstRow);
        }
    }
}

}  // namespace searchanim
