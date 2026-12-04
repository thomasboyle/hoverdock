#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#if defined(__ARM_NEON) || defined(_M_ARM64)
#include <arm_neon.h>
#define DOCK_AUDIO_SIMD_NEON 1
#elif defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define DOCK_AUDIO_SIMD_SSE2 1
#endif

#if defined(_WIN32) && !defined(DOCK_AUDIO_POLICY_NO_WIN32)
#pragma warning(push)
#pragma warning(disable : 4061 4100 4265 4365 4371 4458 4464 4619 4668 4986 5026 5027 5204 5220 5246)
#include <Windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <devicetopology.h>
#include <endpointvolume.h>
#pragma warning(pop)
#endif

namespace audio_policy {

inline constexpr size_t kMaxAudioChannels = 8;
inline constexpr float kBluetoothBalanceTolerance = 0.002F;
inline constexpr float kWiredBalancedTolerance = 0.015F;

enum class BtAudioProfile : uint8_t {
    None = 0,
    A2dpStereo = 1,
    HandsFree = 2,
};

[[nodiscard]] constexpr wchar_t AsciiLower(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
}

inline constexpr std::array<int8_t, 128> kHexLut = []() constexpr {
    std::array<int8_t, 128> t{};
    for (int i = 0; i < 128; ++i) {
        t[static_cast<size_t>(i)] = -1;
    }
    for (int i = 0; i < 10; ++i) {
        t[static_cast<size_t>('0' + i)] = static_cast<int8_t>(i);
    }
    for (int i = 0; i < 6; ++i) {
        t[static_cast<size_t>('a' + i)] = static_cast<int8_t>(10 + i);
        t[static_cast<size_t>('A' + i)] = static_cast<int8_t>(10 + i);
    }
    return t;
}();

[[nodiscard]] constexpr int FastHexNibble(wchar_t ch) noexcept {
    const unsigned u = static_cast<unsigned>(ch);
    return u < 128u ? static_cast<int>(kHexLut[u]) : -1;
}

[[nodiscard]] inline bool StartsWithAsciiLower(
    const wchar_t* data, size_t remaining, std::wstring_view lowerNeedle) noexcept {
    if (remaining < lowerNeedle.size()) {
        return false;
    }
    for (size_t i = 0; i < lowerNeedle.size(); ++i) {
        if (AsciiLower(data[i]) != lowerNeedle[i]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool ContainsInsensitive(std::wstring_view haystack,
    std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (needle.size() > haystack.size()) {
        return false;
    }
    const wchar_t firstLower = AsciiLower(needle[0]);
    const size_t last = haystack.size() - needle.size();
    const wchar_t* data = haystack.data();
    for (size_t start = 0; start <= last; ++start) {
        if (AsciiLower(data[start]) != firstLower) {
            continue;
        }
        bool match = true;
        for (size_t index = 1; index < needle.size(); ++index) {
            if (AsciiLower(data[start + index]) != AsciiLower(needle[index])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

// SIMD-accelerated scan for the next index in [start, end) where
// (data[i] | 0x20) == c0 && (data[i + 1] | 0x20) == c1.
// Caller must guarantee end + 1 <= buffer_size so data[end] is readable.
[[nodiscard]] inline size_t FindLowerPairFast(const wchar_t* data, size_t start,
    size_t end, unsigned c0, unsigned c1) noexcept {
    size_t i = start;
#if defined(DOCK_AUDIO_SIMD_NEON)
    if constexpr (sizeof(wchar_t) == 4) {
        const uint32x4_t vCase = vdupq_n_u32(0x20u);
        const uint32x4_t vC0 = vdupq_n_u32(c0);
        const uint32x4_t vC1 = vdupq_n_u32(c1);
        if (i + 16 <= end) {
            uint32x4_t a0 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i)), vCase);
            for (; i + 16 <= end; i += 16) {
                const uint32x4_t a1 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 4)), vCase);
                const uint32x4_t a2 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 8)), vCase);
                const uint32x4_t a3 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 12)), vCase);
                const uint32x4_t a4 = (i + 20 <= end)
                    ? vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 16)), vCase)
                    : vdupq_n_u32(static_cast<uint32_t>(data[i + 16]) | 0x20u);
                const uint32x4_t m0 = vandq_u32(vceqq_u32(a0, vC0), vceqq_u32(vextq_u32(a0, a1, 1), vC1));
                const uint32x4_t m1 = vandq_u32(vceqq_u32(a1, vC0), vceqq_u32(vextq_u32(a1, a2, 1), vC1));
                const uint32x4_t m2 = vandq_u32(vceqq_u32(a2, vC0), vceqq_u32(vextq_u32(a2, a3, 1), vC1));
                const uint32x4_t m3 = vandq_u32(vceqq_u32(a3, vC0), vceqq_u32(vextq_u32(a3, a4, 1), vC1));
                const uint32x4_t any = vorrq_u32(vorrq_u32(m0, m1), vorrq_u32(m2, m3));
                if (vmaxvq_u32(any) != 0u) {
                    for (size_t k = 0; k < 16; ++k) {
                        if ((static_cast<unsigned>(data[i + k]) | 0x20u) == c0 &&
                            (static_cast<unsigned>(data[i + k + 1]) | 0x20u) == c1) {
                            return i + k;
                        }
                    }
                }
                a0 = a4;
            }
        }
        for (; i + 4 <= end; i += 4) {
            const uint32x4_t d0 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i)), vCase);
            const uint32x4_t d1 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 1)), vCase);
            if (vmaxvq_u32(vandq_u32(vceqq_u32(d0, vC0), vceqq_u32(d1, vC1))) != 0u) {
                for (size_t k = 0; k < 4; ++k) {
                    if ((static_cast<unsigned>(data[i + k]) | 0x20u) == c0 &&
                        (static_cast<unsigned>(data[i + k + 1]) | 0x20u) == c1) {
                        return i + k;
                    }
                }
            }
        }
    } else if constexpr (sizeof(wchar_t) == 2) {
        const uint16x8_t vCase = vdupq_n_u16(0x20u);
        const uint16x8_t vC0 = vdupq_n_u16(static_cast<uint16_t>(c0));
        const uint16x8_t vC1 = vdupq_n_u16(static_cast<uint16_t>(c1));
        for (; i + 16 <= end; i += 16) {
            const uint16x8_t a0 = vorrq_u16(vld1q_u16(reinterpret_cast<const uint16_t*>(data + i)), vCase);
            const uint16x8_t a1 = vorrq_u16(vld1q_u16(reinterpret_cast<const uint16_t*>(data + i + 8)), vCase);
            const uint16x8_t a2 = vdupq_n_u16(static_cast<uint16_t>(static_cast<unsigned>(data[i + 16]) | 0x20u));
            const uint16x8_t m0 = vandq_u16(vceqq_u16(a0, vC0), vceqq_u16(vextq_u16(a0, a1, 1), vC1));
            const uint16x8_t m1 = vandq_u16(vceqq_u16(a1, vC0), vceqq_u16(vextq_u16(a1, a2, 1), vC1));
            if (vmaxvq_u16(vorrq_u16(m0, m1)) != 0u) {
                for (size_t k = 0; k < 16; ++k) {
                    if ((static_cast<unsigned>(data[i + k]) | 0x20u) == c0 &&
                        (static_cast<unsigned>(data[i + k + 1]) | 0x20u) == c1) {
                        return i + k;
                    }
                }
            }
        }
    }
#elif defined(DOCK_AUDIO_SIMD_SSE2)
    if constexpr (sizeof(wchar_t) == 2) {
        const __m128i vCase = _mm_set1_epi16(0x20);
        const __m128i vC0 = _mm_set1_epi16(static_cast<short>(c0));
        const __m128i vC1 = _mm_set1_epi16(static_cast<short>(c1));
        for (; i + 16 <= end; i += 16) {
            const __m128i d0 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i)), vCase);
            const __m128i d1 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 1)), vCase);
            const __m128i d2 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 8)), vCase);
            const __m128i d3 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 9)), vCase);
            const __m128i m0 = _mm_and_si128(_mm_cmpeq_epi16(d0, vC0), _mm_cmpeq_epi16(d1, vC1));
            const __m128i m1 = _mm_and_si128(_mm_cmpeq_epi16(d2, vC0), _mm_cmpeq_epi16(d3, vC1));
            if (_mm_movemask_epi8(_mm_or_si128(m0, m1)) != 0) {
                for (size_t k = 0; k < 16; ++k) {
                    if ((static_cast<unsigned>(data[i + k]) | 0x20u) == c0 &&
                        (static_cast<unsigned>(data[i + k + 1]) | 0x20u) == c1) {
                        return i + k;
                    }
                }
            }
        }
        for (; i + 8 <= end; i += 8) {
            const __m128i d0 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i)), vCase);
            const __m128i d1 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 1)), vCase);
            if (_mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi16(d0, vC0), _mm_cmpeq_epi16(d1, vC1))) != 0) {
                for (size_t k = 0; k < 8; ++k) {
                    if ((static_cast<unsigned>(data[i + k]) | 0x20u) == c0 &&
                        (static_cast<unsigned>(data[i + k + 1]) | 0x20u) == c1) {
                        return i + k;
                    }
                }
            }
        }
    }
#endif
    for (; i < end; ++i) {
        if ((static_cast<unsigned>(data[i]) | 0x20u) == c0 &&
            (static_cast<unsigned>(data[i + 1]) | 0x20u) == c1) {
            return i;
        }
    }
    return end;
}

// SIMD-accelerated scan for next 'b' followed by 't' or 'l' (matches every
// Bluetooth connector prefix: btha2dp, bthhfenum, bthenum, bthle, bluetoothdevice_).
[[nodiscard]] inline size_t FindBtPrefixFast(const wchar_t* data, size_t start, size_t end) noexcept {
    size_t i = start;
#if defined(DOCK_AUDIO_SIMD_NEON)
    if constexpr (sizeof(wchar_t) == 4) {
        const uint32x4_t vCase = vdupq_n_u32(0x20u);
        const uint32x4_t vB = vdupq_n_u32(static_cast<uint32_t>(L'b'));
        const uint32x4_t vT = vdupq_n_u32(static_cast<uint32_t>(L't'));
        const uint32x4_t vL = vdupq_n_u32(static_cast<uint32_t>(L'l'));
        if (i + 16 <= end) {
            uint32x4_t a0 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i)), vCase);
            for (; i + 16 <= end; i += 16) {
                const uint32x4_t a1 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 4)), vCase);
                const uint32x4_t a2 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 8)), vCase);
                const uint32x4_t a3 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 12)), vCase);
                const uint32x4_t a4 = (i + 20 <= end)
                    ? vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 16)), vCase)
                    : vdupq_n_u32(static_cast<uint32_t>(data[i + 16]) | 0x20u);
                const uint32x4_t n0 = vextq_u32(a0, a1, 1);
                const uint32x4_t n1 = vextq_u32(a1, a2, 1);
                const uint32x4_t n2 = vextq_u32(a2, a3, 1);
                const uint32x4_t n3 = vextq_u32(a3, a4, 1);
                const uint32x4_t m0 = vandq_u32(vceqq_u32(a0, vB), vorrq_u32(vceqq_u32(n0, vT), vceqq_u32(n0, vL)));
                const uint32x4_t m1 = vandq_u32(vceqq_u32(a1, vB), vorrq_u32(vceqq_u32(n1, vT), vceqq_u32(n1, vL)));
                const uint32x4_t m2 = vandq_u32(vceqq_u32(a2, vB), vorrq_u32(vceqq_u32(n2, vT), vceqq_u32(n2, vL)));
                const uint32x4_t m3 = vandq_u32(vceqq_u32(a3, vB), vorrq_u32(vceqq_u32(n3, vT), vceqq_u32(n3, vL)));
                if (vmaxvq_u32(vorrq_u32(vorrq_u32(m0, m1), vorrq_u32(m2, m3))) != 0u) {
                    for (size_t k = 0; k < 16; ++k) {
                        const unsigned a = static_cast<unsigned>(data[i + k]) | 0x20u;
                        const unsigned b = static_cast<unsigned>(data[i + k + 1]) | 0x20u;
                        if (a == static_cast<unsigned>(L'b') &&
                            (b == static_cast<unsigned>(L't') || b == static_cast<unsigned>(L'l'))) {
                            return i + k;
                        }
                    }
                }
                a0 = a4;
            }
        }
        for (; i + 4 <= end; i += 4) {
            const uint32x4_t d0 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i)), vCase);
            const uint32x4_t d1 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 1)), vCase);
            if (vmaxvq_u32(vandq_u32(vceqq_u32(d0, vB), vorrq_u32(vceqq_u32(d1, vT), vceqq_u32(d1, vL)))) != 0u) {
                for (size_t k = 0; k < 4; ++k) {
                    const unsigned a = static_cast<unsigned>(data[i + k]) | 0x20u;
                    const unsigned b = static_cast<unsigned>(data[i + k + 1]) | 0x20u;
                    if (a == static_cast<unsigned>(L'b') &&
                        (b == static_cast<unsigned>(L't') || b == static_cast<unsigned>(L'l'))) {
                        return i + k;
                    }
                }
            }
        }
    } else if constexpr (sizeof(wchar_t) == 2) {
        const uint16x8_t vCase = vdupq_n_u16(0x20u);
        const uint16x8_t vB = vdupq_n_u16(static_cast<uint16_t>(L'b'));
        const uint16x8_t vT = vdupq_n_u16(static_cast<uint16_t>(L't'));
        const uint16x8_t vL = vdupq_n_u16(static_cast<uint16_t>(L'l'));
        for (; i + 16 <= end; i += 16) {
            const uint16x8_t a0 = vorrq_u16(vld1q_u16(reinterpret_cast<const uint16_t*>(data + i)), vCase);
            const uint16x8_t a1 = vorrq_u16(vld1q_u16(reinterpret_cast<const uint16_t*>(data + i + 8)), vCase);
            const uint16x8_t a2 = vdupq_n_u16(static_cast<uint16_t>(static_cast<unsigned>(data[i + 16]) | 0x20u));
            const uint16x8_t n0 = vextq_u16(a0, a1, 1);
            const uint16x8_t n1 = vextq_u16(a1, a2, 1);
            const uint16x8_t m0 = vandq_u16(vceqq_u16(a0, vB), vorrq_u16(vceqq_u16(n0, vT), vceqq_u16(n0, vL)));
            const uint16x8_t m1 = vandq_u16(vceqq_u16(a1, vB), vorrq_u16(vceqq_u16(n1, vT), vceqq_u16(n1, vL)));
            if (vmaxvq_u16(vorrq_u16(m0, m1)) != 0u) {
                for (size_t k = 0; k < 16; ++k) {
                    const unsigned a = static_cast<unsigned>(data[i + k]) | 0x20u;
                    const unsigned b = static_cast<unsigned>(data[i + k + 1]) | 0x20u;
                    if (a == static_cast<unsigned>(L'b') &&
                        (b == static_cast<unsigned>(L't') || b == static_cast<unsigned>(L'l'))) {
                        return i + k;
                    }
                }
            }
        }
    }
#elif defined(DOCK_AUDIO_SIMD_SSE2)
    if constexpr (sizeof(wchar_t) == 2) {
        const __m128i vCase = _mm_set1_epi16(0x20);
        const __m128i vB = _mm_set1_epi16(static_cast<short>(L'b'));
        const __m128i vT = _mm_set1_epi16(static_cast<short>(L't'));
        const __m128i vL = _mm_set1_epi16(static_cast<short>(L'l'));
        for (; i + 16 <= end; i += 16) {
            const __m128i d0 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i)), vCase);
            const __m128i d1 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 1)), vCase);
            const __m128i d2 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 8)), vCase);
            const __m128i d3 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 9)), vCase);
            const __m128i m0 = _mm_and_si128(_mm_cmpeq_epi16(d0, vB),
                _mm_or_si128(_mm_cmpeq_epi16(d1, vT), _mm_cmpeq_epi16(d1, vL)));
            const __m128i m1 = _mm_and_si128(_mm_cmpeq_epi16(d2, vB),
                _mm_or_si128(_mm_cmpeq_epi16(d3, vT), _mm_cmpeq_epi16(d3, vL)));
            if (_mm_movemask_epi8(_mm_or_si128(m0, m1)) != 0) {
                for (size_t k = 0; k < 16; ++k) {
                    const unsigned a = static_cast<unsigned>(data[i + k]) | 0x20u;
                    const unsigned b = static_cast<unsigned>(data[i + k + 1]) | 0x20u;
                    if (a == static_cast<unsigned>(L'b') &&
                        (b == static_cast<unsigned>(L't') || b == static_cast<unsigned>(L'l'))) {
                        return i + k;
                    }
                }
            }
        }
        for (; i + 8 <= end; i += 8) {
            const __m128i d0 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i)), vCase);
            const __m128i d1 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 1)), vCase);
            const __m128i both = _mm_and_si128(_mm_cmpeq_epi16(d0, vB),
                _mm_or_si128(_mm_cmpeq_epi16(d1, vT), _mm_cmpeq_epi16(d1, vL)));
            if (_mm_movemask_epi8(both) != 0) {
                for (size_t k = 0; k < 8; ++k) {
                    const unsigned a = static_cast<unsigned>(data[i + k]) | 0x20u;
                    const unsigned b = static_cast<unsigned>(data[i + k + 1]) | 0x20u;
                    if (a == static_cast<unsigned>(L'b') &&
                        (b == static_cast<unsigned>(L't') || b == static_cast<unsigned>(L'l'))) {
                        return i + k;
                    }
                }
            }
        }
    }
#endif
    for (; i < end; ++i) {
        const unsigned a = static_cast<unsigned>(data[i]) | 0x20u;
        const unsigned b = static_cast<unsigned>(data[i + 1]) | 0x20u;
        if (a == static_cast<unsigned>(L'b') &&
            (b == static_cast<unsigned>(L't') || b == static_cast<unsigned>(L'l'))) {
            return i;
        }
    }
    return end;
}

// SIMD-accelerated scan on confirmed Bluetooth render endpoints for any HFP
// indicator: ('h','f') for bthhfenum/bthhfpaudio, ('1','e')/('0','8') for
// 0000111e/00001108, or ('h','a') for handsfree/hands-free (zero false hits
// on btha2dp / 0000110b).
[[nodiscard]] inline bool HasHfpIndicatorFast(const wchar_t* data, size_t len) noexcept {
    if (len < 8) {
        return false;
    }
    const size_t scanEnd = len - 1;
    size_t i = 0;
    const auto checkHit = [&](size_t pos) noexcept -> bool {
        const size_t rem = len - pos;
        const wchar_t lc = AsciiLower(data[pos]);
        if (lc == L'h') {
            const wchar_t n1 = AsciiLower(data[pos + 1]);
            if (n1 == L'f' && pos >= 3 && rem >= 6 &&
                AsciiLower(data[pos - 3]) == L'b' && AsciiLower(data[pos - 2]) == L't' &&
                AsciiLower(data[pos - 1]) == L'h' &&
                (StartsWithAsciiLower(data + pos + 2, rem - 2, L"enum") ||
                    StartsWithAsciiLower(data + pos + 2, rem - 2, L"paudio"))) {
                return true;
            }
            if (n1 == L'a' && rem >= 9 && StartsWithAsciiLower(data + pos + 1, rem - 1, L"ands") &&
                (StartsWithAsciiLower(data + pos + 5, rem - 5, L"free") ||
                    StartsWithAsciiLower(data + pos + 5, rem - 5, L"-free"))) {
                return true;
            }
        } else if ((lc == L'1' && AsciiLower(data[pos + 1]) == L'e') ||
            (lc == L'0' && data[pos + 1] == L'8')) {
            if (pos >= 6 && data[pos - 6] == L'0' && data[pos - 5] == L'0' &&
                data[pos - 4] == L'0' && data[pos - 3] == L'0' &&
                data[pos - 2] == L'1' && data[pos - 1] == L'1') {
                return true;
            }
        }
        return false;
    };
#if defined(DOCK_AUDIO_SIMD_NEON)
    if constexpr (sizeof(wchar_t) == 4) {
        const uint32x4_t vCase = vdupq_n_u32(0x20u);
        const uint32x4_t vH = vdupq_n_u32(static_cast<uint32_t>(L'h'));
        const uint32x4_t vF = vdupq_n_u32(static_cast<uint32_t>(L'f'));
        const uint32x4_t vA = vdupq_n_u32(static_cast<uint32_t>(L'a'));
        const uint32x4_t v1 = vdupq_n_u32(static_cast<uint32_t>(L'1'));
        const uint32x4_t vE = vdupq_n_u32(static_cast<uint32_t>(L'e'));
        const uint32x4_t v0 = vdupq_n_u32(static_cast<uint32_t>(L'0'));
        const uint32x4_t v8 = vdupq_n_u32(static_cast<uint32_t>(L'8'));
        if (i + 16 <= scanEnd) {
            uint32x4_t a0 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i)), vCase);
            for (; i + 16 <= scanEnd; i += 16) {
                const uint32x4_t a1 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 4)), vCase);
                const uint32x4_t a2 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 8)), vCase);
                const uint32x4_t a3 = vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 12)), vCase);
                const uint32x4_t a4 = (i + 20 <= scanEnd)
                    ? vorrq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(data + i + 16)), vCase)
                    : vdupq_n_u32(static_cast<uint32_t>(data[i + 16]) | 0x20u);
                const auto laneHit = [&](uint32x4_t x, uint32x4_t y) noexcept {
                    const uint32x4_t hHit = vandq_u32(vceqq_u32(x, vH), vorrq_u32(vceqq_u32(y, vF), vceqq_u32(y, vA)));
                    const uint32x4_t uHit = vorrq_u32(
                        vandq_u32(vceqq_u32(x, v1), vceqq_u32(y, vE)),
                        vandq_u32(vceqq_u32(x, v0), vceqq_u32(y, v8)));
                    return vorrq_u32(hHit, uHit);
                };
                const uint32x4_t any = vorrq_u32(
                    vorrq_u32(laneHit(a0, vextq_u32(a0, a1, 1)), laneHit(a1, vextq_u32(a1, a2, 1))),
                    vorrq_u32(laneHit(a2, vextq_u32(a2, a3, 1)), laneHit(a3, vextq_u32(a3, a4, 1))));
                if (vmaxvq_u32(any) != 0u) {
                    for (size_t k = 0; k < 16; ++k) {
                        if (checkHit(i + k)) {
                            return true;
                        }
                    }
                }
                a0 = a4;
            }
        }
    }
#elif defined(DOCK_AUDIO_SIMD_SSE2)
    if constexpr (sizeof(wchar_t) == 2) {
        const __m128i vCase = _mm_set1_epi16(0x20);
        const __m128i vH = _mm_set1_epi16(static_cast<short>(L'h'));
        const __m128i vF = _mm_set1_epi16(static_cast<short>(L'f'));
        const __m128i vA = _mm_set1_epi16(static_cast<short>(L'a'));
        const __m128i v1 = _mm_set1_epi16(static_cast<short>(L'1'));
        const __m128i vE = _mm_set1_epi16(static_cast<short>(L'e'));
        const __m128i v0 = _mm_set1_epi16(static_cast<short>(L'0'));
        const __m128i v8 = _mm_set1_epi16(static_cast<short>(L'8'));
        for (; i + 8 <= scanEnd; i += 8) {
            const __m128i x = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i)), vCase);
            const __m128i y = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 1)), vCase);
            const __m128i hHit = _mm_and_si128(_mm_cmpeq_epi16(x, vH),
                _mm_or_si128(_mm_cmpeq_epi16(y, vF), _mm_cmpeq_epi16(y, vA)));
            const __m128i uHit = _mm_or_si128(
                _mm_and_si128(_mm_cmpeq_epi16(x, v1), _mm_cmpeq_epi16(y, vE)),
                _mm_and_si128(_mm_cmpeq_epi16(x, v0), _mm_cmpeq_epi16(y, v8)));
            if (_mm_movemask_epi8(_mm_or_si128(hHit, uHit)) != 0) {
                for (size_t k = 0; k < 8; ++k) {
                    if (checkHit(i + k)) {
                        return true;
                    }
                }
            }
        }
    }
#endif
    for (; i < scanEnd; ++i) {
        if (checkHit(i)) {
            return true;
        }
    }
    return false;
}

// Single-pass Bluetooth connector classifier:
// Uses 16-wide SIMD 'bt'/'bl' prefix skip to reject HDAudio/USB/HDMI fast;
// breaks as soon as BT connector is identified, then checks HFP only for render.
[[nodiscard]] inline BtAudioProfile ClassifyBtAudioFilter(std::wstring_view filterId,
    bool isRenderEndpoint) noexcept {
    const size_t len = filterId.size();
    if (len < 5) {
        return BtAudioProfile::None;
    }
    const wchar_t* data = filterId.data();
    const size_t scanEnd = len - 4;
    bool isBt = false;
    bool isHfp = !isRenderEndpoint;
    for (size_t i = 0; i < scanEnd; ++i) {
        i = FindBtPrefixFast(data, i, scanEnd);
        if (i >= scanEnd) {
            break;
        }
        if (AsciiLower(data[i]) != L'b') {
            continue;
        }
        const size_t rem = len - i;
        if (AsciiLower(data[i + 1]) == L't' && AsciiLower(data[i + 2]) == L'h') {
            const wchar_t c3 = AsciiLower(data[i + 3]);
            if (c3 == L'a' && StartsWithAsciiLower(data + i + 4, rem - 4, L"2dp")) {
                isBt = true;
                break;
            }
            if (c3 == L'h' && StartsWithAsciiLower(data + i + 4, rem - 4, L"fenum")) {
                return BtAudioProfile::HandsFree;
            }
            if (c3 == L'e' && StartsWithAsciiLower(data + i + 4, rem - 4, L"num")) {
                isBt = true;
                break;
            }
            if (c3 == L'l' && AsciiLower(data[i + 4]) == L'e') {
                isBt = true;
                break;
            }
        } else if (rem >= 16 &&
            StartsWithAsciiLower(data + i + 1, rem - 1, L"luetoothdevice_")) {
            isBt = true;
            break;
        }
    }
    if (!isBt) {
        return BtAudioProfile::None;
    }
    if (isHfp || HasHfpIndicatorFast(data, len)) {
        return BtAudioProfile::HandsFree;
    }
    return BtAudioProfile::A2dpStereo;
}

[[nodiscard]] inline bool IsBluetoothConnectorId(std::wstring_view id) noexcept {
    const size_t len = id.size();
    if (len < 5) {
        return false;
    }
    const wchar_t* data = id.data();
    const size_t scanEnd = len - 4;
    for (size_t i = 0; i < scanEnd; ++i) {
        i = FindBtPrefixFast(data, i, scanEnd);
        if (i >= scanEnd) {
            break;
        }
        if (AsciiLower(data[i]) != L'b') {
            continue;
        }
        const size_t rem = len - i;
        if (AsciiLower(data[i + 1]) == L't' && AsciiLower(data[i + 2]) == L'h') {
            const wchar_t c3 = AsciiLower(data[i + 3]);
            if ((c3 == L'a' && StartsWithAsciiLower(data + i + 4, rem - 4, L"2dp")) ||
                (c3 == L'h' && StartsWithAsciiLower(data + i + 4, rem - 4, L"fenum")) ||
                (c3 == L'e' && StartsWithAsciiLower(data + i + 4, rem - 4, L"num")) ||
                (c3 == L'l' && AsciiLower(data[i + 4]) == L'e')) {
                return true;
            }
        } else if (rem >= 16 &&
            StartsWithAsciiLower(data + i + 1, rem - 1, L"luetoothdevice_")) {
            return true;
        }
    }
    return false;
}

// SIMD 2-char-anchored Bluetooth MAC matcher: scans for the address's first
// byte (c0, c1) with NEON/SSE2 vector compare (~0.1% hit rate), then verifies
// either 12-hex (A4C1389012EF) or 17-colon (A4:C1:38:90:12:EF).
[[nodiscard]] inline bool FilterMatchesBtAddress(std::wstring_view filterId,
    uint64_t address) noexcept {
    const size_t len = filterId.size();
    if (address == 0 || len < 12) {
        return false;
    }
    constexpr wchar_t kLowerHex[16] = {
        L'0', L'1', L'2', L'3', L'4', L'5', L'6', L'7',
        L'8', L'9', L'a', L'b', L'c', L'd', L'e', L'f'};
    const unsigned c0 = static_cast<unsigned>(kLowerHex[(address >> 44U) & 0xFU]);
    const unsigned c1 = static_cast<unsigned>(kLowerHex[(address >> 40U) & 0xFU]);
    const wchar_t* data = filterId.data();
    const size_t scanEnd = len - 11; // valid starts: [0, len - 12]

    for (size_t i = 0; i < scanEnd; ++i) {
        i = FindLowerPairFast(data, i, scanEnd, c0, c1);
        if (i >= scanEnd) {
            break;
        }
        // Verify exact first byte (guards against control chars 0x10..0x19).
        if (static_cast<unsigned>(AsciiLower(data[i])) != c0 ||
            static_cast<unsigned>(AsciiLower(data[i + 1])) != c1) {
            continue;
        }
        // Check colon-separated form (XX:XX:XX:XX:XX:XX) if ':' follows first byte.
        if (i + 17 <= len && data[i + 2] == L':') {
            if (data[i + 5] == L':' && data[i + 8] == L':' &&
                data[i + 11] == L':' && data[i + 14] == L':') {
                bool ok = true;
                for (int b = 1; b < 6; ++b) {
                    const unsigned shift = static_cast<unsigned>((5 - b) * 8);
                    const unsigned hi = static_cast<unsigned>(kLowerHex[(address >> (shift + 4U)) & 0xFU]);
                    const unsigned lo = static_cast<unsigned>(kLowerHex[(address >> shift) & 0xFU]);
                    if (static_cast<unsigned>(AsciiLower(data[i + static_cast<size_t>(b * 3)])) != hi ||
                        static_cast<unsigned>(AsciiLower(data[i + static_cast<size_t>(b * 3 + 1)])) != lo) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    return true;
                }
            }
        }
        // Check compact 12-hex form (XXXXXXXXXXXX).
        bool ok = true;
        for (int n = 2; n < 12; ++n) {
            const unsigned shift = static_cast<unsigned>((11 - n) * 4);
            const unsigned want = static_cast<unsigned>(kLowerHex[(address >> shift) & 0xFU]);
            if (static_cast<unsigned>(AsciiLower(data[i + static_cast<size_t>(n)])) != want) {
                ok = false;
                break;
            }
        }
        if (ok) {
            return true;
        }
    }
    return false;
}

// Connect pages stereo A2DP alone so HFP never precedes or contends with AVDTP;
// falls back to HFP only for voice-only headsets when Hands-Free is enabled.
[[nodiscard]] inline std::vector<std::wstring> SelectConnectFilters(
    const std::vector<std::wstring>& a2dpFilters,
    const std::vector<std::wstring>& hfpFilters,
    bool handsFreeEnabled) {
    if (!a2dpFilters.empty()) {
        return a2dpFilters;
    }
    return handsFreeEnabled ? hfpFilters : std::vector<std::wstring>{};
}

[[nodiscard]] inline std::vector<std::wstring> SelectDisconnectFilters(
    const std::vector<std::wstring>& a2dpFilters,
    const std::vector<std::wstring>& hfpFilters) {
    std::vector<std::wstring> combined = a2dpFilters;
    for (const std::wstring& filter : hfpFilters) {
        if (std::find(combined.begin(), combined.end(), filter) == combined.end()) {
            combined.push_back(filter);
        }
    }
    return combined;
}

[[nodiscard]] constexpr bool ShouldReconnectHfpPostConnect(bool handsFreeEnabled,
    bool a2dpActive, bool anyHfpActive, bool hasHfpFilters) noexcept {
    return handsFreeEnabled && a2dpActive && !anyHfpActive && hasHfpFilters;
}

// Opening IAudioClient::Start() on a Bluetooth capture endpoint forces the
// headset from A2DP stereo into HFP eSCO call mode, muting stereo playback.
[[nodiscard]] constexpr bool ShouldOpenCaptureStream(bool popupVisible,
    bool onHomePage, bool onMicrophonePage, bool isBluetoothEndpoint,
    bool handsFreeEnabled) noexcept {
    if (!popupVisible || (!onHomePage && !onMicrophonePage)) {
        return false;
    }
    return isBluetoothEndpoint ? (onMicrophonePage && handsFreeEnabled) : true;
}

[[nodiscard]] inline bool NeedsBluetoothBalanceRepair(const float* channelLevels,
    size_t channelCount, float* outTargetLevel = nullptr) noexcept {
    if (channelLevels == nullptr || channelCount < 2) {
        if (outTargetLevel != nullptr) {
            *outTargetLevel = (channelLevels != nullptr && channelCount == 1)
                ? std::clamp(channelLevels[0], 0.0F, 1.0F)
                : 0.0F;
        }
        return false;
    }
    const size_t count = (std::min)(channelCount, kMaxAudioChannels);
    float lo = std::clamp(channelLevels[0], 0.0F, 1.0F);
    float hi = lo;
    for (size_t i = 1; i < count; ++i) {
        const float v = std::clamp(channelLevels[i], 0.0F, 1.0F);
        lo = (std::min)(lo, v);
        hi = (std::max)(hi, v);
    }
    if (outTargetLevel != nullptr) {
        *outTargetLevel = hi;
    }
    return (hi - lo) > kBluetoothBalanceTolerance;
}

struct SavedChannelBalance {
    std::array<float, kMaxAudioChannels> weights{};
    size_t channelCount = 0;
    bool valid = false;
};

inline void ComputeChannelVolumeTargets(float targetMaster, bool isBluetooth,
    const float* currentChannels, size_t channelCount, SavedChannelBalance& saved,
    float* outTargets) noexcept {
    if (outTargets == nullptr || channelCount == 0) {
        return;
    }
    const float master = std::clamp(targetMaster, 0.0F, 1.0F);
    const size_t count = (std::min)(channelCount, kMaxAudioChannels);
    const auto fillEqual = [&]() noexcept {
        for (size_t i = 0; i < count; ++i) {
            outTargets[i] = master;
        }
    };
    if (isBluetooth || count < 2 || currentChannels == nullptr) {
        saved = {};
        return fillEqual();
    }

    float lo = std::clamp(currentChannels[0], 0.0F, 1.0F);
    float hi = lo;
    for (size_t i = 1; i < count; ++i) {
        const float v = std::clamp(currentChannels[i], 0.0F, 1.0F);
        lo = (std::min)(lo, v);
        hi = (std::max)(hi, v);
    }
    if (hi > 1.0e-4F) {
        if ((hi - lo) <= kWiredBalancedTolerance) {
            saved = {};
            return fillEqual();
        }
        if (!saved.valid || saved.channelCount != count || hi >= 0.10F) {
            saved.channelCount = count;
            saved.valid = true;
            for (size_t i = 0; i < count; ++i) {
                saved.weights[i] = std::clamp(currentChannels[i], 0.0F, 1.0F) / hi;
            }
        }
    } else if (!saved.valid || saved.channelCount != count) {
        return fillEqual();
    }
    for (size_t i = 0; i < count; ++i) {
        outTargets[i] = std::clamp(master * saved.weights[i], 0.0F, 1.0F);
    }
}

#if defined(_WIN32) && !defined(DOCK_AUDIO_POLICY_NO_WIN32)

inline constexpr GUID kVolumeEventContext = {
    0x9d41e8c2, 0x6f73, 0x4b91, {0xa4, 0x5d, 0x2e, 0x8b, 0x17, 0xc3, 0x90, 0x4a}};
inline constexpr CLSID kPolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};

struct PolicyDeviceShareMode;

MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, PolicyDeviceShareMode*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, PolicyDeviceShareMode*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR deviceId, ERole role) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

[[nodiscard]] inline std::wstring EndpointDeviceId(IMMDevice* device) {
    if (device == nullptr) {
        return {};
    }
    LPWSTR rawId = nullptr;
    if (FAILED(device->GetId(&rawId)) || rawId == nullptr) {
        return {};
    }
    std::wstring id(rawId);
    CoTaskMemFree(rawId);
    return id;
}

[[nodiscard]] inline bool IsBluetoothEndpoint(IMMDevice* device, uint64_t matchAddress = 0) {
    if (device == nullptr) {
        return false;
    }
    IDeviceTopology* topology = nullptr;
    if (SUCCEEDED(device->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(&topology))) &&
        topology != nullptr) {
        UINT connectors = 0;
        topology->GetConnectorCount(&connectors);
        bool matched = false;
        for (UINT index = 0; index < connectors && !matched; ++index) {
            IConnector* connector = nullptr;
            if (FAILED(topology->GetConnector(index, &connector)) || connector == nullptr) {
                continue;
            }
            LPWSTR connectedId = nullptr;
            if (SUCCEEDED(connector->GetDeviceIdConnectedTo(&connectedId)) &&
                connectedId != nullptr) {
                matched = IsBluetoothConnectorId(connectedId) &&
                    (matchAddress == 0 || FilterMatchesBtAddress(connectedId, matchAddress));
                CoTaskMemFree(connectedId);
            }
            connector->Release();
        }
        topology->Release();
        if (matched) {
            return true;
        }
    }
    return matchAddress == 0 && IsBluetoothConnectorId(EndpointDeviceId(device));
}

inline bool RepairBluetoothBalance(IAudioEndpointVolume* volume, float* outRepairedLevel = nullptr) {
    if (volume == nullptr) {
        return false;
    }
    UINT channelCount = 0;
    if (FAILED(volume->GetChannelCount(&channelCount)) || channelCount < 2) {
        return false;
    }
    const size_t tracked = (std::min)(static_cast<size_t>(channelCount), kMaxAudioChannels);
    std::array<float, kMaxAudioChannels> channels{};
    for (size_t i = 0; i < tracked; ++i) {
        if (FAILED(volume->GetChannelVolumeLevelScalar(static_cast<UINT>(i), &channels[i]))) {
            return false;
        }
    }
    float target = 0.0F;
    if (!NeedsBluetoothBalanceRepair(channels.data(), tracked, &target)) {
        return false;
    }
    for (size_t i = 0; i < tracked; ++i) {
        if (std::fabs(channels[i] - target) > kBluetoothBalanceTolerance) {
            static_cast<void>(volume->SetChannelVolumeLevelScalar(
                static_cast<UINT>(i), target, &kVolumeEventContext));
        }
    }
    if (outRepairedLevel != nullptr) {
        *outRepairedLevel = target;
    }
    return true;
}

#endif  // defined(_WIN32) && !defined(DOCK_AUDIO_POLICY_NO_WIN32)

}  // namespace audio_policy
