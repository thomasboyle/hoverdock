#include "DockApp.h"
#include "DockConfigIni.h"
#include "DockTheme.hlsli"
#include "IconDiskCache.h"
#include "PerfBoost.h"
#include "Profile.h"
#include <share.h>
#include <string>
#include "RecycleBin.h"
#include "Startup.h"
#include "Updater.h"
#include "SystemTemps.h"
#include "Version.h"

#include <ShellScalingApi.h>
#include <Shellapi.h>
#include <ShlObj.h>
#include <ShObjIdl.h>
#include <WtsApi32.h>
#include <CommCtrl.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <windowsx.h>
#include <oleidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <malloc.h>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
std::mutex g_configSaveMutex;
std::atomic<uint64_t> g_configSaveGeneration{0};
std::mutex g_iconCacheSaveMutex;
std::atomic<uint64_t> g_iconCacheSaveGeneration{0};

std::wstring PinIconCachePath() {
    std::wstring dir;
    const DWORD needed = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (needed > 1) {
        dir.resize(needed);
        const DWORD copied = GetEnvironmentVariableW(L"LOCALAPPDATA", dir.data(), needed);
        if (copied > 0 && copied < needed) {
            dir.resize(copied);
        } else {
            dir.clear();
        }
    }
    if (dir.empty()) {
        PWSTR base = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &base)) ||
            base == nullptr) {
            return {};
        }
        dir.assign(base);
        CoTaskMemFree(base);
    }
    dir += L"\\Hoverdock";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\icon-cache.bin";
}
}  // namespace

DockApp* DockApp::s_instance = nullptr;

std::vector<uint8_t> BoxDownsamplePremultiplied(const std::vector<uint8_t>& source, UINT sourceExtent,
    UINT destExtent) {
    if (sourceExtent == destExtent) {
        return source;
    }

    std::vector<uint8_t> dest(static_cast<size_t>(destExtent) * destExtent * 4U, 0);
    if (sourceExtent == 0 || destExtent == 0 ||
        source.size() < static_cast<size_t>(sourceExtent) * sourceExtent * 4U) {
        return dest;
    }

    for (UINT y = 0; y < destExtent; ++y) {
        const UINT sourceY0 = y * sourceExtent / destExtent;
        const UINT sourceY1 = std::max(sourceY0 + 1U, (y + 1U) * sourceExtent / destExtent);
        for (UINT x = 0; x < destExtent; ++x) {
            const UINT sourceX0 = x * sourceExtent / destExtent;
            const UINT sourceX1 = std::max(sourceX0 + 1U, (x + 1U) * sourceExtent / destExtent);
            UINT blue = 0;
            UINT green = 0;
            UINT red = 0;
            UINT alpha = 0;
            UINT count = 0;
            for (UINT sourceY = sourceY0; sourceY < sourceY1; ++sourceY) {
                for (UINT sourceX = sourceX0; sourceX < sourceX1; ++sourceX) {
                    const size_t offset =
                        (static_cast<size_t>(sourceY) * sourceExtent + sourceX) * 4U;
                    blue += source[offset];
                    green += source[offset + 1];
                    red += source[offset + 2];
                    alpha += source[offset + 3];
                    ++count;
                }
            }
            if (count == 0) {
                continue;
            }
            const size_t destOffset = (static_cast<size_t>(y) * destExtent + x) * 4U;
            dest[destOffset] = static_cast<uint8_t>(blue / count);
            dest[destOffset + 1] = static_cast<uint8_t>(green / count);
            dest[destOffset + 2] = static_cast<uint8_t>(red / count);
            dest[destOffset + 3] = static_cast<uint8_t>(alpha / count);
        }
    }
    return dest;
}

namespace dock_detail {

constexpr double kDragThresholdLogicalPixels = 20.0;
constexpr double kMinDragPressSeconds = 0.100;
constexpr double kMaxPointerStallSeconds = 0.220;
constexpr size_t kMaxMissingIconsPerRefresh = 2;
constexpr float kMinDockScale = 0.75F;
constexpr float kMaxDockScale = 1.5F;
constexpr int kBottomHotZonePixels = 8;
constexpr UINT kRefreshIntervalMs = 15000;
// While the dock is hidden, rebuild the icon row often enough that a reveal
// already has the apps opened in the meantime. The visible cadence stays 15 s.
constexpr UINT kHiddenRefreshIntervalMs = 400;
constexpr BYTE kInputWindowAlpha = 1;
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
#ifndef WDA_NONE
#define WDA_NONE 0x00000000
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif
#ifndef DWMWCP_DONOTROUND
#define DWMWCP_DONOTROUND 1
#endif
#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#ifndef DWMSBT_NONE
#define DWMSBT_NONE 1
#endif
#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#endif
#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif
#ifndef HSHELL_WINDOWREPLACED
#define HSHELL_WINDOWREPLACED 13
#endif
#ifndef HSHELL_RUDEAPPACTIVATED
#define HSHELL_RUDEAPPACTIVATED (HSHELL_WINDOWACTIVATED | 0x8000)
#endif
constexpr wchar_t kStartTarget[] = L"dock:start";
constexpr wchar_t kSearchTarget[] = L"dock:search";
constexpr wchar_t kDividerTarget[] = L"dock:divider";

template <typename T>
constexpr T LesserOf(T left, T right) noexcept {
    return right < left ? right : left;
}

template <typename T>
constexpr T GreaterOf(T left, T right) noexcept {
    return left < right ? right : left;
}

constexpr int SaturatedInt(LONG value) noexcept {
    return value > static_cast<LONG>(std::numeric_limits<int>::max())
        ? std::numeric_limits<int>::max()
        : value < static_cast<LONG>(std::numeric_limits<int>::min())
        ? std::numeric_limits<int>::min()
        : static_cast<int>(value);
}

std::wstring ConfigDirectory(const std::wstring& path) {
    const size_t separator = path.find_last_of(L"\\/");
    return separator == std::wstring::npos ? L"" : path.substr(0, separator);
}

bool IsInside(const RECT& bounds, LONG x, LONG y) {
    return x >= bounds.left && x < bounds.right && y >= bounds.top && y < bounds.bottom;
}

POINT ClientFromDockOrigin(POINT screen, LONG windowX, LONG currentY) noexcept {
    return {screen.x - windowX, screen.y - currentY};
}


POINT ScreenFromDockClient(POINT client, LONG windowX, LONG currentY) noexcept {
    return {client.x + windowX, client.y + currentY};
}


POINT ScreenPointFromClient(HWND window, LPARAM lParam) {
    POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    if (ClientToScreen(window, &point) == FALSE) {
        GetCursorPos(&point);
    }
    return point;
}

bool HasPostedMessage(HWND window, UINT message) noexcept {
    if (window == nullptr) {
        return false;
    }
    MSG pending{};
    return PeekMessageW(&pending, window, message, message, PM_NOREMOVE) != FALSE;
}

POINT CoalescePostedClientMoves(HWND window, POINT current) {
    MSG pending{};
    POINT point = current;
    while (PeekMessageW(&pending, window, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE) != FALSE) {
        point = ScreenPointFromClient(window, pending.lParam);
    }
    return point;
}

POINT CoalescePostedPointers(HWND window, UINT message, POINT current) {
    MSG pending{};
    POINT point = current;
    while (PeekMessageW(&pending, window, message, message, PM_REMOVE) != FALSE) {
        point.x = static_cast<LONG>(static_cast<INT_PTR>(pending.wParam));
        point.y = static_cast<LONG>(pending.lParam);
    }
    return point;
}

bool IsSpecialDockTarget(const std::wstring& target) {
    return target == kStartTarget || target == kSearchTarget;
}

bool IsDividerTarget(const std::wstring& target) {
    return target == kDividerTarget;
}

bool IsLayoutOnlyTarget(const std::wstring& target) {
    return IsDividerTarget(target);
}

bool EnsureWindowCapturable(HWND window) {
    // Stay WDA_NONE so Snipping Tool, Game Bar, and desktop capture see the
    // window on every frame. The glass sample excludes it with the magnifier
    // filter list instead of toggling WDA_EXCLUDEFROMCAPTURE (that toggle
    // blanked the dock in recordings).
    return window != nullptr && SetWindowDisplayAffinity(window, WDA_NONE) != FALSE;
}

void ApplyPopupDwmPlate(HWND window) noexcept {
    if (window == nullptr) {
        return;
    }
    const DWORD corner = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    const DWORD backdrop = DWMSBT_NONE;
    DwmSetWindowAttribute(window, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
    // Blur-behind was painting an opaque black plate in the corner wedges.
    // Leave it off. An empty-but-enabled blur region is what kept the squares.
    DWM_BLURBEHIND blur{};
    blur.dwFlags = DWM_BB_ENABLE | DWM_BB_BLURREGION;
    blur.fEnable = FALSE;
    blur.hRgnBlur = nullptr;
    DwmEnableBlurBehindWindow(window, &blur);
    const DWMNCRENDERINGPOLICY policy = DWMNCRP_DISABLED;
    DwmSetWindowAttribute(window, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));
    const COLORREF border = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(window, DWMWA_BORDER_COLOR, &border, sizeof(border));
}

BOOL CALLBACK ApplyPopupChildPlate(HWND child, LPARAM) {
    ApplyPopupDwmPlate(child);
    return TRUE;
}

void ClearPopupLayeredCorners(HWND window) {
    if (window == nullptr) {
        return;
    }
    // Windows 11 DWM rounds top-level HWNDs and fills the clipped corner
    // wedges with an opaque black plate, including on WS_EX_LAYERED popups.
    // Quick Settings already draws a frosted squircle in per-pixel alpha, so
    // that plate reads as black squares. Opt out of system rounding, Mica,
    // acrylic, and the non-client frame, and do the same for any child HWND
    // (the magnifier host's child is one of these) so it cannot paint an
    // opaque rectangle outside the radius.
    ApplyPopupDwmPlate(window);
    EnumChildWindows(window, ApplyPopupChildPlate, 0);
}

float PopupSquircleDistance(float x, float y, float width, float height, float radius) noexcept {
    const float halfW = width * 0.5F;
    const float halfH = height * 0.5F;
    const float corner = std::min(radius, std::min(halfW, halfH));
    const float qx = std::fabs(x - halfW) - (halfW - corner);
    const float qy = std::fabs(y - halfH) - (halfH - corner);
    const float outside = std::sqrt(std::max(qx, 0.0F) * std::max(qx, 0.0F) +
        std::max(qy, 0.0F) * std::max(qy, 0.0F));
    const float inside = std::min(std::max(qx, qy), 0.0F);
    return outside + inside - corner;
}

// GlassPS draws the panel drop shadow into the square wedges outside the
// squircle (panels have no shadow margin, so the shade is clipped by the HWND
// into a dark rectangle). Force those pixels to exact transparent black so
// UpdateLayeredWindow and the window region both let the wallpaper through.
void PunchPopupSquircleWedges(HWND window, uint8_t* pixels, LONG width, LONG height,
    bool preservePopupShadow, float radiusOverridePx = 0.0F, const RECT* dirty = nullptr) noexcept {
    if (preservePopupShadow || pixels == nullptr || width <= 1 || height <= 1) {
        return;
    }
    UINT dpi = 96;
    if (window != nullptr) {
        const UINT windowDpi = GetDpiForWindow(window);
        if (windowDpi > 0) {
            dpi = windowDpi;
        }
    }
    const float dpiScale = std::max(static_cast<float>(dpi) / 96.0F, 1.0F);
    const float radius = radiusOverridePx > 0.0F ? radiusOverridePx : DOCK_CORNER_RADIUS_PT * dpiScale;
    const float aa = 1.35F * dpiScale;
    const int reach = std::max(2, static_cast<int>(std::ceil(radius + aa + 1.0F)));
    const int origins[4][2] = {{0, 0}, {std::max(0, static_cast<int>(width) - reach), 0},
        {0, std::max(0, static_cast<int>(height) - reach)},
        {std::max(0, static_cast<int>(width) - reach), std::max(0, static_cast<int>(height) - reach)}};
    const float fw = static_cast<float>(width);
    const float fh = static_cast<float>(height);
    for (const auto& origin : origins) {
        int x0 = origin[0];
        int y0 = origin[1];
        int x1 = std::min(static_cast<int>(width), x0 + reach);
        int y1 = std::min(static_cast<int>(height), y0 + reach);
        if (dirty != nullptr) {
            x0 = std::max(x0, static_cast<int>(dirty->left));
            y0 = std::max(y0, static_cast<int>(dirty->top));
            x1 = std::min(x1, static_cast<int>(dirty->right));
            y1 = std::min(y1, static_cast<int>(dirty->bottom));
            if (x0 >= x1 || y0 >= y1) {
                continue;
            }
        }
        for (int y = y0; y < y1; ++y) {
            uint8_t* row = pixels + (static_cast<size_t>(y) * static_cast<size_t>(width)) * 4U;
            for (int x = x0; x < x1; ++x) {
                const float distance = PopupSquircleDistance(static_cast<float>(x) + 0.5F,
                    static_cast<float>(y) + 0.5F, fw, fh, radius);
                if (distance < aa) {
                    continue;
                }
                uint8_t* pixel = row + static_cast<size_t>(x) * 4U;
                pixel[0] = 0;
                pixel[1] = 0;
                pixel[2] = 0;
                pixel[3] = 0;
            }
        }
    }
}

void ClipLayeredPopupToCoverage(HWND window, const uint8_t* pixels, LONG width, LONG height) noexcept {
    if (window == nullptr || pixels == nullptr || width <= 0 || height <= 0) {
        return;
    }
    try {
        thread_local std::vector<RECT> spans;
        spans.clear();
        if (spans.capacity() < static_cast<size_t>(height)) {
            spans.reserve(static_cast<size_t>(height));
        }
        const auto* words = reinterpret_cast<const uint32_t*>(pixels);
        const size_t stride = static_cast<size_t>(width);
        for (LONG y = 0; y < height; ++y) {
            const uint32_t* row = words + static_cast<size_t>(y) * stride;
            LONG x = 0;
            while (x < width) {
                while (x + 4L <= width &&
                    ((row[x] | row[x + 1] | row[x + 2] | row[x + 3]) & 0xFF000000U) == 0U) {
                    x += 4L;
                }
                while (x < width && (row[x] & 0xFF000000U) == 0U) {
                    ++x;
                }
                if (x >= width) {
                    break;
                }
                const LONG startX = x;
                while (x + 4L <= width && (row[x] & 0xFF000000U) != 0U &&
                    (row[x + 1] & 0xFF000000U) != 0U && (row[x + 2] & 0xFF000000U) != 0U &&
                    (row[x + 3] & 0xFF000000U) != 0U) {
                    x += 4L;
                }
                while (x < width && (row[x] & 0xFF000000U) != 0U) {
                    ++x;
                }
                spans.push_back(RECT{startX, y, x, y + 1});
            }
        }
        if (spans.empty()) {
            return;
        }
        uint32_t hash = 2166136261U;
        hash ^= static_cast<uint32_t>(width);
        hash *= 16777619U;
        hash ^= static_cast<uint32_t>(height);
        hash *= 16777619U;
        hash ^= static_cast<uint32_t>(spans.size());
        hash *= 16777619U;
        const size_t sample = std::min<size_t>(spans.size(), 8U);
        for (size_t index = 0; index < sample; ++index) {
            const RECT& span = spans[(index * (spans.size() - 1)) / std::max<size_t>(sample - 1, 1U)];
            hash ^= static_cast<uint32_t>(span.left);
            hash *= 16777619U;
            hash ^= static_cast<uint32_t>(span.right);
            hash *= 16777619U;
        }
        struct RegionCache {
            HWND window = nullptr;
            uint32_t hash = 0;
        };
        static RegionCache cache[4]{};
        for (RegionCache& entry : cache) {
            if (entry.window == window && entry.hash == hash) {
                return;
            }
        }
        const DWORD count = static_cast<DWORD>(spans.size());
        const DWORD bytes = sizeof(RGNDATAHEADER) + count * sizeof(RECT);
        thread_local std::vector<uint8_t> buffer;
        if (buffer.size() < bytes) {
            buffer.resize(bytes);
        }
        auto* data = reinterpret_cast<RGNDATA*>(buffer.data());
        data->rdh.dwSize = sizeof(RGNDATAHEADER);
        data->rdh.iType = RDH_RECTANGLES;
        data->rdh.nCount = count;
        data->rdh.nRgnSize = count * sizeof(RECT);
        data->rdh.rcBound = RECT{0, 0, width, height};
        std::memcpy(data->Buffer, spans.data(), static_cast<size_t>(count) * sizeof(RECT));
        HRGN region = ExtCreateRegion(nullptr, bytes, data);
        if (region == nullptr) {
            return;
        }
        if (SetWindowRgn(window, region, FALSE) == 0) {
            DeleteObject(region);
            return;
        }
        for (RegionCache& entry : cache) {
            if (entry.window == nullptr || entry.window == window) {
                entry.window = window;
                entry.hash = hash;
                return;
            }
        }
        cache[0] = RegionCache{window, hash};
    } catch (...) {
    }
}

HRGN CreateDockInputRegion(int width, int height, int cornerDiameter) {
    if (width <= 0 || height <= 0) {
        return nullptr;
    }

    // Match the shared DOCK_CORNER_RADIUS_PT used by the glass shader.
    const int rounding = std::max(2, cornerDiameter);
    return CreateRoundRectRgn(0, 0, width + 1, height + 1, rounding, rounding);
}

// Shadow margin around the pill, in device px (shared DOCK_SHADOW_MARGIN_PT).
LONG DockShadowMarginPx(float scale) noexcept {
    return std::lround(DOCK_SHADOW_MARGIN_PT * scale);
}

// Exact rounded division by 255 for x in [0, 65025]: matches (x + 127) / 255 bit for bit.
inline unsigned Div255Round(unsigned x) noexcept {
    const unsigned t = x + 128U;
    return (t + (t >> 8U)) >> 8U;
}

// Premultiplied src-over of one pixel. Matches (s*255 + d*(255-a) + 127) / 255
// bit for bit with zero integer divisions and an opaque fast path.
inline void CompositePremulPixel(uint8_t* dst, const uint8_t* src) noexcept {
    const unsigned alpha = src[3];
    if (alpha == 0U) {
        return;
    }
    if (alpha == 255U) {
        std::memcpy(dst, src, 4U);
        return;
    }
    const unsigned inv = 255U - alpha;
    dst[0] = static_cast<uint8_t>(src[0] + Div255Round(dst[0] * inv));
    dst[1] = static_cast<uint8_t>(src[1] + Div255Round(dst[1] * inv));
    dst[2] = static_cast<uint8_t>(src[2] + Div255Round(dst[2] * inv));
    dst[3] = static_cast<uint8_t>(alpha + Div255Round(dst[3] * inv));
}

// Per-channel lookup for compositing one constant premultiplied pixel, built on
// first use so fills only pay for it when they have fully covered pixels.
struct PremulConstant {
    uint8_t pixel[4]{};
    uint8_t table[4][256]{};
    bool built = false;

    void Composite(uint8_t* dst) noexcept {
        if (pixel[3] == 0U) {
            return;
        }
        if (pixel[3] == 255U) {
            std::memcpy(dst, pixel, 4U);
            return;
        }
        if (!built) {
            built = true;
            const unsigned inv = 255U - pixel[3];
            for (unsigned channel = 0; channel < 4U; ++channel) {
                for (unsigned value = 0; value < 256U; ++value) {
                    table[channel][value] =
                        static_cast<uint8_t>(pixel[channel] + Div255Round(value * inv));
                }
            }
        }
        dst[0] = table[0][dst[0]];
        dst[1] = table[1][dst[1]];
        dst[2] = table[2][dst[2]];
        dst[3] = table[3][dst[3]];
    }

    // Same exact formula as the table, as division-free arithmetic over a
    // contiguous run so the compiler can vectorise long interior spans.
    void CompositeSpan(uint8_t* dst, int count) const noexcept {
        if (pixel[3] == 0U || count <= 0) {
            return;
        }
        if (pixel[3] == 255U) {
            uint32_t packed = 0;
            std::memcpy(&packed, pixel, 4U);
            auto* dst32 = reinterpret_cast<uint32_t*>(dst);
            for (int x = 0; x < count; ++x) {
                dst32[x] = packed;
            }
            return;
        }
        const unsigned inv = 255U - pixel[3];
        const unsigned p0 = pixel[0];
        const unsigned p1 = pixel[1];
        const unsigned p2 = pixel[2];
        const unsigned p3 = pixel[3];
        for (int x = 0; x < count; ++x, dst += 4) {
            dst[0] = static_cast<uint8_t>(p0 + Div255Round(dst[0] * inv));
            dst[1] = static_cast<uint8_t>(p1 + Div255Round(dst[1] * inv));
            dst[2] = static_cast<uint8_t>(p2 + Div255Round(dst[2] * inv));
            dst[3] = static_cast<uint8_t>(p3 + Div255Round(dst[3] * inv));
        }
    }
};

// Row-span fill for shapes whose coverage never rises moving away from the
// middle of a row (circle, pill, squircle). Only edge pixels evaluate the
// distance field; the fully covered span between them uses the solid table.
// Every pixel is composited once with the same value as a per-pixel loop.
template <class CoverageAt, class Edge>
void FillCoverageSpans(uint8_t* dest, int destWidth, int left, int top, int right, int bottom,
    PremulConstant& solid, CoverageAt coverageAt, Edge edge) {
    for (int y = top; y < bottom; ++y) {
        uint8_t* row = dest + static_cast<size_t>(y) * static_cast<size_t>(destWidth) * 4U;
        int inner = left;
        for (; inner < right; ++inner) {
            const float coverage = coverageAt(inner, y);
            if (coverage >= 1.0F) {
                break;
            }
            if (coverage > 0.0F) {
                edge(row + static_cast<size_t>(inner) * 4U, inner, y, coverage);
            }
        }
        if (inner >= right) {
            continue;
        }
        int outer = right - 1;
        for (; outer > inner; --outer) {
            const float coverage = coverageAt(outer, y);
            if (coverage >= 1.0F) {
                break;
            }
            if (coverage > 0.0F) {
                edge(row + static_cast<size_t>(outer) * 4U, outer, y, coverage);
            }
        }
        const int span = outer - inner + 1;
        if (span >= 4) {
            solid.CompositeSpan(row + static_cast<size_t>(inner) * 4U, span);
        } else {
            for (int x = inner; x <= outer; ++x) {
                solid.Composite(row + static_cast<size_t>(x) * 4U);
            }
        }
    }
}

void CompositePremul(uint8_t* dest, int destWidth, int destHeight, int destX, int destY,
    const uint8_t* source, int sourceWidth, int sourceHeight) {
    const int x0 = std::max(0, -destX);
    const int x1 = std::min(sourceWidth, destWidth - destX);
    const int y0 = std::max(0, -destY);
    const int y1 = std::min(sourceHeight, destHeight - destY);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    for (int y = y0; y < y1; ++y) {
        uint8_t* dst = dest + (static_cast<size_t>(destY + y) * destWidth + destX + x0) * 4U;
        const uint8_t* src = source + (static_cast<size_t>(y) * sourceWidth + x0) * 4U;
        int x = x0;
        // Layers are mostly transparent: skip four alpha-0 pixels per test.
        for (; x + 4 <= x1; x += 4, dst += 16, src += 16) {
            uint64_t lo = 0;
            uint64_t hi = 0;
            std::memcpy(&lo, src, 8);
            std::memcpy(&hi, src + 8, 8);
            if (((lo | hi) & 0xFF000000FF000000ULL) == 0U) {
                continue;
            }
            CompositePremulPixel(dst, src);
            CompositePremulPixel(dst + 4, src + 4);
            CompositePremulPixel(dst + 8, src + 8);
            CompositePremulPixel(dst + 12, src + 12);
        }
        for (; x < x1; ++x, dst += 4, src += 4) {
            CompositePremulPixel(dst, src);
        }
    }
}


// CompositePremul of one constant BGRA pixel over a clamped rect. Per-channel
// tables evaluate the exact CompositePremul expression once per dest value.
void CompositeConstantPremulRect(uint8_t* dest, int destWidth, int destHeight, RECT bounds,
    const uint8_t (&pixel)[4]) {
    const int left = std::max(0L, bounds.left);
    const int top = std::max(0L, bounds.top);
    const int right = std::min(static_cast<LONG>(destWidth), bounds.right);
    const int bottom = std::min(static_cast<LONG>(destHeight), bounds.bottom);
    const float srcA = static_cast<float>(pixel[3]) / 255.0F;
    if (srcA <= 0.0F || left >= right || top >= bottom) {
        return;
    }
    const float inv = 1.0F - srcA;
    uint8_t table[4][256];
    for (int channel = 0; channel < 4; ++channel) {
        for (int value = 0; value < 256; ++value) {
            table[channel][value] = static_cast<uint8_t>(std::lround(
                static_cast<float>(pixel[channel]) + static_cast<float>(value) * inv));
        }
    }
    for (int y = top; y < bottom; ++y) {
        uint8_t* dst = dest + (static_cast<size_t>(y) * destWidth + left) * 4U;
        for (int x = left; x < right; ++x, dst += 4) {
            dst[0] = table[0][dst[0]];
            dst[1] = table[1][dst[1]];
            dst[2] = table[2][dst[2]];
            dst[3] = table[3][dst[3]];
        }
    }
}

void BoxBlurRgb(uint8_t* pixels, int width, int height, int radius) {
    if (pixels == nullptr || width <= 0 || height <= 0 || radius <= 0) {
        return;
    }
    std::vector<uint8_t> temp(static_cast<size_t>(width) * height * 4U);
    const int diameter = radius * 2 + 1;
    for (int y = 0; y < height; ++y) {
        int blue = 0;
        int green = 0;
        int red = 0;
        for (int x = -radius; x <= radius; ++x) {
            const int sample = std::clamp(x, 0, width - 1);
            const uint8_t* src = pixels + (static_cast<size_t>(y) * width + sample) * 4U;
            blue += src[0];
            green += src[1];
            red += src[2];
        }
        for (int x = 0; x < width; ++x) {
            uint8_t* dst = temp.data() + (static_cast<size_t>(y) * width + x) * 4U;
            dst[0] = static_cast<uint8_t>(blue / diameter);
            dst[1] = static_cast<uint8_t>(green / diameter);
            dst[2] = static_cast<uint8_t>(red / diameter);
            dst[3] = 255;
            const int leave = std::clamp(x - radius, 0, width - 1);
            const int enter = std::clamp(x + radius + 1, 0, width - 1);
            const uint8_t* left = pixels + (static_cast<size_t>(y) * width + leave) * 4U;
            const uint8_t* right = pixels + (static_cast<size_t>(y) * width + enter) * 4U;
            blue += right[0] - left[0];
            green += right[1] - left[1];
            red += right[2] - left[2];
        }
    }
    for (int x = 0; x < width; ++x) {
        int blue = 0;
        int green = 0;
        int red = 0;
        for (int y = -radius; y <= radius; ++y) {
            const int sample = std::clamp(y, 0, height - 1);
            const uint8_t* src = temp.data() + (static_cast<size_t>(sample) * width + x) * 4U;
            blue += src[0];
            green += src[1];
            red += src[2];
        }
        for (int y = 0; y < height; ++y) {
            uint8_t* dst = pixels + (static_cast<size_t>(y) * width + x) * 4U;
            dst[0] = static_cast<uint8_t>(blue / diameter);
            dst[1] = static_cast<uint8_t>(green / diameter);
            dst[2] = static_cast<uint8_t>(red / diameter);
            dst[3] = 255;
            const int leave = std::clamp(y - radius, 0, height - 1);
            const int enter = std::clamp(y + radius + 1, 0, height - 1);
            const uint8_t* top = temp.data() + (static_cast<size_t>(leave) * width + x) * 4U;
            const uint8_t* bottom = temp.data() + (static_cast<size_t>(enter) * width + x) * 4U;
            blue += bottom[0] - top[0];
            green += bottom[1] - top[1];
            red += bottom[2] - top[2];
        }
    }
}

void BoxBlurFloatPlane(std::vector<float>& pixels, int width, int height, int radius) {
    if (width <= 0 || height <= 0 || radius <= 0 ||
        pixels.size() < static_cast<size_t>(width) * static_cast<size_t>(height)) {
        return;
    }
    std::vector<float> temp(static_cast<size_t>(width) * height);
    const int diameter = radius * 2 + 1;
    for (int y = 0; y < height; ++y) {
        float sum = 0.0F;
        for (int x = -radius; x <= radius; ++x) {
            sum += pixels[static_cast<size_t>(y) * width + std::clamp(x, 0, width - 1)];
        }
        for (int x = 0; x < width; ++x) {
            temp[static_cast<size_t>(y) * width + x] = sum / static_cast<float>(diameter);
            sum += pixels[static_cast<size_t>(y) * width + std::clamp(x + radius + 1, 0, width - 1)] -
                pixels[static_cast<size_t>(y) * width + std::clamp(x - radius, 0, width - 1)];
        }
    }
    for (int x = 0; x < width; ++x) {
        float sum = 0.0F;
        for (int y = -radius; y <= radius; ++y) {
            sum += temp[static_cast<size_t>(std::clamp(y, 0, height - 1)) * width + x];
        }
        for (int y = 0; y < height; ++y) {
            pixels[static_cast<size_t>(y) * width + x] = sum / static_cast<float>(diameter);
            sum += temp[static_cast<size_t>(std::clamp(y + radius + 1, 0, height - 1)) * width + x] -
                temp[static_cast<size_t>(std::clamp(y - radius, 0, height - 1)) * width + x];
        }
    }
}


// Liquid-glass face for CPU popups (Quick Settings, Dock Settings, context).
// Matches GlassPS: heavy blur is done by the caller; this maps each blurred
// backdrop sample through the calibrated lift (#000->#3a, #fff->#e1) and
// finishes with the same rim polish / dither / shape alpha as before.
int PopupFrostRadiusPx(float frostAmount, float scale) noexcept
{
    // Cap radius: 3 stacked box blurs already approximate a wide Gaussian.
    // The old (2+22*frost)*scale formula hit ~36px at 150% DPI and froze the
    // UI thread when the frost slider rebaked on every mouse move.
    const float amt = std::clamp(frostAmount, 0.0F, 1.0F);
    const int radius = static_cast<int>(std::lround((1.5F + 10.0F * amt) * scale));
    return std::clamp(radius, 1, 16);
}

void ApplyLiquidGlassFace(uint8_t* pixels, int width, int height,
    const std::vector<float>& coverage, const std::vector<float>& blurredCoverage,
    float frostAmount, bool dockFace, bool lightPlate)
{
    if (pixels == nullptr || width <= 0 || height <= 0) {
        return;
    }
    // CPU popup fallback only (QS / Dock Settings / context). Match GlassPS:
    // dark or light text-panel veil for QS / Dock Settings, charcoal for context.
    const float overBlack = (!dockFace ? DOCK_PANEL_FACE_OVER_BLACK
        : (lightPlate ? DOCK_TEXT_PANEL_LIGHT_OVER_BLACK : DOCK_TEXT_PANEL_FACE_OVER_BLACK)) *
        255.0F;
    const float overWhite = (!dockFace ? DOCK_PANEL_FACE_OVER_WHITE
        : (lightPlate ? DOCK_TEXT_PANEL_LIGHT_OVER_WHITE : DOCK_TEXT_PANEL_FACE_OVER_WHITE)) *
        255.0F;
    const float frost = std::clamp(
        dockFace ? (std::max)(frostAmount, DOCK_TEXT_PANEL_FROST_FLOOR) : frostAmount, 0.0F, 1.0F);
    float plateMix = frost <= 0.5F ? (0.10F + 0.90F * (frost * 2.0F)) : 1.0F;
    plateMix = (std::max)(plateMix,
        dockFace ? DOCK_TEXT_PANEL_PLATE_MIX_FLOOR : DOCK_PANEL_PLATE_MIX_FLOOR);
    const float alpha = dockFace ? DOCK_QS_SETTINGS_GLASS_ALPHA
                                : DOCK_PANEL_GLASS_ALPHA + (1.0F - DOCK_PANEL_GLASS_ALPHA) * frost;
    constexpr float kChannelK[3] = {0.99F, 0.985F, 0.98F}; // DIB B,G,R
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t flat = static_cast<size_t>(y) * static_cast<size_t>(width) + x;
            const float shape = coverage[flat];
            const float rim =
                std::clamp((blurredCoverage[flat] - shape) * 2.0F, 0.0F, 1.0F);
            const float rim4 = rim * rim * rim * rim;
            float noise = static_cast<float>(x) * 0.06711056F + static_cast<float>(y) * 0.00583715F;
            noise = noise - std::floor(noise);
            noise = 52.9829189F * noise;
            noise = (noise - std::floor(noise)) - 0.5F;
            uint8_t* pixel = pixels + flat * 4U;
            for (int channel = 0; channel < 3; ++channel) {
                const float frosted = static_cast<float>(pixel[channel]);
                // Neutral charcoal face tone map (same as GlassPS), blended by plateMix.
                const float toneMapped =
                    overBlack + (overWhite - overBlack) * (frosted / 255.0F);
                float mapped = frosted + (toneMapped - frosted) * plateMix;
                const float target = mapped * kChannelK[channel] + overWhite * 0.08F;
                float shaded = mapped + 0.22F * (target - mapped);
                shaded += overWhite * rim * 0.12F + 255.0F * rim4 * 0.18F;
                shaded = std::clamp(shaded + noise, 0.0F, 255.0F);
                pixel[channel] = static_cast<uint8_t>(std::lround(shaded * shape * alpha));
            }
            pixel[3] = static_cast<uint8_t>(std::lround(255.0F * shape * alpha));
        }
    }
}

void ApplyPopupOuterShadow(uint8_t* pixels, int width, int height, int margin, float radius,
    float scale) noexcept
{
    if (pixels == nullptr || width <= 0 || height <= 0 || margin <= 0) {
        return;
    }
    const int innerWidth = width - margin * 2;
    const int innerHeight = height - margin * 2;
    if (innerWidth <= 2 || innerHeight <= 2) {
        return;
    }
    // Softer than the old 16px/0.20 contact shade so the Quick Settings plate
    // falls off the way the mock's outer shadow does.
    const float shadowWidth = std::max(1.0F, 22.0F * scale);
    const float shadowOffset = 3.0F * scale;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const float localX = static_cast<float>(x - margin) + 0.5F;
            const float localY = static_cast<float>(y - margin) + 0.5F;
            const float edge = PopupSquircleDistance(localX, localY,
                static_cast<float>(innerWidth), static_cast<float>(innerHeight), radius);
            if (edge <= 0.0F) {
                continue;
            }
            // Offset the virtual plate down, matching GlassPS's contact shade.
            const float shadowDistance = PopupSquircleDistance(localX, localY - shadowOffset,
                static_cast<float>(innerWidth), static_cast<float>(innerHeight), radius);
            if (shadowDistance >= shadowWidth) {
                continue;
            }
            const float t = 1.0F - std::clamp(std::max(shadowDistance, 0.0F) / shadowWidth,
                0.0F, 1.0F);
            const float smooth = t * t * (3.0F - 2.0F * t);
            uint8_t* pixel = pixels +
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4U;
            if (pixel[3] == 0) {
                pixel[0] = 0;
                pixel[1] = 0;
                pixel[2] = 0;
                pixel[3] = static_cast<uint8_t>(std::lround(255.0F * 0.11F * smooth));
            }
        }
    }
}

HFONT CreateFlyoutFont(int pixelHeight, int weight) {
    // LOGFONT metrics only - DrawFlyoutText rasterizes via DirectWrite grayscale
    // (NATURAL_SYMMETRIC + FLAT) so GDI lfQuality is unused for flyout ink.
    return CreateFontW(-pixelHeight, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        DockTextFontFace());
}

// Active flyout chrome ink (mirrors AdaptiveChromeInk). Set once per menu paint.
uint8_t g_flyoutInkR = DOCK_INK_R;
uint8_t g_flyoutInkG = DOCK_INK_G;
uint8_t g_flyoutInkB = DOCK_INK_B;

// Soft dark halo behind flyout text (no plate): set around text that sits on bare glass.
bool g_flyoutTextHalo = false;

void SetFlyoutChromeInk(uint8_t r, uint8_t g, uint8_t b) noexcept {
    g_flyoutInkR = r;
    g_flyoutInkG = g;
    g_flyoutInkB = b;
}

// AdaptiveChromeInk cut (dark ink over a light face) measured on the baked
// glass so glyphs follow whatever the panel actually sits over.
void SetFlyoutChromeInkForGlass(const uint8_t* pixels, int width, int height) noexcept {
    constexpr int kGrid = 8;
    constexpr float kLightFaceLuma = 0.55F;
    float lumaSum = 0.0F;
    int samples = 0;
    if (pixels != nullptr && width > 0 && height > 0) {
        for (int gy = 0; gy < kGrid; ++gy) {
            for (int gx = 0; gx < kGrid; ++gx) {
                const int x = (2 * gx + 1) * width / (2 * kGrid);
                const int y = (2 * gy + 1) * height / (2 * kGrid);
                const uint8_t* p = pixels + (static_cast<size_t>(y) * width + x) * 4U;
                if (p[3] == 0) {
                    continue;
                }
                lumaSum += (0.0722F * p[0] + 0.7152F * p[1] + 0.2126F * p[2]) / p[3];
                ++samples;
            }
        }
    }
    if (samples > 0 && lumaSum / static_cast<float>(samples) >= kLightFaceLuma) {
        SetFlyoutChromeInk(DOCK_INK_R, DOCK_INK_G, DOCK_INK_B);
    } else {
        SetFlyoutChromeInk(DOCK_CHROME_INK_R, DOCK_CHROME_INK_G, DOCK_CHROME_INK_B);
    }
}

void RemapPremulInkColor(std::vector<uint8_t>& pixels, uint8_t r, uint8_t g, uint8_t b) {
    for (size_t index = 0; index + 3 < pixels.size(); index += 4) {
        const unsigned alpha = pixels[index + 3];
        if (alpha == 0U) {
            continue;
        }
        pixels[index] = static_cast<uint8_t>((b * alpha + 127U) / 255U);
        pixels[index + 1] = static_cast<uint8_t>((g * alpha + 127U) / 255U);
        pixels[index + 2] = static_cast<uint8_t>((r * alpha + 127U) / 255U);
    }
}

float Srgb8ToLinear(uint8_t value) noexcept {
    const float c = static_cast<float>(value) / 255.0F;
    return c <= 0.04045F ? c / 12.92F : std::pow((c + 0.055F) / 1.055F, 2.4F);
}

IDWriteFactory* FlyoutDWriteFactory() {
    static IDWriteFactory* factory = nullptr;
    if (factory == nullptr) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(&factory)))) {
            factory = nullptr;
        }
    }
    return factory;
}

// Stack-resident COM renderer: refcount is a no-op (DrawFlyoutText owns lifetime).
struct FlyoutTextRenderer final : IDWriteTextRenderer {
    IDWriteBitmapRenderTarget* target = nullptr;
    IDWriteRenderingParams* params = nullptr;
    COLORREF color = RGB(255, 255, 255);

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) ||
            riid == __uuidof(IDWriteTextRenderer)) {
            *object = static_cast<IDWriteTextRenderer*>(this);
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* isDisabled) override {
        if (isDisabled == nullptr) {
            return E_POINTER;
        }
        *isDisabled = FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* transform) override {
        if (transform == nullptr || target == nullptr) {
            return E_POINTER;
        }
        target->GetCurrentTransform(transform);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixelsPerDip) override {
        if (pixelsPerDip == nullptr || target == nullptr) {
            return E_POINTER;
        }
        *pixelsPerDip = target->GetPixelsPerDip();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT baselineOriginX, FLOAT baselineOriginY,
        DWRITE_MEASURING_MODE measuringMode, DWRITE_GLYPH_RUN const* glyphRun,
        DWRITE_GLYPH_RUN_DESCRIPTION const*, IUnknown*) override {
        if (target == nullptr || params == nullptr || glyphRun == nullptr) {
            return E_POINTER;
        }
        return target->DrawGlyphRun(baselineOriginX, baselineOriginY, measuringMode, glyphRun,
            params, color, nullptr);
    }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, DWRITE_UNDERLINE const*,
        IUnknown*) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, DWRITE_STRIKETHROUGH const*,
        IUnknown*) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL,
        BOOL, IUnknown*) override {
        return S_OK;
    }
};

const std::array<uint8_t, 256>& FlyoutLightGammaLut() noexcept {
    static const auto kLightGammaLut = []() {
        std::array<uint8_t, 256> lut{};
        for (size_t i = 0; i < 256U; ++i) {
            const float c = static_cast<float>(i) / 255.0F;
            lut[i] = static_cast<uint8_t>(std::lround(std::pow(c, 1.0F / 1.8F) * 255.0F));
        }
        return lut;
    }();
    return kLightGammaLut;
}

void LinearCoverageToPremulInk(uint8_t* pixels, int width, int height, int strideBytes,
    uint8_t gray) {
    // DirectWrite renders with gamma=1.0 (linear coverage) and CompositePremul
    // blends in sRGB. For light ink on dark glass, sRGB blending erodes ~30%
    // of anti-aliased stem weight; gamma-encoding coverage (~1/1.8) restores
    // crisp stems matching macOS CoreText.
    const bool lightInk = (static_cast<unsigned>(g_flyoutInkR) * 54U +
        static_cast<unsigned>(g_flyoutInkG) * 183U +
        static_cast<unsigned>(g_flyoutInkB) * 19U) > (128U << 8U);
    const auto& lightGammaLut = FlyoutLightGammaLut();
    const unsigned inkB = g_flyoutInkB;
    const unsigned inkG = g_flyoutInkG;
    const unsigned inkR = g_flyoutInkR;
    for (int y = 0; y < height; ++y) {
        uint8_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(strideBytes);
        for (int x = 0; x < width; ++x) {
            uint8_t* px = row + static_cast<size_t>(x) * 4U;
            uint32_t word = 0;
            std::memcpy(&word, px, 4U);
            if ((word & 0x00FFFFFFU) == 0U) {
                px[0] = 0;
                px[1] = 0;
                px[2] = 0;
                px[3] = 0;
                continue;
            }
            // BitmapRenderTarget is BGRX; gamma=1.0 rendering params emit linear coverage.
            unsigned coverage =
                (static_cast<unsigned>(px[0]) * 19U +
                    static_cast<unsigned>(px[1]) * 183U +
                    static_cast<unsigned>(px[2]) * 54U) >>
                8U;
            if (lightInk) {
                coverage = lightGammaLut[coverage];
            }
            const unsigned alpha = Div255Round(coverage * gray);
            px[0] = static_cast<uint8_t>(Div255Round(inkB * alpha));
            px[1] = static_cast<uint8_t>(Div255Round(inkG * alpha));
            px[2] = static_cast<uint8_t>(Div255Round(inkR * alpha));
            px[3] = static_cast<uint8_t>(alpha);
        }
    }
}

// Fused linear-coverage conversion + premultiplied composite directly into dest:
// skips transparent background pixels (~85% of a text box) in one check without
// writing back to the scratch DIB or running a second CompositePremul pass.
void CompositeLinearCoverageText(uint8_t* dest, int destWidth, int destHeight, int destX, int destY,
    const uint8_t* srcBits, int width, int height, int srcStrideBytes, uint8_t gray) noexcept {
    const int x0 = std::max(0, -destX);
    const int x1 = std::min(width, destWidth - destX);
    const int y0 = std::max(0, -destY);
    const int y1 = std::min(height, destHeight - destY);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    const bool lightInk = (static_cast<unsigned>(g_flyoutInkR) * 54U +
        static_cast<unsigned>(g_flyoutInkG) * 183U +
        static_cast<unsigned>(g_flyoutInkB) * 19U) > (128U << 8U);
    const auto& lightGammaLut = FlyoutLightGammaLut();
    const unsigned inkB = g_flyoutInkB;
    const unsigned inkG = g_flyoutInkG;
    const unsigned inkR = g_flyoutInkR;
    for (int y = y0; y < y1; ++y) {
        const uint8_t* srcRow = srcBits + static_cast<size_t>(y) * static_cast<size_t>(srcStrideBytes);
        uint8_t* dstRow =
            dest + (static_cast<size_t>(destY + y) * static_cast<size_t>(destWidth) + destX) * 4U;
        for (int x = x0; x < x1; ++x) {
            const uint8_t* px = srcRow + static_cast<size_t>(x) * 4U;
            uint32_t word = 0;
            std::memcpy(&word, px, 4U);
            if ((word & 0x00FFFFFFU) == 0U) {
                continue;
            }
            unsigned coverage =
                (static_cast<unsigned>(px[0]) * 19U +
                    static_cast<unsigned>(px[1]) * 183U +
                    static_cast<unsigned>(px[2]) * 54U) >>
                8U;
            if (lightInk) {
                coverage = lightGammaLut[coverage];
            }
            const unsigned alpha = Div255Round(coverage * gray);
            if (alpha == 0U) {
                continue;
            }
            const unsigned sB = Div255Round(inkB * alpha);
            const unsigned sG = Div255Round(inkG * alpha);
            const unsigned sR = Div255Round(inkR * alpha);
            uint8_t* dst = dstRow + static_cast<size_t>(x) * 4U;
            if (alpha == 255U) {
                dst[0] = static_cast<uint8_t>(sB);
                dst[1] = static_cast<uint8_t>(sG);
                dst[2] = static_cast<uint8_t>(sR);
                dst[3] = 255U;
            } else {
                const unsigned inv = 255U - alpha;
                dst[0] = static_cast<uint8_t>(sB + Div255Round(dst[0] * inv));
                dst[1] = static_cast<uint8_t>(sG + Div255Round(dst[1] * inv));
                dst[2] = static_cast<uint8_t>(sR + Div255Round(dst[2] * inv));
                dst[3] = static_cast<uint8_t>(alpha + Div255Round(dst[3] * inv));
            }
        }
    }
}

// Per-thread DirectWrite state reused across DrawFlyoutText calls. A Quick
// Settings rebuild draws dozens of strings; recreating the GDI interop,
// rendering params, a DIB-backed render target and the text format per call
// dominated text cost. Only the text layout is per string now.
struct FlyoutDWriteCache {
    struct Format {
        std::wstring face;
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
        bool italic = false;
        float size = 0.0F;
        UINT layoutBits = 0;
        IDWriteTextFormat* format = nullptr;
    };
    IDWriteGdiInterop* interop = nullptr;
    IDWriteRenderingParams* params = nullptr;
    IDWriteBitmapRenderTarget* target = nullptr;
    int targetWidth = 0;
    int targetHeight = 0;
    uint8_t* targetBits = nullptr;
    int targetStrideBytes = 0;
    std::vector<Format> formats;
    std::vector<float> haloAlpha;
    std::vector<float> haloTemp;
    std::vector<uint8_t> haloShadow;

    FlyoutDWriteCache() = default;
    FlyoutDWriteCache(const FlyoutDWriteCache&) = delete;
    FlyoutDWriteCache& operator=(const FlyoutDWriteCache&) = delete;
    ~FlyoutDWriteCache() {
        ReleaseFormats();
        if (target != nullptr) {
            target->Release();
        }
        if (params != nullptr) {
            params->Release();
        }
        if (interop != nullptr) {
            interop->Release();
        }
    }
    void ReleaseFormats() noexcept {
        for (Format& entry : formats) {
            entry.format->Release();
        }
        formats.clear();
    }
};

FlyoutDWriteCache& FlyoutDWriteState() {
    thread_local FlyoutDWriteCache cache;
    return cache;
}

// Text format with alignment / wrapping / ellipsis applied, cached by font and
// the DT_* bits that map onto format state.
IDWriteTextFormat* FlyoutTextFormat(IDWriteFactory* factory, FlyoutDWriteCache& cache, const wchar_t* face,
    DWRITE_FONT_WEIGHT weight, bool italic, float size, UINT format) {
    constexpr UINT kLayoutBits = DT_CENTER | DT_RIGHT | DT_VCENTER | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS;
    const UINT layoutBits = format & kLayoutBits;
    for (const FlyoutDWriteCache::Format& entry : cache.formats) {
        if (entry.weight == weight && entry.italic == italic && entry.size == size &&
            entry.layoutBits == layoutBits && entry.face == face) {
            return entry.format;
        }
    }
    IDWriteTextFormat* textFormat = nullptr;
    if (FAILED(factory->CreateTextFormat(face, nullptr, weight,
            italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
            L"en-us", &textFormat)) ||
        textFormat == nullptr) {
        return nullptr;
    }
    if ((format & DT_CENTER) != 0U) {
        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if ((format & DT_RIGHT) != 0U) {
        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    } else {
        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    if ((format & DT_VCENTER) != 0U) {
        textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else if ((format & DT_BOTTOM) != 0U) {
        textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_FAR);
    } else {
        textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    textFormat->SetWordWrapping(
        (format & DT_SINGLELINE) != 0U ? DWRITE_WORD_WRAPPING_NO_WRAP : DWRITE_WORD_WRAPPING_WRAP);
    if ((format & DT_END_ELLIPSIS) != 0U) {
        IDWriteInlineObject* ellipsis = nullptr;
        if (SUCCEEDED(factory->CreateEllipsisTrimmingSign(textFormat, &ellipsis)) && ellipsis != nullptr) {
            // Character granularity like GDI's DT_END_ELLIPSIS: word granularity
            // dropped whole words ("Tap to boost" -> "Tap to") in narrow tiles.
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            textFormat->SetTrimming(&trimming, ellipsis);
            ellipsis->Release();
        }
    }
    // DPI changes mint new sizes; keep the cache bounded.
    if (cache.formats.size() >= 96U) {
        cache.ReleaseFormats();
    }
    FlyoutDWriteCache::Format entry;
    entry.face = face;
    entry.weight = weight;
    entry.italic = italic;
    entry.size = size;
    entry.layoutBits = layoutBits;
    entry.format = textFormat;
    cache.formats.push_back(std::move(entry));
    return textFormat;
}

// Render target at least width x height. It only grows; callers read their own
// width x height corner, which is cleared before every draw.
IDWriteBitmapRenderTarget* FlyoutRenderTarget(IDWriteFactory* factory, FlyoutDWriteCache& cache, int width,
    int height) {
    if (cache.interop == nullptr && (FAILED(factory->GetGdiInterop(&cache.interop)) || cache.interop == nullptr)) {
        cache.interop = nullptr;
        return nullptr;
    }
    if (cache.params == nullptr) {
        // gamma=1 -> linear coverage in RGB; clearTypeLevel=0 + FLAT -> grayscale AA
        // (no RGB fringes). enhancedContrast=0 avoids stem fattening that reads soft.
        if (FAILED(factory->CreateCustomRenderingParams(1.0F, 0.0F, 0.0F, DWRITE_PIXEL_GEOMETRY_FLAT,
                DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, &cache.params)) ||
            cache.params == nullptr) {
            cache.params = nullptr;
            return nullptr;
        }
    }
    bool refreshTargetBits = false;
    if (cache.target == nullptr) {
        HDC screen = GetDC(nullptr);
        if (screen == nullptr) {
            return nullptr;
        }
        const int initialW = std::max(width, 256);
        const int initialH = std::max(height, 64);
        const HRESULT hr = cache.interop->CreateBitmapRenderTarget(screen, initialW, initialH, &cache.target);
        ReleaseDC(nullptr, screen);
        if (FAILED(hr) || cache.target == nullptr) {
            cache.target = nullptr;
            return nullptr;
        }
        cache.target->SetPixelsPerDip(1.0F);
        cache.targetWidth = initialW;
        cache.targetHeight = initialH;
        refreshTargetBits = true;
    } else if (width > cache.targetWidth || height > cache.targetHeight) {
        const int grownW = std::max(width, cache.targetWidth);
        const int grownH = std::max(height, cache.targetHeight);
        if (FAILED(cache.target->Resize(static_cast<UINT32>(grownW), static_cast<UINT32>(grownH)))) {
            return nullptr;
        }
        cache.targetWidth = grownW;
        cache.targetHeight = grownH;
        refreshTargetBits = true;
    }
    if (refreshTargetBits || cache.targetBits == nullptr) {
        cache.targetBits = nullptr;
        cache.targetStrideBytes = 0;
        HDC memory = cache.target->GetMemoryDC();
        HBITMAP dib = memory != nullptr ? static_cast<HBITMAP>(GetCurrentObject(memory, OBJ_BITMAP)) : nullptr;
        BITMAP bm{};
        if (dib == nullptr || GetObjectW(dib, sizeof(bm), &bm) == 0 || bm.bmBits == nullptr ||
            bm.bmBitsPixel != 32) {
            return nullptr;
        }
        cache.targetBits = static_cast<uint8_t*>(bm.bmBits);
        cache.targetStrideBytes = bm.bmWidthBytes;
    }
    return cache.target;
}

bool DrawFlyoutTextDirectWrite(uint8_t* dest, int destWidth, int destHeight, RECT bounds,
    HFONT font, const std::wstring& text, UINT format, uint8_t gray, int underlineFrom) {
    IDWriteFactory* factory = FlyoutDWriteFactory();
    if (factory == nullptr) {
        return false;
    }

    LOGFONTW logFont{};
    if (GetObjectW(font, sizeof(logFont), &logFont) == 0) {
        return false;
    }
    const float fontEmSize = logFont.lfHeight < 0 ? static_cast<float>(-logFont.lfHeight)
                                                  : static_cast<float>(logFont.lfHeight);
    if (fontEmSize <= 0.0F) {
        return false;
    }

    const int width = std::max(1L, bounds.right - bounds.left);
    const int height = std::max(1L, bounds.bottom - bounds.top);

    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
    if (logFont.lfWeight > 0) {
        weight = static_cast<DWRITE_FONT_WEIGHT>(std::clamp(logFont.lfWeight, 1L, 999L));
    }

    const wchar_t* face =
        logFont.lfFaceName[0] != L'\0' ? logFont.lfFaceName : DockTextFontFace();
    FlyoutDWriteCache& cache = FlyoutDWriteState();
    IDWriteTextFormat* textFormat =
        FlyoutTextFormat(factory, cache, face, weight, logFont.lfItalic != 0, fontEmSize, format);
    if (textFormat == nullptr) {
        return false;
    }

    IDWriteTextLayout* layout = nullptr;
    if (FAILED(factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), textFormat,
            static_cast<FLOAT>(width), static_cast<FLOAT>(height), &layout)) ||
        layout == nullptr) {
        return false;
    }
    if (underlineFrom >= 0 && static_cast<size_t>(underlineFrom) < text.size()) {
        const DWRITE_TEXT_RANGE range{
            static_cast<UINT32>(underlineFrom),
            static_cast<UINT32>(text.size() - static_cast<size_t>(underlineFrom))};
        layout->SetUnderline(TRUE, range);
    }

    IDWriteBitmapRenderTarget* target = FlyoutRenderTarget(factory, cache, width, height);
    if (target == nullptr || cache.targetBits == nullptr || cache.targetStrideBytes <= 0) {
        layout->Release();
        return false;
    }
    uint8_t* bits = cache.targetBits;
    const int strideBytes = cache.targetStrideBytes;
    // Clear this string's width x height corner to black (BGRX; DrawGlyphRun
    // blends white text over RGB and conversion ignores the X byte).
    const size_t rowBytes = static_cast<size_t>(width) * 4U;
    for (int y = 0; y < height; ++y) {
        std::memset(bits + static_cast<size_t>(y) * static_cast<size_t>(strideBytes), 0, rowBytes);
    }

    FlyoutTextRenderer renderer;
    renderer.target = target;
    renderer.params = cache.params;
    renderer.color = RGB(255, 255, 255);
    const HRESULT drawHr = layout->Draw(nullptr, &renderer, 0.0F, 0.0F);
    layout->Release();
    if (FAILED(drawHr)) {
        return false;
    }

    if (!g_flyoutTextHalo) {
        CompositeLinearCoverageText(dest, destWidth, destHeight, bounds.left, bounds.top,
            bits, width, height, strideBytes, gray);
        return true;
    }

    LinearCoverageToPremulInk(bits, width, height, strideBytes, gray);
    // Blurred (r=2, two passes) copy of the glyph alpha as a dark shadow under the ink.
    const size_t total = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<float>& a = cache.haloAlpha;
    std::vector<float>& tmp = cache.haloTemp;
    std::vector<uint8_t>& shadow = cache.haloShadow;
    a.resize(total);
    tmp.resize(total);
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = bits + static_cast<size_t>(y) * static_cast<size_t>(strideBytes);
        float* aRow = a.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
        for (int x = 0; x < width; ++x) {
            aRow[x] = row[static_cast<size_t>(x) * 4U + 3U] * (1.0F / 255.0F);
        }
    }
    for (int pass = 0; pass < 2; ++pass) {
        for (int y = 0; y < height; ++y) {
            const float* srcRow = a.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
            float* dstRow = tmp.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
            for (int x = 0; x < width; ++x) {
                float s = 0.0F;
                for (int k = -2; k <= 2; ++k) {
                    s += srcRow[std::clamp(x + k, 0, width - 1)];
                }
                dstRow[x] = s * 0.2F;
            }
        }
        for (int y = 0; y < height; ++y) {
            float* dstRow = a.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
            const float* r0 = tmp.data() + static_cast<size_t>(std::clamp(y - 2, 0, height - 1)) * width;
            const float* r1 = tmp.data() + static_cast<size_t>(std::clamp(y - 1, 0, height - 1)) * width;
            const float* r2 = tmp.data() + static_cast<size_t>(y) * width;
            const float* r3 = tmp.data() + static_cast<size_t>(std::clamp(y + 1, 0, height - 1)) * width;
            const float* r4 = tmp.data() + static_cast<size_t>(std::clamp(y + 2, 0, height - 1)) * width;
            for (int x = 0; x < width; ++x) {
                dstRow[x] = (r0[x] + r1[x] + r2[x] + r3[x] + r4[x]) * 0.2F;
            }
        }
    }
    shadow.assign(total * 4U, 0);
    for (size_t i = 0; i < total; ++i) {
        shadow[i * 4U + 3U] = static_cast<uint8_t>(std::clamp(a[i] * 1.8F, 0.0F, 0.62F) * 255.0F);
    }
    CompositePremul(dest, destWidth, destHeight, bounds.left, bounds.top, shadow.data(),
        width, height);
    for (int y = 0; y < height; ++y) {
        CompositePremul(dest, destWidth, destHeight, bounds.left, bounds.top + y,
            bits + static_cast<size_t>(y) * static_cast<size_t>(strideBytes), width, 1);
    }
    return true;
}

void DrawFlyoutTextGdiFallback(uint8_t* dest, int destWidth, int destHeight, RECT bounds,
    HFONT font, const std::wstring& text, UINT format, uint8_t gray, int underlineFrom) {
    // 1x ANTIALIASED + linear coverage (no box downsample). Used only if DWrite fails.
    const int width = std::max(1L, bounds.right - bounds.left);
    const int height = std::max(1L, bounds.bottom - bounds.top);

    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return;
    }
    HDC memory = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (memory == nullptr) {
        return;
    }

    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = width;
    header.bV5Height = -height;
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00ff0000U;
    header.bV5GreenMask = 0x0000ff00U;
    header.bV5BlueMask = 0x000000ffU;
    header.bV5AlphaMask = 0xff000000U;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(memory, reinterpret_cast<const BITMAPINFO*>(&header),
        DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr || bits == nullptr) {
        DeleteDC(memory);
        return;
    }
    HFONT underlineFont = nullptr;
    HFONT drawFont = font;
    if (underlineFrom >= 0) {
        LOGFONTW logFont{};
        if (GetObjectW(font, sizeof(logFont), &logFont) != 0) {
            logFont.lfUnderline = TRUE;
            underlineFont = CreateFontIndirectW(&logFont);
            if (underlineFont != nullptr) {
                drawFont = underlineFont;
            }
        }
    }
    HGDIOBJ previousBitmap = SelectObject(memory, bitmap);
    HGDIOBJ previousFont = SelectObject(memory, drawFont);
    {
        auto* px = static_cast<uint8_t*>(bits);
        const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
        for (size_t i = 0; i < count; ++i) {
            px[i * 4U + 0] = 0;
            px[i * 4U + 1] = 0;
            px[i * 4U + 2] = 0;
            px[i * 4U + 3] = 255;
        }
    }
    SetBkColor(memory, RGB(0, 0, 0));
    SetBkMode(memory, OPAQUE);
    SetTextColor(memory, RGB(255, 255, 255));
    RECT local{0, 0, width, height};
    DrawTextW(memory, text.c_str(), static_cast<int>(text.size()), &local, format | DT_NOPREFIX);

    auto* src = static_cast<uint8_t*>(bits);
    const size_t byteCount = static_cast<size_t>(width) * static_cast<size_t>(height) * 4U;
    for (size_t index = 0; index + 3 < byteCount; index += 4) {
        const float linear =
            Srgb8ToLinear(src[index]) * (19.0F / 256.0F) +
            Srgb8ToLinear(src[index + 1]) * (183.0F / 256.0F) +
            Srgb8ToLinear(src[index + 2]) * (54.0F / 256.0F);
        const unsigned coverage =
            static_cast<unsigned>(std::lround(std::clamp(linear, 0.0F, 1.0F) * 255.0F));
        const unsigned alpha = (coverage * gray + 127U) / 255U;
        src[index] = static_cast<uint8_t>((g_flyoutInkB * alpha + 127U) / 255U);
        src[index + 1] = static_cast<uint8_t>((g_flyoutInkG * alpha + 127U) / 255U);
        src[index + 2] = static_cast<uint8_t>((g_flyoutInkR * alpha + 127U) / 255U);
        src[index + 3] = static_cast<uint8_t>(alpha);
    }
    CompositePremul(dest, destWidth, destHeight, bounds.left, bounds.top, src, width, height);
    SelectObject(memory, previousFont);
    SelectObject(memory, previousBitmap);
    if (underlineFont != nullptr) {
        DeleteObject(underlineFont);
    }
    DeleteObject(bitmap);
    DeleteDC(memory);
}

void DrawFlyoutText(uint8_t* dest, int destWidth, int destHeight, RECT bounds, HFONT font,
    const std::wstring& text, UINT format, uint8_t gray, int underlineFrom = -1) {
    if (dest == nullptr || font == nullptr || text.empty()) {
        return;
    }
    // Device-pixel DirectWrite grayscale alpha mask: sharp at HostDpi without
    // ClearType RGB fringes and without the soft 2x box-downsample of 1.1.38.
    // Flyout HWND sizes already match the layered DIB (PerMonitorV2); no DIP stretch.
    // underlineFrom is a character index; negative leaves the run plain.
    if (!DrawFlyoutTextDirectWrite(dest, destWidth, destHeight, bounds, font, text, format, gray,
            underlineFrom)) {
        DrawFlyoutTextGdiFallback(dest, destWidth, destHeight, bounds, font, text, format, gray,
            underlineFrom);
    }
}

void FillCirclePremul(uint8_t* dest, int destWidth, int destHeight, float cx, float cy,
    float radius, float alpha, bool useInk = false) {
    const float inkB = useInk ? static_cast<float>(g_flyoutInkB) / 255.0F : 1.0F;
    const float inkG = useInk ? static_cast<float>(g_flyoutInkG) / 255.0F : 1.0F;
    const float inkR = useInk ? static_cast<float>(g_flyoutInkR) / 255.0F : 1.0F;
    const int left = std::max(0, static_cast<int>(std::floor(cx - radius - 1.0F)));
    const int top = std::max(0, static_cast<int>(std::floor(cy - radius - 1.0F)));
    const int right = std::min(destWidth, static_cast<int>(std::ceil(cx + radius + 1.0F)));
    const int bottom = std::min(destHeight, static_cast<int>(std::ceil(cy + radius + 1.0F)));
    const float aa = 1.15F;
    PremulConstant solid;
    solid.pixel[0] = static_cast<uint8_t>(std::lround(255.0F * alpha * inkB));
    solid.pixel[1] = static_cast<uint8_t>(std::lround(255.0F * alpha * inkG));
    solid.pixel[2] = static_cast<uint8_t>(std::lround(255.0F * alpha * inkR));
    solid.pixel[3] = static_cast<uint8_t>(std::lround(255.0F * alpha));
    FillCoverageSpans(dest, destWidth, left, top, right, bottom, solid,
        [&](int x, int y) {
            const float dx = static_cast<float>(x) + 0.5F - cx;
            const float dy = static_cast<float>(y) + 0.5F - cy;
            return 1.0F - std::clamp((std::sqrt(dx * dx + dy * dy) - radius) / aa + 0.5F, 0.0F, 1.0F);
        },
        [&](uint8_t* dst, int, int, float coverage) {
            const float srcA = coverage * alpha;
            const uint8_t pixel[4] = {
                static_cast<uint8_t>(std::lround(255.0F * srcA * inkB)),
                static_cast<uint8_t>(std::lround(255.0F * srcA * inkG)),
                static_cast<uint8_t>(std::lround(255.0F * srcA * inkR)),
                static_cast<uint8_t>(std::lround(255.0F * srcA)),
            };
            CompositePremulPixel(dst, pixel);
        });
}

void FillRectPremul(uint8_t* dest, int destWidth, int destHeight, RECT bounds, float alpha) {
    const float a = std::clamp(alpha, 0.0F, 1.0F);
    const uint8_t pixel[4] = {
        static_cast<uint8_t>(std::lround(static_cast<float>(g_flyoutInkB) * a)),
        static_cast<uint8_t>(std::lround(static_cast<float>(g_flyoutInkG) * a)),
        static_cast<uint8_t>(std::lround(static_cast<float>(g_flyoutInkR) * a)),
        static_cast<uint8_t>(std::lround(255.0F * a)),
    };
    CompositeConstantPremulRect(dest, destWidth, destHeight, bounds, pixel);
}

void FillRectColorPremul(uint8_t* dest, int destWidth, int destHeight, RECT bounds, float alpha,
    uint8_t blue, uint8_t green, uint8_t red) {
    const float a = std::clamp(alpha, 0.0F, 1.0F);
    const uint8_t pixel[4] = {
        static_cast<uint8_t>(std::lround(static_cast<float>(blue) * a)),
        static_cast<uint8_t>(std::lround(static_cast<float>(green) * a)),
        static_cast<uint8_t>(std::lround(static_cast<float>(red) * a)),
        static_cast<uint8_t>(std::lround(255.0F * a)),
    };
    CompositeConstantPremulRect(dest, destWidth, destHeight, bounds, pixel);
}

void FillPillColorPremul(uint8_t* dest, int destWidth, int destHeight, float cxLeft,
    float cxRight, float cy, float radius, float alpha, uint8_t blue, uint8_t green,
    uint8_t red) {
    // Single-pass "stadium" rasterization: distance to the horizontal segment
    // [cxLeft, cxRight], composited exactly once per pixel. Drawing a pill as
    // rect + two circles instead double-paints the overlap (src-over applied
    // twice), which leaves a visible semicircle seam where each cap meets the
    // middle.
    if (cxRight < cxLeft) {
        const float swap = cxLeft;
        cxLeft = cxRight;
        cxRight = swap;
    }
    const int left = std::max(0, static_cast<int>(std::floor(cxLeft - radius - 1.0F)));
    const int top = std::max(0, static_cast<int>(std::floor(cy - radius - 1.0F)));
    const int right = std::min(destWidth, static_cast<int>(std::ceil(cxRight + radius + 1.0F)));
    const int bottom = std::min(destHeight, static_cast<int>(std::ceil(cy + radius + 1.0F)));
    const float aa = 1.15F;
    PremulConstant solid;
    solid.pixel[0] = static_cast<uint8_t>(std::lround(static_cast<float>(blue) * alpha));
    solid.pixel[1] = static_cast<uint8_t>(std::lround(static_cast<float>(green) * alpha));
    solid.pixel[2] = static_cast<uint8_t>(std::lround(static_cast<float>(red) * alpha));
    solid.pixel[3] = static_cast<uint8_t>(std::lround(255.0F * alpha));
    FillCoverageSpans(dest, destWidth, left, top, right, bottom, solid,
        [&](int x, int y) {
            const float px = static_cast<float>(x) + 0.5F;
            const float py = static_cast<float>(y) + 0.5F;
            const float dx = px < cxLeft ? cxLeft - px : (px > cxRight ? px - cxRight : 0.0F);
            const float dy = py - cy;
            return 1.0F - std::clamp((std::sqrt(dx * dx + dy * dy) - radius) / aa + 0.5F, 0.0F, 1.0F);
        },
        [&](uint8_t* dst, int, int, float coverage) {
            const float srcA = coverage * alpha;
            const uint8_t pixel[4] = {
                static_cast<uint8_t>(std::lround(static_cast<float>(blue) * srcA)),
                static_cast<uint8_t>(std::lround(static_cast<float>(green) * srcA)),
                static_cast<uint8_t>(std::lround(static_cast<float>(red) * srcA)),
                static_cast<uint8_t>(std::lround(255.0F * srcA)),
            };
            CompositePremulPixel(dst, pixel);
        });
}

// Same superellipse as SdSquircleBox in Shaders.hlsl (n = 4). Negative inside.
float SdSquircleBox(float px, float py, float cx, float cy, float halfW, float halfH,
    float radius) noexcept {
    const float cap = std::min(halfW, halfH);
    radius = std::clamp(radius, 0.0F, std::max(0.0F, cap));
    const float qx = std::abs(px - cx) - (halfW - radius);
    const float qy = std::abs(py - cy) - (halfH - radius);
    const float ax = std::max(qx, 0.0F);
    const float ay = std::max(qy, 0.0F);
    const float quartic = ax * ax * ax * ax + ay * ay * ay * ay;
    const float outside = std::sqrt(std::sqrt(std::max(quartic, 0.0F)));
    const float inside = std::min(std::max(qx, qy), 0.0F);
    return outside + inside - radius;
}

float SquircleCoverage(float signedDistance) noexcept {
    constexpr float aa = 1.15F;
    return 1.0F - std::clamp(signedDistance / aa + 0.5F, 0.0F, 1.0F);
}

void CompositeCoverage(uint8_t* dest, int destWidth, int destHeight, int x, int y,
    float coverage, float alpha, uint8_t blue, uint8_t green, uint8_t red) {
    if (coverage <= 0.0F || alpha <= 0.0F) {
        return;
    }
    if (x < 0 || y < 0 || x >= destWidth || y >= destHeight) {
        return;
    }
    const float srcA = coverage * alpha;
    const uint8_t pixel[4] = {
        static_cast<uint8_t>(std::lround(static_cast<float>(blue) * srcA)),
        static_cast<uint8_t>(std::lround(static_cast<float>(green) * srcA)),
        static_cast<uint8_t>(std::lround(static_cast<float>(red) * srcA)),
        static_cast<uint8_t>(std::lround(255.0F * srcA)),
    };
    CompositePremulPixel(dest + (static_cast<size_t>(y) * destWidth + x) * 4U, pixel);
}

// Nested panel controls. The plate uses DOCK_CORNER_RADIUS_PT (20); chips inside
// it use 12pt so corners stay in the same family without swallowing a short row.
float ContentSquircleRadius(const RECT& bounds, float scale) noexcept {
    const float w = static_cast<float>(std::max(1L, bounds.right - bounds.left));
    const float h = static_cast<float>(std::max(1L, bounds.bottom - bounds.top));
    const float cap = 0.5F * std::min(w, h);
    return std::min(cap, std::max(6.0F * scale, 12.0F * scale));
}

void FillSquircleColorPremul(uint8_t* dest, int destWidth, int destHeight, RECT bounds,
    float radius, float alpha, uint8_t blue, uint8_t green, uint8_t red) {
    if (alpha <= 0.0F || bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
        return;
    }
    const float halfW = 0.5F * static_cast<float>(bounds.right - bounds.left);
    const float halfH = 0.5F * static_cast<float>(bounds.bottom - bounds.top);
    const float cx = 0.5F * static_cast<float>(bounds.left + bounds.right);
    const float cy = 0.5F * static_cast<float>(bounds.top + bounds.bottom);
    const int left = std::max(0, static_cast<int>(bounds.left) - 1);
    const int top = std::max(0, static_cast<int>(bounds.top) - 1);
    const int right = std::min(destWidth, static_cast<int>(bounds.right) + 1);
    const int bottom = std::min(destHeight, static_cast<int>(bounds.bottom) + 1);
    PremulConstant solid;
    solid.pixel[0] = static_cast<uint8_t>(std::lround(static_cast<float>(blue) * alpha));
    solid.pixel[1] = static_cast<uint8_t>(std::lround(static_cast<float>(green) * alpha));
    solid.pixel[2] = static_cast<uint8_t>(std::lround(static_cast<float>(red) * alpha));
    solid.pixel[3] = static_cast<uint8_t>(std::lround(255.0F * alpha));
    FillCoverageSpans(dest, destWidth, left, top, right, bottom, solid,
        [&](int x, int y) {
            return SquircleCoverage(SdSquircleBox(static_cast<float>(x) + 0.5F, static_cast<float>(y) + 0.5F,
                cx, cy, halfW, halfH, radius));
        },
        [&](uint8_t*, int x, int y, float coverage) {
            CompositeCoverage(dest, destWidth, destHeight, x, y, coverage, alpha, blue, green, red);
        });
}

void FillSquirclePremul(uint8_t* dest, int destWidth, int destHeight, RECT bounds, float radius,
    float alpha) {
    FillSquircleColorPremul(dest, destWidth, destHeight, bounds, radius, alpha, g_flyoutInkB,
        g_flyoutInkG, g_flyoutInkR);
}

std::wstring NotifyIconTitle(const TrayNotifyIcon& icon) {
    if (!icon.tip.empty()) {
        const size_t cut = icon.tip.find_first_of(L"\r\n");
        std::wstring title = cut == std::wstring::npos ? icon.tip : icon.tip.substr(0, cut);
        const size_t dash = title.find(L" - ");
        if (dash != std::wstring::npos && dash > 0) {
            title.resize(dash);
        }
        return title;
    }
    std::wstring name = icon.exeName;
    const size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        name = name.substr(slash + 1);
    }
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        name.resize(dot);
    }
    return name;
}

std::wstring NotifyIconStatus(const TrayNotifyIcon& icon) {
    std::wstring status;
    const size_t cut = icon.tip.find_first_of(L"\r\n");
    if (cut != std::wstring::npos && cut + 1 < icon.tip.size()) {
        size_t start = cut + 1;
        while (start < icon.tip.size() &&
            (icon.tip[start] == L'\n' || icon.tip[start] == L'\r' ||
                std::iswspace(icon.tip[start]) != 0)) {
            ++start;
        }
        status = icon.tip.substr(start);
    } else {
        const size_t dash = icon.tip.find(L" - ");
        if (dash != std::wstring::npos && dash + 3 < icon.tip.size()) {
            status = icon.tip.substr(dash + 3);
        }
    }
    const size_t line = status.find_first_of(L"\r\n");
    if (line != std::wstring::npos) {
        status.resize(line);
    }
    const size_t paren = status.find(L" (");
    if (paren != std::wstring::npos && paren > 0) {
        status.resize(paren);
    }
    const size_t end = status.find_last_not_of(L" \t");
    if (end == std::wstring::npos) {
        return {};
    }
    status.resize(end + 1);
    return status;
}

bool IsVisibleUncloakedWindow(HWND window) {
    if (window == nullptr || IsWindowVisible(window) == FALSE) {
        return false;
    }
    int cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0) {
        return false;
    }
    return true;
}

bool RectsEqual(const RECT& left, const RECT& right) noexcept {
    return left.left == right.left && left.top == right.top && left.right == right.right &&
        left.bottom == right.bottom;
}

bool MonitorRect(HMONITOR monitor, RECT& bounds) noexcept {
    MONITORINFO information{sizeof(information)};
    if (monitor == nullptr || GetMonitorInfoW(monitor, &information) == FALSE) {
        return false;
    }
    bounds = information.rcMonitor;
    return true;
}

bool PrimaryWorkAreaIs(const RECT& expected) noexcept {
    RECT work{};
    return SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0) != FALSE && RectsEqual(work, expected);
}

const GUID kMonitorPowerOnGuid{0x02731015, 0x4510, 0x4526,
    {0x99, 0xe6, 0xe5, 0xa1, 0x7e, 0xbd, 0x1a, 0xea}};

UINT GetTaskbarAppBarState() noexcept {
    APPBARDATA data{};
    data.cbSize = sizeof(data);
    return static_cast<UINT>(SHAppBarMessage(ABM_GETSTATE, &data));
}

void SetTaskbarAppBarState(UINT state) noexcept {
    APPBARDATA data{};
    data.cbSize = sizeof(data);
    data.hWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    data.lParam = static_cast<LPARAM>(state);
    SHAppBarMessage(ABM_SETSTATE, &data);
}

void HideTaskbarWindow(HWND taskbar) noexcept {
    if (taskbar == nullptr || IsWindow(taskbar) == FALSE) {
        return;
    }
    // SWP_ASYNCWINDOWPOS avoids stalling the dock UI thread if Explorer's
    // taskbar window is still busy initializing during Windows logon.
    SetWindowPos(taskbar, HWND_BOTTOM, 0, 0, 0, 0,
        SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

constexpr wchar_t kExplorerAdvancedKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";
constexpr wchar_t kMultiMonTaskbarValue[] = L"MMTaskbarEnabled";

bool ReadDwordValue(const wchar_t* valueName, DWORD& value) noexcept {
    DWORD size = sizeof(value);
    DWORD type = 0;
    return RegGetValueW(HKEY_CURRENT_USER, kExplorerAdvancedKey, valueName, RRF_RT_REG_DWORD, &type,
               &value, &size) == ERROR_SUCCESS;
}

void WriteDwordValue(const wchar_t* valueName, DWORD value) noexcept {
    RegSetKeyValueW(HKEY_CURRENT_USER, kExplorerAdvancedKey, valueName, REG_DWORD, &value,
        sizeof(value));
}

BOOL CALLBACK CollectMonitorBounds(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    MONITORINFO information{sizeof(information)};
    if (GetMonitorInfoW(monitor, &information) == FALSE) {
        return TRUE;
    }
    auto* monitors = reinterpret_cast<std::vector<std::pair<HMONITOR, RECT>>*>(data);
    monitors->push_back({monitor, information.rcMonitor});
    return TRUE;
}

LRESULT CALLBACK FullscreenClaimProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    if (message == WM_ERASEBKGND) {
        return 1;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

INPUT KeyboardInput(WORD key, DWORD flags) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = key;
    input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(key, MAPVK_VK_TO_VSC));
    input.ki.dwFlags = flags;
    return input;
}

bool SendWinKey() {
    // Scan code 0x5B plus EXTENDEDKEY. wVk alone is dropped on some builds when
    // the dock's click did not move foreground (the input window is NOACTIVATE).
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wScan = 0x5B;
    inputs[0].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY;
    inputs[1] = inputs[0];
    inputs[1].ki.dwFlags |= KEYEVENTF_KEYUP;
    return SendInput(static_cast<UINT>(std::size(inputs)), inputs, sizeof(INPUT)) ==
        static_cast<UINT>(std::size(inputs));
}

bool SendCtrlEsc() {
    INPUT inputs[4]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_CONTROL;
    inputs[0].ki.wScan = 0x1D;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = VK_ESCAPE;
    inputs[1].ki.wScan = 0x01;
    inputs[2] = inputs[1];
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3] = inputs[0];
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    return SendInput(static_cast<UINT>(std::size(inputs)), inputs, sizeof(INPUT)) ==
        static_cast<UINT>(std::size(inputs));
}

bool GrantExplorerForeground(HWND tray) noexcept {
    DWORD processId = 0;
    if (tray != nullptr) {
        GetWindowThreadProcessId(tray, &processId);
    }
    if (processId != 0) {
        return AllowSetForegroundWindow(processId) != FALSE;
    }
    return AllowSetForegroundWindow(ASFW_ANY) != FALSE;
}

bool TriggerStartViaSysCommand(HWND fallbackWindow) {
    // WM_SYSCOMMAND / SC_TASKLIST goes directly to explorer.exe (medium
    // integrity), so UIPI does not drop it when an elevated app holds
    // foreground, foreground keyboard hooks cannot swallow it, and posting to
    // Shell_TrayWnd serializes behind MarkFullscreenWindow(FALSE).
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    static_cast<void>(GrantExplorerForeground(tray));
    if (tray != nullptr && PostMessageW(tray, WM_SYSCOMMAND, SC_TASKLIST, 0) != FALSE) {
        return true;
    }
    if (fallbackWindow != nullptr &&
        PostMessageW(fallbackWindow, WM_SYSCOMMAND, SC_TASKLIST, 0) != FALSE) {
        return true;
    }
    return false;
}

bool InjectStartHotkey(bool useCtrlEsc = false) {
    // A NOACTIVATE dock click leaves the previous app in front. Join its
    // thread and hand foreground to Explorer when possible before SendInput.
    HWND foreground = GetForegroundWindow();
    DWORD foregroundThread = 0;
    if (foreground != nullptr) {
        foregroundThread = GetWindowThreadProcessId(foreground, nullptr);
    }
    const DWORD thisThread = GetCurrentThreadId();
    const bool attached = foreground != nullptr && IsHungAppWindow(foreground) == FALSE &&
        foregroundThread != 0 && foregroundThread != thisThread &&
        AttachThreadInput(thisThread, foregroundThread, TRUE) != FALSE;

    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    static_cast<void>(GrantExplorerForeground(tray));
    if (tray != nullptr && IsWindowVisible(tray) != FALSE) {
        SetForegroundWindow(tray);
    }

    bool opened = useCtrlEsc ? SendCtrlEsc() : SendWinKey();
    if (!opened && !useCtrlEsc) {
        opened = SendCtrlEsc();
    }

    if (attached) {
        AttachThreadInput(thisThread, foregroundThread, FALSE);
    }
    return opened;
}


bool IsWindowProcessElevated(HWND window) noexcept {
    if (window == nullptr) {
        return false;
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId == 0) {
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr) {
        // Access denied often means a higher-integrity process when we are not elevated.
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    HANDLE token = nullptr;
    bool elevated = false;
    if (OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE) {
        TOKEN_ELEVATION elevation{};
        DWORD returned = 0;
        if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation),
                &returned) != FALSE) {
            elevated = elevation.TokenIsElevated != 0;
        }
        CloseHandle(token);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        // Medium IL can open PROCESS_QUERY_LIMITED_INFORMATION on a High IL
        // process, then get ERROR_ACCESS_DENIED on OpenProcessToken.
        elevated = true;
    }
    CloseHandle(process);
    return elevated;
}

struct CoreWindowProcessQuery {
    const std::wstring_view* names = nullptr;
    size_t nameCount = 0;
    bool requireVisible = true;
    HWND found = nullptr;
};

BOOL CALLBACK EnumCoreWindowByProcess(HWND window, LPARAM data) {
    auto* query = reinterpret_cast<CoreWindowProcessQuery*>(data);
    if (query->requireVisible && IsWindowVisible(window) == FALSE) {
        return TRUE;
    }
    wchar_t className[64]{};
    if (GetClassNameW(window, className, static_cast<int>(std::size(className))) == 0 ||
        std::wstring_view(className) != L"Windows.UI.Core.CoreWindow") {
        return TRUE;
    }
    if (query->requireVisible) {
        int cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
            cloaked != 0) {
            return TRUE;
        }
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId == 0 || processId == GetCurrentProcessId()) {
        return TRUE;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr) {
        return TRUE;
    }
    wchar_t imagePath[MAX_PATH]{};
    DWORD pathSize = static_cast<DWORD>(std::size(imagePath));
    const BOOL queried = QueryFullProcessImageNameW(process, 0, imagePath, &pathSize);
    CloseHandle(process);
    if (queried == FALSE) {
        return TRUE;
    }
    std::wstring_view image(imagePath, pathSize);
    const size_t slash = image.find_last_of(L"\\/");
    const std::wstring_view fileName =
        slash == std::wstring_view::npos ? image : image.substr(slash + 1);
    for (size_t idx = 0; idx < query->nameCount; ++idx) {
        const std::wstring_view want = query->names[idx];
        if (fileName.size() == want.size() &&
            std::equal(fileName.begin(), fileName.end(), want.begin(),
                [](wchar_t lhs, wchar_t rhs) { return std::towlower(lhs) == std::towlower(rhs); })) {
            query->found = window;
            return FALSE;
        }
    }
    return TRUE;
}

bool IsStartLauncherVisible() {
    // Cache the Start host CoreWindow HWND so repeated visibility checks are
    // O(1) without EnumWindows or OpenProcess (even on non-English locales).
    static HWND s_cachedStartCore = nullptr;
    if (s_cachedStartCore != nullptr && IsWindow(s_cachedStartCore) != FALSE) {
        return IsVisibleUncloakedWindow(s_cachedStartCore);
    }
    s_cachedStartCore = nullptr;

    if (HWND startCore = FindWindowW(L"Windows.UI.Core.CoreWindow", L"Start"); startCore != nullptr) {
        s_cachedStartCore = startCore;
        return IsVisibleUncloakedWindow(startCore);
    }
    if (IsVisibleUncloakedWindow(FindWindowW(L"XamlExplorerHostIslandWindow", L"Start"))) {
        return true;
    }
    static constexpr std::wstring_view kStartHosts[] = {L"StartMenuExperienceHost.exe"};
    CoreWindowProcessQuery query{kStartHosts, std::size(kStartHosts), false, nullptr};
    EnumWindows(&EnumCoreWindowByProcess, reinterpret_cast<LPARAM>(&query));
    if (query.found != nullptr) {
        s_cachedStartCore = query.found;
        return IsVisibleUncloakedWindow(query.found);
    }
    return false;
}

bool IsNotificationCenterVisible() {
    // Win+N calendar/notifications live in ShellExperienceHost (Win10 action
    // center lineage) or Explorer as a top-level Windows.UI.Core.CoreWindow.
    static constexpr std::wstring_view kNotificationHosts[] = {
        L"ShellExperienceHost.exe",
        L"explorer.exe",
    };
    CoreWindowProcessQuery query{kNotificationHosts, std::size(kNotificationHosts), true, nullptr};
    EnumWindows(&EnumCoreWindowByProcess, reinterpret_cast<LPARAM>(&query));
    return query.found != nullptr;
}

bool IsAnyShellFlyoutVisible() {
    return IsStartLauncherVisible() || IsNotificationCenterVisible();
}

bool EqualInsensitiveWide(std::wstring_view left, std::wstring_view right) {
    return left.size() == right.size() &&
        std::equal(left.begin(), left.end(), right.begin(), [](wchar_t lhs, wchar_t rhs) {
            return std::towlower(lhs) == std::towlower(rhs);
        });
}

class ComApartment {
public:
    ComApartment()
        : m_result(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {
    }

    ~ComApartment() {
        if (m_result == S_OK) {
            CoUninitialize();
        }
    }

private:
    HRESULT m_result = E_FAIL;
};

std::vector<uint8_t> RasterizeIconHandle(HICON icon, UINT extent) {
    if (icon == nullptr) {
        return {};
    }

    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return {};
    }
    HDC memory = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (memory == nullptr) {
        return {};
    }

    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = static_cast<LONG>(extent);
    header.bV5Height = -static_cast<LONG>(extent);
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00ff0000U;
    header.bV5GreenMask = 0x0000ff00U;
    header.bV5BlueMask = 0x000000ffU;
    header.bV5AlphaMask = 0xff000000U;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(memory, reinterpret_cast<const BITMAPINFO*>(&header),
        DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr || bits == nullptr) {
        DeleteDC(memory);
        return {};
    }
    HGDIOBJ previousBitmap = SelectObject(memory, bitmap);
    if (previousBitmap == nullptr || previousBitmap == HGDI_ERROR) {
        DeleteObject(bitmap);
        DeleteDC(memory);
        return {};
    }

    std::memset(bits, 0, static_cast<size_t>(extent) * static_cast<size_t>(extent) * sizeof(DWORD));
    DrawIconEx(memory, 0, 0, icon, static_cast<int>(extent), static_cast<int>(extent), 0, nullptr,
        DI_NORMAL);
    const size_t pixelCount = static_cast<size_t>(extent) * static_cast<size_t>(extent);
    const auto* pixels = static_cast<const DWORD*>(bits);
    std::vector<uint8_t> result(pixelCount * 4U);
    for (size_t index = 0; index < pixelCount; ++index) {
        const DWORD pixel = pixels[index];
        result[index * 4U + 0U] = static_cast<uint8_t>((pixel >> 16) & 0xffU);
        result[index * 4U + 1U] = static_cast<uint8_t>((pixel >> 8) & 0xffU);
        result[index * 4U + 2U] = static_cast<uint8_t>(pixel & 0xffU);
        result[index * 4U + 3U] = static_cast<uint8_t>((pixel >> 24) & 0xffU);
    }

    SelectObject(memory, previousBitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
    return result;
}

std::vector<uint8_t> RasterizeBitmapHandle(HBITMAP bitmap, UINT extent) {
    if (bitmap == nullptr) {
        return {};
    }

    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return {};
    }
    HDC memory = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (memory == nullptr) {
        return {};
    }

    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = static_cast<LONG>(extent);
    header.bV5Height = -static_cast<LONG>(extent);
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00ff0000U;
    header.bV5GreenMask = 0x0000ff00U;
    header.bV5BlueMask = 0x000000ffU;
    header.bV5AlphaMask = 0xff000000U;
    void* bits = nullptr;
    HBITMAP target = CreateDIBSection(memory, reinterpret_cast<const BITMAPINFO*>(&header),
        DIB_RGB_COLORS, &bits, nullptr, 0);
    if (target == nullptr || bits == nullptr) {
        DeleteDC(memory);
        return {};
    }
    HGDIOBJ previousTarget = SelectObject(memory, target);
    HDC source = CreateCompatibleDC(screen);
    if (source == nullptr) {
        SelectObject(memory, previousTarget);
        DeleteObject(target);
        DeleteDC(memory);
        return {};
    }
    HGDIOBJ previousSource = SelectObject(source, bitmap);
    if (previousTarget == nullptr || previousTarget == HGDI_ERROR || previousSource == nullptr ||
        previousSource == HGDI_ERROR) {
        if (previousSource != nullptr && previousSource != HGDI_ERROR) {
            SelectObject(source, previousSource);
        }
        DeleteDC(source);
        if (previousTarget != nullptr && previousTarget != HGDI_ERROR) {
            SelectObject(memory, previousTarget);
        }
        DeleteObject(target);
        DeleteDC(memory);
        return {};
    }

    std::memset(bits, 0, static_cast<size_t>(extent) * static_cast<size_t>(extent) * sizeof(DWORD));
    BitBlt(memory, 0, 0, static_cast<int>(extent), static_cast<int>(extent), source, 0, 0,
        SRCCOPY);
    const size_t pixelCount = static_cast<size_t>(extent) * static_cast<size_t>(extent);
    const auto* pixels = static_cast<const DWORD*>(bits);
    std::vector<uint8_t> result(pixelCount * 4U);
    for (size_t index = 0; index < pixelCount; ++index) {
        const DWORD pixel = pixels[index];
        result[index * 4U + 0U] = static_cast<uint8_t>((pixel >> 16) & 0xffU);
        result[index * 4U + 1U] = static_cast<uint8_t>((pixel >> 8) & 0xffU);
        result[index * 4U + 2U] = static_cast<uint8_t>(pixel & 0xffU);
        result[index * 4U + 3U] = static_cast<uint8_t>((pixel >> 24) & 0xffU);
    }

    SelectObject(source, previousSource);
    DeleteDC(source);
    SelectObject(memory, previousTarget);
    DeleteObject(target);
    DeleteDC(memory);
    return result;
}

DWORD_PTR SafeShellFileInfo(const wchar_t* target, DWORD fileAttributes,
    SHFILEINFOW* information, UINT flags) noexcept {
    // Shell icon lookup executes third-party handler code in-process; a corrupt
    // handler must not take the dock down. SHFILEINFOW is POD, so it can cross
    // the SEH boundary safely. Overlays are deliberately never requested: the
    // overlay manager has faulted here before, and the overlay index is never
    // consumed (only hIcon is rasterized).
    __try {
        return SHGetFileInfoW(target, fileAttributes, information, sizeof(SHFILEINFOW), flags);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

HBITMAP SafeDragShellBitmap(const wchar_t* target, UINT extent) noexcept {
    // SEH guard: same third-party shell-handler rationale as SafeShellFileInfo.
    // POD-only so __try is legal (C2712); references leak on a fault.
    __try {
        IShellItem* item = nullptr;
        if (FAILED(SHCreateItemFromParsingName(target, nullptr, IID_PPV_ARGS(&item))) ||
            item == nullptr) {
            return nullptr;
        }
        IShellItemImageFactory* factory = nullptr;
        const HRESULT queried = item->QueryInterface(IID_PPV_ARGS(&factory));
        if (FAILED(queried) || factory == nullptr) {
            item->Release();
            return nullptr;
        }
        SIZE size{static_cast<LONG>(extent), static_cast<LONG>(extent)};
        HBITMAP bitmap = nullptr;
        const HRESULT imaged = factory->GetImage(size,
            static_cast<SIIGBF>(SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK), &bitmap);
        factory->Release();
        item->Release();
        if (FAILED(imaged) || bitmap == nullptr) {
            return nullptr;
        }
        return bitmap;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

std::vector<uint8_t> ExtractDragIconPixels(const std::wstring& target, UINT extent) {
    ComApartment apartment;
    if (HBITMAP bitmap = SafeDragShellBitmap(target.c_str(), extent)) {
        const std::vector<uint8_t> pixels = RasterizeBitmapHandle(bitmap, extent);
        DeleteObject(bitmap);
        if (!pixels.empty()) {
            return pixels;
        }
    }

    SHFILEINFOW information{};
    if (SafeShellFileInfo(target.c_str(), FILE_ATTRIBUTE_NORMAL, &information,
            SHGFI_ICON | SHGFI_LARGEICON) != 0 &&
        information.hIcon != nullptr) {
        const std::vector<uint8_t> pixels = RasterizeIconHandle(information.hIcon, extent);
        DestroyIcon(information.hIcon);
        return pixels;
    }
    return {};
}

HBITMAP CreateDragGhostBitmapFromPixels(const std::vector<uint8_t>& pixels, UINT extent) {
    if (pixels.empty() || extent == 0) {
        return nullptr;
    }

    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return nullptr;
    }
    HDC memory = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (memory == nullptr) {
        return nullptr;
    }

    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = static_cast<LONG>(extent);
    header.bV5Height = -static_cast<LONG>(extent);
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00ff0000U;
    header.bV5GreenMask = 0x0000ff00U;
    header.bV5BlueMask = 0x000000ffU;
    header.bV5AlphaMask = 0xff000000U;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(memory, reinterpret_cast<const BITMAPINFO*>(&header),
        DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr || bits == nullptr) {
        DeleteDC(memory);
        return nullptr;
    }
    HGDIOBJ previousBitmap = SelectObject(memory, bitmap);
    if (previousBitmap == nullptr || previousBitmap == HGDI_ERROR) {
        DeleteObject(bitmap);
        DeleteDC(memory);
        return nullptr;
    }

    const size_t pixelCount = pixels.size() / 4U;
    const UINT sourceExtent =
        static_cast<UINT>(std::lround(std::sqrt(static_cast<double>(pixelCount))));
    if (sourceExtent == 0 ||
        static_cast<size_t>(sourceExtent) * sourceExtent * 4U != pixels.size()) {
        SelectObject(memory, previousBitmap);
        DeleteObject(bitmap);
        DeleteDC(memory);
        return nullptr;
    }

    const std::vector<uint8_t> displayPixels =
        BoxDownsamplePremultiplied(pixels, sourceExtent, extent);
    const size_t bytes = static_cast<size_t>(extent) * extent * 4U;
    if (displayPixels.size() < bytes) {
        SelectObject(memory, previousBitmap);
        DeleteObject(bitmap);
        DeleteDC(memory);
        return nullptr;
    }
    std::memcpy(bits, displayPixels.data(), bytes);

    SelectObject(memory, previousBitmap);
    DeleteDC(memory);
    return bitmap;
}

HBITMAP CreateDragGhostBitmap(const PinnedApp& app, HWND runningWindow, UINT extent) {
    const std::vector<std::wstring> candidates =
        WindowCatalog::IconResolutionCandidates(app, runningWindow);
    std::vector<uint8_t> pixels = Renderer::ExtractIconPixels(candidates, extent);
    if (pixels.empty() && !candidates.empty()) {
        pixels = ExtractDragIconPixels(candidates.front(), extent);
    }
    if (pixels.empty()) {
        return nullptr;
    }
    return CreateDragGhostBitmapFromPixels(pixels, extent);
}

}  // namespace dock_detail
using namespace dock_detail;

// --- Trash OLE drop target (shell files -> Recycle Bin) ---------------------
// Registered on the dock input window. Only the Trash icon accepts drops;
// all other dock areas return DROPEFFECT_NONE so Explorer keeps its image.
struct TrashDropReply {
    std::wstring error;
    bool moved = false;
};

class DockAppTrashDropTarget : public IDropTarget {
public:
    explicit DockAppTrashDropTarget(DockApp* app) : m_app(app) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_ref));
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_ref));
        if (count == 0) {
            delete this;
        }
        return count;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(
        IDataObject* data, DWORD /*keys*/, POINTL pt, DWORD* effect) override {
        if (effect == nullptr) {
            return E_POINTER;
        }
        m_accepting = data != nullptr && RecycleBin::DataObjectHasFiles(data);
        if (!m_accepting) {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
        const DWORD allowed = *effect;
        const POINT screen{pt.x, pt.y};
        const bool overTrash =
            m_app != nullptr && m_app->IsPointOverTrash(screen);
        if (overTrash) {
            m_app->OnTrashDragEnter();
        }
        // AND with the source's allowed mask. Prefer MOVE; accept COPY when
        // that is all the source offers (cross-volume) so the drop still fires.
        *effect = overTrash ? RecycleBin::ChooseTrashDropEffect(allowed)
                            : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD /*keys*/, POINTL pt, DWORD* effect) override {
        if (effect == nullptr) {
            return E_POINTER;
        }
        if (!m_accepting || m_app == nullptr) {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
        const DWORD allowed = *effect;
        const POINT screen{pt.x, pt.y};
        const bool overTrash = m_app->IsPointOverTrash(screen);
        const DWORD chosen = overTrash ? RecycleBin::ChooseTrashDropEffect(allowed)
                                       : DROPEFFECT_NONE;
        if (chosen != DROPEFFECT_NONE) {
            m_app->OnTrashDragOver(screen);
            *effect = chosen;
        } else {
            m_app->OnTrashDragLeave();
            *effect = DROPEFFECT_NONE;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        m_accepting = false;
        if (m_app != nullptr) {
            m_app->OnTrashDragLeave();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(
        IDataObject* data, DWORD /*keys*/, POINTL pt, DWORD* effect) override {
        if (effect == nullptr) {
            return E_POINTER;
        }
        // Capture source-allowed mask before any early exit overwrites *effect.
        const DWORD allowed = *effect;
        const bool wasAccepting = m_accepting;
        m_accepting = false;
        if (!wasAccepting || m_app == nullptr || data == nullptr) {
            *effect = DROPEFFECT_NONE;
            if (m_app != nullptr) {
                m_app->OnTrashDragLeave();
            }
            return S_OK;
        }
        const POINT screen{pt.x, pt.y};
        if (!m_app->IsPointOverTrash(screen)) {
            *effect = DROPEFFECT_NONE;
            m_app->OnTrashDragLeave();
            return S_OK;
        }
        // Hold the data object through recycle + SetData (optimized-move signal).
        data->AddRef();
        std::vector<std::wstring> paths = RecycleBin::FilesFromDataObject(data);
        m_app->OnTrashDragLeave();
        if (paths.empty()) {
            *effect = DROPEFFECT_NONE;
            data->Release();
            return S_OK;
        }
        // Recycle synchronously so *pdwEffect matches the real outcome. Returning
        // MOVE before DeleteItem finished left Explorer/desktop views stale.
        const bool recycled = m_app->OnTrashDrop(paths);
        if (recycled) {
            RecycleBin::SignalOptimizedRecycle(data);
            RecycleBin::NotifyPathsDeleted(paths);
            // Success: prefer MOVE (masked). COPY-only sources get COPY; the
            // TARGETCLSID + SHChangeNotify above still clear their views.
            *effect = RecycleBin::ChooseTrashDropEffect(allowed);
        } else {
            *effect = DROPEFFECT_NONE;
        }
        data->Release();
        return S_OK;
    }

private:
    DockApp* m_app = nullptr;
    LONG m_ref = 1;
    bool m_accepting = false;
};

DockApp::DockApp(HINSTANCE instance)
    : m_instance(instance) {
    // OleInitialize (superset of CoInitializeEx STA) is required for the Trash
    // IDropTarget (RegisterDragDrop) while keeping the existing STA model.
    m_comResult = OleInitialize(nullptr);
}

DockApp::~DockApp() {
    PerfBoost::DeactivateSession();
    ShutdownFanControl();
    ShutdownPeripheralBattery();
    ShutdownQuickSettingsWorkers();
    ++m_pinIconGeneration;
    if (m_bootIconCacheFuture.valid()) {
        m_bootIconCacheFuture.wait();
    }
    // Refresh jobs use this object: finish them first.
    m_catalogWorker.Stop();
    m_bluetooth.Stop();
    RevokeTrashDropTarget();
    UnregisterTrashNotify();
    StopSearchServices();
    DestroyDockSettings();
    DestroyOverflowPopup();
    DestroyContextMenu();
    DestroyHoverLabelWindow();
    DestroyHoverLabelFont();
    DestroyDragGhostWindow();
    StopCursorWatch();
    UnregisterForegroundWatch();
    m_mouseHookService.Stop();
    UnregisterSystemResumeNotifications();
    RestoreTaskbar();
    if (m_singleInstanceMutex != nullptr) {
        CloseHandle(m_singleInstanceMutex);
    }
    if (m_backdropWaitable != nullptr) {
        CancelWaitableTimer(m_backdropWaitable);
        CloseHandle(m_backdropWaitable);
        m_backdropWaitable = nullptr;
    }
    if (m_glintWaitable != nullptr) {
        CancelWaitableTimer(m_glintWaitable);
        CloseHandle(m_glintWaitable);
        m_glintWaitable = nullptr;
    }
    if (m_dragAnimWaitable != nullptr) {
        CancelWaitableTimer(m_dragAnimWaitable);
        CloseHandle(m_dragAnimWaitable);
        m_dragAnimWaitable = nullptr;
    }
    if (s_instance == this) {
        s_instance = nullptr;
    }
    if (m_comResult == S_OK) {
        OleUninitialize();
    }
}

int DockApp::Run() {
    {
        wchar_t mutexName[128] = L"Local\\LiquidGlassDock.SingleInstance";
        const DWORD mutexEnv = GetEnvironmentVariableW(L"HOVERDOCK_INSTANCE_MUTEX", mutexName,
            static_cast<DWORD>(std::size(mutexName)));
        if (mutexEnv == 0 || mutexEnv >= std::size(mutexName)) {
            wcsncpy_s(mutexName, L"Local\\LiquidGlassDock.SingleInstance", _TRUNCATE);
        }
        m_singleInstanceMutex = CreateMutexW(nullptr, TRUE, mutexName);
    }
    if (m_singleInstanceMutex == nullptr) {
        MessageBoxW(nullptr, L"Liquid Glass Dock could not create its single-instance lock.",
            L"Liquid Glass Dock", MB_ICONERROR | MB_OK);
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(m_singleInstanceMutex);
        m_singleInstanceMutex = nullptr;
        return 0;
    }

    if (SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) == FALSE) {
        Log(L"Per-Monitor V2 DPI awareness was already set or unavailable.");
    }

    s_instance = this;
    // Fast startup load: read dock.ini immediately and defer CloudStore /
    // IShellLink taskbar pin reconciliation off the startup critical path.
    m_config.LoadOrCreate(true);
    m_dockScale = m_config.DockScale();
    // A registered install newer than this binary means this copy is stale
    // (Setup updated the install dir while an older copy kept launching).
    // Hand off before touching taskbar/startup state; the new copy owns it.
    if (const std::optional<int> handOff = HandOffToNewerInstalledCopy()) {
        return *handOff;
    }
    // Start D3D12 device, frame resources, and cached/parallel PSO pipelines
    // on a worker thread as early as possible so GPU init overlaps with window
    // creation, layout, hooks, and hotkeys.
    m_renderer.BeginDeviceCreation();
    {
        std::string current = Updater::CurrentVersion();
        std::wstring wide(current.begin(), current.end());
        m_updateStatus = m_config.CheckForUpdates()
            ? L"Version " + wide + L" - checking for updates..."
            : L"Version " + wide + L" - automatic updates off.";
    }
    // Clear a fulfilled install record, or reclaim one retry when the last
    // launched install never took effect on this copy.
    ReconcileLastUpdate();
    CreateOverlayWindow();
    UpdatePrimaryMonitor();
    m_taskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");
    m_openPerfMenusMessage = RegisterWindowMessageW(L"Hoverdock.OpenPerfMenus");
    m_closePerfMenusMessage = RegisterWindowMessageW(L"Hoverdock.ClosePerfMenus");
    m_openQsPageMessage = RegisterWindowMessageW(L"Hoverdock.OpenQsPage");
    m_bluetoothTestMessage = RegisterWindowMessageW(L"Hoverdock.BluetoothTest");
    RegisterSystemResumeNotifications();

    // Attach ready notification for the already-running D3D12 worker thread
    // and warm DXGI desktop duplication in parallel so the first reveal uses
    // cached desktop dirt tracking without activating WC_MAGNIFIER.
    m_renderer.SetDeviceCreationNotify(m_window, kRendererReadyMessage, kRendererLostMessage);
    m_renderer.WarmDesktopChangeWatch(m_hostMonitor);
    // Treat the first 10 s after cold boot like post-wake: zero-spin BeginShow
    // catalog catchup and automatic hook-eviction safety watch.
    m_postWakeUntil = QpcSeconds() + wake_policy::kPostWakeFastWatchSeconds;

    // The dock face only renders clock + battery; skip synchronous WLAN/audio/
    // network COM RPC at boot (Quick Settings refreshes those when opened).
    static_cast<void>(m_tray.RefreshForDock());
    RebuildDisplayApps();
    RebuildLayout(false);
    BeginPinIconDiskCacheLoad();

    // Run WH_MOUSE_LL on a dedicated high-priority hook thread first so edge
    // triggers are live immediately and cold-boot D3D12, COM, Explorer IPC, or
    // disk stalls on this UI thread can never delay Windows's Raw Input Thread
    // or freeze the system cursor.
    PublishMouseHookSnapshot();
    if (!m_mouseHookService.Start(m_instance)) {
        Log(L"Low-level mouse hook unavailable; the dock can still be shown by moving over its window.");
    }
    // Register Ctrl+Space and Print Screen hotkeys before entering the loop
    // (Search falls back to CPU glass until D3D12 is ready and upgrades
    // seamlessly once kRendererReadyMessage arrives).
    StartSearchHotkey();
    StartScreenshotHotkey();
    RegisterForegroundWatch();
    StartCursorWatch();

    GetCursorPos(&m_lastCursor);
    m_lastPointerSampleAt = QpcSeconds();
    HandlePointer(m_lastCursor);
    PublishMouseHookSnapshot();
    if (m_visibility == VisibilityState::Hidden) {
        StartRefreshTimer();
    }

    // Suppress the native taskbar on the very first message-loop turn so
    // WH_MOUSE_LL and Ctrl+Space are already pumping even if Explorer is busy.
    PostMessageW(m_window, kStartupTaskbarMessage, 0, 0);

    // Stagger non-critical background services (Task Scheduler sync, taskbar
    // pin sync, Weather, Badges, Bluetooth, DDC brightness) so they do not
    // contend with D3D12 and dock icon extraction at t=0. Opening Quick
    // Settings or Dock Settings early starts them immediately.
    SetTimer(m_window, kDeferredBootTimerId, kDeferredBootDelayMs, nullptr);
    // Delayed first update check (lets the dock settle), then every 6 h while
    // running. The worker skips itself when auto-checks are disabled.
    StartUpdateTimer(kUpdateInitialDelayMs);

    double lastSlideTickAt = 0.0;
    for (;;) {
        const bool slideAnimating = m_visibility == VisibilityState::Showing ||
            m_visibility == VisibilityState::Hiding;
        HANDLE frameWaitable = slideAnimating ? m_renderer.FrameLatencyWaitableObject() : nullptr;
        HANDLE waits[4]{};
        DWORD waitCount = 0;
        DWORD frameSlot = static_cast<DWORD>(-1);
        DWORD backdropSlot = static_cast<DWORD>(-1);
        DWORD glintSlot = static_cast<DWORD>(-1);
        DWORD dragAnimSlot = static_cast<DWORD>(-1);
        if (frameWaitable != nullptr) {
            frameSlot = waitCount;
            waits[waitCount++] = frameWaitable;
        }
        if (m_backdropFastArmed && m_backdropWaitable != nullptr) {
            backdropSlot = waitCount;
            waits[waitCount++] = m_backdropWaitable;
        }
        if (m_glintWaitableArmed && m_glintWaitable != nullptr) {
            glintSlot = waitCount;
            waits[waitCount++] = m_glintWaitable;
        }
        if (m_dragAnimWaitableArmed && m_dragAnimWaitable != nullptr) {
            dragAnimSlot = waitCount;
            waits[waitCount++] = m_dragAnimWaitable;
        }
        const DWORD timeout = slideAnimating ? 16 : INFINITE;
        // WH_MOUSE_LL is delivered by a sent message, which sets QS_SENDMESSAGE.
        // That bit is in QS_ALLINPUT but not QS_INPUT, so an idle wait missed the
        // hook until LowLevelHooksTimeout and the system cursor stalled. The dock
        // stayed smooth because its 16 ms glint timer still woke this thread.
        const DWORD wakeMask = slideAnimating
            ? QS_ALLINPUT
            : (QS_SENDMESSAGE | QS_INPUT | QS_POSTMESSAGE | QS_TIMER | QS_PAINT);
        const DWORD wait = MsgWaitForMultipleObjectsEx(waitCount,
            waitCount == 0 ? nullptr : waits, timeout, wakeMask, MWMO_INPUTAVAILABLE);

        const bool objectSignaled = waitCount > 0 && wait >= WAIT_OBJECT_0 &&
            wait < WAIT_OBJECT_0 + waitCount;
        const bool frameDue = wait == WAIT_TIMEOUT ||
            (objectSignaled && frameSlot != static_cast<DWORD>(-1) &&
                wait == WAIT_OBJECT_0 + frameSlot);
        const double slideInterval = 1.0 / static_cast<double>(
            std::clamp(m_hostRefreshHz == 0 ? 60U : m_hostRefreshHz, 30U, 240U));
        if (frameDue || (slideAnimating && (QpcSeconds() - lastSlideTickAt) >= slideInterval)) {
            if (m_visibility == VisibilityState::Showing || m_visibility == VisibilityState::Hiding) {
                lastSlideTickAt = QpcSeconds();
                AdvanceAnimation();
            }
        }
        if (objectSignaled && backdropSlot != static_cast<DWORD>(-1) &&
            wait == WAIT_OBJECT_0 + backdropSlot) {
            OnBackdropTick();
        }
        if (objectSignaled && glintSlot != static_cast<DWORD>(-1) &&
            wait == WAIT_OBJECT_0 + glintSlot) {
            TickGlint();
        }
        if (objectSignaled && dragAnimSlot != static_cast<DWORD>(-1) &&
            wait == WAIT_OBJECT_0 + dragAnimSlot) {
            TickDragAnimation();
        }

        if (wait == WAIT_OBJECT_0 + waitCount || wait == WAIT_FAILED || objectSignaled ||
            wait == WAIT_TIMEOUT) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
                if (message.message == WM_QUIT) {
                    if (!m_fatalError.empty()) {
                        if (m_window != nullptr) {
                            DestroyWindow(m_window);
                            m_window = nullptr;
                        }
                        throw std::runtime_error(m_fatalError);
                    }
                    return static_cast<int>(message.wParam);
                }
                TranslateMessage(&message);
                DispatchMessageW(&message);
                PublishMouseHookSnapshot();
            }
        }
        PublishMouseHookSnapshot();

    }
}

LRESULT CALLBACK DockApp::WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    DockApp* app = nullptr;
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<DockApp*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->m_window = window;
    } else {
        app = reinterpret_cast<DockApp*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    }
    if (app != nullptr && InSendMessageEx(nullptr) != ISMEX_NOSEND) {
        if (message == DockApp::kSearchResultMessage || message == DockApp::kSearchAppsMessage ||
            message == DockApp::kSearchIconMessage || message == DockApp::kAiImageMessage ||
            message == DockApp::kAiAttachmentMessage || message == DockApp::kTrayIconsMessage ||
            message == DockApp::kBoostResultMessage || message == DockApp::kUpdateResultMessage ||
            message == DockApp::kTaskbarPinsSyncMessage) {
            return 0;
        }
    }
    return app == nullptr ? DefWindowProcW(window, message, wParam, lParam)
                          : app->HandleRendererMessage(window, message, wParam, lParam);
}

LRESULT CALLBACK DockApp::InputWindowProcedure(HWND window, UINT message, WPARAM wParam,
    LPARAM lParam) {
    DockApp* app = nullptr;
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<DockApp*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->m_inputWindow = window;
    } else {
        app = reinterpret_cast<DockApp*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    }
    return app == nullptr ? DefWindowProcW(window, message, wParam, lParam)
                          : app->HandleInputMessage(window, message, wParam, lParam);
}

LRESULT CALLBACK DockApp::HoverLabelWindowProcedure(HWND window, UINT message, WPARAM wParam,
    LPARAM lParam) {
    switch (message) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_ERASEBKGND:
        return 1;

    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

LRESULT CALLBACK DockApp::HoverPreviewWindowProcedure(HWND window, UINT message, WPARAM wParam,
    LPARAM lParam) {
    switch (message) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        if (dc != nullptr) {
            SetDCBrushColor(dc, RGB(32, 32, 36));
            FillRect(dc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        }
        EndPaint(window, &ps);
        return 0;
    }

    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

LRESULT CALLBACK DockApp::DragGhostWindowProcedure(HWND window, UINT message, WPARAM wParam,
    LPARAM lParam) {
    switch (message) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_ERASEBKGND:
        return 1;

    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

LRESULT CALLBACK DockApp::OverflowWindowProcedure(HWND window, UINT message, WPARAM wParam,
    LPARAM lParam) {
    DockApp* app = nullptr;
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<DockApp*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    } else {
        app = reinterpret_cast<DockApp*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    }

    switch (message) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_LBUTTONDOWN: {
        if (app == nullptr) {
            break;
        }
        if (app->m_qsReorderActive) {
            return 0;  // settling after a drop: ignore presses on stale hit rects
        }
        const POINT downPoint{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const int downHit = app->OverflowHitIndex(downPoint);
        bool sliderPress = false;
        bool editActionPress = false;
        if (downHit >= 0 && static_cast<size_t>(downHit) < app->m_overflowHits.size()) {
            const TrayFlyoutHit& slider = app->m_overflowHits[static_cast<size_t>(downHit)];
            const bool editing = app->m_qsEditMode && app->m_qsPage == QuickSettingsPage::Home;
            if (slider.kind == TrayFlyoutHitKind::QsRemoveModule ||
                slider.kind == TrayFlyoutHitKind::QsAddModule ||
                slider.kind == TrayFlyoutHitKind::QsEditControls ||
                slider.kind == TrayFlyoutHitKind::Settings) {
                editActionPress = true;
            }
            if (!editing && slider.kind == TrayFlyoutHitKind::FanCurveGraph) {
                if (app->BeginFanCurveDrag(slider.index, slider.bounds, downPoint)) {
                    SetCapture(window);
                    sliderPress = true;
                }
            } else if (!editing && (slider.kind == TrayFlyoutHitKind::VolumeSlider ||
                slider.kind == TrayFlyoutHitKind::BrightnessSlider ||
                slider.kind == TrayFlyoutHitKind::CaptureGain ||
                slider.kind == TrayFlyoutHitKind::MediaSeek ||
                slider.kind == TrayFlyoutHitKind::FanSlider)) {
                app->m_qsDragging = true;
                app->m_qsDragMoved = false;
                app->m_qsDragKind = slider.kind;
                app->m_qsDragIndex = slider.index;
                app->m_qsDragBounds = slider.bounds;
                SetCapture(window);
                app->ApplyQuickSettingsSlider(slider.kind, slider.bounds, downPoint.x, slider.index);
                sliderPress = true;
            }
        }
        // Like macOS, modules rearrange in Edit Controls mode or while the
        // modifier is held (Ctrl stands in for Command). A release before the
        // drag threshold is still an ordinary click.
        if (!sliderPress && !editActionPress && (app->m_qsEditMode || GetKeyState(VK_CONTROL) < 0)) {
            const int module = app->QsModuleAt(downPoint);
            if (module >= 0) {
                app->m_qsPressArmed = true;
                app->m_qsPressPoint = downPoint;
                app->m_qsPressModule = module;
                SetCapture(window);
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (app == nullptr) {
            break;
        }
        if (app->m_qsFanCurveDragPoint >= 0) {
            const POINT dragPoint{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            app->UpdateFanCurveDrag(dragPoint);
            return 0;
        }
        if (app->m_qsDragging) {
            app->m_qsDragMoved = true;
            const POINT dragPoint{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            app->ApplyQuickSettingsSlider(app->m_qsDragKind, app->m_qsDragBounds, dragPoint.x,
                app->m_qsDragIndex);
            return 0;
        }
        if (app->m_qsReorderActive) {
            app->UpdateQsReorder(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            return 0;
        }
        if (app->m_qsPressArmed) {
            const POINT movePoint{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const float dpiScale = static_cast<float>(app->HostDpi() == 0 ? 96U : app->HostDpi()) / 96.0F;
            const LONG threshold = (std::max)(static_cast<LONG>(GetSystemMetrics(SM_CXDRAG)),
                static_cast<LONG>(std::lround(6.0F * dpiScale)));
            if ((wParam & MK_LBUTTON) == 0) {
                app->m_qsPressArmed = false;
                ReleaseCapture();
            } else if (std::abs(movePoint.x - app->m_qsPressPoint.x) > threshold ||
                std::abs(movePoint.y - app->m_qsPressPoint.y) > threshold) {
                app->m_qsPressArmed = false;
                if (app->BeginQsReorder(app->m_qsPressModule, app->m_qsPressPoint)) {
                    app->UpdateQsReorder(movePoint);
                    return 0;
                }
                ReleaseCapture();
            } else {
                return 0;
            }
        }
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (app->m_qsPage == QuickSettingsPage::Fans) {
            app->UpdateFanCurveHover(point);
        }
        const int hover = app->OverflowHitIndex(point);
        if (hover != app->m_overflowHover) {
            app->m_overflowHover = hover;
            app->QueueOverflowPaint(true);
            app->KickQsChevronFade();
        }
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
        TrackMouseEvent(&track);
        return 0;
    }

    case WM_LBUTTONUP:
    case WM_RBUTTONUP: {
        if (app == nullptr) {
            break;
        }
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (app->m_qsReorderActive) {
            if (message == WM_LBUTTONUP && !app->m_qsReorderDropped) {
                app->UpdateQsReorder(point);
                app->EndQsReorder(true);
                ReleaseCapture();
            }
            return 0;
        }
        if (message == WM_LBUTTONUP && app->m_qsPressArmed) {
            app->m_qsPressArmed = false;
            ReleaseCapture();
        }
        if (message == WM_LBUTTONUP && app->m_qsFanCurveDragPoint >= 0) {
            app->UpdateFanCurveDrag(point);
            app->EndFanCurveDrag(true);
            ReleaseCapture();
            return 0;
        }
        if (message == WM_LBUTTONUP && app->m_qsDragging) {
            const bool moved = app->m_qsDragMoved;
            const TrayFlyoutHitKind dragKind = app->m_qsDragKind;
            const int dragIndex = app->m_qsDragIndex;
            const RECT dragBounds = app->m_qsDragBounds;
            app->m_qsDragging = false;
            app->m_qsDragMoved = false;
            app->m_qsDragIndex = -1;
            ReleaseCapture();
            if (!moved) {
                app->ApplyQuickSettingsSlider(dragKind, dragBounds, point.x, dragIndex);
            }
            if (dragKind == TrayFlyoutHitKind::MediaSeek) {
                app->CommitQuickSettingsMediaSeek();
            }
            return 0;
        }
        const int hit = app->OverflowHitIndex(point);
        if (hit >= 0 && static_cast<size_t>(hit) < app->m_overflowHits.size()) {
            app->HandleOverflowClick(app->m_overflowHits[static_cast<size_t>(hit)], message);
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        // Lost capture mid-drag (another window took it): snap back.
        if (app != nullptr) {
            app->m_qsPressArmed = false;
            if (app->m_qsFanCurveDragPoint >= 0) {
                app->EndFanCurveDrag(true);
            }
            if (app->m_qsDragging && app->m_qsDragKind == TrayFlyoutHitKind::MediaSeek) {
                app->m_qsDragging = false;
                app->m_qsDragMoved = false;
                app->CommitQuickSettingsMediaSeek();
            }
            if (app->m_qsReorderActive && !app->m_qsReorderDropped) {
                app->EndQsReorder(false);
            }
        }
        break;

    case WM_KEYDOWN:
        // NOACTIVATE, so this only fires if the popup actually has focus.
        // The low-level hook covers Escape while another app is foreground.
        if (wParam == VK_ESCAPE && app != nullptr) {
            app->DismissQuickSettings();
            return 0;
        }
        break;

    case WM_MOUSELEAVE:
        // Leaving the popup only clears hover. Drill-ins resize away from the
        // cursor; closing here would hide the new page before the pointer enters.
        if (app != nullptr && app->m_qsFanCurveHoverPoint >= 0) {
            app->m_qsFanCurveHoverPoint = -1;
            app->m_qsFanCurveHoverFan = -1;
        }
        if (app != nullptr && app->m_overflowHover >= 0) {
            app->m_overflowHover = -1;
            app->QueueOverflowPaint(true);
            app->KickQsChevronFade();
        }
        return 0;

    case kQsCacheResultMessage:
        if (app != nullptr && app->IsOverflowOpen()) {
            if (ApplyQuickSettingsCacheResult(app->m_qsCache)) {
                // Home already has a presented frame (fast reopen or prewarm).
                // PaintQuickSettings is still ~95ms of squircle/text even with
                // warm glass - never spend that on a background cache fill while
                // Home is up. Subpages that list wifi/devices still need it.
                if (app->m_qsPage != QuickSettingsPage::Home) {
                    app->QueueOverflowPaint(false);
                }
            }
        }
        return 0;

    case kQsRefreshResultMessage:
        if (app != nullptr) {
            const int hz = static_cast<int>(wParam);
            app->m_qsRefreshPendingHz = 0;
            if (lParam != 0) {
                app->m_qsCache.refreshHz = hz;
                app->m_qsRefreshNote.clear();
            } else {
                app->m_qsRefreshNote = L"Couldn\u2019t switch to " + std::to_wstring(hz) + L" Hz.";
            }
            if (app->IsOverflowOpen()) {
                // Confirm against the driver (it may round or refuse quietly).
                app->m_qsCache.stampNetwork = 0;
                RequestQuickSettingsCacheAsync(window, kQsCacheResultMessage, app->m_qsPage);
                app->m_overflowHover = -1;
                app->m_overflowHoverDirtyValid = false;
                app->QueueOverflowPaint(false);
            }
        }
        return 0;

    case kQsEnergyResultMessage:
        if (app != nullptr && app->IsOverflowOpen()) {
            if (ApplyEnergyAppsResult(app->m_qsCache)) {
                app->QueueOverflowPaint(false);
            }
        }
        return 0;

    case kQsTempsResultMessage:
        // Worker posted a changed CPU/GPU reading: present just the two value
        // rects over the cached underlay (no blur / layout rebuild).
        if (app != nullptr && app->IsOverflowOpen() && app->m_qsPage == QuickSettingsPage::Home) {
            if (ApplyQuickSettingsTemps(app->m_qsCache)) {
                app->m_qsTempsDirty = true;
                app->PaintOverflowLiveFast();
            }
        }
        return 0;

    case kQsFansResultMessage:
        if (app != nullptr) {
            const bool prevActive = app->m_qsCache.fans.anyActiveControl ||
                app->m_qsCache.fans.anyIdentifyActive;
            const size_t prevCount = app->m_qsCache.fans.fans.size();
            const bool prevScanning = app->m_qsCache.fans.scanning;
            const bool prevNeedsElev = app->m_qsCache.fans.needsElevatedHelper;
            const std::wstring prevSummary = app->m_qsCache.fans.summarySource;
            const bool prevLoop = app->m_qsCache.fans.anyActiveControl;
            if (app->ApplyQuickSettingsFansPreservingDrag()) {
                app->SyncFanConfigToIni();
                if (app->IsOverflowOpen()) {
                    if (app->m_qsPage == QuickSettingsPage::Fans) {
                        const bool structureChanged =
                            app->m_qsCache.fans.fans.size() != prevCount ||
                            app->m_qsCache.fans.scanning != prevScanning ||
                            app->m_qsCache.fans.needsElevatedHelper != prevNeedsElev ||
                            app->m_qsCache.fans.summarySource != prevSummary ||
                            app->m_qsCache.fans.anyActiveControl != prevLoop ||
                            !app->m_qsFansViewportValid;
                        if (structureChanged) {
                            app->QueueOverflowPaint(false);
                        } else {
                            app->PaintOverflowFansFast(-1, true);
                        }
                    } else if (app->m_qsPage == QuickSettingsPage::Home && app->m_qsFansStatusValid) {
                        const bool nowActive = app->m_qsCache.fans.anyActiveControl ||
                            app->m_qsCache.fans.anyIdentifyActive;
                        if (nowActive != prevActive) {
                            app->QueueOverflowPaint(false);
                        } else {
                            app->m_qsFansStatusDirty = true;
                            app->PaintOverflowLiveFast();
                        }
                    }
                }
            }
        }
        return 0;

    case kQsBatteryResultMessage:
        if (app != nullptr) {
            if (ApplyQuickSettingsBatteries(app->m_qsCache) && app->IsOverflowOpen()) {
                if (app->m_qsPage == QuickSettingsPage::Battery) {
                    app->QueueOverflowPaint(false);
                } else if (app->m_qsPage == QuickSettingsPage::Home && app->m_qsBatteryStatusValid) {
                    app->m_qsBatteryStatusDirty = true;
                    app->PaintOverflowLiveFast();
                }
            }
        }
        return 0;

    case WM_TIMER:
        if (wParam == kQsFansAnimTimerId && app != nullptr) {
            app->StepFansAnim();
            return 0;
        }
        if (wParam == kQsChevronFadeTimerId && app != nullptr) {
            app->StepQsChevronFade();
            return 0;
        }
        if (wParam == kQsReorderTimerId && app != nullptr) {
            app->StepQsReorder();
            return 0;
        }
        if (wParam == kEnergySampleTimerId && app != nullptr) {
            if (app->m_qsPage != QuickSettingsPage::Power || !app->IsOverflowOpen()) {
                KillTimer(window, kEnergySampleTimerId);
                return 0;
            }
            RequestEnergyAppsAsync(window, DockApp::kQsEnergyResultMessage);
            return 0;
        }
        if (wParam == kQsTempsTimerId && app != nullptr) {
            if (app->m_qsPage != QuickSettingsPage::Home || !app->IsOverflowOpen()) {
                KillTimer(window, kQsTempsTimerId);
                return 0;
            }
            // Keep-alive only; sensor reads stay on the temperature worker.
            RequestQuickSettingsTemps(window, DockApp::kQsTempsResultMessage);
            return 0;
        }
        if (wParam == kQsLiveTimerId && app != nullptr) {
            if (!app->IsOverflowOpen()) {
                KillTimer(window, kQsLiveTimerId);
                return 0;
            }
            const QsLiveChange change = RefreshQuickSettingsLive(app->m_qsCache);
            if (change == QsLiveChange::Labels) {
                app->QueueOverflowPaint();
            } else if (change == QsLiveChange::MetersOnly) {
                app->PaintOverflowLiveFast();
            }
            return 0;
        }
        break;

    case WM_MOUSEWHEEL: {
        if (app == nullptr) {
            break;
        }
        // Wheel routing is decided on the main thread (see
        // kOverflowWheelMessage); the hook path posts there too.
        PostMessageW(app->m_window, kOverflowWheelMessage,
            static_cast<WPARAM>(static_cast<INT_PTR>(GET_WHEEL_DELTA_WPARAM(wParam))), 0);
        return 0;
    }

    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

LRESULT CALLBACK DockApp::ContextWindowProcedure(HWND window, UINT message, WPARAM wParam,
    LPARAM lParam) {
    DockApp* app = nullptr;
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<DockApp*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    } else {
        app = reinterpret_cast<DockApp*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    }

    switch (message) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_MOUSEMOVE: {
        if (app == nullptr) {
            break;
        }
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        int hover = app->ContextHitIndex(point);
        if (hover >= 0 && static_cast<size_t>(hover) < app->m_contextItems.size() &&
            app->m_contextItems[static_cast<size_t>(hover)].disabled) {
            hover = -1;
        }
        if (hover != app->m_contextHover) {
            app->m_contextHover = hover;
            app->QueueContextPaint(true);
        }
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
        TrackMouseEvent(&track);
        return 0;
    }

    case WM_LBUTTONUP: {
        if (app == nullptr) {
            break;
        }
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const int hit = app->ContextHitIndex(point);
        if (hit >= 0 && static_cast<size_t>(hit) < app->m_contextHits.size() &&
            static_cast<size_t>(hit) < app->m_contextItems.size()) {
            if (app->m_contextItems[static_cast<size_t>(hit)].disabled) {
                return 0;
            }
            const UINT command = app->m_contextHits[static_cast<size_t>(hit)].command;
            app->ExecuteContextCommand(command);
        } else {
            app->CloseContextMenu();
        }
        return 0;
    }

    case WM_RBUTTONUP:
        if (app != nullptr) {
            app->CloseContextMenu();
        }
        return 0;

    case WM_MOUSELEAVE:
        // The concept menu dismisses as soon as the cursor leaves it.
        // Clearing hover alone left the popup stranded when moving off-menu,
        // so close outright (click-outside and flyout-zone leave also close).
        if (app != nullptr) {
            app->CloseContextMenu();
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE && app != nullptr) {
            app->CloseContextMenu();
            return 0;
        }
        break;

    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void DockApp::PublishMouseHookSnapshot() noexcept {
    MouseHookSnapshot snap{};
    snap.targetWindow = m_window;
    snap.inputWindow = m_inputWindow;
    snap.pointerMessage = kPointerMessage;
    snap.overflowDismissMessage = kOverflowDismissMessage;
    snap.overflowWheelMessage = kOverflowWheelMessage;
    snap.searchHotkeySyncMessage = kSearchHotkeySyncMessage;
    snap.bottomHotZonePx = kBottomHotZonePixels;

    snap.visibility = static_cast<uint8_t>(m_visibility);
    snap.shellFlyoutHold = m_shellFlyoutHold;
    snap.isDragActive = IsDragActive();
    snap.holdPopupOpen = IsSearchOpen() || IsOverflowOpen();
    snap.hasDockHoverOrGlint =
        m_hoveredIcon >= 0 || m_hoveredDivider >= 0 || m_glintTargetStrength > 0.0F;
    snap.searchHotkeyTrackMonitor = m_searchHotkeyTrackMonitor;

    snap.contextMenuOpen = IsContextMenuOpen();
    snap.overflowOpen = IsOverflowOpen();
    snap.settingsOpen = IsDockSettingsOpen();
    snap.bluetoothPairing = snap.overflowOpen && m_bluetooth.IsPairing();
    snap.fansPageScrollable =
        snap.overflowOpen && m_qsPage == QuickSettingsPage::Fans && m_qsFansMaxScroll > 0;

    snap.pillScreenBounds = m_pillScreenBounds;
    snap.hostBounds = m_hostBounds;

    if (m_fgBorderlessValid && m_fgBorderlessCached) {
        snap.fgBorderlessHwnd = m_fgBorderlessHwnd;
        snap.fgBorderlessMonitor = m_fgBorderlessMonitor;
        snap.fgBorderlessSuppress = true;
    }

    const size_t monCount = (std::min)(m_cachedMonitors.size(), MouseHookSnapshot::kMaxMonitors);
    snap.monitorCount = monCount;
    for (size_t i = 0; i < monCount; ++i) {
        snap.monitors[i] = m_cachedMonitors[i];
    }

    if (snap.contextMenuOpen && m_contextWindow != nullptr) {
        GetWindowRect(m_contextWindow, &snap.contextMenuRect);
    }
    if (snap.settingsOpen && m_settingsWindow != nullptr) {
        GetWindowRect(m_settingsWindow, &snap.settingsRect);
    }
    if (snap.overflowOpen && m_overflowWindow != nullptr) {
        GetWindowRect(m_overflowWindow, &snap.overflowRect);
        POINT overflowOrigin{0, 0};
        if (ClientToScreen(m_overflowWindow, &overflowOrigin) != FALSE) {
            size_t wheelCount = 0;
            for (const TrayFlyoutHit& hit : m_overflowHits) {
                if (wheelCount >= MouseHookSnapshot::kMaxWheelRects) {
                    break;
                }
                if (hit.kind == TrayFlyoutHitKind::Sound ||
                    hit.kind == TrayFlyoutHitKind::VolumeSlider ||
                    hit.kind == TrayFlyoutHitKind::Brightness ||
                    hit.kind == TrayFlyoutHitKind::BrightnessSlider ||
                    hit.kind == TrayFlyoutHitKind::CaptureGain) {
                    RECT screenHit = hit.bounds;
                    OffsetRect(&screenHit, overflowOrigin.x, overflowOrigin.y);
                    snap.wheelRects[wheelCount++] = screenHit;
                }
            }
            snap.wheelRectCount = wheelCount;
        }
        size_t hitCount = 0;
        for (size_t i = 0; i < m_iconRenderData.size() &&
             hitCount < MouseHookSnapshot::kMaxIconHitRects; ++i) {
            const DockIconRenderData& icon = m_iconRenderData[i];
            if (icon.kind == DockIconKind::Divider || icon.kind == DockIconKind::TrayDivider) {
                continue;
            }
            RECT hit = icon.bounds;
            if (icon.kind == DockIconKind::Tray || icon.kind == DockIconKind::Clock ||
                icon.kind == DockIconKind::Weather || icon.kind == DockIconKind::Trash) {
                hit.top = 0;
                hit.bottom = static_cast<LONG>(m_dockHeight);
            }
            OffsetRect(&hit, m_windowX, m_currentY);
            snap.iconHitRects[hitCount++] = hit;
        }
        snap.iconHitCount = hitCount;
    }

    m_mouseHookService.UpdateSnapshot(snap);
}

void DockApp::InstallOverflowDismissHook() noexcept {
    PublishMouseHookSnapshot();
    m_mouseHookService.SetEscapeDismissEnabled(true);
}

void DockApp::RemoveOverflowDismissHook() noexcept {
    m_mouseHookService.SetEscapeDismissEnabled(false);
}

void DockApp::DismissQuickSettings() {
    if (IsContextMenuOpen()) {
        CloseContextMenu();
        return;
    }
    if (IsDockSettingsOpen()) {
        CloseDockSettings();
        return;
    }
    if (IsOverflowOpen()) {
        CloseOverflowPopup();
    }
}

BOOL CALLBACK DockApp::FindTaskbarWindow(HWND window, LPARAM data) {
    wchar_t className[64]{};
    if (GetClassNameW(window, className, static_cast<int>(std::size(className))) == 0) {
        return TRUE;
    }

    // Compare in place. A temporary wstring here is allocated once per top-level
    // window on every taskbar-monitor pass (hidden or visible) and was a steady
    // source of soft faults while the dock was resting.
    if (lstrcmpW(className, L"Shell_TrayWnd") != 0 &&
        lstrcmpW(className, L"Shell_SecondaryTrayWnd") != 0) {
        return TRUE;
    }
    auto* taskbars = reinterpret_cast<std::vector<HWND>*>(data);
    taskbars->push_back(window);
    return TRUE;
}

LRESULT DockApp::HandleRendererMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (m_openPerfMenusMessage != 0 && message == m_openPerfMenusMessage) {
        // Hidden agent/perf hook: open Quick Settings + Dock Settings so live
        // glass CPU can be sampled without synthetic mouse hit-testing.
        // Stagger Dock Settings by 300 ms so the two full panel bakes do not
        // land in the same 200 ms CPU sample (each alone stays near budget).
        if (m_visibility != VisibilityState::Visible) {
            BeginShow();
        }
        if (!IsOverflowOpen()) {
            BeginOverflowShow();
        }
        if (!IsDockSettingsOpen()) {
            SetTimer(m_window, kPerfOpenSettingsTimerId, 300, nullptr);
        }
        return 0;
    }
    if (m_closePerfMenusMessage != 0 && message == m_closePerfMenusMessage) {
        CloseDockSettings();
        if (IsOverflowOpen()) {
            BeginOverflowHide(false);
        }
        return 0;
    }
    if (m_openQsPageMessage != 0 && message == m_openQsPageMessage) {
        // Hidden agent hook: open Quick Settings (and optionally a drill-in)
        // without synthetic mouse input, for screenshots / profile runs.
        if (m_visibility != VisibilityState::Visible) {
            BeginShow();
        }
        if (!IsOverflowOpen()) {
            BeginOverflowShow();
        }
        if (IsOverflowOpen()) {
            if (wParam == 1) {
                OpenQuickSettingsPage(QuickSettingsPage::Bluetooth);
            } else if (wParam == 0 && m_qsPage != QuickSettingsPage::Home) {
                m_qsReturn = QuickSettingsPage::Home;
                CloseQuickSettingsPage();
            }
        }
        return 0;
    }
    {
        // TEST-ONLY phase-2 timing harness. Inert unless HOVERDOCK_BT_TESTHOOK=1.
        // Drives the same BluetoothService jobs a click enqueues, without cursor input.
        static const UINT kBtTestLive = RegisterWindowMessageW(L"Hoverdock.BtTestLive");
        static const bool kBtTestLiveOn = []() {
#ifdef HOVERDOCK_ENABLE_TEST_HOOKS
            wchar_t v[8]{};
            return GetEnvironmentVariableW(L"HOVERDOCK_BT_TESTHOOK", v, 8) != 0 && v[0] != L'0';
#else
            return false;
#endif
        }();
#pragma warning(suppress:4127)
        if (kBtTestLiveOn && kBtTestLive != 0 && message == kBtTestLive) {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            char mark[160]{};
            std::snprintf(mark, sizeof(mark), "BtTest trigger kind=%d arg=%lld qpc=%lld", static_cast<int>(wParam),
                static_cast<long long>(lParam), static_cast<long long>(qpc.QuadPart));
            ProfileScope::Mark(mark);
            std::wstring airpods;
            const BluetoothSnapshot btNow = m_bluetooth.GetSnapshot();
            for (const BluetoothDeviceInfo& d : btNow.paired) {
                if (d.name.find(L"AirPods") != std::wstring::npos) {
                    airpods = d.id;
                    break;
                }
            }
            switch (wParam) {
            case 1:
            case 2:
                if (airpods.empty()) {
                    ProfileScope::Mark("BtTest no-airpods");
                } else if (wParam == 1) {
                    m_bluetooth.Connect(airpods);
                } else {
                    m_bluetooth.Disconnect(airpods);
                }
                break;
            case 3:
                m_bluetooth.SetRadioEnabled(lParam != 0);
                break;
            case 4:
                m_bluetooth.RequestRefresh(true);
                break;
            case 5:
                ProfileScope::Mark("BtTest monitor n/a (A)");
                break;
            default:
                break;
            }
            return 0;
        }
    }
    if (m_bluetoothTestMessage != 0 && message == m_bluetoothTestMessage) {
        // Dry-run harness only: drives the same HandleOverflowClick path a
        // real click takes, but BluetoothService simulates every mutating
        // job (radio / connect / disconnect / pair) instead of touching
        // hardware. Ignored entirely unless HOVERDOCK_BT_DRYRUN=1.
        if (!BluetoothService::DryRun() || !IsOverflowOpen()) {
            return 0;
        }
        TrayFlyoutHit hit;
        hit.index = static_cast<int>(lParam);
        switch (wParam) {
        case 1:
            hit.kind = TrayFlyoutHitKind::BluetoothRadio;
            break;
        case 2:
            hit.kind = TrayFlyoutHitKind::BluetoothConnect;
            break;
        case 3:
            hit.kind = TrayFlyoutHitKind::BluetoothDiscover;
            break;
        case 4:
            hit.kind = TrayFlyoutHitKind::BluetoothPair;
            break;
        default:
            return 0;
        }
        Log(L"BluetoothTest hook kind=" + std::to_wstring(wParam) + L" index=" +
            std::to_wstring(static_cast<long long>(lParam)));
        HandleOverflowClick(hit, WM_LBUTTONUP);
        return 0;
    }
    if (m_shellHookMessage != 0 && message == m_shellHookMessage) {
        const WPARAM code = wParam & 0x7FFFU;
        if ((code == HSHELL_WINDOWCREATED || code == HSHELL_WINDOWDESTROYED ||
                code == HSHELL_WINDOWREPLACED || code == HSHELL_WINDOWACTIVATED) &&
            (m_visibility == VisibilityState::Hidden || m_visibility == VisibilityState::Hiding)) {
            m_hiddenCatalogEpoch.fetch_add(1, std::memory_order_relaxed);
            m_hiddenCatalogDirty.store(true, std::memory_order_relaxed);
            if (m_visibility == VisibilityState::Hidden) {
                ScheduleDeferredRefresh();
            }
        }
        return 0;
    }

    switch (message) {
    case WM_NCHITTEST: {
        if (m_visibility != VisibilityState::Showing && m_visibility != VisibilityState::Visible) {
            return HTTRANSPARENT;
        }
        const POINT cursor{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (m_scalingDivider || DividerAtScreenPoint(cursor) >= 0) {
            return HTCLIENT;
        }
        return HTTRANSPARENT;
    }

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_SETCURSOR:
        if (m_visibility == VisibilityState::Showing || m_visibility == VisibilityState::Visible) {
            POINT cursor{};
            GetCursorPos(&cursor);
            if (m_scalingDivider || DividerAtScreenPoint(cursor) >= 0) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
                return TRUE;
            }
        }
        break;

    case WM_LBUTTONDOWN: {
        const POINT point = ScreenPointFromClient(window, lParam);
        if (DividerAtScreenPoint(point) >= 0) {
            ClearPressState();
            m_scalingDivider = true;
            m_hoveredDivider = m_dividerIndex;
            m_scaleDragStartY = point.y;
            m_scaleDragStartValue = m_dockScale;
            SetCapture(m_inputWindow != nullptr ? m_inputWindow : window);
            RenderFrame();
            return 0;
        }
        break;
    }

    case WM_DPICHANGED:
        UpdatePrimaryMonitor();
        if (IsExclusiveFullscreenShellDeferActive(m_temporaryFullscreenMonitors.empty())) {
            m_deferredTaskbarSuppressAfterFullscreen = true;
            ClearWakeLayout();
            if (m_visibility == VisibilityState::Hidden) {
                m_layoutDirtyAfterExclusiveFullscreen = true;
            } else {
                RebuildLayout(true);
            }
        } else {
            m_layoutDirtyAfterExclusiveFullscreen = false;
            RebuildLayout(true);
            HideTaskbar();
        }
        return 0;

    case WM_DISPLAYCHANGE: {
        m_displayModesDirty = true;
        UpdatePrimaryMonitor();
        if (m_rendererInitialized) {
            m_renderer.ResetAfterWake();
        } else if (m_deviceRecovery.IsPending() &&
            !wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
            BeginRendererRecovery();
        }
        const bool deferForExclusiveFs =
            IsExclusiveFullscreenShellDeferActive(m_temporaryFullscreenMonitors.empty());
        if (deferForExclusiveFs) {
            ClearWakeLayout();
            m_deferredTaskbarSuppressAfterFullscreen = true;
            SuspendFullscreenClaimWindowsForExclusiveFullscreen();
            const bool hostIsTempFs =
                IsMonitorInTemporaryFullscreenMode(m_hostMonitor) || m_cachedMonitors.size() <= 1U;
            if (hostIsTempFs) {
                SnapHideForExclusiveFullscreen();
            } else if (m_visibility == VisibilityState::Hidden && m_rendererInitialized &&
                !IsSearchOpen()) {
                m_renderer.ReleaseHiddenResources();
            }
            if (m_visibility == VisibilityState::Hidden) {
                m_layoutDirtyAfterExclusiveFullscreen = true;
            } else {
                RebuildLayout(true);
            }
            SyncSearchHotkeyForFullscreen();
            SyncBoostDockQuiesce();
            return 0;
        }
        m_layoutDirtyAfterExclusiveFullscreen = false;
        m_deferredTaskbarSuppressAfterFullscreen = false;
        RebuildLayout(true);
        // Defer taskbar suppression off the synchronous WM_DISPLAYCHANGE send
        // so fullscreen game mode switches cannot deadlock on Explorer.
        PostMessageW(m_window, kStartupTaskbarMessage, 0, 0);
        SyncSearchHotkeyForFullscreen();
        SyncBoostDockQuiesce();
        ScheduleWakeLayoutSettle();
        return 0;
    }

    case WM_SETTINGCHANGE:
        if (wParam == SPI_SETWORKAREA && m_taskbarHidden && !m_shellFlyoutHold) {
            if (IsExclusiveFullscreenShellDeferActive()) {
                m_deferredTaskbarSuppressAfterFullscreen = true;
                ClearWakeLayout();
                return 0;
            }
            RECT livePrimary{};
            if (!MonitorRect(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), livePrimary) ||
                !RectsEqual(livePrimary, m_primaryBounds)) {
                // Mode switch is already underway; wait for WM_DISPLAYCHANGE
                // instead of writing a stale work-area rect into win32k.
                return 0;
            }
            if (!PrimaryWorkAreaIs(m_primaryBounds)) {
                RECT full = m_primaryBounds;
                static_cast<void>(SystemParametersInfoW(SPI_SETWORKAREA, 0, &full, 0));
                m_workAreaExpanded = true;
                m_collapsedTaskbars.clear();
                if (m_workAreaStorm.NoteShrinkEvent(QpcSeconds())) {
                    ScheduleWakeLayoutSettle();
                }
            }
        }
        return 0;

    case WM_POWERBROADCAST:
        return HandlePowerBroadcast(wParam, lParam);

    case WM_WTSSESSION_CHANGE:
        if (wParam == WTS_SESSION_LOCK || wParam == WTS_CONSOLE_DISCONNECT ||
            wParam == WTS_REMOTE_DISCONNECT) {
            CaptureWakeLayout();
            if (wParam == WTS_SESSION_LOCK) {
                m_sessionLocked = true;
                SuspendBackgroundWork();
            }
        } else if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_CONSOLE_CONNECT) {
            const bool unlocked = (wParam == WTS_SESSION_UNLOCK);
            if (unlocked) {
                m_sessionLocked = false;
                m_displayOff = false;
            }
            OnSystemWake(unlocked);
        }
        return 0;

    case WM_ENDSESSION:
        if (wParam != FALSE) {
            PerfBoost::DeactivateSession();
            ShutdownFanControl();
            ShutdownPeripheralBattery();
            FlushConfigSave();
            StopSearchServices();
            RestoreTaskbar();
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            if (IsContextMenuOpen()) {
                CloseContextMenu();
            } else if (IsDockSettingsOpen()) {
                CloseDockSettings();
            } else if (IsOverflowOpen()) {
                CloseOverflowPopup();
            } else {
                BeginHide();
            }
            return 0;
        }
        if (wParam == VK_F12) {
            m_config.SetShowDevBounds(!m_config.ShowDevBounds());
            SaveConfigNow();
            RenderFrame();
            return 0;
        }
        break;

    case kCursorWatchSyncMessage: {
        // Foreground just changed. Drop the elevation & fullscreen caches before
        // the cadence sync so Task Manager / fullscreen transitions take effect now.
        m_elevatedForegroundValid = false;
        m_elevatedForegroundHwnd = nullptr;
        m_elevatedFgHookCountAtFocus = m_mouseHookService.EventCount();
        m_cursorWatchCalm = false;
        m_cursorWatchStationaryPumps = 0;
        m_fgBorderlessValid = false;
        UpdateLastAppForegroundPid(GetForegroundWindow());
        if (m_lastAppForegroundPid != 0 && PerfBoost::MayNeedFocusRestore(m_lastAppForegroundPid)) {
            RestoreFocusedProcessIfThrottledAsync(m_lastAppForegroundPid);
        }
        if (m_visibility == VisibilityState::Visible && !m_overlayHiddenForFlyout) {
            PromoteBackdropTimer();
        }
        if (m_startMenuRetryStage != 0U && m_startMenuExpectedVisible) {
            HWND foreground = GetForegroundWindow();
            if (foreground != nullptr &&
                foreground != m_startMenuPrevForeground &&
                foreground != m_window &&
                foreground != m_inputWindow &&
                foreground != FindWindowW(L"Shell_TrayWnd", nullptr)) {
                // Start (or another target) already took foreground: cancel the
                // fallback timer so the happy path does zero timer wakeups.
                StopShellFlyoutWatch();
            }
        }
        HMONITOR fgMonitor = nullptr;
        active_dock_policy::ForegroundWindowSnapshot fgSnapshot{};
        const bool fgFullscreen = IsForegroundAppFullscreen(&fgMonitor, &fgSnapshot);
        if (fgFullscreen || fgSnapshot.isGameWindowClass || !m_temporaryFullscreenMonitors.empty()) {
            m_displayModesDirty = true;
        }
        const bool deferForExclusiveFs = IsExclusiveFullscreenShellDeferActive();
        const bool exclusiveGameEntry = deferForExclusiveFs ||
            (fgSnapshot.hasForeground && !fgSnapshot.isDesktopLauncher &&
                fgSnapshot.isGameWindowClass && !fgSnapshot.hasCaptionOrThickFrame);
        if (exclusiveGameEntry) {
            ClearWakeLayout();
            if (deferForExclusiveFs) {
                m_deferredTaskbarSuppressAfterFullscreen = true;
                SuspendFullscreenClaimWindowsForExclusiveFullscreen();
            }
            const bool hostAffected = m_cachedMonitors.size() <= 1U ||
                fgMonitor == nullptr || fgMonitor == m_hostMonitor ||
                IsMonitorInTemporaryFullscreenMode(m_hostMonitor);
            if (hostAffected && m_visibility != VisibilityState::Hidden) {
                SnapHideForExclusiveFullscreen();
            }
        } else {
            ResumeDeferredFullscreenWorkIfReady();
        }
        SyncBoostDockQuiesce(&fgSnapshot, fgFullscreen);
        EnsureMouseHook();
        SyncCursorWatchInterval();
        // Foreground changes (e.g. the notification panel closing) must
        // resample even when Hidden: with a healthy hook the cursor timer is
        // off and the hook only posts on movement, so a stationary hot-zone
        // cursor would otherwise never reveal until the next wiggle.
        if (!IsDragActive()) {
            POINT cursor{};
            if (GetCursorPos(&cursor) != FALSE) {
                HandlePointer(cursor);
            }
        }
        // App launch / focus while the dock is tucked away: refresh the running
        // set now so RebuildLayout lands before the next reveal (no icon flash).
        if (m_visibility == VisibilityState::Hidden) {
            ScheduleDeferredRefresh();
        }
        return 0;
    }

    case kPointerMessage: {
        POINT point{static_cast<LONG>(static_cast<INT_PTR>(wParam)),
            static_cast<LONG>(lParam)};
        point = CoalescePostedPointers(window, kPointerMessage, point);
        if (IsDragActive() && HasPostedMessage(m_inputWindow, WM_LBUTTONUP)) {
            return 0;
        }
        if (!NeedsHookPointerPost(point)) {
            return 0;
        }
        HandlePointer(point);
        return 0;
    }

    case kRenderMessage:
        m_renderQueued = false;
        {
            // A coalesced frame may mix input-driven and backdrop-timer requests.
            // Bias toward non-blocking so the 120Hz backdrop timer can never stall
            // this thread (which also services the low-level mouse hook) on vsync.
            const bool allowBlocking = m_renderAllowBlockingGpuWait;
            m_renderAllowBlockingGpuWait = true;
            if (m_visibility != VisibilityState::Hidden && !IsAnimating()) {
                FinishDropPresent(RenderFrame(allowBlocking && !m_dropPresentPending));
            }
        }
        return 0;

    case kBeginShowDeferredMessage: {
        // Deferred half of BeginShow: full tray refresh (COM/IPC + forced layout)
        // runs after the first animation tick has positioned and painted, so the
        // reveal itself is just the two ShowWindow calls. Stale-show guard: a
        // hide flicker between PostMessage and dispatch must not refresh a
        // hidden dock.
        if (m_visibility != VisibilityState::Showing &&
            m_visibility != VisibilityState::Visible) {
            return 0;
        }
        if (static_cast<UINT>(wParam) != m_showSessionId) {
            return 0;
        }
        // Tray timer is stopped while hidden; pull a fresh clock/battery now that
        // the first frame is on its way instead of before it.
        RefreshTray(true);
        return 0;
    }

    case kLayoutApplyMessage:
        if (m_layoutApplyPending) {
            m_layoutApplyPending = false;
            UpdateInputRegion();
            PositionOverlayWindows();
            if (m_rendererInitialized) {
                m_renderer.Resize(m_dockWidth, m_dockHeight);
            }
        }
        if (m_trayIconsApplyPending) {
            m_trayIconsApplyPending = false;
            EnsureTrayIcons();
            QueueRenderFrame();
        }
        if (m_badgeIconsApplyPending) {
            m_badgeIconsApplyPending = false;
            EnsureBadgeIcons();
            QueueRenderFrame();
        }
        return 0;

    case kDeferredClickMessage: {
        m_deferredClickPending = false;
        const POINT point{static_cast<LONG>(static_cast<SHORT>(LOWORD(lParam))),
            static_cast<LONG>(static_cast<SHORT>(HIWORD(lParam)))};
        if (m_dragAnim.IsSettling()) {
            return 0;
        }
        const int branch = static_cast<int>(wParam);
        if (branch == 0) {
            ScheduleConfigSave();
            ReloadIconsIfExtentChanged();
            if (m_visibility == VisibilityState::Visible ||
                m_visibility == VisibilityState::Showing) {
                static_cast<void>(CaptureLiveBackdrop());
            }
            QueueRenderFrame();
        } else if (branch == 1) {
            FinishDrag(point);
        } else {
            ActivatePressedApp();
        }
        if (GetCapture() == m_inputWindow) {
            ReleaseCapture();
        }
        if (!m_dragAnim.IsSettling() && !m_dropPresentPending) {
            ClearPressState();
        }
        if (branch != 1) {
            QueueRenderFrame();
        }
        return 0;
    }

    case kRefreshApplyMessage:
        ApplyBackgroundRefresh(static_cast<UINT>(wParam));
        return 0;

    case kHiddenCatalogMessage:
        if (m_visibility == VisibilityState::Hidden) {
            ScheduleDeferredRefresh();
        }
        return 0;

    case kPinIconMessage:
        ApplyPinIcons(static_cast<UINT>(wParam));
        return 0;

    case kRendererReadyMessage:
        FinishRendererInitialization();
        return 0;

    case kRendererLostMessage:
        HandleRendererDeviceLost();
        return 0;

    case kStartupTaskbarMessage:
        if (IsExclusiveFullscreenShellDeferActive()) {
            m_deferredTaskbarSuppressAfterFullscreen = true;
            ClearWakeLayout();
            SuspendFullscreenClaimWindowsForExclusiveFullscreen();
            return 0;
        }
        m_deferredTaskbarSuppressAfterFullscreen = false;
        HideTaskbar();
        return 0;

    case kTaskbarPinsSyncMessage: {
        std::unique_ptr<std::vector<PinnedApp>> imported(
            reinterpret_cast<std::vector<PinnedApp>*>(lParam));
        if (imported != nullptr) {
            ApplyTaskbarPinsSync(std::move(*imported));
        }
        return 0;
    }

    case kTrayAsyncResultMessage: {
        std::optional<TrayStatus> pending;
        {
            const std::lock_guard lock(m_trayStatusMutex);
            pending = std::move(m_trayStatusPending);
            m_trayStatusPending.reset();
        }
        if (pending.has_value() && m_tray.ApplyStatus(std::move(*pending))) {
            RebuildLayout(false);
            if (IsOverflowOpen()) {
                QueueOverflowPaint();
            }
            QueueRenderFrame(false);
        }
        return 0;
    }

        case kOverflowPaintMessage:
        m_overflowPaintQueued = false;
        if (IsOverflowOpen()) {
            const bool hoverOnly = m_overflowHoverPaintOnly;
            m_overflowHoverPaintOnly = false;
            if (hoverOnly && !m_overflowBaseBits.empty() &&
                m_overflowBaseBits.size() == m_overflowPresentBits.size() &&
                m_overflowPresentSize.cx == m_overflowSize.cx &&
                m_overflowPresentSize.cy == m_overflowSize.cy) {
                PaintOverflowHoverFast();
            } else {
                PaintOverflowPopup();
            }
        }
        return 0;

    case kOpenDockSettingsMessage:
        // Deferred from ToggleDockSettings (QS cog) so the click/hook path
        // never sync-bakes Dock Settings.
        if (!IsDockSettingsOpen()) {
            OpenDockSettings();
        }
        return 0;

    case kSettingsPaintMessage:
        m_settingsPaintQueued = false;
        // Guarded: a paint queued before the panel closed must not re-show it.
        if (IsDockSettingsOpen()) {
            const bool hoverOnly = m_settingsHoverPaintOnly;
            m_settingsHoverPaintOnly = false;
            if (hoverOnly && !m_settingsBaseBits.empty() &&
                m_settingsBaseBits.size() == m_settingsPresentBits.size() &&
                m_settingsPresentSize.cx == m_settingsSize.cx &&
                m_settingsPresentSize.cy == m_settingsSize.cy) {
                PaintSettingsHoverFast();
            } else {
                PaintSettingsPopup();
            }
        }
        return 0;

    case kTrashNotifyMessage: {
        // SHCNRF_NewDelivery: lock, discard pidls, unlock, then refresh.
        if (wParam != 0 && lParam != 0) {
            PIDLIST_ABSOLUTE* pidls = nullptr;
            LONG eventId = 0;
            HANDLE lock = SHChangeNotification_Lock(reinterpret_cast<HANDLE>(wParam),
                static_cast<DWORD>(lParam), &pidls, &eventId);
            if (lock != nullptr) {
                SHChangeNotification_Unlock(lock);
            }
        }
        RefreshTrash(false);
        return 0;
    }

    case kTrashRefreshMessage:
        RefreshTrash(false);
        return 0;

    case kTrashDropMessage: {
        auto* reply = reinterpret_cast<TrashDropReply*>(lParam);
        if (reply == nullptr) {
            m_trashDropInFlight = false;
            RefreshTrash(true);
            return 0;
        }
        HandleTrashDropResult(reply->error, reply->moved);
        delete reply;
        return 0;
    }

    case kContextPaintMessage:
        m_contextPaintQueued = false;
        // Guarded: a paint queued before the menu closed must not re-show it.
        if (IsContextMenuOpen()) {
            const bool hoverOnly = m_contextHoverPaintOnly;
            m_contextHoverPaintOnly = false;
            if (hoverOnly && !m_contextBaseBits.empty() &&
                m_contextBaseBits.size() == m_contextPresentBits.size() &&
                m_contextPresentSize.cx == m_contextSize.cx &&
                m_contextPresentSize.cy == m_contextSize.cy) {
                PaintContextHoverFast();
            } else {
                PaintContextMenu();
            }
        }
        return 0;

    case kOverflowDismissMessage:
        if (wParam == 1) {
            CloseOverflowPopup();
        } else {
            DismissQuickSettings();
        }
        return 0;

    case kOverflowWheelMessage: {
        // Scroll wheel over the volume/brightness circles adjusts that level.
        // Other positions ignore the wheel so underlying apps keep scrolling.
        if (!IsOverflowOpen()) {
            return 0;
        }
        POINT cursor{};
        GetCursorPos(&cursor);
        if (!IsCursorOverOverflow(cursor)) {
            return 0;
        }
        if (m_qsPage == QuickSettingsPage::Fans && m_qsFansMaxScroll > 0) {
            ScrollFansList(static_cast<int>(static_cast<INT_PTR>(wParam)));
            return 0;
        }
        POINT client = cursor;
        if (ScreenToClient(m_overflowWindow, &client) == FALSE) {
            return 0;
        }
        const int hit = OverflowHitIndex(client);
        if (hit < 0 || static_cast<size_t>(hit) >= m_overflowHits.size()) {
            return 0;
        }
        const TrayFlyoutHitKind kind = m_overflowHits[static_cast<size_t>(hit)].kind;
        if (kind == TrayFlyoutHitKind::CaptureGain) {
            m_flyoutWheelAccum += static_cast<int>(static_cast<INT_PTR>(wParam));
            while (m_flyoutWheelAccum >= WHEEL_DELTA) {
                m_flyoutWheelAccum -= WHEEL_DELTA;
                AdjustCaptureGain(0.05F);
            }
            while (m_flyoutWheelAccum <= -WHEEL_DELTA) {
                m_flyoutWheelAccum += WHEEL_DELTA;
                AdjustCaptureGain(-0.05F);
            }
            return 0;
        }
        const bool volumeHit = kind == TrayFlyoutHitKind::Sound ||
            kind == TrayFlyoutHitKind::VolumeSlider;
        const bool brightnessHit = kind == TrayFlyoutHitKind::Brightness ||
            kind == TrayFlyoutHitKind::BrightnessSlider;
        if (!volumeHit && !brightnessHit) {
            return 0;
        }
        if (volumeHit) {
            m_flyoutWheelAccum += static_cast<int>(static_cast<INT_PTR>(wParam));
            bool adjusted = false;
            while (m_flyoutWheelAccum >= WHEEL_DELTA) {
                m_flyoutWheelAccum -= WHEEL_DELTA;
                if (m_tray.AdjustVolume(0.05F)) {
                    adjusted = true;
                }
            }
            while (m_flyoutWheelAccum <= -WHEEL_DELTA) {
                m_flyoutWheelAccum += WHEEL_DELTA;
                if (m_tray.AdjustVolume(-0.05F)) {
                    adjusted = true;
                }
            }
            if (adjusted) {
                EnsureTrayIcons();
                QueueOverflowPaint();
                QueueRenderFrame();
            }
            return 0;
        }
        ScrollBrightness(static_cast<int>(static_cast<INT_PTR>(wParam)));
        return 0;
    }

    case kSearchResultMessage:
        ApplySearchReply(std::unique_ptr<FileSearchReply>(reinterpret_cast<FileSearchReply*>(lParam)));
        return 0;

    case kSearchAppsMessage:
        ApplySearchApps(std::unique_ptr<SearchAppsReply>(reinterpret_cast<SearchAppsReply*>(lParam)));
        return 0;

    case kSearchIconMessage:
        ApplySearchIcons(std::unique_ptr<SearchIconReply>(reinterpret_cast<SearchIconReply*>(lParam)));
        return 0;

    case kSearchStatusMessage:
        if (IsSearchOpen()) {
            if (wParam == FileSearchService::kStatusLiveUpdate) {
                RequerySearchLive();
            } else {
                SearchTextChanged();
            }
        }
        return 0;

    case kSearchHotkeyMessage: {
        POINT cursor{};
        const bool haveCursor = GetCursorPos(&cursor) != FALSE;
        // A press racing a switch into fullscreen still never opens Search
        // over a fullscreen app on the cursor's monitor.
        if (!IsSearchOpen() &&
            (haveCursor ? IsForegroundAppFullscreenAt(cursor) : IsForegroundAppFullscreen())) {
            SyncSearchHotkeyForFullscreen();
            return 0;
        }
        // Open on the monitor under the cursor, like the dock's edge-show:
        // the dock moves there and Search sits above it at that monitor's DPI.
        if (!IsSearchOpen() && haveCursor) {
            static_cast<void>(AdoptMonitorForCursor(cursor));
        }
        ToggleSearch();
        return 0;
    }

    case kSearchHotkeySyncMessage:
        SyncSearchHotkeyForFullscreen();
        return 0;

    case kScreenshotHotkeyMessage:
        m_screenshot.Toggle(m_window);
        return 0;

    case kHoverLabelWarmMessage:
        if (m_hoveredIcon >= 0 && m_visibility == VisibilityState::Visible) {
            UpdateHoverLabel(true);
        }
        return 0;

    case kSearchMftAccessMessage:
        m_searchMftPrompting = false;
        if (wParam != 0) {
            Log(L"Search: full-disk (MFT) indexing enabled; reindexing.");
            m_fileSearch.Restart();
        }
        return 0;

    case kAiUpdateMessage:
        ApplyAiUpdate(static_cast<uint64_t>(wParam));
        return 0;

    case kAiImageMessage:
        ApplyAiImage(std::unique_ptr<AiImageReply>(reinterpret_cast<AiImageReply*>(lParam)));
        return 0;

    case kOpenSearchEntryMessage:
        OpenSearchEntry(static_cast<SearchMode>(wParam));
        return 0;

    case kAiAttachmentMessage:
        ApplyAiAttachment(std::unique_ptr<AiAttachmentReply>(reinterpret_cast<AiAttachmentReply*>(lParam)));
        return 0;

    case kTrayIconsMessage: {
        std::unique_ptr<std::vector<TrayNotifyIcon>> icons(reinterpret_cast<std::vector<TrayNotifyIcon>*>(lParam));
        m_trayIconsInFlight.store(false);
        if (icons != nullptr) {
            ApplyTrayIcons(std::move(*icons));
        }
        return 0;
    }

    case kBoostResultMessage: {
        std::unique_ptr<BoostReply> reply(reinterpret_cast<BoostReply*>(lParam));
        if (reply != nullptr) {
            bool activeChanged = false;
            if (reply->session.has_value()) {
                const bool wasActive = m_boostActive;
                m_boostSession = std::move(*reply->session);
                m_boostActive = m_boostSession.active;
                activeChanged = (wasActive != m_boostActive);
                m_lastBoostRefreshTick = GetTickCount64();
                m_autoBoostTracker.sessionActive = m_boostActive;
                if (!m_boostActive) {
                    m_autoBoostTracker.NoteRestored();
                    m_powerHoldTracker.Clear();
                }
                SyncBoostMaintenanceTimer();
                SyncBoostDockQuiesce();
                m_boostSession.dockQuiesced = m_mouseHookSuspendedForBoost || m_boostActive;
                StartRefreshTimer();
            }
            if (reply->report.has_value()) {
                m_boostReport = std::move(reply->report);
                m_boostReportTick = GetTickCount64();
            }
            ApplyBoostResult(reply->status, reply->finished);
            if (activeChanged && IsOverflowOpen() && m_qsPage == QuickSettingsPage::Home) {
                // Glyph disc accent fill flipped on/off: rebuild the Home plate once.
                QueueOverflowPaint();
            }
        }
        return 0;
    }

    case kUpdateResultMessage: {
        std::unique_ptr<UpdateReply> reply(reinterpret_cast<UpdateReply*>(lParam));
        if (reply != nullptr) {
            ApplyUpdateResult(*reply);
        }
        return 0;
    }

    case kWeatherMessage:
        OnWeatherUpdated();
        return 0;

    case kBadgeMessage:
        OnBadgesUpdated();
        return 0;

    case kBadgeSeenMessage:
        MarkBadgesSeenFor(reinterpret_cast<HWND>(wParam));
        return 0;

    case kBluetoothMessage:
        ApplyBluetoothSnapshot();
        return 0;

    case kSpeedTestMessage:
        // Progress only matters while the Wi-Fi page shows it.
        if (IsOverflowOpen() && m_qsPage == QuickSettingsPage::Wifi) {
            QueueOverflowPaint();
        }
        return 0;

    case WM_TIMER:
        if (wParam == kRefreshTimerId) {
            RefreshRunningWindows();
        } else if (wParam == kDeferredRefreshTimerId) {
            CancelDeferredRefresh();
            if (m_visibility == VisibilityState::Visible ||
                m_visibility == VisibilityState::Hidden) {
                RefreshRunningWindows(true);
            }
        } else if (wParam == kConfigSaveTimerId) {
            KillTimer(window, kConfigSaveTimerId);
            m_configSavePending = false;
            // Disk write off the UI/hook thread so pin/unpin never stalls the cursor.
            const uint64_t generation = ++g_configSaveGeneration;
            const DockConfig snapshot = m_config;
            std::thread([snapshot, generation]() {
                std::lock_guard<std::mutex> lock(g_configSaveMutex);
                if (generation == g_configSaveGeneration.load(std::memory_order_acquire)) {
                    static_cast<void>(snapshot.Save());
                }
            }).detach();
        } else if (wParam == kCursorWatchTimerId) {
            PumpCursorWatch();
        } else if (wParam == kStartMenuTimerId) {
            HandleStartMenuRetryTimer();
        } else if (wParam == kGlintTimerId) {
            TickGlint();
        } else if (wParam == kDragAnimTimerId) {
            TickDragAnimation();
        } else if (wParam == kChromeInkTimerId) {
            TickChromeInk();
        } else if (wParam == kBackdropTimerId) {
            OnBackdropTick();
        } else if (wParam == kPerfOpenSettingsTimerId) {
            KillTimer(window, kPerfOpenSettingsTimerId);
            if (!IsDockSettingsOpen()) {
                OpenDockSettings();
            }
        } else if (wParam == kWakeLayoutTimerId) {
            RepairWakeLayoutPass();
        } else if (wParam == kResumeZOrderTimerId) {
            ReassertOverlayZOrder();
            if (--m_resumeZOrderPasses <= 0) {
                KillTimer(window, kResumeZOrderTimerId);
            }
        } else if (wParam == kDeferredBootTimerId) {
            EnsureDeferredBootServicesStarted();
        } else if (wParam == kTaskbarMonitorTimerId) {
            // Adaptive cadence: poll fast while suppression is actively fighting
            // Explorer (or waiting for Shell_TrayWnd to appear on early boot),
            // then back off 10x when steady. Suppression latency in the worst
            // steady case is one slow tick; TaskbarCreated/display-change events
            // still re-hide immediately via HideTaskbar().
            if (!m_taskbarHidden) {
                if (IsExclusiveFullscreenShellDeferActive()) {
                    m_deferredTaskbarSuppressAfterFullscreen = true;
                } else {
                    CollectTaskbarWindows(m_taskbarEnumScratch);
                    if (!m_taskbarEnumScratch.empty()) {
                        SuppressNativeTaskbar();
                        m_taskbarMonitorQuietPasses = 0;
                        m_taskbarStartupSearchPasses = 0;
                        if (!m_taskbarMonitorFast) {
                            m_taskbarMonitorFast = true;
                            SetTimer(window, kTaskbarMonitorTimerId, kTaskbarMonitorIntervalMs, nullptr);
                        }
                    } else if (m_taskbarMonitorFast && ++m_taskbarStartupSearchPasses >= 150) {
                        m_taskbarMonitorFast = false;
                        SetTimer(window, kTaskbarMonitorTimerId, kTaskbarMonitorSlowIntervalMs, nullptr);
                    }
                }
            } else if (MaintainNativeTaskbarSuppression()) {
                m_taskbarMonitorQuietPasses = 0;
                if (!m_taskbarMonitorFast) {
                    m_taskbarMonitorFast = true;
                    SetTimer(window, kTaskbarMonitorTimerId, kTaskbarMonitorIntervalMs, nullptr);
                }
            } else if (++m_taskbarMonitorQuietPasses >= kTaskbarMonitorCalmPasses &&
                m_taskbarMonitorFast) {
                m_taskbarMonitorFast = false;
                SetTimer(window, kTaskbarMonitorTimerId, kTaskbarMonitorSlowIntervalMs, nullptr);
            }
            // Apps can enter or leave fullscreen without a focus change.
            SyncSearchHotkeyForFullscreen();
            SyncBoostDockQuiesce();
            // Hook reinstall + cursor-watch cadence sync. When Hidden with a healthy
            // hook the cursor timer is off (0 Hz); elevated FG / missing hook re-arms
            // 33 ms. Foreground WinEvent also posts kCursorWatchSyncMessage for lag-free
            // promote (Task Manager UIPI case) without a standing poll.
            if (m_visibility == VisibilityState::Hidden && !m_sessionLocked) {
                PumpCursorWatch();
            } else {
                EnsureMouseHook();
                SyncCursorWatchInterval();
            }
        } else if (wParam == kTrayTimerId) {
            RefreshTray(false);
            // Re-arm: overflow wants 1 Hz IPC; dock-face clock has no seconds.
            StartTrayTimer();
        } else if (wParam == kWeatherTimerId) {
            if (!(m_boostActive && CurrentDetectedGamePid() != 0)) {
                m_weather.RequestRefresh();
            }
        } else if (wParam == kBoostMaintenanceTimerId) {
            TickBoostMaintenance();
        } else if (wParam == kRendererRecoverTimerId) {
            BeginRendererRecovery();
        } else if (wParam == kBluetoothTimerId) {
            // Paired list is only on the Bluetooth QS page; skip CollectPaired
            // polling elsewhere. While pointer is hot, defer refresh; otherwise
            // 12s idle / 4s after recent BT UI interaction.
            if (IsOverflowOpen() && m_qsPage == QuickSettingsPage::Bluetooth &&
                !m_bluetoothSnapshot.discovering && !m_bluetooth.IsPairing()) {
                constexpr double kBluetoothHotPointerSec = 0.35;
                constexpr double kBluetoothIdleRefreshSec = 12.0;
                constexpr double kBluetoothActiveRefreshSec = 4.0;
                constexpr double kBluetoothUiHotSec = 8.0;
                const double now = QpcSeconds();
                const bool pointerHot = m_lastPointerMotionAt > 0.0 &&
                    (now - m_lastPointerMotionAt) < kBluetoothHotPointerSec;
                const bool btUiHot = m_lastBluetoothUiAt > 0.0 &&
                    (now - m_lastBluetoothUiAt) < kBluetoothUiHotSec;
                const double minInterval =
                    btUiHot ? kBluetoothActiveRefreshSec : kBluetoothIdleRefreshSec;
                if (!pointerHot &&
                    (m_lastBluetoothRefreshAt <= 0.0 ||
                        (now - m_lastBluetoothRefreshAt) >= minInterval)) {
                    m_bluetooth.RequestRefresh(false);
                    m_lastBluetoothRefreshAt = now;
                }
            }
        } else if (wParam == kUpdateTimerId) {
            // First tick is the delayed startup check; re-arm for the steady
            // 6 h cadence afterwards.
            KillTimer(window, kUpdateTimerId);
            SetTimer(window, kUpdateTimerId, kUpdateIntervalMs, nullptr);
            if (m_config.CheckForUpdates() && !m_updateInFlight.load() &&
                !m_updateInstalling.load() &&
                !(m_boostActive && CurrentDetectedGamePid() != 0)) {
                CheckForUpdatesAsync(false);
            }
        }
        return 0;

    case WM_CLOSE:
        if (DestroyWindow(window) == FALSE) {
            Log(L"Could not destroy the renderer window.");
        }
        return 0;

    case WM_DESTROY:
        FlushConfigSave();
        KillTimer(window, kWeatherTimerId);
        KillTimer(window, kBoostMaintenanceTimerId);
        KillTimer(window, kRendererRecoverTimerId);
        KillTimer(window, kBluetoothTimerId);
        m_weather.Stop();
        m_badges.Stop();
        m_bluetooth.Stop();
        StopTaskbarMonitor();
        ClearWakeLayout();
        StopUpdateTimer();
        UnregisterSystemResumeNotifications();
        StopShellFlyoutWatch();
        StopSearchServices();
        StopScreenshotServices();
        DestroyDockSettings();
        BeginOverflowHide(false);
        DestroyOverflowPopup();
        DestroyContextMenu();
        HideHoverLabel();
        DestroyHoverLabelWindow();
        ClearPressState();
        if (m_inputWindow != nullptr && DestroyWindow(m_inputWindow) == FALSE) {
            Log(L"Could not destroy the dock input window.");
        }
        m_inputWindow = nullptr;
        PostQuitMessage(0);
        return 0;

    default:
        if (m_taskbarCreatedMessage != 0 && message == m_taskbarCreatedMessage) {
            if (IsExclusiveFullscreenShellDeferActive()) {
                m_deferredTaskbarSuppressAfterFullscreen = true;
            } else {
                HideTaskbar();
            }
            return 0;
        }
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

LRESULT DockApp::HandleInputMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_NCHITTEST:
        return m_visibility == VisibilityState::Showing || m_visibility == VisibilityState::Visible
            ? HTCLIENT
            : HTTRANSPARENT;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_SETCURSOR:
        if (m_visibility == VisibilityState::Showing || m_visibility == VisibilityState::Visible) {
            static const HCURSOR kSizeNsCursor = LoadCursorW(nullptr, IDC_SIZENS);
            static const HCURSOR kArrowCursor = LoadCursorW(nullptr, IDC_ARROW);
            POINT cursor{};
            GetCursorPos(&cursor);
            if (m_scalingDivider || DividerAtScreenPoint(cursor) >= 0) {
                SetCursor(kSizeNsCursor);
                return TRUE;
            }
            SetCursor(kArrowCursor);
            return TRUE;
        }
        break;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC paintDc = BeginPaint(window, &paint);
        if (paintDc != nullptr) {
            EndPaint(window, &paint);
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        if (m_dragAnim.IsSettling()) {
            return 0;
        }
        m_deferredClickPending = false;
        const POINT point = ScreenPointFromClient(window, lParam);
        ClearPressState();
        // Dismiss the tooltip on press, not just on the deferred click: the
        // Quick Settings popup captures its glass right after, and a still-
        // visible bubble would bake into (or show through) that glass.
        HideHoverLabel();
        const int divider = DividerAtScreenPoint(point);
        if (divider >= 0) {
            m_scalingDivider = true;
            m_hoveredDivider = divider;
            m_scaleDragStartY = point.y;
            m_scaleDragStartValue = m_dockScale;
            SetCapture(window);
            RenderFrame();
            return 0;
        }
        m_pressedIcon = IconAtScreenPoint(point);
        LogInputMouse(message, point, m_pressedIcon);
        if (m_pressedIcon >= 0) {
            m_pressedAt = point;
            m_pressedAtTime = QpcSeconds();
            m_lastPointerSampleAt = m_pressedAtTime;
            m_suppressDragUntilRelease = false;
            m_pressedTarget =
                static_cast<size_t>(m_pressedIcon) < m_displayApps.size()
                    ? m_displayApps[static_cast<size_t>(m_pressedIcon)].app.target
                    : std::wstring{};
            m_draggedTarget.clear();
            SetCapture(window);
            RenderFrame();
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        POINT point = CoalescePostedClientMoves(window, ScreenPointFromClient(window, lParam));
        if (m_dragAnim.IsSettling()) {
            return 0;
        }
        if (HasPostedMessage(window, WM_LBUTTONUP)) {
            return 0;
        }
        if (m_scalingDivider) {
            UpdateDividerScaleDrag(point);
            return 0;
        }
        if (m_draggedIcon >= 0) {
            UpdateDrag(point);
            return 0;
        }
        HandlePointer(point);
        const uint64_t hookEvents = m_mouseHookService.EventCount();
        if (wake_policy::ShouldReinstallDeadMouseHook(m_mouseHookService.IsMouseInstalled(),
                IsElevatedForeground(), m_sessionLocked, true,
                m_lastHookEventCount, hookEvents)) {
            Log(L"Client move detected silent mouse-hook eviction; reinstalling.");
            ReinstallMouseHook();
            SyncCursorWatchInterval();
        } else {
            m_lastHookEventCount = hookEvents;
        }
        const double nowMove = QpcSeconds();
        if (m_pressedIcon >= 0 && m_lastPointerSampleAt > 0.0 &&
            nowMove - m_lastPointerSampleAt > kMaxPointerStallSeconds) {
            // Suppress accidental drag after a hitch, but preserve m_pressedIcon
            // so the click itself still activates on release.
            m_suppressDragUntilRelease = true;
        }
        m_lastPointerSampleAt = nowMove;
        if (!m_suppressDragUntilRelease && !m_launchClickInProgress && m_pressedIcon >= 0 &&
            IsPersistentDisplayIcon(m_pressedIcon) &&
            (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 &&
            (nowMove - m_pressedAtTime) >= kMinDragPressSeconds &&
            HasCrossedDragThreshold(point)) {
            BeginDrag(point);
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        ProfileScope scope("WM_LBUTTONUP");
        POINT point{};
        GetCursorPos(&point);
        LogInputMouse(message, point, IconAtScreenPoint(point));
        if (m_dragAnim.IsSettling()) {
            return 0;
        }
        // Input-critical work only: the actions below (app Focus/launch via
        // shell IPC, drag-finish, scale-save + live capture, sync render with
        // GPU waits) measured up to 72ms. Snapshot the branch + UP point and
        // defer past this scope so the hook thread stays under 1ms. Same-thread
        // FIFO preserves ordering; the point travels in lParam because the
        // cursor may move before dispatch.
        const WPARAM branch = m_scalingDivider ? 0 : (m_draggedIcon >= 0 ? 1 : 2);
        if (branch == 2) {
            // Authorize foreground handoff immediately while handling the real
            // hardware mouse-up event before deferring activation.
            AllowSetForegroundWindow(ASFW_ANY);
        }
        m_deferredClickPending = true;
        PostMessageW(m_window, kDeferredClickMessage, branch, MAKELPARAM(point.x, point.y));
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (m_draggedIcon >= 0 && m_dragAnim.IsDragging() && !m_deferredClickPending) {
            CancelDragWithSnapBack(m_lastCursor);
        } else if (!IsDragActive() && !m_deferredClickPending) {
            ClearPressState();
            if (QpcSeconds() >= m_suppressBackdropUntil) {
                QueueRenderFrame();
            }
        }
        return 0;

    case WM_RBUTTONUP: {
        const POINT point = ScreenPointFromClient(window, lParam);
        LogInputMouse(message, point, IconAtScreenPoint(point));
        HandleContextMenu(point);
        return 0;
    }

    case WM_DPICHANGED:
        RebuildLayout(true);
        return 0;

    case WM_CLOSE:
        if (DestroyWindow(m_window) == FALSE) {
            Log(L"Could not destroy the renderer window from the input window.");
        }
        return 0;

    case WM_DESTROY:
        m_deferredClickPending = false;
        ClearPressState();
        if (m_inputWindow == window) {
            m_inputWindow = nullptr;
        }
        return 0;

    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void DockApp::CreateOverlayWindow() {
    const wchar_t rendererClassName[] = L"LiquidGlassDockWindow";
    WNDCLASSEXW rendererClass{sizeof(rendererClass)};
    rendererClass.lpfnWndProc = &DockApp::WindowProcedure;
    rendererClass.hInstance = m_instance;
    rendererClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    rendererClass.lpszClassName = rendererClassName;
    rendererClass.style = CS_HREDRAW | CS_VREDRAW;
    if (RegisterClassExW(&rendererClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        throw std::runtime_error("Register renderer window class failed.");
    }

    const wchar_t inputClassName[] = L"LiquidGlassDockInputWindow";
    WNDCLASSEXW inputClass{sizeof(inputClass)};
    inputClass.lpfnWndProc = &DockApp::InputWindowProcedure;
    inputClass.hInstance = m_instance;
    inputClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    inputClass.lpszClassName = inputClassName;
    inputClass.style = CS_HREDRAW | CS_VREDRAW;
    if (RegisterClassExW(&inputClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        throw std::runtime_error("Register dock input window class failed.");
    }

    constexpr DWORD style = WS_POPUP;
    constexpr DWORD rendererExtendedStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
        WS_EX_NOREDIRECTIONBITMAP;
    m_window = CreateWindowExW(rendererExtendedStyle, rendererClassName, L"Liquid Glass Dock", style,
        0, 0, 1, 1, nullptr, nullptr, m_instance, this);
    if (m_window == nullptr) {
        throw std::runtime_error("Create renderer window failed.");
    }

    constexpr DWORD inputExtendedStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED;
    m_inputWindow = CreateWindowExW(inputExtendedStyle, inputClassName, L"", style, 0, 0, 1, 1,
        nullptr, nullptr, m_instance, this);
    if (m_inputWindow == nullptr) {
        DestroyWindow(m_window);
        throw std::runtime_error("Create dock input window failed.");
    }
    if (SetLayeredWindowAttributes(m_inputWindow, 0, kInputWindowAlpha, LWA_ALPHA) == FALSE) {
        DestroyWindow(m_inputWindow);
        m_inputWindow = nullptr;
        DestroyWindow(m_window);
        throw std::runtime_error("Set dock input window alpha failed.");
    }
    EnsureWindowCapturable(m_window);
    EnsureWindowCapturable(m_inputWindow);
    CreateHoverLabelWindow();
}

void DockApp::CreateHoverLabelWindow() {
    const wchar_t hoverLabelClassName[] = L"LiquidGlassDockHoverLabel";
    WNDCLASSEXW hoverLabelClass{sizeof(hoverLabelClass)};
    hoverLabelClass.lpfnWndProc = &DockApp::HoverLabelWindowProcedure;
    hoverLabelClass.hInstance = m_instance;
    hoverLabelClass.lpszClassName = hoverLabelClassName;
    if (RegisterClassExW(&hoverLabelClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        Log(L"Could not register the hover label window class.");
        return;
    }

    constexpr DWORD extendedStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED |
        WS_EX_TRANSPARENT;
    m_hoverLabelWindow = CreateWindowExW(extendedStyle, hoverLabelClassName, L"", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, m_instance, nullptr);
    if (m_hoverLabelWindow == nullptr) {
        Log(L"Could not create the hover label window.");
        return;
    }
    if (m_rendererInitialized) {
        m_renderer.SetHoverLabelWindow(m_hoverLabelWindow);
    }

    // DWM thumbnails require a non-layered top-level window. Own it by the
    // card window so it always stays above the frosted card frame in z-order.
    const wchar_t hoverPreviewClassName[] = L"LiquidGlassDockHoverPreview";
    WNDCLASSEXW hoverPreviewClass{sizeof(hoverPreviewClass)};
    hoverPreviewClass.lpfnWndProc = &DockApp::HoverPreviewWindowProcedure;
    hoverPreviewClass.hInstance = m_instance;
    hoverPreviewClass.lpszClassName = hoverPreviewClassName;
    if (RegisterClassExW(&hoverPreviewClass) == 0 &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        Log(L"Could not register the hover preview window class.");
        return;
    }

    constexpr DWORD previewExStyle =
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_TOPMOST;
    m_hoverPreviewWindow = CreateWindowExW(previewExStyle, hoverPreviewClassName, L"", WS_POPUP,
        0, 0, 1, 1, m_hoverLabelWindow, nullptr, m_instance, nullptr);
    if (m_hoverPreviewWindow == nullptr) {
        Log(L"Could not create the hover preview window.");
        return;
    }
    EnsureWindowCapturable(m_hoverPreviewWindow);
    const DWORD corner = DWMWCP_ROUNDSMALL;
    DwmSetWindowAttribute(
        m_hoverPreviewWindow, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    const DWORD backdrop = DWMSBT_NONE;
    DwmSetWindowAttribute(
        m_hoverPreviewWindow, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
    const COLORREF border = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(m_hoverPreviewWindow, DWMWA_BORDER_COLOR, &border, sizeof(border));
    if (m_rendererInitialized) {
        m_renderer.SetHoverPreviewWindow(m_hoverPreviewWindow);
    }
}

void DockApp::DestroyHoverLabelFont() noexcept {
    if (m_hoverLabelFont != nullptr) {
        DeleteObject(m_hoverLabelFont);
        m_hoverLabelFont = nullptr;
        m_hoverLabelFontDpi = 0;
        m_hoverLabelFontPx = 0;
    }
}

HFONT DockApp::HoverLabelFont() {
    const UINT dpi = m_window != nullptr ? GetDpiForWindow(m_window) : 96U;
    const float scale =
        static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F * std::max(0.75F, m_dockScale);
    // macOS dock labels are a small semibold system face (~16px at 96 DPI).
    const int pixelHeight = std::max(14, static_cast<int>(std::lround(16.0F * scale)));
    if (m_hoverLabelFont != nullptr && dpi == m_hoverLabelFontDpi &&
        pixelHeight == m_hoverLabelFontPx) {
        return m_hoverLabelFont;
    }

    DestroyHoverLabelFont();
    m_hoverLabelFont = CreateFontW(-pixelHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, DockTextFontFace());
    m_hoverLabelFontDpi = dpi;
    m_hoverLabelFontPx = pixelHeight;
    return m_hoverLabelFont == nullptr
        ? static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT))
        : m_hoverLabelFont;
}

void DockApp::DestroyHoverLabelWindow() {
    HideHoverPreview();
    ClearHoverLabelCache(true);
    ReleaseLayerPresentDib(m_hoverLabelDib);
    m_hoverLabelVisible = false;
    m_hoverLabelScreenBounds = {};
    if (m_rendererInitialized) {
        m_renderer.SetHoverPreviewWindow(nullptr);
        m_renderer.SetHoverLabelWindow(nullptr);
    }
    if (m_hoverPreviewWindow != nullptr) {
        if (DestroyWindow(m_hoverPreviewWindow) == FALSE) {
            Log(L"Could not destroy the hover preview window.");
        }
        m_hoverPreviewWindow = nullptr;
    }
    if (m_hoverLabelWindow == nullptr) {
        return;
    }

    if (DestroyWindow(m_hoverLabelWindow) == FALSE) {
        Log(L"Could not destroy the hover label window.");
    }
    m_hoverLabelWindow = nullptr;
}

void DockApp::RebuildLayout(bool reloadIcons) {
    ProfileScope scope("RebuildLayout");
    const UINT previousWidth = m_dockWidth;
    const UINT previousHeight = m_dockHeight;
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi) / 96.0F;
    const float layoutScale = scale * m_dockScale;
    const LONG iconSize = std::lround(56.0F * layoutScale);
    // macOS 27 dock geometry, in units of the icon body S (measured spec):
    // bar height 1.752 S with the icon centred, side padding 0.373 S, icon
    // pitch 1.321 S (gap 0.321 S), a divider section 0.605 S wider than a
    // pitch (slot 0.284 S between two gaps) holding a 1.28 S line, and the
    // running dot 0.21 S below the body (drawn in the slot strip by IconPS).
    const float iconS = static_cast<float>(iconSize);
    const LONG iconSlotHeight = iconSize + static_cast<LONG>(std::ceil(0.26F * iconS)) + 1L;
    const LONG pillHeight = std::lround(1.752F * iconS);
    const LONG padding = std::lround(0.373F * iconS);
    const LONG padTop = (pillHeight - iconSize) / 2L;
    const LONG gap = std::lround(0.321F * iconS);
    const LONG dividerSlotWidth = std::lround(0.284F * iconS);
    const LONG dividerHeight = std::lround(1.28F * iconS);
    const LONG margin = std::lround(10.0F * scale);
    const LONG trayGlyph = std::max(22L, std::lround(28.0F * layoutScale));
    const LONG trayGap = std::lround(10.0F * layoutScale);
    const LONG trayDividerWidth = dividerSlotWidth;
    const LONG trayLeadGap = std::lround(10.0F * layoutScale);
    const LONG trayClockGap = std::lround(16.0F * layoutScale);
    const SIZE clockSize = m_tray.MeasureClock(layoutScale);
    const LONG atlasExtent = std::min(256L, std::max(1L, static_cast<LONG>(IconPixelExtent()) * 2L));
    const LONG clockWidth = std::min(atlasExtent,
        std::max(clockSize.cx, std::lround(80.0F * layoutScale)));
    const LONG clockHeight = std::min(atlasExtent,
        std::min(iconSlotHeight, std::max(clockSize.cy, std::lround(40.0F * layoutScale))));
    const size_t displayCount = m_displayApps.size();
    constexpr TraySlot kTrayGlyphSlots[] = {
        TraySlot::Overflow, TraySlot::Power};

    // Trash sits immediately left of the Quick Settings caret (Overflow) at
    // full dock app-icon size (not tray-glyph metrics).
    LONG trayWidth = trayDividerWidth + trayLeadGap + iconSize + trayGap;
    LONG visibleGlyphs = 0;
    for (const TraySlot slot : kTrayGlyphSlots) {
        if (!SystemTray::SlotVisible(slot, m_tray.Status())) {
            continue;
        }
        if (visibleGlyphs > 0) {
            trayWidth += trayGap;
        }
        trayWidth += trayGlyph;
        ++visibleGlyphs;
    }
    // Weather glyph uses full pin metrics (iconSize) and shares the pin baseline
    // (top), while still sitting beside the clock chronologically.
    const LONG weatherSize = iconSize;
    const LONG weatherGap = std::max(4L, std::lround(6.0F * layoutScale));
    const LONG weatherReserve = weatherSize + weatherGap;
    trayWidth += trayClockGap + weatherReserve + clockWidth;

    LONG contentWidth = 0;
    for (size_t index = 0; index < displayCount; ++index) {
        if (IsLayoutOnlyTarget(m_displayApps[index].app.target)) {
            contentWidth += dividerSlotWidth;
        } else {
            contentWidth += iconSize;
        }
        if (index + 1 < displayCount) {
            contentWidth += gap;
        }
    }
    if (displayCount > 0) {
        contentWidth += gap;
    }
    contentWidth += trayWidth;

    // The window carries a shadow margin around the pill (shared
    // DOCK_SHADOW_MARGIN_PT): icons stay pill-relative, the shader draws the
    // drop shade into the margin ring.
    const LONG shadowMargin = DockShadowMarginPx(scale);
    m_dockWidth = static_cast<UINT>(padding * 2 + contentWidth + shadowMargin * 2);
    m_dockHeight = static_cast<UINT>(pillHeight + shadowMargin * 2);
    // The window carries a shadow ring around the pill; anchoring the window
    // bottom to the screen bottom would leave the pill floating a full
    // shadowMargin above the edge. Sink the window so only a small breathing
    // gap remains between the pill and the screen edge (the bottom shadow
    // clips off-screen, as with a native taskbar).
    const LONG bottomGap = std::lround(4.0F * scale);
    m_visibleY =
        m_hostBounds.bottom - static_cast<LONG>(m_dockHeight) + shadowMargin - bottomGap;
    m_hiddenY = m_visibleY + static_cast<LONG>(m_dockHeight) + margin;
    if (m_visibility == VisibilityState::Hidden) {
        m_currentY = m_hiddenY;
    } else if (m_visibility == VisibilityState::Visible || m_scalingDivider) {
        m_currentY = m_visibleY;
    } else if (m_visibility == VisibilityState::Showing) {
        m_animationToY = m_visibleY;
    } else if (m_visibility == VisibilityState::Hiding) {
        m_animationToY = m_hiddenY;
    }
    m_windowX = m_hostBounds.left +
        ((m_hostBounds.right - m_hostBounds.left) - static_cast<LONG>(m_dockWidth)) / 2;

    m_iconRenderData.clear();
    m_trashIndex = -1;
    m_iconRenderData.reserve(displayCount + 8U);
    const LONG top = shadowMargin + padTop;
    const LONG dividerTop = shadowMargin + (pillHeight - dividerHeight) / 2L;
    LONG left = padding + shadowMargin;
    for (size_t index = 0; index < displayCount; ++index) {
        DockIconRenderData data;
        if (IsLayoutOnlyTarget(m_displayApps[index].app.target)) {
            data.bounds = {left, dividerTop, left + dividerSlotWidth, dividerTop + dividerHeight};
            data.kind = DockIconKind::Divider;
            data.adaptiveInk = true;
            left += dividerSlotWidth + gap;
        } else {
            data.bounds = {left, top, left + iconSize, top + iconSlotHeight};
            data.running = m_displayApps[index].IsRunning();
            // Start carries the Windows 11 logo artwork (blue gradient, no halo)
            // and Search its own two-tone artwork (charcoal fill + white halo),
            // so they must not be remapped to flat adaptive ink.
            data.adaptiveInk = false;
            left += iconSize + gap;
        }
        m_iconRenderData.push_back(data);
    }

    DockIconRenderData trayDivider;
    trayDivider.kind = DockIconKind::TrayDivider;
    trayDivider.adaptiveInk = true;
    trayDivider.bounds = {left, dividerTop, left + trayDividerWidth, dividerTop + dividerHeight};
    m_iconRenderData.push_back(trayDivider);
    left += trayDividerWidth + trayLeadGap;

    const LONG trayTop = top + (iconSize - trayGlyph) / 2;
    // Trash / Recycle Bin: full dock icon cell, immediately left of Quick Settings.
    {
        DockIconRenderData trash;
        trash.kind = DockIconKind::Trash;
        trash.adaptiveInk = false;
        trash.bounds = {left, top, left + iconSize, top + iconSlotHeight};
        m_trashIndex = static_cast<int>(m_iconRenderData.size());
        m_iconRenderData.push_back(trash);
        left += iconSize + trayGap;
    }
    for (const TraySlot slot : kTrayGlyphSlots) {
        if (!SystemTray::SlotVisible(slot, m_tray.Status())) {
            continue;
        }
        DockIconRenderData data;
        data.kind = DockIconKind::Tray;
        data.traySlot = slot;
        data.adaptiveInk = true;
        data.bounds = {left, trayTop, left + trayGlyph, trayTop + trayGlyph};
        m_iconRenderData.push_back(data);
        left += trayGlyph + trayGap;
    }
    left += trayClockGap - trayGap;
    // The icon glyph is the pill's vertical center; the strip under it is the
    // running dot. Centering the clock in the full slot drops the time/date.
    const LONG clockTop = top + (iconSize - clockHeight) / 2;
    {
        // Always reserve the slot so the clock does not jump when the first
        // Open-Meteo fetch lands; RasterizeIcon falls back to cloudy.
        // Full pin size at the same top/baseline as dock app icons (not the
        // smaller time-row alignment from 1.1.33).
        const LONG weatherTop = top;
        DockIconRenderData weather;
        weather.kind = DockIconKind::Weather;
        weather.adaptiveInk = false;
        weather.bounds = {left, weatherTop, left + weatherSize, weatherTop + weatherSize};
        m_iconRenderData.push_back(weather);
        left += weatherSize + weatherGap;
    }
    DockIconRenderData clock;
    clock.kind = DockIconKind::Clock;
    clock.traySlot = TraySlot::Clock;
    clock.adaptiveInk = true;
    clock.bounds = {left, clockTop, left + clockWidth, clockTop + clockHeight};
    m_iconRenderData.push_back(clock);

    CacheLayoutSlotBounds();
    UpdatePillScreenBounds();
    if (m_dragAnim.IsDragging() && m_draggedIcon >= 0) {
        if (!m_dragAnim.SyncLayout(BuildDragLayoutMetrics(), m_draggedIcon)) {
            ClearPressState();
        }
    } else if (m_dragAnim.IsDotFadingIn()) {
        m_dragAnim.CancelDotFadeIn();
        StopDragAnimTimer();
    }
    m_chromeInkBackdropSerial = ~0ULL;

    const bool sizeChanged = previousWidth != m_dockWidth || previousHeight != m_dockHeight;
    m_hoverLabelIcon = -1;
    if (sizeChanged) {
        if (m_window != nullptr) {
            // GPU-backed apply (region + reposition + swapchain Resize with its
            // unbounded Flush wait) leaves via kLayoutApplyMessage so this
            // function stays under 1ms. Posts coalesce: rapid bursts
            // (scale-drag) set the flag repeatedly and the handler applies the
            // latest dims once.
            m_layoutApplyPending = true;
            PostMessageW(m_window, kLayoutApplyMessage, 0, 0);
        } else {
            UpdateInputRegion();
            PositionOverlayWindows();
            if (m_rendererInitialized) {
                m_renderer.Resize(m_dockWidth, m_dockHeight);
            }
        }
    }
    if (reloadIcons && m_rendererInitialized) {
        ReloadIconsIfExtentChanged();
    }
    AssignIconTextureIndices();
    if (TrayIconsNeedApply()) {
        // Glyph raster + atlas re-upload (GPU waits) leaves via
        // kLayoutApplyMessage; the key check itself is microseconds.
        m_trayIconsApplyPending = true;
        if (m_window != nullptr) {
            PostMessageW(m_window, kLayoutApplyMessage, 0, 0);
        }
    }
    static_cast<void>(RefreshBadgeAssignments());
    if (IsOverflowOpen()) {
        PositionOverflowPopup();
    }
}

void DockApp::UpdateInputRegion() {
    if (m_inputWindow == nullptr) {
        return;
    }

    const int width = static_cast<int>(m_dockWidth);
    const int height = static_cast<int>(m_dockHeight);
    // Hit-testing matches the shared DOCK_CORNER_RADIUS_PT (diameter = 2 x radius).
    // The region covers the pill only: inset by the shadow margin so clicks
    // fall through the drop shade to the desktop.
    const float scale = static_cast<float>(HostDpi()) / 96.0F;
    const int shadowMargin = static_cast<int>(DockShadowMarginPx(scale));
    // macOS 27 squircle corner (extent 0.738 S, S = pill height / 1.752); the
    // closest circular arc is ~0.68 S, which GDI RoundRect approximates.
    const float pillS = static_cast<float>(height - shadowMargin * 2) / 1.752F;
    HRGN region = CreateDockInputRegion(width - shadowMargin * 2, height - shadowMargin * 2,
        static_cast<int>(std::lround(2.0F * 0.68F * pillS)));
    if (region == nullptr) {
        Log(L"Could not create the dock input region.");
        return;
    }
    OffsetRgn(region, shadowMargin, shadowMargin);
    if (SetWindowRgn(m_inputWindow, region, FALSE) == 0) {
        DeleteObject(region);
        Log(L"Could not apply the dock input region.");
    }
}

void DockApp::PositionOverlayWindows() {
    ProfileScope scope("PositionOverlayWindows");
    // Change-cache: animation ticks and layout callers invoke this far more
    // often than the rect actually moves. Skipping the DWM round-trips when
    // nothing moved drops steady calls to microseconds; the hover/popup tail
    // below still runs every time.
    const LONG width = static_cast<LONG>(m_dockWidth);
    const LONG height = static_cast<LONG>(m_dockHeight);
    // Desktop capture omits a WS_EX_NOREDIRECTIONBITMAP window for as long as
    // its HWND is moving. Keep the renderer parked over the whole slide and
    // move only the composition visual. The input window still tracks the pill.
    const bool sliding = m_visibility == VisibilityState::Showing ||
        m_visibility == VisibilityState::Hiding;
    LONG renderY = m_currentY;
    LONG renderH = height;
    float contentOffsetY = 0.0F;
    if (sliding) {
        const LONG top = std::min(m_visibleY, m_hiddenY);
        const LONG bottom = std::max(m_visibleY, m_hiddenY) + height;
        renderY = top;
        renderH = std::max(height, bottom - top);
        contentOffsetY = static_cast<float>(m_currentY - top);
    }
    const bool renderMoved = !m_overlayPosValid || m_overlayX != m_windowX ||
        m_overlayW != width || m_overlayRenderY != renderY || m_overlayRenderH != renderH;
    const bool inputMoved = !m_overlayPosValid || m_inputWindow == nullptr ||
        m_overlayX != m_windowX || m_overlayY != m_currentY || m_overlayW != width ||
        m_overlayH != height;
    if (renderMoved || inputMoved) {
        // One DWM round-trip for both windows instead of two: DeferWindowPos
        // batches the topmost renderer + layered input moves atomically.
        // NOREDRAW + NOCOPYBITS: frames come from the D3D present, so GDI
        // invalidation and bit-shifting on move are pure overhead. While
        // Hidden, keep SWP_NOZORDER so off-screen dock HWNDs never re-assert
        // HWND_TOPMOST through DWM (e.g. during exclusive fullscreen switches).
        const UINT moveFlags =
            SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOREDRAW | SWP_NOCOPYBITS |
            (m_visibility == VisibilityState::Hidden ? SWP_NOZORDER : 0U);
        ProfileScope moveScope("PositionOverlayWindows::Move");
        bool positioned = false;
        // Input HWND last + HWND_TOPMOST so it sits above the DComp renderer.
        // OLE WindowFromPoint then resolves to the same window that owns mouse
        // input and RegisterDragDrop (divider handling already lives on input).
        if (HDWP batch = BeginDeferWindowPos(m_inputWindow != nullptr ? 2 : 1)) {
            if (DeferWindowPos(batch, m_window, HWND_TOPMOST, m_windowX, renderY, width,
                    renderH, moveFlags) != nullptr &&
                (m_inputWindow == nullptr ||
                    DeferWindowPos(batch, m_inputWindow, HWND_TOPMOST, m_windowX, m_currentY,
                        width, height, moveFlags) != nullptr) &&
                EndDeferWindowPos(batch) != FALSE) {
                positioned = true;
            }
        }
        if (!positioned) {
            // Batch unavailable: fall back to direct moves (previous behavior).
            if (SetWindowPos(m_window, HWND_TOPMOST, m_windowX, renderY, width, renderH,
                    moveFlags) == FALSE) {
                Log(L"Could not position the renderer window.");
            } else if (m_inputWindow != nullptr &&
                SetWindowPos(m_inputWindow, HWND_TOPMOST, m_windowX, m_currentY, width, height,
                    moveFlags) == FALSE) {
                Log(L"Could not position the dock input window.");
            }
        }
        m_overlayX = m_windowX;
        m_overlayY = m_currentY;
        m_overlayW = width;
        m_overlayH = height;
        m_overlayRenderY = renderY;
        m_overlayRenderH = renderH;
        m_overlayPosValid = true;
    }
    UpdatePillScreenBounds();
    if (m_rendererInitialized) {
        m_renderer.SetContentOffsetY(contentOffsetY);
    }
    if (IsDragActive()) {
        BringDragGhostToFront();
    } else if (renderMoved || inputMoved || m_hoveredIcon != m_hoverLabelIcon) {
        UpdateHoverLabel();
    }
    PositionSearch();
    PositionOverflowPopup();
    PositionDockSettings();
    PositionContextMenu();
}

void DockApp::ReassertOverlayZOrder() {
    if (m_window == nullptr) {
        return;
    }
    // Drop the change-cache so the HWND_TOPMOST move runs even though the
    // rect is unchanged; that is what lifts the dock back above windows.
    m_overlayPosValid = false;
    PositionOverlayWindows();
}

void DockApp::ScheduleResumeZOrderReassert() {
    if (m_window == nullptr) {
        return;
    }
    ReassertOverlayZOrder();
    m_resumeZOrderPasses = kResumeZOrderPasses;
    SetTimer(m_window, kResumeZOrderTimerId, kResumeZOrderIntervalMs, nullptr);
}

namespace {

bool IsDesktopLauncherWindow(HWND window) noexcept;

constexpr size_t kMaxWakeLayoutWindows = 512;

BOOL CALLBACK CollectWakeLayoutWindow(HWND window, LPARAM parameter) {
    auto* windows = reinterpret_cast<std::vector<std::pair<HWND, bool>>*>(parameter);
    if (windows->size() >= kMaxWakeLayoutWindows) {
        return FALSE;
    }
    if (!IsVisibleUncloakedWindow(window) || IsIconic(window) != FALSE) {
        return TRUE;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == GetCurrentProcessId()) {
        return TRUE;
    }
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    const LONG_PTR extended = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if ((extended & WS_EX_TOOLWINDOW) != 0 || (style & (WS_CAPTION | WS_THICKFRAME)) == 0) {
        return TRUE;
    }
    wchar_t className[64]{};
    const int classLen = GetClassNameW(window, className, static_cast<int>(std::size(className)));
    const std::wstring_view classView(
        className, classLen > 0 ? static_cast<size_t>(classLen) : 0U);
    if (wake_policy::IsShellWorkAreaWindowClass(classView) ||
        (active_dock_policy::IsGameWindowClass(classView) && !IsDesktopLauncherWindow(window))) {
        return TRUE;
    }
    windows->emplace_back(window, IsZoomed(window) != FALSE);
    return TRUE;
}

LONG DefaultTaskbarStripPx(const RECT& primaryBounds, bool workAreaSaved,
    const RECT& savedWorkArea, UINT dpi) noexcept {
    LONG strip = workAreaSaved ? primaryBounds.bottom - savedWorkArea.bottom : 0;
    if (strip <= 0) {
        strip = std::max(40L, static_cast<LONG>(std::lround(
            48.0F * static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F)));
    }
    return strip;
}

} // namespace

void DockApp::SyncWorkAreaWindows(bool notifyAll) {
    const LONG strip = DefaultTaskbarStripPx(
        m_primaryBounds, m_workAreaSaved, m_savedWorkArea, HostDpi());
    const bool useSnapshot = !notifyAll && m_wakeLayoutCaptured &&
        GetSystemMetrics(SM_CMONITORS) == m_wakeLayoutMonitors &&
        RectsEqual(m_primaryBounds, m_wakeLayoutPrimary);

    std::vector<std::pair<HWND, bool>> windows;
    EnumWindows(&CollectWakeLayoutWindow, reinterpret_cast<LPARAM>(&windows));
    for (const auto& [window, zoomed] : windows) {
        if (notifyAll) {
            SendNotifyMessageW(window, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
        }
        RECT current{};
        if (GetWindowRect(window, &current) == FALSE) {
            continue;
        }
        WakeWindowLayout* savedEntry = nullptr;
        if (!notifyAll) {
            for (WakeWindowLayout& entry : m_wakeLayout) {
                if (entry.window == window && entry.state.zoomed == zoomed &&
                    (useSnapshot || entry.synthesized)) {
                    savedEntry = &entry;
                    break;
                }
            }
        }
        const HMONITOR mon = savedEntry != nullptr
            ? MonitorFromRect(&savedEntry->state.savedRect, MONITOR_DEFAULTTONEAREST)
            : MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        MONITORINFO monInfo{sizeof(monInfo)};
        if (mon == nullptr || GetMonitorInfoW(mon, &monInfo) == FALSE) {
            continue;
        }
        if (savedEntry == nullptr) {
            if (!zoomed) {
                continue;
            }
            RECT expanded{};
            if (!wake_policy::ComputeExpandedZoomedRect(
                    current, monInfo.rcMonitor, monInfo.rcWork, strip, expanded)) {
                continue;
            }
            if (notifyAll) {
                SetWindowPos(window, nullptr, expanded.left, expanded.top,
                    expanded.right - expanded.left, expanded.bottom - expanded.top,
                    SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED |
                        SWP_ASYNCWINDOWPOS);
                continue;
            }
            WakeWindowLayout synthesized;
            synthesized.window = window;
            synthesized.state.savedRect = expanded;
            synthesized.state.zoomed = true;
            synthesized.synthesized = true;
            m_wakeLayout.push_back(synthesized);
            savedEntry = &m_wakeLayout.back();
        }
        if (!wake_policy::ShouldRestoreWakeWindow(
                savedEntry->state, current, monInfo.rcMonitor, monInfo.rcWork, strip)) {
            continue;
        }
        if (!notifyAll) {
            SendNotifyMessageW(window, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
        }
        const RECT& target = savedEntry->state.savedRect;
        SetWindowPos(window, nullptr, target.left, target.top,
            target.right - target.left, target.bottom - target.top,
            SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE |
                (zoomed ? SWP_FRAMECHANGED : 0U) | SWP_ASYNCWINDOWPOS);
    }
}

void DockApp::SuspendBackgroundWork() noexcept {
    if (m_window != nullptr) {
        KillTimer(m_window, kRendererRecoverTimerId);
    }
    StopRefreshTimer();
    StopBackdropTimer();
    StopTaskbarMonitor();
    StopTrayTimer();
    StopGlint();
    StopChromeInk();
    m_badges.SetActive(false);
    SyncCursorWatchInterval();
    if (m_rendererInitialized && !IsSearchOpen()) {
        m_renderer.ReleaseHiddenResources();
    }
}

void DockApp::OnSystemWake(bool sessionJustUnlocked) {
    m_displayModesDirty = true;
    if (m_rendererInitialized) {
        m_renderer.ResetAfterWake();
    } else if (m_deviceRecovery.IsPending() &&
        !wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        BeginRendererRecovery();
    }
    m_elevatedForegroundValid = false;
    m_postWakeUntil = QpcSeconds() + wake_policy::kPostWakeFastWatchSeconds;
    m_cursorWatchCalm = false;
    m_cursorWatchStationaryPumps = 0;
    m_workAreaStorm.Reset();
    ReinstallMouseHook();
    SyncCursorWatchInterval();
    HideTaskbar();
    SyncSearchHotkeyForFullscreen();
    ScheduleWakeLayoutSettle();
    ScheduleResumeZOrderReassert();
    if (!wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        StartTaskbarMonitor();
        StartRefreshTimer();
        RefreshTray(false);
        StartTrayTimer();
        m_badges.SetActive(m_visibility == VisibilityState::Visible ||
            m_visibility == VisibilityState::Showing);
        if (m_visibility == VisibilityState::Visible && !m_overlayHiddenForFlyout) {
            StartBackdropTimer();
            QueueRenderFrame();
        }
        m_lastWindowRefresh = 0.0;
        RefreshRunningWindows(true);
        if (!IsDragActive()) {
            POINT cursor{};
            if (GetCursorPos(&cursor) != FALSE) {
                if (sessionJustUnlocked) {
                    m_lastCursor = cursor;
                }
                HandlePointer(cursor);
            }
        }
    }
}

void DockApp::CaptureWakeLayout() {
    if (!m_taskbarHidden || m_wakeLayoutCaptured || !PrimaryWorkAreaIs(m_primaryBounds)) {
        return;
    }
    std::vector<std::pair<HWND, bool>> windows;
    EnumWindows(&CollectWakeLayoutWindow, reinterpret_cast<LPARAM>(&windows));
    m_wakeLayout.clear();
    m_wakeLayout.reserve(windows.size());
    for (const auto& [window, zoomed] : windows) {
        RECT rect{};
        if (GetWindowRect(window, &rect) != FALSE && rect.right > rect.left && rect.bottom > rect.top) {
            WakeWindowLayout entry;
            entry.window = window;
            entry.state.savedRect = rect;
            entry.state.zoomed = zoomed;
            m_wakeLayout.push_back(entry);
        }
    }
    m_wakeLayoutPrimary = m_primaryBounds;
    m_wakeLayoutMonitors = GetSystemMetrics(SM_CMONITORS);
    m_wakeLayoutCaptured = true;
}

void DockApp::ScheduleWakeLayoutSettle() {
    if (m_window == nullptr || !m_taskbarHidden) {
        return;
    }
    m_wakeLayoutFollowUps = wake_policy::kWakeLayoutFollowUpPasses;
    SetTimer(m_window, kWakeLayoutTimerId, wake_policy::kWakeLayoutSettleMs, nullptr);
}

void DockApp::ClearWakeLayout() noexcept {
    if (m_window != nullptr) {
        KillTimer(m_window, kWakeLayoutTimerId);
    }
    m_wakeLayout.clear();
    m_wakeLayoutFollowUps = 0;
    m_wakeLayoutCaptured = false;
}

void DockApp::RepairWakeLayoutPass() {
    if (!m_taskbarHidden) {
        ClearWakeLayout();
        return;
    }
    if (IsExclusiveFullscreenShellDeferActive()) {
        m_deferredTaskbarSuppressAfterFullscreen = true;
        ClearWakeLayout();
        return;
    }
    if (m_sessionLocked) {
        KillTimer(m_window, kWakeLayoutTimerId);
        static_cast<void>(ExpandPrimaryWorkArea(false));
        return;
    }

    if (!PrimaryWorkAreaIs(m_primaryBounds) || m_collapsedTaskbars.empty()) {
        static_cast<void>(CollapseNativeTaskbarAppBar(true));
        CollectTaskbarWindows(m_taskbarEnumScratch);
        for (HWND taskbar : m_taskbarEnumScratch) {
            if (IsWindowVisible(taskbar) != FALSE) {
                HideTaskbarWindow(taskbar);
            }
        }
        static_cast<void>(ExpandPrimaryWorkArea(false));
        static_cast<void>(ExpandSecondaryMonitorWorkAreas(true));
    }

    const bool lastPass = --m_wakeLayoutFollowUps <= 0;
    if (lastPass) {
        KillTimer(m_window, kWakeLayoutTimerId);
    } else {
        SetTimer(m_window, kWakeLayoutTimerId, wake_policy::kWakeLayoutFollowUpMs, nullptr);
    }

    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
        SyncWorkAreaWindows(false);
    }
    if (lastPass) {
        ClearWakeLayout();
    }
}

struct HoverBubbleLayout {
    LONG width = 0;
    LONG body = 0;
    LONG tail = 0;
    LONG tailBase = 0;
    LONG height = 0;
    LONG shadow = 0;
    LONG padX = 0;
};

HoverBubbleLayout LayoutHoverBubble(LONG textWidth, float scale) {
    const LONG padX = GreaterOf(8L, static_cast<LONG>(std::lround(8.0F * scale)));
    const LONG maxWidth = GreaterOf(260L, static_cast<LONG>(std::lround(300.0F * scale)));
    HoverBubbleLayout layout;
    // Shorter than a circle, with a flat top and bottom, and a small sharp tail.
    layout.body = GreaterOf(28L, static_cast<LONG>(std::lround(32.0F * scale)));
    layout.tail = GreaterOf(6L, static_cast<LONG>(std::lround(8.0F * scale)));
    layout.tailBase = GreaterOf(12L, static_cast<LONG>(std::lround(16.0F * scale)));
    layout.shadow = GreaterOf(6L, static_cast<LONG>(std::lround(8.0F * scale)));
    layout.padX = padX;
    // Short names stay a pill. Wider than this, the side gap is padX.
    const LONG minWidth = layout.body * 2L;
    LONG width = textWidth + padX * 2L;
    if (width < minWidth) {
        width = minWidth;
    }
    if (width > maxWidth) {
        width = maxWidth;
    }
    layout.width = width;
    layout.height = layout.body + layout.tail;
    return layout;
}

// Coverage of a rounded bar with a small downward triangle on its flat floor.
float HoverBubbleCoverage(float x, float y, float width, float bodyH, float tailH, float tailBase) {
    const float cx = width * 0.5F;
    const float radius = std::min(bodyH * 0.42F, width * 0.5F);
    const float dx = std::fabs(x - cx) - std::max(0.0F, width * 0.5F - radius);
    const float dy = std::fabs(y - bodyH * 0.5F) - std::max(0.0F, bodyH * 0.5F - radius);
    const float ax = std::max(dx, 0.0F);
    const float ay = std::max(dy, 0.0F);
    const float pill = std::sqrt(ax * ax + ay * ay) + std::min(std::max(dx, dy), 0.0F) - radius;

    float tail = 1.0e6F;
    const float baseY = bodyH - 1.5F;
    const float tipY = bodyH + tailH;
    if (y >= baseY && y <= tipY && tipY > baseY) {
        const float v = (y - baseY) / (tipY - baseY);
        tail = std::fabs(x - cx) - tailBase * 0.5F * (1.0F - v);
    } else if (y > tipY) {
        tail = y - tipY;
    }
    return std::clamp(0.5F - std::min(pill, tail), 0.0F, 1.0F);
}

void DockApp::UpdateHoverLabel(bool forceGlassRefresh) {
    if (IsDragActive() || m_draggedIcon >= 0 || m_hoveredDivider >= 0 || IsOverflowOpen() ||
        IsContextMenuOpen()) {
        HideHoverLabel();
        return;
    }

    if (m_hoverLabelWindow == nullptr || m_visibility != VisibilityState::Visible ||
        m_hoveredIcon < 0 || static_cast<size_t>(m_hoveredIcon) >= m_iconRenderData.size()) {
        HideHoverLabel();
        return;
    }

    if (m_hoveredIcon == m_hoverLabelIcon && !forceGlassRefresh) {
        const bool previewStale = m_hoverPreviewVisible &&
            (m_hoverPreviewSource == nullptr || IsWindow(m_hoverPreviewSource) == FALSE);
        if (!previewStale) {
            // Label sits above the dock; dock HWND_TOPMOST bumps can still sink it.
            // Re-assert topmost without re-baking glass.
            if (m_hoverLabelWindow != nullptr && m_hoverLabelVisible) {
                SetWindowPos(m_hoverLabelWindow, HWND_TOPMOST, 0, 0, 0, 0,
                    SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_NOREDRAW);
            }
            if (m_hoverPreviewWindow != nullptr && m_hoverPreviewVisible) {
                SetWindowPos(m_hoverPreviewWindow, HWND_TOPMOST, 0, 0, 0, 0,
                    SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_NOREDRAW);
            }
            return;
        }
    }

    const UINT dpi = GetDpiForWindow(m_window);
    const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;

    POINT iconTopLeft{m_iconRenderData[static_cast<size_t>(m_hoveredIcon)].bounds.left,
        m_iconRenderData[static_cast<size_t>(m_hoveredIcon)].bounds.top};
    POINT iconBottomRight{m_iconRenderData[static_cast<size_t>(m_hoveredIcon)].bounds.right,
        m_iconRenderData[static_cast<size_t>(m_hoveredIcon)].bounds.bottom};
    if (ClientToScreen(m_window, &iconTopLeft) == FALSE ||
        ClientToScreen(m_window, &iconBottomRight) == FALSE) {
        HideHoverLabel();
        return;
    }
    RECT dockScreen{};
    if (GetWindowRect(m_window, &dockScreen) == FALSE) {
        HideHoverLabel();
        return;
    }
    // Speech bubble against the glass top (window top + shadow margin), not the
    // HWND top — otherwise labels float in the shadow band.
    const LONG gap = GreaterOf(4L, static_cast<LONG>(std::lround(8.0F * scale)));
    const LONG shadowMargin = DockShadowMarginPx(scale);
    const LONG glassTop = dockScreen.top + shadowMargin;

    const bool isAppIcon = !IsTrashRenderIndex(m_hoveredIcon) &&
        !IsWeatherRenderIndex(m_hoveredIcon) && !IsTrayRenderIndex(m_hoveredIcon) &&
        static_cast<size_t>(m_hoveredIcon) < m_displayApps.size();
    if (isAppIcon) {
        const DisplayApp& displayApp = m_displayApps[static_cast<size_t>(m_hoveredIcon)];
        const bool isSpecialOrLayout = IsSpecialDockTarget(displayApp.app.target) ||
            IsLayoutOnlyTarget(displayApp.app.target);
        if (hover_preview_policy::ShouldShowWindowPreview(m_config.WindowPreviews(), true,
                isSpecialOrLayout, displayApp.runningWindow != nullptr)) {
            const LONG iconCenterX = iconTopLeft.x + (iconBottomRight.x - iconTopLeft.x) / 2L;
            if (TryShowHoverPreview(displayApp, scale, iconCenterX, glassTop)) {
                return;
            }
        }
    }
    HideHoverPreview();

    std::wstring text;
    if (IsTrashRenderIndex(m_hoveredIcon)) {
        text = TrashHoverText();
    } else if (IsWeatherRenderIndex(m_hoveredIcon)) {
        const WeatherService::Snapshot snap = m_weather.GetSnapshot();
        text = snap.tip.empty() ? L"Weather" : snap.tip;
    } else if (IsTrayRenderIndex(m_hoveredIcon)) {
        text = SystemTray::LabelForSlot(m_iconRenderData[static_cast<size_t>(m_hoveredIcon)].traySlot,
            m_tray.Status());
    } else if (static_cast<size_t>(m_hoveredIcon) < m_displayApps.size()) {
        const DisplayApp& hoveredApp = m_displayApps[static_cast<size_t>(m_hoveredIcon)];
        bool nameCached = true;
        text = WindowCatalog::CachedDisplayNameForApp(
            hoveredApp.app, hoveredApp.runningWindow, &nameCached);
        if (!nameCached) {
            WarmDisplayNameAsync(hoveredApp.app, hoveredApp.runningWindow);
        }
    }
    if (text.empty() || text.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        HideHoverLabel();
        return;
    }

    HFONT font = HoverLabelFont();
    if (dpi != m_hoverLabelCacheDpi || m_hoverLabelFontPx != m_hoverLabelCacheFontPx) {
        m_hoverLabelCache.clear();
        m_hoverPreviewCache.clear();
        m_hoverLabelCacheDpi = dpi;
        m_hoverLabelCacheFontPx = m_hoverLabelFontPx;
    }

    const HoverLabelCacheEntry* cached = nullptr;
    for (const HoverLabelCacheEntry& entry : m_hoverLabelCache) {
        if (entry.text == text) {
            cached = &entry;
            break;
        }
    }

    if (cached == nullptr) {
        LONG textWidth = 0;
        HDC measureDc = m_hoverLabelDib.dc;
        HDC tempScreen = nullptr;
        HDC tempMemory = nullptr;
        if (measureDc == nullptr) {
            tempScreen = GetDC(nullptr);
            if (tempScreen != nullptr) {
                tempMemory = CreateCompatibleDC(tempScreen);
                measureDc = tempMemory;
            }
        }
        if (measureDc != nullptr) {
            HGDIOBJ prev = SelectObject(measureDc, font);
            SIZE textSize{};
            if (GetTextExtentPoint32W(measureDc, text.c_str(), static_cast<int>(text.size()),
                    &textSize) != FALSE) {
                textWidth = textSize.cx;
            }
            if (prev != nullptr && prev != HGDI_ERROR) {
                SelectObject(measureDc, prev);
            }
        }
        if (tempMemory != nullptr) {
            DeleteDC(tempMemory);
        }
        if (tempScreen != nullptr) {
            ReleaseDC(nullptr, tempScreen);
        }

        const HoverBubbleLayout bubble = LayoutHoverBubble(textWidth, scale);
        const LONG outerWidth = bubble.width + bubble.shadow * 2L;
        const LONG outerHeight = bubble.height + bubble.shadow * 2L;
        if (outerWidth <= 0 || outerHeight <= 0) {
            HideHoverLabel();
            return;
        }
        HoverLabelCacheEntry entry;
        entry.text = text;
        entry.shadow = bubble.shadow;
        entry.pixels.resize(
            static_cast<size_t>(outerWidth) * static_cast<size_t>(outerHeight) * 4U);
        if (!RasterizeHoverLabel(
                text, textWidth, scale, entry.labelSize, entry.pixels.data())) {
            HideHoverLabel();
            return;
        }
        if (m_hoverLabelCache.size() >= kMaxHoverLabelCacheEntries) {
            m_hoverLabelCache.erase(m_hoverLabelCache.begin());
        }
        m_hoverLabelCache.push_back(std::move(entry));
        cached = &m_hoverLabelCache.back();
    }

    if (!EnsureLayerPresentDibAtLeast(
            m_hoverLabelDib, cached->labelSize.cx, cached->labelSize.cy) ||
        m_hoverLabelDib.bits == nullptr || m_hoverLabelDib.dc == nullptr) {
        HideHoverLabel();
        return;
    }

    const size_t rowBytes = static_cast<size_t>(cached->labelSize.cx) * 4U;
    const size_t dstStride = static_cast<size_t>(m_hoverLabelDib.width) * 4U;
    const uint8_t* src = cached->pixels.data();
    auto* dst = static_cast<uint8_t*>(m_hoverLabelDib.bits);
    if (dstStride == rowBytes) {
        std::memcpy(dst, src, cached->pixels.size());
    } else {
        for (LONG y = 0; y < cached->labelSize.cy; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * dstStride,
                src + static_cast<size_t>(y) * rowBytes, rowBytes);
        }
    }

    POINT destination{
        iconTopLeft.x + (iconBottomRight.x - iconTopLeft.x) / 2L - cached->labelSize.cx / 2L,
        glassTop - cached->labelSize.cy + cached->shadow - gap};
    const RECT newBounds{destination.x, destination.y,
        destination.x + cached->labelSize.cx, destination.y + cached->labelSize.cy};
    if (m_rendererInitialized) {
        const RECT dirtyUnion = m_hoverLabelVisible
            ? active_dock_policy::UnionRects(m_hoverLabelScreenBounds, newBounds)
            : newBounds;
        m_renderer.NoteHoverLabelSelfPresent(dirtyUnion);
    }

    SIZE labelSize = cached->labelSize;
    POINT source{0L, 0L};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    const BOOL updated = UpdateLayeredWindow(m_hoverLabelWindow, nullptr, &destination, &labelSize,
        m_hoverLabelDib.dc, &source, 0, &blend, ULW_ALPHA);
    if (updated == FALSE) {
        Log(L"Could not update the hover label window.");
        HideHoverLabel();
        return;
    }
    if (!m_hoverLabelVisible) {
        if (SetWindowPos(m_hoverLabelWindow, HWND_TOPMOST, 0, 0, 0, 0,
                SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW) ==
            FALSE) {
            Log(L"Could not position the hover label window.");
        }
        m_hoverLabelVisible = true;
    }
    m_hoverLabelScreenBounds = newBounds;
    m_hoverLabelIcon = m_hoveredIcon;
}

bool DockApp::RasterizeHoverLabel(const std::wstring& text, LONG measuredTextWidth, float scale,
    SIZE& labelSize, uint8_t* bits) {
    HFONT font = HoverLabelFont();
    if (font == nullptr || bits == nullptr) {
        return false;
    }
    const HoverBubbleLayout bubble = LayoutHoverBubble(measuredTextWidth, scale);
    labelSize = {bubble.width + bubble.shadow * 2L, bubble.height + bubble.shadow * 2L};
    const size_t pixelCount =
        static_cast<size_t>(labelSize.cx) * static_cast<size_t>(labelSize.cy);

    // Capsule + tail coverage, then an exact O(W*H) prefix-sum 2-pass box blur
    // for the drop shadow and direct premultiplied fill into the DIB.
    m_hoverLabelCoverage.resize(pixelCount);
    const float originX = static_cast<float>(bubble.shadow);
    const float originY = static_cast<float>(bubble.shadow);
    const float shapeW = static_cast<float>(bubble.width);
    const float bodyH = static_cast<float>(bubble.body);
    const float tailH = static_cast<float>(bubble.tail);
    const float tailBase = static_cast<float>(bubble.tailBase);
    for (LONG y = 0; y < labelSize.cy; ++y) {
        float* const covRow =
            m_hoverLabelCoverage.data() + static_cast<size_t>(y) * static_cast<size_t>(labelSize.cx);
        const float localY = static_cast<float>(y) + 0.5F - originY;
        for (LONG x = 0; x < labelSize.cx; ++x) {
            const float localX = static_cast<float>(x) + 0.5F - originX;
            covRow[x] = HoverBubbleCoverage(localX, localY, shapeW, bodyH, tailH, tailBase);
        }
    }

    m_hoverLabelShadow.assign(m_hoverLabelCoverage.begin(), m_hoverLabelCoverage.end());
    const int blurRadius = std::max(3, static_cast<int>(std::lround(5.0F * scale)));
    active_dock_policy::BoxBlurTruncated2Pass(
        m_hoverLabelShadow.data(), SaturatedInt(labelSize.cx), SaturatedInt(labelSize.cy),
        blurRadius);

    constexpr float kLabelC = 198.0F;
    constexpr float kLabelAlpha = 204.0F / 255.0F;
    constexpr float kShadowAlpha = 0.28F;
    const LONG shadowDrop = std::max(1L, static_cast<LONG>(std::lround(2.0F * scale)));
    for (LONG y = 0; y < labelSize.cy; ++y) {
        for (LONG x = 0; x < labelSize.cx; ++x) {
            const size_t index =
                static_cast<size_t>(y) * static_cast<size_t>(labelSize.cx) + static_cast<size_t>(x);
            const float cov = m_hoverLabelCoverage[index];
            const LONG shadowY = y - shadowDrop;
            const float shade = shadowY >= 0
                ? m_hoverLabelShadow[static_cast<size_t>(shadowY) * static_cast<size_t>(labelSize.cx) +
                      static_cast<size_t>(x)]
                : 0.0F;
            const float glassA = kLabelAlpha * cov;
            const float outA = glassA + shade * kShadowAlpha * (1.0F - glassA);
            const uint8_t c = static_cast<uint8_t>(std::lround(kLabelC * cov));
            uint8_t* p = bits + index * 4U;
            p[0] = c;
            p[1] = c;
            p[2] = c;
            p[3] = static_cast<uint8_t>(std::lround(std::clamp(outA, 0.0F, 1.0F) * 255.0F));
        }
    }

    // Hover labels stay dark on the light speech bubble, on every wallpaper.
    SetFlyoutChromeInk(DOCK_INK_R, DOCK_INK_G, DOCK_INK_B);
    const LONG textBottom = bubble.shadow + bubble.body;
    RECT textBounds{bubble.shadow + bubble.padX / 2L, bubble.shadow,
        bubble.shadow + bubble.width - bubble.padX / 2L, textBottom};
    DrawFlyoutText(bits, SaturatedInt(labelSize.cx), SaturatedInt(labelSize.cy), textBounds,
        font, text, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, 255);
    return true;
}

void DockApp::ClearHoverLabelCache(bool releaseScratch) noexcept {
    m_hoverLabelCache.clear();
    m_hoverPreviewCache.clear();
    m_hoverLabelCacheDpi = 0;
    m_hoverLabelCacheFontPx = 0;
    if (releaseScratch) {
        m_hoverLabelCoverage.clear();
        m_hoverLabelCoverage.shrink_to_fit();
        m_hoverLabelShadow.clear();
        m_hoverLabelShadow.shrink_to_fit();
        m_hoverPreviewCardBits.clear();
        m_hoverPreviewCardBits.shrink_to_fit();
    }
}

void DockApp::HideHoverPreview() noexcept {
    if (m_hoverPreviewThumb != nullptr) {
        DwmUnregisterThumbnail(m_hoverPreviewThumb);
        m_hoverPreviewThumb = nullptr;
    }
    m_hoverPreviewSource = nullptr;
    if (!m_hoverPreviewVisible) {
        return;
    }
    m_hoverPreviewVisible = false;
    if (m_hoverPreviewWindow != nullptr) {
        ShowWindow(m_hoverPreviewWindow, SW_HIDE);
    }
}

bool DockApp::RasterizeHoverPreviewCard(const std::wstring& title,
    const hover_preview_policy::HoverPreviewLayout& layout, float scale, uint8_t* bits) {
    HFONT font = HoverLabelFont();
    if (font == nullptr || bits == nullptr || !layout.valid ||
        layout.outerWidth <= 0 || layout.outerHeight <= 0) {
        return false;
    }
    const LONG outerW = layout.outerWidth;
    const LONG outerH = layout.outerHeight;
    const size_t pixelCount = static_cast<size_t>(outerW) * static_cast<size_t>(outerH);
    m_hoverLabelCoverage.resize(pixelCount);

    const float originX = static_cast<float>(layout.shadow);
    const float originY = static_cast<float>(layout.shadow);
    const float cardW = static_cast<float>(layout.cardWidth);
    const float bodyH = static_cast<float>(layout.bodyHeight);
    const float cornerR = static_cast<float>(layout.cornerRadius);
    const float tailH = static_cast<float>(layout.tailHeight);
    const float tailBase = static_cast<float>(layout.tailBase);
    for (LONG y = 0; y < outerH; ++y) {
        float* const covRow =
            m_hoverLabelCoverage.data() + static_cast<size_t>(y) * static_cast<size_t>(outerW);
        const float localY = static_cast<float>(y) + 0.5F - originY;
        for (LONG x = 0; x < outerW; ++x) {
            const float localX = static_cast<float>(x) + 0.5F - originX;
            covRow[x] = hover_preview_policy::HoverPreviewCardCoverage(
                localX, localY, cardW, bodyH, cornerR, layout.tailCenterX, tailH, tailBase);
        }
    }

    m_hoverLabelShadow.assign(m_hoverLabelCoverage.begin(), m_hoverLabelCoverage.end());
    const int blurRadius = std::max(3, static_cast<int>(std::lround(5.0F * scale)));
    active_dock_policy::BoxBlurTruncated2Pass(
        m_hoverLabelShadow.data(), SaturatedInt(outerW), SaturatedInt(outerH), blurRadius);

    constexpr float kLabelC = 198.0F;
    constexpr float kLabelAlpha = 204.0F / 255.0F;
    constexpr float kShadowAlpha = 0.28F;
    const LONG shadowDrop = std::max(1L, static_cast<LONG>(std::lround(2.0F * scale)));
    for (LONG y = 0; y < outerH; ++y) {
        for (LONG x = 0; x < outerW; ++x) {
            const size_t index =
                static_cast<size_t>(y) * static_cast<size_t>(outerW) + static_cast<size_t>(x);
            const float cov = m_hoverLabelCoverage[index];
            const LONG shadowY = y - shadowDrop;
            const float shade = shadowY >= 0
                ? m_hoverLabelShadow[static_cast<size_t>(shadowY) * static_cast<size_t>(outerW) +
                      static_cast<size_t>(x)]
                : 0.0F;
            const float glassA = kLabelAlpha * cov;
            const float outA = glassA + shade * kShadowAlpha * (1.0F - glassA);
            const uint8_t c = static_cast<uint8_t>(std::lround(kLabelC * cov));
            uint8_t* p = bits + index * 4U;
            p[0] = c;
            p[1] = c;
            p[2] = c;
            p[3] = static_cast<uint8_t>(std::lround(std::clamp(outA, 0.0F, 1.0F) * 255.0F));
        }
    }

    SetFlyoutChromeInk(DOCK_INK_R, DOCK_INK_G, DOCK_INK_B);
    const int widthInt = SaturatedInt(outerW);
    const int heightInt = SaturatedInt(outerH);
    const RECT thumbFrame{
        layout.shadow + layout.thumbLocalX - 1L,
        layout.shadow + layout.thumbLocalY - 1L,
        layout.shadow + layout.thumbLocalX + layout.thumbWidth + 1L,
        layout.shadow + layout.thumbLocalY + layout.thumbHeight + 1L,
    };
    FillRectPremul(bits, widthInt, heightInt, thumbFrame, 0.16F);

    if (!title.empty()) {
        const RECT headerBounds{
            layout.shadow + layout.padX,
            layout.shadow + layout.padTop,
            layout.shadow + layout.cardWidth - layout.padX,
            layout.shadow + layout.padTop + layout.headerHeight,
        };
        DrawFlyoutText(bits, widthInt, heightInt, headerBounds, font, title,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, 255);
    }
    return true;
}

bool DockApp::TryShowHoverPreview(const DisplayApp& displayApp, float scale, LONG iconCenterX,
    LONG glassTop) {
    if (m_hoverPreviewWindow == nullptr || m_hoverLabelWindow == nullptr) {
        return false;
    }

    std::vector<HWND> candidates = m_windows.FindWindowsFor(displayApp.app);
    if (candidates.empty() && displayApp.runningWindow != nullptr &&
        IsWindow(displayApp.runningWindow) != FALSE &&
        IsWindowVisible(displayApp.runningWindow) != FALSE) {
        candidates.push_back(displayApp.runningWindow);
    }
    if (candidates.empty()) {
        return false;
    }

    // Hide any prior preview window and unregister its thumbnail first so
    // switching icons never flashes the new thumbnail at the old icon's rect.
    HideHoverPreview();

    const DWORD currentPid = GetCurrentProcessId();
    HTHUMBNAIL newThumb = nullptr;
    HWND previewSource = nullptr;
    SIZE sourceSize{};
    for (HWND candidate : candidates) {
        if (candidate == nullptr || candidate == m_window || candidate == m_hoverLabelWindow ||
            candidate == m_hoverPreviewWindow || IsWindow(candidate) == FALSE) {
            continue;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(candidate, &pid);
        if (pid == currentPid) {
            continue;
        }
        HTHUMBNAIL thumb = nullptr;
        if (FAILED(DwmRegisterThumbnail(m_hoverPreviewWindow, candidate, &thumb)) ||
            thumb == nullptr) {
            continue;
        }
        SIZE queried{};
        if (SUCCEEDED(DwmQueryThumbnailSourceSize(thumb, &queried)) &&
            queried.cx > 0 && queried.cy > 0) {
            newThumb = thumb;
            previewSource = candidate;
            sourceSize = queried;
            break;
        }
        DwmUnregisterThumbnail(thumb);
    }
    if (newThumb == nullptr || previewSource == nullptr) {
        return false;
    }

    // Ensure HoverLabelFont() is current so m_hoverLabelFontPx reflects DPI/dockScale.
    static_cast<void>(HoverLabelFont());
    const LONG minHeaderHeight = std::max(
        GreaterOf(20L, static_cast<LONG>(std::lround(22.0F * scale))),
        static_cast<LONG>(m_hoverLabelFontPx) +
            GreaterOf(4L, static_cast<LONG>(std::lround(6.0F * scale))));

    RECT monitorBounds = m_hostBounds;
    if (active_dock_policy::RectIsEmpty(monitorBounds)) {
        HMONITOR monitor = MonitorFromWindow(m_window, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{sizeof(info)};
        if (monitor != nullptr && GetMonitorInfoW(monitor, &info) != FALSE) {
            monitorBounds = info.rcMonitor;
        }
    }

    const hover_preview_policy::HoverPreviewLayout layout =
        hover_preview_policy::ComputeHoverPreviewLayout(sourceSize.cx, sourceSize.cy, scale,
            minHeaderHeight, iconCenterX, glassTop, monitorBounds.left, monitorBounds.top,
            monitorBounds.right, monitorBounds.bottom);
    if (!layout.valid || layout.outerWidth <= 0 || layout.outerHeight <= 0 ||
        layout.thumbWidth <= 0 || layout.thumbHeight <= 0) {
        DwmUnregisterThumbnail(newThumb);
        return false;
    }

    // Place and size the hidden host window before applying thumbnail properties
    // so its client rect already matches rcDestination on the first shown frame.
    SetWindowPos(m_hoverPreviewWindow, nullptr, SaturatedInt(layout.thumbScreenLeft),
        SaturatedInt(layout.thumbScreenTop), SaturatedInt(layout.thumbWidth),
        SaturatedInt(layout.thumbHeight), SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER);

    DWM_THUMBNAIL_PROPERTIES props{};
    props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY |
        DWM_TNP_SOURCECLIENTAREAONLY;
    props.rcDestination = RECT{0, 0, layout.thumbWidth, layout.thumbHeight};
    props.opacity = 255;
    props.fVisible = TRUE;
    props.fSourceClientAreaOnly = FALSE;
    if (FAILED(DwmUpdateThumbnailProperties(newThumb, &props))) {
        DwmUnregisterThumbnail(newThumb);
        return false;
    }

    wchar_t rawTitleBuf[256]{};
    const int titleLen =
        GetWindowTextW(previewSource, rawTitleBuf, static_cast<int>(std::size(rawTitleBuf)));
    const std::wstring_view rawTitle(
        rawTitleBuf, titleLen > 0 ? static_cast<size_t>(titleLen) : 0U);
    bool nameCached = true;
    const std::wstring appName = WindowCatalog::CachedDisplayNameForApp(
        displayApp.app, previewSource, &nameCached);
    if (!nameCached) {
        WarmDisplayNameAsync(displayApp.app, previewSource);
    }
    const std::wstring title = hover_preview_policy::SelectPreviewTitle(rawTitle, appName);

    const size_t cardBytes =
        static_cast<size_t>(layout.outerWidth) * static_cast<size_t>(layout.outerHeight) * 4U;
    const UINT dpi = GetDpiForWindow(m_window);
    if (dpi != m_hoverLabelCacheDpi || m_hoverLabelFontPx != m_hoverLabelCacheFontPx) {
        m_hoverLabelCache.clear();
        m_hoverPreviewCache.clear();
        m_hoverLabelCacheDpi = dpi;
        m_hoverLabelCacheFontPx = m_hoverLabelFontPx;
    }
    const HoverPreviewCacheEntry* cachedCard = nullptr;
    for (const HoverPreviewCacheEntry& entry : m_hoverPreviewCache) {
        if (entry.outerWidth == layout.outerWidth && entry.outerHeight == layout.outerHeight &&
            entry.thumbLocalX == layout.thumbLocalX && entry.thumbLocalY == layout.thumbLocalY &&
            entry.thumbWidth == layout.thumbWidth && entry.thumbHeight == layout.thumbHeight &&
            entry.title == title && entry.pixels.size() == cardBytes) {
            cachedCard = &entry;
            break;
        }
    }
    const uint8_t* src = nullptr;
    if (cachedCard != nullptr) {
        src = cachedCard->pixels.data();
    } else {
        HoverPreviewCacheEntry entry;
        entry.title = title;
        entry.outerWidth = layout.outerWidth;
        entry.outerHeight = layout.outerHeight;
        entry.thumbLocalX = layout.thumbLocalX;
        entry.thumbLocalY = layout.thumbLocalY;
        entry.thumbWidth = layout.thumbWidth;
        entry.thumbHeight = layout.thumbHeight;
        entry.pixels.resize(cardBytes);
        if (!RasterizeHoverPreviewCard(title, layout, scale, entry.pixels.data())) {
            DwmUnregisterThumbnail(newThumb);
            return false;
        }
        if (m_hoverPreviewCache.size() >= kMaxHoverPreviewCacheEntries) {
            m_hoverPreviewCache.erase(m_hoverPreviewCache.begin());
        }
        m_hoverPreviewCache.push_back(std::move(entry));
        src = m_hoverPreviewCache.back().pixels.data();
    }

    if (!EnsureLayerPresentDibAtLeast(m_hoverLabelDib, layout.outerWidth, layout.outerHeight) ||
        m_hoverLabelDib.bits == nullptr || m_hoverLabelDib.dc == nullptr) {
        DwmUnregisterThumbnail(newThumb);
        return false;
    }

    const size_t rowBytes = static_cast<size_t>(layout.outerWidth) * 4U;
    const size_t dstStride = static_cast<size_t>(m_hoverLabelDib.width) * 4U;
    auto* dst = static_cast<uint8_t*>(m_hoverLabelDib.bits);
    if (dstStride == rowBytes) {
        std::memcpy(dst, src, cardBytes);
    } else {
        for (LONG y = 0; y < layout.outerHeight; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * dstStride,
                src + static_cast<size_t>(y) * rowBytes, rowBytes);
        }
    }

    POINT destination{layout.outerLeft, layout.outerTop};
    const RECT newBounds{destination.x, destination.y,
        destination.x + layout.outerWidth, destination.y + layout.outerHeight};
    if (m_rendererInitialized) {
        const RECT dirtyUnion = m_hoverLabelVisible
            ? active_dock_policy::UnionRects(m_hoverLabelScreenBounds, newBounds)
            : newBounds;
        m_renderer.NoteHoverLabelSelfPresent(dirtyUnion);
    }

    SIZE cardSize{layout.outerWidth, layout.outerHeight};
    POINT source{0L, 0L};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    if (UpdateLayeredWindow(m_hoverLabelWindow, nullptr, &destination, &cardSize,
            m_hoverLabelDib.dc, &source, 0, &blend, ULW_ALPHA) == FALSE) {
        DwmUnregisterThumbnail(newThumb);
        return false;
    }

    const UINT cardPosFlags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOMOVE | SWP_NOSIZE |
        (m_hoverLabelVisible ? SWP_NOREDRAW : SWP_SHOWWINDOW);
    SetWindowPos(m_hoverLabelWindow, HWND_TOPMOST, 0, 0, 0, 0, cardPosFlags);
    SetWindowPos(m_hoverPreviewWindow, HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);

    m_hoverPreviewThumb = newThumb;
    m_hoverPreviewSource = previewSource;
    m_hoverPreviewVisible = true;
    m_hoverLabelVisible = true;
    m_hoverLabelScreenBounds = newBounds;
    m_hoverLabelIcon = m_hoveredIcon;
    return true;
}

void DockApp::HideHoverLabel() noexcept {
    HideHoverPreview();
    m_hoverLabelIcon = -1;
    if (!m_hoverLabelVisible) {
        return;
    }
    m_hoverLabelVisible = false;
    if (m_rendererInitialized && !active_dock_policy::RectIsEmpty(m_hoverLabelScreenBounds)) {
        m_renderer.NoteHoverLabelSelfPresent(m_hoverLabelScreenBounds);
    }
    m_hoverLabelScreenBounds = {};
    if (m_hoverLabelWindow != nullptr) {
        ShowWindow(m_hoverLabelWindow, SW_HIDE);
    }
}

void DockApp::LoadIconTextures() {
    const IconLoadRequest request = PrepareIconLoad();
    std::vector<std::vector<uint8_t>> pixels =
        Renderer::ExtractIconPixelBuffers(request.candidates, request.extent);
    std::vector<std::pair<std::wstring, std::vector<uint8_t>>> cacheUpdates;
    cacheUpdates.reserve(request.cacheKeys.size());
    for (size_t i = 0; i < request.cacheKeys.size() && i < pixels.size(); ++i) {
        if (!pixels[i].empty() && !IsSpecialDockTarget(request.cacheKeys[i])) {
            cacheUpdates.emplace_back(request.cacheKeys[i], pixels[i]);
        }
    }
    ApplyIconLoad(request, pixels);
    PersistPinIconDiskCacheAsync(m_renderer.IconAtlasPixelExtent(), std::move(cacheUpdates));
}

DockApp::IconLoadRequest DockApp::PrepareIconLoad() {
    // A full reload supersedes any in-flight incremental pin-icon work, which
    // was extracted for a possibly different extent.
    ++m_pinIconGeneration;
    m_pinIconInFlightExtent = 0;
    m_pinIconInFlightKeys.clear();
    m_pinIconInFlightTrashEmpty = false;
    m_pinIconInFlightTrashFull = false;
    m_trashIconsLoading = false;
    {
        const std::lock_guard lock(m_pinIconMutex);
        m_pinIconPending.reset();
    }
    IconLoadRequest request;
    request.cacheKeys.reserve(m_displayApps.size());
    request.candidates.reserve(m_displayApps.size());
    for (const DisplayApp& app : m_displayApps) {
        if (IsLayoutOnlyTarget(app.app.target)) {
            continue;
        }
        request.cacheKeys.push_back(WindowCatalog::IconCacheKey(app.app));
        request.candidates.push_back(
            WindowCatalog::IconResolutionCandidates(app.app, app.runningWindow));
    }
    m_loadedIconExtent = IconPixelExtent();
    request.extent = m_loadedIconExtent;
    return request;
}

void DockApp::ApplyIconLoad(const IconLoadRequest& request,
    const std::vector<std::vector<uint8_t>>& pixels, bool deferTrashIcons) {
    m_renderer.BeginIconBatch();
    try {
        m_renderer.LoadIcons(request.cacheKeys, pixels, request.extent);
        m_trayVisualKey.clear();
        EnsureTrayIcons();
        if (!deferTrashIcons) {
            EnsureTrashIcons();
        }
        // LoadIcons dropped every atlas key, badge slots included.
        m_badgeVisualKey.clear();
        EnsureBadgeIcons();
    } catch (...) {
        m_renderer.CancelIconBatch();
        throw;
    }
    m_renderer.EndIconBatch();
    if (!deferTrashIcons) {
        RefreshTrash(true);
    }
}

void DockApp::FinishRendererInitialization() {
    if (m_rendererInitialized || m_rendererInitFailed || m_window == nullptr) {
        return;
    }

    // Seed procedural glyphs (Start, Search) plus any persisted disk-cached pin
    // and Trash icons in one sequential read so frame 1 renders real icons with
    // zero cold-disk Shell COM / Defender stalls.
    IconLoadRequest iconLoad = PrepareIconLoad();
    const UINT expectedAtlasExtent = Renderer::IconAtlasExtentForDisplay(iconLoad.extent);
    std::unordered_map<std::wstring, std::vector<uint8_t>> cachedIcons;
    if (m_bootIconCacheFuture.valid()) {
        try {
            if (m_bootIconCacheExtent == expectedAtlasExtent) {
                cachedIcons = m_bootIconCacheFuture.get();
            } else {
                static_cast<void>(m_bootIconCacheFuture.get());
            }
        } catch (...) {
            cachedIcons.clear();
        }
    }

    std::vector<std::vector<uint8_t>> initialIcons(iconLoad.candidates.size());
    for (size_t i = 0; i < iconLoad.candidates.size(); ++i) {
        if (!iconLoad.candidates[i].empty() && IsSpecialDockTarget(iconLoad.candidates[i][0])) {
            initialIcons[i] = Renderer::ExtractIconPixels(iconLoad.candidates[i], iconLoad.extent);
        } else if (auto it = cachedIcons.find(iconLoad.cacheKeys[i]); it != cachedIcons.end()) {
            initialIcons[i] = std::move(it->second);
        }
    }

    bool seededTrashEmpty = false;
    bool seededTrashFull = false;
    if (iconLoad.cacheKeys.size() < 512U) {
        if (auto it = cachedIcons.find(RecycleBin::kEmptyTarget); it != cachedIcons.end()) {
            iconLoad.cacheKeys.emplace_back(RecycleBin::kEmptyTarget);
            initialIcons.push_back(std::move(it->second));
            seededTrashEmpty = true;
        }
    }
    if (iconLoad.cacheKeys.size() < 512U) {
        if (auto it = cachedIcons.find(RecycleBin::kFullTarget); it != cachedIcons.end()) {
            iconLoad.cacheKeys.emplace_back(RecycleBin::kFullTarget);
            initialIcons.push_back(std::move(it->second));
            seededTrashFull = true;
        }
    }

    const bool recovering = m_rendererEverInitialized || m_deviceRecovery.IsPending();
    auto handleInitFailure = [this](const char* detail) {
        const bool deviceLost = m_renderer.IsDeviceLost();
        const HRESULT lostReason = m_renderer.DeviceLostReason();
        m_rendererInitialized = false;
        m_renderer.ResetDevice();
        if (device_lost_policy::ShouldRecoverFromInitFailure(m_rendererEverInitialized, deviceLost)) {
            const UINT retryMs =
                m_deviceRecovery.OnRecoveryFailed(static_cast<uint32_t>(lostReason));
            const unsigned long loggedHr = static_cast<unsigned long>(
                lostReason != S_OK ? lostReason : static_cast<HRESULT>(m_deviceRecovery.lastReason));
            wchar_t note[256]{};
            swprintf_s(note,
                L"Renderer recovery attempt failed (HRESULT 0x%08lX); retrying in %u ms.",
                loggedHr, retryMs);
            Log(note);
            ScheduleRendererRecovery(retryMs);
            return;
        }
        m_rendererInitFailed = true;
        m_fatalError = detail;
        PostQuitMessage(1);
    };

    try {
        m_renderer.Initialize(m_window, m_dockWidth, m_dockHeight);
        m_rendererInitialized = true;
        m_renderer.SetHoverLabelWindow(m_hoverLabelWindow);
        m_renderer.SetHoverPreviewWindow(m_hoverPreviewWindow);
        ApplyIconLoad(iconLoad, initialIcons, true);
        if (m_renderer.IsDeviceLost()) {
            handleInitFailure("GPU device lost during icon upload.");
            return;
        }
        if (seededTrashEmpty && seededTrashFull) {
            m_loadedTrashExtent = m_renderer.IconAtlasPixelExtent();
        }
        AssignIconTextureIndices();
    } catch (const std::exception& exception) {
        handleInitFailure(exception.what());
        return;
    } catch (...) {
        handleInitFailure("Renderer initialization failed.");
        return;
    }

    m_rendererEverInitialized = true;
    m_deviceRecovery.OnRecovered();
    KillTimer(m_window, kRendererRecoverTimerId);
    Log(recovering ? L"Renderer recovered after GPU device loss." : L"Dock initialized.");

    // Upgrade any open panels from CPU fallback / stale glass to live GPU glass.
    if (IsSearchOpen()) {
        m_searchGlass.clear();
        PaintSearch();
    }
    if (IsDockSettingsOpen()) {
        InvalidateSettingsGlass();
        QueueSettingsPaint();
    }
    if (IsOverflowOpen()) {
        InvalidateOverflowGlass();
        QueueOverflowPaint();
    }
    if (IsContextMenuOpen()) {
        InvalidateContextGlass();
        PaintContextMenu();
    }

    // Honour an edge-show (or active dock/popup) requested while D3D12 was coming up
    // before launching non-blocking background workers.
    const bool pendingShow = m_showPendingRenderer;
    m_showPendingRenderer = false;
    POINT cursor{};
    const bool haveCursor = GetCursorPos(&cursor) != FALSE;
    if (pendingShow) {
        if (IsSearchOpen() || IsOverflowOpen() || IsDockSettingsOpen() || IsContextMenuOpen()) {
            BeginShow();
        } else if (haveCursor && (IsCursorInBottomHotZone(cursor) || IsCursorOverDock(cursor)) &&
            !IsForegroundBorderlessFullscreenAt(cursor)) {
            static_cast<void>(AdoptMonitorForCursor(cursor));
            BeginShow();
        }
    } else if (haveCursor) {
        HandlePointer(cursor);
    }

    EnsureMissingPinIconsAsync();
    RefreshRunningWindows(true);
    m_renderer.WarmDesktopChangeWatch(m_hostMonitor);
}

void DockApp::HandleRendererDeviceLost() {
    if (!m_rendererInitialized || m_rendererInitFailed || m_window == nullptr) {
        return;
    }
    const HRESULT reason = m_renderer.DeviceLostReason();
    const uint32_t effectiveReason = reason != S_OK
        ? static_cast<uint32_t>(reason)
        : device_lost_policy::kDxgiErrorDeviceRemoved;
    wchar_t note[256]{};
    swprintf_s(note,
        L"GPU device lost (HRESULT 0x%08lX / %lu); tearing down and recovering renderer.",
        static_cast<unsigned long>(effectiveReason),
        static_cast<unsigned long>(effectiveReason));
    Log(note);

    if (m_visibility == VisibilityState::Showing || m_visibility == VisibilityState::Visible) {
        m_showPendingRenderer = true;
    }
    m_renderQueued = false;
    m_renderAllowBlockingGpuWait = true;
    m_dropPresentPending = false;
    StopBackdropTimer();
    StopGlint();
    StopChromeInk();
    if (GetCapture() == m_inputWindow) {
        ReleaseCapture();
    }
    ClearPressState();
    HideHoverLabel();
    if (m_visibility != VisibilityState::Hidden) {
        m_visibility = VisibilityState::Hidden;
        m_currentY = m_hiddenY;
        ShowWindow(m_inputWindow, SW_HIDE);
        ShowWindow(m_window, SW_HIDE);
        m_overlayPosValid = false;
        PositionOverlayWindows();
        StartRefreshTimer();
        SyncCursorWatchInterval();
    }

    m_livePopupGlassPending = -1;
    InvalidateSettingsGlass();
    InvalidateOverflowGlass();
    InvalidateContextGlass();
    m_searchGlass.clear();

    m_rendererInitialized = false;
    m_renderer.ResetDevice();

    m_trayVisualKey.clear();
    m_badgeVisualKey.clear();
    m_loadedTrashExtent = 0;
    m_loadedIconExtent = 0;
    m_chromeInkBackdropSerial = ~0ULL;
    m_cachedIconKeysSerial = ~0ULL;
    m_layoutApplyPending = false;
    m_trayIconsApplyPending = false;
    m_badgeIconsApplyPending = false;
    ++m_pinIconGeneration;
    m_pinIconInFlightExtent = 0;
    m_pinIconInFlightKeys.clear();
    m_pinIconInFlightTrashEmpty = false;
    m_pinIconInFlightTrashFull = false;
    m_trashIconsLoading = false;
    {
        const std::lock_guard lock(m_pinIconMutex);
        m_pinIconPending.reset();
    }

    if (IsSearchOpen()) {
        PaintSearch();
    }

    const UINT retryMs = m_deviceRecovery.OnDeviceLost(effectiveReason);
    ScheduleRendererRecovery(retryMs);
}

void DockApp::ScheduleRendererRecovery(UINT delayMs) noexcept {
    if (m_window == nullptr || m_rendererInitialized || m_rendererInitFailed) {
        return;
    }
    KillTimer(m_window, kRendererRecoverTimerId);
    if (wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        return;
    }
    SetTimer(m_window, kRendererRecoverTimerId, std::max(delayMs, 1U), nullptr);
}

void DockApp::BeginRendererRecovery() {
    if (m_window != nullptr) {
        KillTimer(m_window, kRendererRecoverTimerId);
    }
    if (m_rendererInitialized || m_rendererInitFailed || m_window == nullptr) {
        return;
    }
    if (wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        return;
    }
    if (m_renderer.IsDeviceCreationInFlight()) {
        return;
    }
    BeginPinIconDiskCacheLoad();
    m_renderer.BeginDeviceCreation(m_window, kRendererReadyMessage);
}

void DockApp::EnsureDeferredBootServicesStarted() {
    if (m_deferredBootStarted || m_window == nullptr) {
        return;
    }
    m_deferredBootStarted = true;
    KillTimer(m_window, kDeferredBootTimerId);

    // Sync startup entries (Run key + Task Scheduler RPC) off the UI thread so
    // a contended Schedule service at logon never stalls dock initialization.
    {
        const bool launchAtStartup = m_config.LaunchAtStartup();
        const std::wstring logDir = ConfigDirectory(m_config.Path());
        std::thread([launchAtStartup, logDir] {
            const StartupSyncResult sync = Startup::SyncWithConfig(launchAtStartup);
            if (!sync.enabled) {
                return;
            }
            const std::wstring msg = sync.logonTaskOk
                ? (L"Startup sync: logon task active (priority " +
                      std::to_wstring(sync.logonTaskPriority) + L"), Run key " +
                      (sync.runKeyOk ? L"ok." : L"failed."))
                : (L"Startup sync: logon task unavailable (HRESULT " +
                      std::to_wstring(static_cast<unsigned long>(sync.logonTaskHr)) +
                      L"); using immediate Run key.");
            if (!logDir.empty()) {
                std::wofstream log(logDir + L"\\dock.log", std::ios::app);
                if (log) {
                    log << msg << L'\n';
                }
            }
            OutputDebugStringW((msg + L"\n").c_str());
        }).detach();
    }

    // Shell change notification and OLE drag-drop registration do synchronous
    // IPC to Explorer/OLE; run them here once the dock is already interactive.
    RegisterTrashNotify();
    RegisterTrashDropTarget();
    RefreshTrash(true);
    // Start the low-priority MFT/cached file index loader after boot settles
    // (OpenSearch also starts it immediately if Ctrl+Space is pressed earlier).
    m_fileSearch.Start(m_window, kSearchStatusMessage);
    // Pre-warm the installed app catalogue alongside the file index so
    // Applications appear at the top immediately on the first Spotlight open.
    RefreshSearchApps(true);

    // Reconcile taskbar pins asynchronously when FollowTaskbarPins is enabled.
    if (m_config.FollowsTaskbarPins()) {
        const HWND replyWindow = m_window;
        std::thread([replyWindow] {
            auto imported = std::make_unique<std::vector<PinnedApp>>(DockConfig::QueryTaskbarPins());
            if (!imported->empty() && IsWindow(replyWindow) != FALSE) {
                auto* raw = imported.release();
                if (PostMessageW(replyWindow, kTaskbarPinsSyncMessage, 0,
                        reinterpret_cast<LPARAM>(raw)) == FALSE) {
                    delete raw;
                }
            }
        }).detach();
    }

    m_weather.Start(m_window, kWeatherMessage);
    SetTimer(m_window, kWeatherTimerId, WeatherService::kRefreshIntervalMs, nullptr);
    m_badges.Start(m_window, kBadgeMessage);
    m_badges.SetActive(m_visibility == VisibilityState::Visible ||
        m_visibility == VisibilityState::Showing);
    m_bluetooth.Start(m_window, kBluetoothMessage);
    m_bluetooth.SetHandsFree(m_config.HandsFree(), false);
    // Load persisted fan rules (does NOT start the worker unless the user has
    // both added the Fans tile and saved an active non-Auto control rule).
    LoadFanControlConfig(m_config.FanSettings());
    SyncQsModuleOrder();
    if (qs_layout::ContainsModule(m_qsOrder, QsModule::Fans) && !m_config.FanSettings().empty()) {
        TriggerFanRescan();
    }
    m_autoBoostTracker.enabled = m_config.BoostAutoGame();
    SyncBoostMaintenanceTimer();
    RefreshBrightnessAsync();
    // Earlier versions ran Automatic on a custom "Hoverdock Automatic" plan.
    // Also clean up any rename-aside update backups and restart HoverDockCpuSensor
    // if an in-place update just stopped it to replace Dock.exe.
    std::thread([] {
        RemoveLegacyAutomaticPowerPlan();
        Updater::CleanupStaleUpdateBackups();
        RestartCpuSensorIfStopped();
    }).detach();
    // Startup transient allocations stay committed in the CRT heap; hand
    // fully-free pages back to the OS once.
    static_cast<void>(_heapmin());
}

void DockApp::ApplyTaskbarPinsSync(std::vector<PinnedApp> imported) {
    if (!m_config.ApplyImportedTaskbarPins(std::move(imported))) {
        return;
    }
    ScheduleConfigSave();
    RebuildDisplayApps();
    RebuildLayout(false);
    EnsureMissingPinIconsAsync();
    RefreshRunningWindows(true);
    QueueRenderFrame(false);
}

namespace {

struct ClockIconExtent {
    UINT width = 128U;
    UINT height = 48U;
};

ClockIconExtent ResolveClockIconExtent(const std::vector<DockIconRenderData>& icons) noexcept {
    RECT clockBounds{};
    for (const DockIconRenderData& icon : icons) {
        if (icon.kind == DockIconKind::Clock) {
            clockBounds = icon.bounds;
            break;
        }
    }
    return {
        clockBounds.right > clockBounds.left
            ? static_cast<UINT>(clockBounds.right - clockBounds.left)
            : 128U,
        clockBounds.bottom > clockBounds.top
            ? static_cast<UINT>(clockBounds.bottom - clockBounds.top)
            : 48U,
    };
}

}  // namespace

std::wstring DockApp::TrayIconsKey() const {
    const ClockIconExtent clock = ResolveClockIconExtent(m_iconRenderData);
    const UINT atlas = m_renderer.IconAtlasPixelExtent();
    const TrayStatus& status = m_tray.Status();
    const WeatherService::Snapshot weather = m_weather.GetSnapshot();
    std::wstring weatherKey = weather.valid
        ? (std::wstring(weather.slug.begin(), weather.slug.end()) + L"|" +
            std::to_wstring(static_cast<int>(std::lround(weather.temperatureC))))
        : L"none";
    return std::to_wstring(atlas) + L"|" + std::to_wstring(clock.width) + L"x" +
        std::to_wstring(clock.height) + L"|" + status.timeText + L"|" + status.dateText + L"|" +
        (status.hasBattery ? L"1" : L"0") + L"|" + (status.batteryCharging ? L"1" : L"0") + L"|" +
        std::to_wstring(status.batteryPercent) + L"|" + weatherKey;
}

bool DockApp::TrayIconsNeedApply() const {
    // Microseconds: key compare (+ icon-exists check mirroring EnsureTrayIcons
    // so a missing clock glyph is never skipped). The raster + atlas upload
    // half runs deferred via kLayoutApplyMessage.
    return m_rendererInitialized &&
        (TrayIconsKey() != m_trayVisualKey ||
            !m_renderer.HasIconForTarget(SystemTray::TargetForSlot(TraySlot::Clock)));
}

void DockApp::AssignIconTextureIndices() {
    if (!m_rendererInitialized) {
        return;
    }

    const size_t appCount = LesserOf(m_iconRenderData.size(), m_displayApps.size());
    for (size_t index = 0; index < appCount; ++index) {
        if (IsLayoutOnlyTarget(m_displayApps[index].app.target)) {
            continue;
        }
        m_iconRenderData[index].textureIndex = m_renderer.TextureIndexForTarget(
            WindowCatalog::IconCacheKey(m_displayApps[index].app));
    }
    for (size_t index = appCount; index < m_iconRenderData.size(); ++index) {
        const DockIconRenderData& icon = m_iconRenderData[index];
        if (icon.kind == DockIconKind::Trash) {
            m_iconRenderData[index].textureIndex = m_renderer.TextureIndexForTarget(
                RecycleBin::TargetForState(m_trashFull));
            continue;
        }
        if (icon.kind == DockIconKind::Weather) {
            m_iconRenderData[index].textureIndex =
                m_renderer.TextureIndexForTarget(WeatherService::Target());
            continue;
        }
        if (icon.kind != DockIconKind::Tray && icon.kind != DockIconKind::Clock) {
            continue;
        }
        m_iconRenderData[index].textureIndex =
            m_renderer.TextureIndexForTarget(SystemTray::TargetForSlot(icon.traySlot));
    }
    AssignBadgeTextureIndices();
}

void DockApp::EnsureTrayIcons() {
    if (!m_rendererInitialized) {
        return;
    }

    const std::wstring key = TrayIconsKey();
    if (key == m_trayVisualKey && m_renderer.HasIconForTarget(
            SystemTray::TargetForSlot(TraySlot::Clock))) {
        AssignIconTextureIndices();
        return;
    }
    m_trayVisualKey = key;

    const TrayStatus& status = m_tray.Status();
    const UINT atlas = m_renderer.IconAtlasPixelExtent();
    const ClockIconExtent clock = ResolveClockIconExtent(m_iconRenderData);

    std::vector<std::wstring> targets;
    std::vector<std::vector<uint8_t>> pixels;
    constexpr TraySlot kSlots[] = {
        TraySlot::Overflow, TraySlot::Power, TraySlot::Clock};
    for (const TraySlot slot : kSlots) {
        if (slot != TraySlot::Clock && !SystemTray::SlotVisible(slot, status)) {
            continue;
        }
        targets.push_back(SystemTray::TargetForSlot(slot));
        if (slot == TraySlot::Clock) {
            const UINT dpi = m_window == nullptr ? 96U : std::max(GetDpiForWindow(m_window), 96U);
            const float layoutScale = static_cast<float>(dpi) / 96.0F * m_dockScale;
            pixels.push_back(m_tray.RasterizeClock(atlas, clock.width, clock.height, layoutScale));
        } else {
            pixels.push_back(m_tray.RasterizeGlyph(slot, atlas));
        }
    }
    {
        // Colorful Meteocons fill glyph (not adaptive ink). Upload even when
        // the last fetch failed so a prior/neutral cloudy frame can show.
        const UINT weatherExtent = std::max(1U, atlas);
        std::vector<uint8_t> weatherPixels = m_weather.RasterizeIcon(weatherExtent);
        if (!weatherPixels.empty()) {
            targets.push_back(WeatherService::Target());
            pixels.push_back(std::move(weatherPixels));
        }
    }
    try {
        m_renderer.UpdateCachedIcons(targets, pixels);
    } catch (const std::exception&) {
        Log(L"Tray icon upload failed.");
    }
    AssignIconTextureIndices();
}

void DockApp::RefreshTray(bool forceLayout) {
    // Never run synchronous COM/WLAN/NLA/audio RPC on the UI thread (especially
    // on the first dock reveal at boot while Windows services are still starting).
    // Clock + battery refresh synchronously in microseconds; full status for
    // Quick Settings runs asynchronously on m_catalogWorker.
    const bool popupOpen = IsOverflowOpen();
    if (popupOpen && m_qsPage == QuickSettingsPage::SystemTray) {
        RequestTrayIconsAsync();
    }
    const bool changed = m_tray.RefreshForDock() || forceLayout;
    if (popupOpen && !m_trayStatusInFlight.exchange(true, std::memory_order_acq_rel)) {
        const int ddcPercent = m_tray.CachedDdcPercent();
        const HWND targetWindow = m_window;
        m_catalogWorker.Post([this, ddcPercent, targetWindow]() {
            TrayStatus snapshot = SystemTray::QueryFullStatus(ddcPercent);
            {
                const std::lock_guard lock(m_trayStatusMutex);
                m_trayStatusPending = std::move(snapshot);
            }
            m_trayStatusInFlight.store(false, std::memory_order_release);
            if (targetWindow != nullptr) {
                PostMessageW(targetWindow, kTrayAsyncResultMessage, 0, 0);
            }
        });
    }
    // Trash polls on the same 1 Hz tick (SHQueryRecycleBin is one cheap syscall).
    RefreshTrash(false);
    if (!changed) {
        return;
    }
    RebuildLayout(false);
    if (IsOverflowOpen()) {
        QueueOverflowPaint();
    }
    // Non-blocking: the 1 Hz clock tick must not Present(1)/vsync-wait on the
    // UI thread while hovering the dock.
    QueueRenderFrame(false);
}

// --- Notification badges -----------------------------------------------------

void DockApp::OnBadgesUpdated() {
    m_badgeSources = m_badges.Snapshot();
    m_badgeMatchMemo.clear();
    if (RefreshBadgeAssignments()) {
        QueueRenderFrame(false);
    }
    // A notification for the app already in front counts as read.
    MarkBadgesSeenFor(GetForegroundWindow());
}

void DockApp::MarkBadgesSeenFor(HWND foreground) {
    if (foreground == nullptr || !IsWindow(foreground)) {
        return;
    }
    HWND root = GetAncestor(foreground, GA_ROOTOWNER);
    if (root == nullptr) {
        root = foreground;
    }
    DWORD foregroundPid = 0;
    GetWindowThreadProcessId(root, &foregroundPid);
    if (foregroundPid == 0 || foregroundPid == GetCurrentProcessId()) {
        return;
    }
    if (!m_badges.IsActive()) {
        std::wstring aumid;
        std::wstring executableName;
        WindowCatalog::BadgeIdentifiersForWindow(root, aumid, executableName);
        m_badges.MarkSeen(aumid, executableName);
    }
    const bool anyToastBadge = std::ranges::any_of(m_badgeSources,
        [](const NotificationBadges::Badge& source) { return source.fromToasts; });
    if (!anyToastBadge) {
        return;
    }
    for (const DisplayApp& entry : m_displayApps) {
        if (entry.runningWindow == nullptr) {
            continue;
        }
        DWORD entryPid = 0;
        GetWindowThreadProcessId(entry.runningWindow, &entryPid);
        if (entry.runningWindow != root && entryPid != foregroundPid) {
            continue;
        }
        for (const NotificationBadges::Badge& source : m_badgeSources) {
            if (source.fromToasts && m_windows.MatchesAppUserModelId(entry.app, root, source.aumid)) {
                m_badges.MarkSeen(source.aumid);
            }
        }
    }
}

bool DockApp::RefreshBadgeAssignments() {
    std::vector<DockBadge> previous = std::move(m_dockBadges);
    m_dockBadges.clear();
    if (!m_badgeSources.empty()) {
        if (m_badgeMatchMemo.size() > 256U) {
            m_badgeMatchMemo.clear();
        }
        const UINT atlas = m_rendererInitialized ? m_renderer.IconAtlasPixelExtent() : 0U;
        const size_t appCount = LesserOf(m_iconRenderData.size(), m_displayApps.size());
        for (size_t index = 0; index < appCount; ++index) {
            const DockIconRenderData& icon = m_iconRenderData[index];
            const DisplayApp& entry = m_displayApps[index];
            if (icon.kind != DockIconKind::App || IsLayoutOnlyTarget(entry.app.target)) {
                continue;
            }
            std::wstring memoKey = entry.app.target;
            memoKey += L'\x1f';
            memoKey += std::to_wstring(reinterpret_cast<uintptr_t>(entry.runningWindow));
            int match = -1;
            if (const auto memo = m_badgeMatchMemo.find(memoKey); memo != m_badgeMatchMemo.end()) {
                match = memo->second;
            } else {
                for (size_t source = 0; source < m_badgeSources.size(); ++source) {
                    if (m_windows.MatchesAppUserModelId(entry.app, entry.runningWindow,
                            m_badgeSources[source].aumid)) {
                        match = static_cast<int>(source);
                        break;
                    }
                }
                m_badgeMatchMemo.emplace(std::move(memoKey), match);
            }
            if (match < 0) {
                continue;
            }

            // macOS proportions: ~0.36 S tall; one digit is a circle, more
            // digits stretch it into a pill.
            const std::wstring& text = m_badgeSources[static_cast<size_t>(match)].text;
            const float iconS = static_cast<float>(icon.bounds.right - icon.bounds.left);
            LONG height = std::max(12L, std::lround(0.36F * iconS));
            const float widthScale = text.size() <= 1 ? 1.0F : (text.size() == 2 ? 1.36F : 1.72F);
            LONG width = std::max(height, std::lround(static_cast<float>(height) * widthScale));
            if (atlas > 0U) {
                width = std::min(width, static_cast<LONG>(atlas));
                height = std::min(height, static_cast<LONG>(atlas));
            }
            DockBadge badge;
            badge.iconIndex = index;
            badge.text = text;
            badge.width = width;
            badge.height = height;
            badge.textureKey = L"dock:badge:" + std::to_wstring(m_dockBadges.size());
            m_dockBadges.push_back(std::move(badge));
        }
    }
    AssignBadgeTextureIndices();
    if (BadgeIconsNeedApply()) {
        // Raster + atlas upload waits on the GPU: defer like the tray glyphs.
        m_badgeIconsApplyPending = true;
        if (m_window != nullptr) {
            PostMessageW(m_window, kLayoutApplyMessage, 0, 0);
        }
    }
    return !std::ranges::equal(previous, m_dockBadges, [](const DockBadge& left, const DockBadge& right) {
        return left.iconIndex == right.iconIndex && left.text == right.text &&
            left.width == right.width && left.height == right.height;
    });
}

void DockApp::AssignBadgeTextureIndices() {
    for (DockBadge& badge : m_dockBadges) {
        badge.ready = m_rendererInitialized && m_renderer.HasIconForTarget(badge.textureKey);
        badge.textureIndex = badge.ready ? m_renderer.TextureIndexForTarget(badge.textureKey) : 0U;
    }
}

std::wstring DockApp::BadgeIconsKey() const {
    if (m_dockBadges.empty()) {
        return {};
    }
    std::wstring key = std::to_wstring(m_renderer.IconAtlasPixelExtent());
    for (const DockBadge& badge : m_dockBadges) {
        key += L'|';
        key += badge.text;
        key += L'@';
        key += std::to_wstring(badge.width);
        key += L'x';
        key += std::to_wstring(badge.height);
    }
    return key;
}

bool DockApp::BadgeIconsNeedApply() const {
    if (!m_rendererInitialized) {
        return false;
    }
    return BadgeIconsKey() != m_badgeVisualKey ||
        std::ranges::any_of(m_dockBadges, [](const DockBadge& badge) { return !badge.ready; });
}

void DockApp::EnsureBadgeIcons() {
    if (!m_rendererInitialized) {
        return;
    }
    const std::wstring key = BadgeIconsKey();
    const bool missing = std::ranges::any_of(m_dockBadges, [this](const DockBadge& badge) {
        return !m_renderer.HasIconForTarget(badge.textureKey);
    });
    if (key != m_badgeVisualKey || missing) {
        m_badgeVisualKey = key;
        if (!m_dockBadges.empty()) {
            const UINT atlas = m_renderer.IconAtlasPixelExtent();
            std::vector<std::wstring> targets;
            std::vector<std::vector<uint8_t>> pixels;
            targets.reserve(m_dockBadges.size());
            pixels.reserve(m_dockBadges.size());
            for (const DockBadge& badge : m_dockBadges) {
                targets.push_back(badge.textureKey);
                pixels.push_back(RasterizeBadge(badge.text, badge.width, badge.height, atlas));
            }
            try {
                m_renderer.UpdateCachedIcons(targets, pixels);
            } catch (const std::exception&) {
                Log(L"Badge icon upload failed.");
            }
        }
    }
    AssignBadgeTextureIndices();
}

RECT DockApp::BadgeBounds(const RECT& iconBounds, LONG width, LONG height) noexcept {
    // macOS anchor: badge centre 0.13 S in from the icon's right edge and
    // 0.15 S down from its top, so it overhangs the corner slightly. Wider
    // pills grow leftwards from the same right edge.
    const float iconS = static_cast<float>(iconBounds.right - iconBounds.left);
    const float half = static_cast<float>(height) * 0.5F;
    const LONG right = std::lround(static_cast<float>(iconBounds.right) - 0.13F * iconS + half);
    const LONG top = std::lround(static_cast<float>(iconBounds.top) + 0.15F * iconS - half);
    return {right - width, top, right, top + height};
}

std::vector<uint8_t> DockApp::RasterizeBadge(const std::wstring& text, LONG width, LONG height,
    UINT atlasExtent) {
    atlasExtent = std::max(1U, atlasExtent);
    width = std::clamp(width, 1L, static_cast<LONG>(atlasExtent));
    height = std::clamp(height, 1L, static_cast<LONG>(atlasExtent));
    std::vector<uint8_t> atlas(static_cast<size_t>(atlasExtent) * atlasExtent * 4U, 0);

    // White label coverage, rendered into a taller scratch strip and then
    // centred on its measured ink box (GDI line boxes sit digits off-centre).
    const LONG scratchHeight = height * 2L;
    std::vector<uint8_t> coverage(static_cast<size_t>(width) * static_cast<size_t>(scratchHeight), 0);
    LONG shiftX = 0;
    LONG shiftY = 0;
    bool hasText = false;
    if (!text.empty()) {
        HDC screen = GetDC(nullptr);
        HDC memory = screen != nullptr ? CreateCompatibleDC(screen) : nullptr;
        if (screen != nullptr) {
            ReleaseDC(nullptr, screen);
        }
        if (memory != nullptr) {
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(info.bmiHeader);
            info.bmiHeader.biWidth = width;
            info.bmiHeader.biHeight = -scratchHeight;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HBITMAP bitmap = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (bitmap != nullptr && bits != nullptr) {
                const HGDIOBJ previousBitmap = SelectObject(memory, bitmap);
                std::memset(bits, 0, static_cast<size_t>(width) * static_cast<size_t>(scratchHeight) * 4U);
                const float fontScale = text.size() >= 3 ? 0.60F : 0.68F;
                const int fontPx = std::max(7, static_cast<int>(std::lround(static_cast<float>(height) * fontScale)));
                HFONT font = CreateFontW(-fontPx, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                    OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                    DockTextFontFace());
                const HGDIOBJ previousFont = SelectObject(memory, font);
                SetBkMode(memory, TRANSPARENT);
                SetTextColor(memory, RGB(255, 255, 255));
                RECT box{0, 0, width, scratchHeight};
                DrawTextW(memory, text.c_str(), static_cast<int>(text.size()), &box,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                GdiFlush();

                const auto* pixels = static_cast<const uint8_t*>(bits);
                LONG minX = width;
                LONG minY = scratchHeight;
                LONG maxX = -1;
                LONG maxY = -1;
                for (LONG y = 0; y < scratchHeight; ++y) {
                    for (LONG x = 0; x < width; ++x) {
                        const uint8_t value = pixels[(static_cast<size_t>(y) * static_cast<size_t>(width) +
                            static_cast<size_t>(x)) * 4U + 1U];
                        coverage[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] = value;
                        if (value > 8U) {
                            minX = std::min(minX, x);
                            maxX = std::max(maxX, x);
                            minY = std::min(minY, y);
                            maxY = std::max(maxY, y);
                        }
                    }
                }
                if (maxX >= minX && maxY >= minY) {
                    hasText = true;
                    shiftX = std::lround((static_cast<float>(width) - static_cast<float>(minX + maxX + 1)) * 0.5F);
                    shiftY = std::lround((static_cast<float>(height) - static_cast<float>(minY + maxY + 1)) * 0.5F);
                }
                SelectObject(memory, previousFont);
                if (font != nullptr) {
                    DeleteObject(font);
                }
                SelectObject(memory, previousBitmap);
            }
            if (bitmap != nullptr) {
                DeleteObject(bitmap);
            }
            DeleteDC(memory);
        }
    }

    // macOS system red (#FF3B30) capsule, 1 px analytic AA, premultiplied BGRA.
    constexpr float kRed[3] = {255.0F, 59.0F, 48.0F};
    const float halfW = static_cast<float>(width) * 0.5F;
    const float halfH = static_cast<float>(height) * 0.5F;
    const float radius = halfH;
    for (LONG y = 0; y < height; ++y) {
        for (LONG x = 0; x < width; ++x) {
            const float px = static_cast<float>(x) + 0.5F;
            const float py = static_cast<float>(y) + 0.5F;
            const float qx = std::max(std::abs(px - halfW) - (halfW - radius), 0.0F);
            const float qy = std::max(std::abs(py - halfH) - (halfH - radius), 0.0F);
            const float distance = std::sqrt(qx * qx + qy * qy) - radius;
            const float shape = std::clamp(0.5F - distance, 0.0F, 1.0F);
            if (shape <= 0.0F) {
                continue;
            }
            float ink = 0.0F;
            if (hasText) {
                const LONG sx = x - shiftX;
                const LONG sy = y - shiftY;
                if (sx >= 0 && sx < width && sy >= 0 && sy < scratchHeight) {
                    ink = static_cast<float>(coverage[static_cast<size_t>(sy) * static_cast<size_t>(width) +
                        static_cast<size_t>(sx)]) / 255.0F;
                }
            }
            uint8_t* out = atlas.data() +
                (static_cast<size_t>(y) * atlasExtent + static_cast<size_t>(x)) * 4U;
            const auto channel = [shape, ink](float base) {
                return static_cast<uint8_t>(std::lround((base * (1.0F - ink) + 255.0F * ink) * shape));
            };
            out[0] = channel(kRed[2]);
            out[1] = channel(kRed[1]);
            out[2] = channel(kRed[0]);
            out[3] = static_cast<uint8_t>(std::lround(255.0F * shape));
        }
    }
    return atlas;
}

// --- Trash / Recycle Bin ----------------------------------------------------

bool DockApp::IsTrashRenderIndex(int icon) const noexcept {
    return icon >= 0 && icon == m_trashIndex &&
        static_cast<size_t>(icon) < m_iconRenderData.size() &&
        m_iconRenderData[static_cast<size_t>(icon)].kind == DockIconKind::Trash;
}

bool DockApp::IsPointOverTrash(POINT screen) const noexcept {
    if (m_trashIndex < 0 ||
        static_cast<size_t>(m_trashIndex) >= m_iconRenderData.size()) {
        return false;
    }
    if (m_visibility != VisibilityState::Showing &&
        m_visibility != VisibilityState::Visible) {
        return false;
    }
    const DockIconRenderData& icon =
        m_iconRenderData[static_cast<size_t>(m_trashIndex)];
    if (icon.kind != DockIconKind::Trash) {
        return false;
    }
    // Hit the full dock-height trash slot (same as IconAtScreenPoint), using
    // live layout bounds rather than a stale or half-size glyph rect.
    const POINT client = ClientFromDockOrigin(screen, m_windowX, m_currentY);
    RECT hit = icon.bounds;
    hit.top = 0;
    hit.bottom = static_cast<LONG>(m_dockHeight);
    return IsInside(hit, client.x, client.y);
}

std::wstring DockApp::TrashHoverText() const {
    RecycleBinState shell{};
    shell.itemCount = m_trashState.itemCount;
    shell.byteSize = m_trashState.byteSize;
    shell.isEmpty = m_trashState.isEmpty;
    return RecycleBin::HoverLabel(shell);
}

void DockApp::EnsureTrashIcons() {
    if (!m_rendererInitialized) {
        return;
    }
    const UINT atlas = m_renderer.IconAtlasPixelExtent();
    const bool hasEmpty = m_renderer.HasIconForTarget(RecycleBin::kEmptyTarget);
    const bool hasFull = m_renderer.HasIconForTarget(RecycleBin::kFullTarget);
    if (hasEmpty && hasFull && atlas == m_loadedTrashExtent) {
        return;
    }
    std::vector<std::wstring> targets;
    targets.reserve(2);
    targets.emplace_back(RecycleBin::kEmptyTarget);
    targets.emplace_back(RecycleBin::kFullTarget);
    std::vector<std::vector<uint8_t>> pixels;
    pixels.reserve(2);
    pixels.push_back(RecycleBin::IconPixels(false, atlas));
    pixels.push_back(RecycleBin::IconPixels(true, atlas));
    // If the stock icons fail (very old Windows / stripped SKU), fall back to
    // the live Recycle Bin folder image for both states so the slot never blanks.
    if (pixels[0].empty() || pixels[1].empty()) {
        const std::vector<std::wstring> fallbackCandidates = {L"shell:RecycleBinFolder"};
        const std::vector<uint8_t> fallback =
            Renderer::ExtractIconPixels(fallbackCandidates, atlas);
        if (pixels[0].empty()) {
            pixels[0] = fallback;
        }
        if (pixels[1].empty()) {
            pixels[1] = fallback;
        }
    }
    if (pixels[0].empty() && pixels[1].empty()) {
        return;
    }
    try {
        m_renderer.UpdateCachedIcons(targets, pixels);
    } catch (const std::exception&) {
        Log(L"Trash icon upload failed.");
        return;
    }
    m_loadedTrashExtent = atlas;
    AssignIconTextureIndices();
}

void DockApp::UpdateTrashIconState(bool full) {
    if (m_trashFull == full) {
        return;
    }
    m_trashFull = full;
    AssignIconTextureIndices();
    QueueRenderFrame();
    // Refresh the hover bubble immediately when it is showing for Trash.
    if (m_hoveredIcon == m_trashIndex) {
        UpdateHoverLabel();
    }
}

void DockApp::RefreshTrash(bool forceLayout) {
    static std::atomic<bool> s_inFlight{false};
    static std::atomic<bool> s_haveResult{false};
    static std::atomic<bool> s_force{false};
    static std::atomic<ULONGLONG> s_itemCount{0};
    static std::atomic<ULONGLONG> s_byteSize{0};

    if (forceLayout) {
        s_force.store(true, std::memory_order_relaxed);
    }
    if (!s_haveResult.exchange(false, std::memory_order_acquire)) {
        if (m_window != nullptr && !s_inFlight.exchange(true, std::memory_order_relaxed)) {
            const HWND reply = m_window;
            std::thread([reply]() {
                RecycleBinState shell{};
                if (RecycleBin::QueryState(shell)) {
                    s_itemCount.store(shell.itemCount, std::memory_order_relaxed);
                    s_byteSize.store(shell.byteSize, std::memory_order_relaxed);
                    s_haveResult.store(true, std::memory_order_release);
                    PostMessageW(reply, kTrashRefreshMessage, 0, 0);
                }
                s_inFlight.store(false, std::memory_order_relaxed);
            }).detach();
        }
        return;
    }

    forceLayout = forceLayout || s_force.exchange(false, std::memory_order_relaxed);
    const ULONGLONG itemCount = s_itemCount.load(std::memory_order_relaxed);
    const ULONGLONG byteSize = s_byteSize.load(std::memory_order_relaxed);
    const bool full = (itemCount > 0);
    const bool changed = (full != m_trashFull) ||
        (itemCount != m_trashState.itemCount) ||
        (byteSize != m_trashState.byteSize) || forceLayout;
    m_trashState.itemCount = itemCount;
    m_trashState.byteSize = byteSize;
    m_trashState.isEmpty = !full;
    if (!changed) {
        // Still ensure icons exist after a full texture reload (extent change).
        if (!m_trashIconsLoading && m_rendererInitialized &&
            (!m_renderer.HasIconForTarget(RecycleBin::kEmptyTarget) ||
             !m_renderer.HasIconForTarget(RecycleBin::kFullTarget))) {
            EnsureTrashIcons();
            QueueRenderFrame();
        }
        return;
    }
    if (!m_trashIconsLoading) {
        EnsureTrashIcons();
    }
    if (full != m_trashFull) {
        m_trashFull = full;
        AssignIconTextureIndices();
    }
    // Count/size changes update the hover label + context menu text.
    if (m_hoveredIcon == m_trashIndex) {
        UpdateHoverLabel();
    }
    if (IsContextMenuOpen() && m_contextIsTrash) {
        // Rebuild the open Trash menu so Empty shows the fresh count.
        POINT anchor = m_contextAnchor;
        const int trash = m_trashIndex;
        ShowContextMenu(anchor, trash);
    }
    QueueRenderFrame();
}

void DockApp::OpenTrash() {
    if (!RecycleBin::Open()) {
        Log(L"Recycle Bin did not open.");
        MessageBoxW(m_window, L"The Recycle Bin could not be opened.",
            L"Recycle Bin", MB_OK | MB_ICONWARNING);
    }
}

void DockApp::EmptyTrashWithConfirm() {
    RecycleBinState shell{};
    if (!RecycleBin::QueryState(shell) || shell.isEmpty) {
        return;
    }
    const std::wstring confirm = RecycleBin::EmptyConfirmText(shell);
    const int answer = MessageBoxW(m_window, confirm.c_str(), L"Empty Recycle Bin",
        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
    if (answer != IDYES) {
        return;
    }
    // Custom confirmation already shown: suppress the shell's duplicate.
    if (!RecycleBin::Empty(m_window, true)) {
        Log(L"Empty Recycle Bin failed.");
        MessageBoxW(m_window, L"The Recycle Bin could not be emptied.",
            L"Recycle Bin", MB_OK | MB_ICONWARNING);
        return;
    }
    // Immediate empty-state feedback; the SHChangeNotify + poll confirms.
    m_trashState = {};
    m_trashState.isEmpty = true;
    UpdateTrashIconState(false);
    RefreshTrash(true);
}

void DockApp::ShowTrashProperties() {
    if (!RecycleBin::ShowProperties(m_window)) {
        Log(L"Recycle Bin properties did not open.");
    }
}

void DockApp::RegisterTrashNotify() {
    if (m_trashNotifyCookie != 0 || m_window == nullptr) {
        return;
    }
    LPITEMIDLIST pidl = nullptr;
    if (FAILED(SHGetSpecialFolderLocation(nullptr, CSIDL_BITBUCKET, &pidl)) ||
        pidl == nullptr) {
        return;
    }
    SHChangeNotifyEntry entry{};
    entry.pidl = pidl;
    entry.fRecursive = TRUE;
    const LONG events = SHCNE_CREATE | SHCNE_DELETE | SHCNE_MKDIR | SHCNE_RMDIR |
        SHCNE_RENAMEITEM | SHCNE_RENAMEFOLDER | SHCNE_UPDATEITEM | SHCNE_UPDATEDIR;
    const ULONG cookie = SHChangeNotifyRegister(m_window,
        SHCNRF_ShellLevel | SHCNRF_InterruptLevel | SHCNRF_NewDelivery,
        events, kTrashNotifyMessage, 1, &entry);
    if (cookie == 0) {
        CoTaskMemFree(pidl);
        return;
    }
    m_trashNotifyCookie = cookie;
    m_trashNotifyPidl = reinterpret_cast<TrashPidl>(pidl);
}

void DockApp::UnregisterTrashNotify() noexcept {
    if (m_trashNotifyCookie != 0) {
        (void)SHChangeNotifyDeregister(m_trashNotifyCookie);
        m_trashNotifyCookie = 0;
    }
    if (m_trashNotifyPidl != nullptr) {
        CoTaskMemFree(m_trashNotifyPidl);
        m_trashNotifyPidl = nullptr;
    }
}

void DockApp::RegisterTrashDropTarget() {
    if (m_trashDropTarget != nullptr) {
        return;
    }
    if (m_window == nullptr && m_inputWindow == nullptr) {
        return;
    }
    auto* target = new (std::nothrow) DockAppTrashDropTarget(this);
    if (target == nullptr) {
        return;
    }
    // Register on the topmost DComp renderer AND the layered input window.
    // OLE's drop-target walk uses WindowFromPoint then parents only: when the
    // renderer sits above the input HWND (HWND_TOPMOST) and still reports as
    // the hit window despite HTTRANSPARENT, the input-only registration never
    // receives DragEnter/Drop. Dual registration covers both hit paths.
    bool any = false;
    if (m_window != nullptr) {
        const HRESULT hr = RegisterDragDrop(m_window, target);
        if (SUCCEEDED(hr)) {
            m_trashDropOnRenderer = true;
            any = true;
        } else {
            Log(L"Trash drop target registration failed on renderer HWND.");
        }
    }
    if (m_inputWindow != nullptr) {
        const HRESULT hr = RegisterDragDrop(m_inputWindow, target);
        if (SUCCEEDED(hr)) {
            m_trashDropOnInput = true;
            any = true;
        } else {
            Log(L"Trash drop target registration failed on input HWND.");
        }
    }
    if (!any) {
        target->Release();
        Log(L"Trash drop target registration failed.");
        return;
    }
    // RegisterDragDrop AddRefs per HWND; keep ours for Revoke.
    m_trashDropTarget = target;
    Log(L"Trash drop target registered (renderer=" +
        std::wstring(m_trashDropOnRenderer ? L"yes" : L"no") + L", input=" +
        std::wstring(m_trashDropOnInput ? L"yes" : L"no") + L").");
}

void DockApp::RevokeTrashDropTarget() noexcept {
    if (m_trashDropTarget == nullptr) {
        return;
    }
    if (m_trashDropOnInput && m_inputWindow != nullptr) {
        (void)RevokeDragDrop(m_inputWindow);
    }
    if (m_trashDropOnRenderer && m_window != nullptr) {
        (void)RevokeDragDrop(m_window);
    }
    m_trashDropOnInput = false;
    m_trashDropOnRenderer = false;
    m_trashDropTarget->Release();
    m_trashDropTarget = nullptr;
}

void DockApp::OnTrashDragEnter() {
    if (m_trashDragOver) {
        return;
    }
    m_trashDragOver = true;
    // Pressed-path darken (~50%); skip hover bubble so it cannot steal OLE hits.
    HideHoverLabel();
    QueueRenderFrame(false);
}

void DockApp::OnTrashDragOver(POINT screen) {
    const bool overTrash = IsPointOverTrash(screen);
    if (overTrash) {
        if (!m_trashDragOver) {
            m_trashDragOver = true;
            HideHoverLabel();
            QueueRenderFrame(false);
        }
    } else if (m_trashDragOver) {
        OnTrashDragLeave();
    }
}

void DockApp::OnTrashDragLeave() {
    if (!m_trashDragOver) {
        return;
    }
    m_trashDragOver = false;
    QueueRenderFrame(false);
}

bool DockApp::OnTrashDrop(const std::vector<std::wstring>& paths) {
    if (paths.empty() || m_trashDropInFlight) {
        return false;
    }
    m_trashDropInFlight = true;
    // Optimistic full-state; HandleTrashDropResult refreshes from the shell.
    UpdateTrashIconState(true);

    // Run on the OLE/UI STA (OleInitialize). Must finish before IDropTarget::Drop
    // returns so *pdwEffect and CFSTR_PERFORMEDDROPEFFECT match reality.
    RecycleBin::MoveResult result = RecycleBin::MoveToRecycleBin(m_window, paths);

    auto* reply = new (std::nothrow) TrashDropReply();
    bool moved = false;
    if (reply == nullptr) {
        m_trashDropInFlight = false;
        RefreshTrash(true);
        return result.moved > 0 && !result.aborted;
    }
    if (result.aborted) {
        reply->error.clear();
        reply->moved = false;
    } else if (result.moved > 0 && result.failed == 0) {
        reply->moved = true;
        moved = true;
    } else if (result.moved > 0) {
        reply->moved = true;
        reply->error = result.error;
        moved = true;
    } else {
        reply->moved = false;
        reply->error = result.error.empty()
            ? L"Windows could not move these items to the Recycle Bin."
            : result.error;
    }
    // Defer MessageBox / icon refresh so we do not re-enter OLE during Drop.
    if (PostMessageW(m_window, kTrashDropMessage, 0,
            reinterpret_cast<LPARAM>(reply)) == FALSE) {
        delete reply;
        m_trashDropInFlight = false;
    }
    return moved;
}

void DockApp::HandleTrashDropResult(const std::wstring& error, bool moved) {
    m_trashDropInFlight = false;
    m_trashDragOver = false;
    if (!moved && !error.empty()) {
        Log(L"Move to Recycle Bin failed: " + error);
        MessageBoxW(m_window, error.c_str(), L"Recycle Bin",
            MB_OK | MB_ICONWARNING);
    }
    // Authoritative refresh (covers partial success, locked files, etc.).
    RefreshTrash(true);
    QueueRenderFrame();
}

void DockApp::OpenTraySlot(TraySlot slot) {
    if (slot == TraySlot::Overflow) {
        ToggleOverflowPopup();
        return;
    }
    if (slot == TraySlot::Volume) {
        if (!m_tray.ToggleMute()) {
            CloseOverflowPopup();
            if (!SystemTray::OpenSoundMixer()) {
                Log(L"Volume control did not accept input.");
            }
            return;
        }
        EnsureTrayIcons();
        if (IsOverflowOpen()) {
            QueueOverflowPaint();
        }
        QueueRenderFrame();
        return;
    }

    CloseOverflowPopup();
    bool opened = false;
    if (slot == TraySlot::Network) {
        opened = SystemTray::OpenNetworkPanel();
    } else if (slot == TraySlot::Power) {
        opened = SystemTray::OpenPowerSettings();
    } else if (slot == TraySlot::Clock) {
        PrepareShellForStartMenu();
        // Same fullscreen-claim refusal as the Start menu (see
        // OpenStartMenuFromDock): unmark first or Explorer can swallow Win+N.
        UnmarkFullscreenClaims();
        opened = SystemTray::OpenNotificationCenter();
        if (opened) {
            return;
        }
        ReleaseShellFlyoutHold();
    }
    if (!opened) {
        Log(L"System flyout did not accept input.");
    }
}

void DockApp::ToggleOverflowPopup() {
    if (IsOverflowOpen()) {
        BeginOverflowHide(false);
        return;
    }
    BeginOverflowShow();
}

void DockApp::QueueOverflowPaint(bool hoverOnly) {
    // Coalesce rapid hover transitions into a single repaint so fast cursor
    // movement can't stack full synchronous paints on this thread (which also
    // services the low-level mouse hook). The latest m_overflowHover wins.
    if (m_overflowWindow == nullptr) {
        return;
    }
    if (!hoverOnly) {
        m_overflowHoverPaintOnly = false;
    } else if (!m_overflowPaintQueued) {
        m_overflowHoverPaintOnly = true;
    }
    if (m_overflowPaintQueued) {
        return;
    }
    m_overflowPaintQueued = true;
    PostMessageW(m_window, kOverflowPaintMessage, 0, 0);
}

void DockApp::RefreshBrightnessAsync() {
    // One-shot worker refresh of the DDC level (never on the UI thread).
    // Repaints through the usual coalesced path when anything changed. Only
    // the popup shows brightness, so no dock icon/render work is needed.
    if (m_brightnessRefreshInFlight.exchange(true)) {
        return;
    }
    std::thread([this] {
        const bool changed = m_tray.RefreshBrightnessFromDdc();
        m_brightnessRefreshInFlight.store(false);
        if (changed) {
            QueueOverflowPaint();
        }
    }).detach();
}

void DockApp::UpdateLastAppForegroundPid(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    wchar_t cls[64]{};
    int clsLen = 0;
    const HWND appFg = ForegroundAppWindow(hwnd, cls, std::size(cls), clsLen);
    if (appFg == nullptr) {
        return;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(appFg, &pid);
    if (pid != 0 && pid != GetCurrentProcessId()) {
        m_lastAppForegroundPid = pid;
        try {
            const double now = QpcSeconds();
            bool updated = false;
            for (auto& entry : m_recentForegroundPids) {
                if (entry.first == pid) {
                    entry.second = now;
                    updated = true;
                    break;
                }
            }
            if (!updated) {
                m_recentForegroundPids.emplace_back(pid, now);
            }
            std::erase_if(m_recentForegroundPids, [now](const std::pair<DWORD, double>& entry) {
                return (now - entry.second) > perf_boost_policy::kRecentForegroundWindowSeconds;
            });
            if (m_recentForegroundPids.size() > 16U) {
                m_recentForegroundPids.erase(m_recentForegroundPids.begin(),
                    m_recentForegroundPids.begin() +
                        static_cast<std::ptrdiff_t>(m_recentForegroundPids.size() - 16U));
            }
        } catch (...) {
        }
    }
}

std::vector<DWORD> DockApp::RecentForegroundPidsSnapshot() const {
    const double now = QpcSeconds();
    std::vector<DWORD> pids;
    pids.reserve(m_recentForegroundPids.size());
    for (const auto& [pid, seenAt] : m_recentForegroundPids) {
        if ((now - seenAt) <= perf_boost_policy::kRecentForegroundWindowSeconds) {
            pids.push_back(pid);
        }
    }
    return pids;
}

DWORD DockApp::CurrentDetectedGamePid(
    active_dock_policy::ForegroundWindowSnapshot* snapshotOut,
    bool* fullscreenOut) const noexcept {
    active_dock_policy::ForegroundWindowSnapshot snapshot{};
    const bool fullscreen = IsForegroundAppFullscreen(nullptr, &snapshot);
    if (snapshotOut != nullptr) {
        *snapshotOut = snapshot;
    }
    if (fullscreenOut != nullptr) {
        *fullscreenOut = fullscreen;
    }
    if (!fullscreen) {
        return 0;
    }
    wchar_t cls[64]{};
    int clsLen = 0;
    const HWND appFg = ForegroundAppWindow(GetForegroundWindow(), cls, std::size(cls), clsLen);
    if (appFg == nullptr) {
        return 0;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(appFg, &pid);
    return pid == GetCurrentProcessId() ? 0 : pid;
}

void DockApp::SyncBoostMaintenanceTimer() noexcept {
    if (m_window == nullptr) {
        return;
    }
    constexpr UINT kBoostMaintenanceIntervalMs = 2000;
    if (m_boostActive || m_config.BoostAutoGame()) {
        SetTimer(m_window, kBoostMaintenanceTimerId, kBoostMaintenanceIntervalMs, nullptr);
    } else {
        KillTimer(m_window, kBoostMaintenanceTimerId);
    }
}

void DockApp::SyncBoostDockQuiesce(
    const active_dock_policy::ForegroundWindowSnapshot* preCaptured,
    bool preCapturedFullscreen) noexcept {
    active_dock_policy::ForegroundWindowSnapshot localSnapshot{};
    bool fullscreenGame = false;
    bool cursorClipped = false;
    bool d3dFullscreen = false;
    bool anyTempMode = !m_temporaryFullscreenMonitors.empty();
    if (preCaptured != nullptr) {
        fullscreenGame = preCapturedFullscreen;
        cursorClipped = preCaptured->cursorClippedToWindow;
        d3dFullscreen = preCaptured->d3dFullscreen;
    } else {
        QUERY_USER_NOTIFICATION_STATE state{};
        if (SHQueryUserNotificationState(&state) == S_OK) {
            d3dFullscreen = state == QUNS_RUNNING_D3D_FULL_SCREEN;
        }
        if (m_boostActive || d3dFullscreen || anyTempMode ||
            m_mouseHookSuspendedForExclusiveFullscreen) {
            fullscreenGame = IsForegroundAppFullscreen(nullptr, &localSnapshot);
            cursorClipped = localSnapshot.cursorClippedToWindow;
            d3dFullscreen = d3dFullscreen || localSnapshot.d3dFullscreen;
        }
    }
    const bool exclusiveFsActive = d3dFullscreen || (anyTempMode && fullscreenGame);
    const bool shouldSuspendForBoost = perf_boost_policy::ShouldSuspendMouseHookForBoost(
        m_boostActive, fullscreenGame, cursorClipped,
        m_visibility != VisibilityState::Hidden, IsOverflowOpen(), IsSearchOpen());
    const bool shouldSuspendForExclusiveFs =
        active_dock_policy::ShouldSuspendMouseHookForExclusiveFullscreen(
            exclusiveFsActive, m_cachedMonitors.size() <= 1U, cursorClipped,
            m_visibility != VisibilityState::Hidden, IsOverflowOpen(), IsSearchOpen());
    const bool wasSuspended =
        m_mouseHookSuspendedForBoost || m_mouseHookSuspendedForExclusiveFullscreen;
    const bool wantSuspended = shouldSuspendForBoost || shouldSuspendForExclusiveFs;
    m_mouseHookSuspendedForBoost = shouldSuspendForBoost;
    m_mouseHookSuspendedForExclusiveFullscreen = shouldSuspendForExclusiveFs;
    if (wantSuspended && !wasSuspended) {
        m_mouseHookService.SetMouseEnabled(false);
        SyncCursorWatchInterval();
        Log(shouldSuspendForBoost
            ? L"Boost: suspended WH_MOUSE_LL during fullscreen cursor-clipped game."
            : L"Suspended WH_MOUSE_LL during exclusive fullscreen.");
    } else if (!wantSuspended && wasSuspended) {
        EnsureMouseHook();
        SyncCursorWatchInterval();
        Log(L"Restored WH_MOUSE_LL.");
    }
    m_boostSession.dockQuiesced = m_mouseHookSuspendedForBoost || m_boostActive;
}

void DockApp::TickBoostMaintenance() {
    if (wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        return;
    }
    // Share one IsForegroundAppFullscreen IPC snapshot across Auto-Boost,
    // PowerHoldTracker, and SyncBoostDockQuiesce (cuts 2x IPC -> 1x).
    active_dock_policy::ForegroundWindowSnapshot fgSnap{};
    bool fullscreen = false;
    const DWORD gamePid = CurrentDetectedGamePid(&fgSnap, &fullscreen);
    const bool gameActive = (gamePid != 0);
    const double nowSec = QpcSeconds();

    m_autoBoostTracker.enabled = m_config.BoostAutoGame();
    const auto decision = m_autoBoostTracker.Update(gameActive, nowSec);
    if (decision == perf_boost_policy::AutoBoostDecision::Activate && !m_boostActive) {
        ActivatePerformanceBoost(true);
        return;
    }
    if (decision == perf_boost_policy::AutoBoostDecision::Deactivate && m_boostActive) {
        DeactivatePerformanceBoost();
        return;
    }

    if (!m_boostActive) {
        return;
    }
    SyncBoostDockQuiesce(&fgSnap, fullscreen);

    // Auto-revert temporary Power Plan & Fan boost when a game ends (5 s) or
    // when a manual desktop pre-launch hold expires (3 min) — never stuck on.
    if ((m_boostSession.powerPlanBoosted || m_boostSession.fansBoosted) &&
        m_powerHoldTracker.Update(gameActive, nowSec)) {
        RevertBoostPowerAndFansAsync();
        return;
    }

    // Periodically refresh the active session every ~10 s so newly launched
    // games get boosted and any app the user switched back to is un-throttled.
    constexpr ULONGLONG kBoostRefreshIntervalMs = 10000ULL;
    const ULONGLONG nowTick = GetTickCount64();
    if (!m_boostSessionInFlight.load() &&
        (nowTick - m_lastBoostRefreshTick) >= kBoostRefreshIntervalMs) {
        RefreshPerformanceBoostAsync();
    }
}

void DockApp::TriggerBoostNow() {
    if (m_boostSessionInFlight.load()) {
        return;
    }
    const bool gameActive = (CurrentDetectedGamePid() != 0);
    m_autoBoostTracker.NoteManualBoost(gameActive);
    ActivatePerformanceBoost(false);
}

void DockApp::ActivatePerformanceBoost(bool autoActivated) {
    if (m_boostSessionInFlight.exchange(true)) {
        return;
    }
    UpdateLastAppForegroundPid(GetForegroundWindow());
    BoostSessionOptions options{};
    options.protectedForegroundPid = m_lastAppForegroundPid;
    options.detectedGamePid = CurrentDetectedGamePid();
    options.recentForegroundPids = RecentForegroundPidsSnapshot();
    options.boostPowerPlan = m_config.BoostPowerPlan();
    options.boostFans = m_config.BoostLinkFans() &&
        qs_layout::ContainsModule(m_qsOrder, QsModule::Fans);
    options.autoActivated = autoActivated;

    if (options.boostPowerPlan || options.boostFans) {
        m_powerHoldTracker.Start(QpcSeconds(), options.detectedGamePid != 0);
    }

    m_boostStatus = L"Boosting...";
    RepaintBoostStatus();

    const HWND replyWindow = m_window;
    std::thread([this, options, replyWindow]() {
        BoostSessionSnapshot snap{};
        std::wstring status = L"Unavailable";
        try {
            snap = PerfBoost::ActivateSession(options);
            status = perf_boost_policy::FormatTileStatus(
                snap.active, false, false, snap.gameBoosted,
                snap.throttledCount, snap.reclaimedBytes);
            Log(L"Boost applied: " + std::to_wstring(snap.throttledCount) +
                L" isolated, " + std::to_wstring(snap.shieldedCount) +
                L" shielded, power=" + snap.activePowerLabel +
                L", fans=" + (snap.fansBoosted ? L"Perf" : L"kept") +
                L", reclaimed=" + PerfBoost::FormatMegabytes(snap.reclaimedBytes));
        } catch (...) {
            snap.active = false;
            status = L"Unavailable";
        }
        auto* reply = new BoostReply{std::move(status), true, std::move(snap), std::nullopt};
        if (replyWindow == nullptr ||
            PostMessageW(replyWindow, kBoostResultMessage, 0,
                reinterpret_cast<LPARAM>(reply)) == FALSE) {
            delete reply;
            m_boostSessionInFlight.store(false);
        }
    }).detach();
}

void DockApp::DeactivatePerformanceBoost() {
    if (m_boostSessionInFlight.exchange(true)) {
        return;
    }
    m_powerHoldTracker.Clear();
    m_boostStatus = L"Restoring...";
    RepaintBoostStatus();

    const HWND replyWindow = m_window;
    std::thread([this, replyWindow]() {
        PerfBoost::DeactivateSession();
        Log(L"Boost restored: priorities, EcoQoS, power plan, and fans back to normal.");
        BoostSessionSnapshot emptySnap{};
        emptySnap.active = false;
        auto* reply = new BoostReply{L"Tap to boost", true, std::move(emptySnap), std::nullopt};
        if (replyWindow == nullptr ||
            PostMessageW(replyWindow, kBoostResultMessage, 0,
                reinterpret_cast<LPARAM>(reply)) == FALSE) {
            delete reply;
            m_boostSessionInFlight.store(false);
        }
    }).detach();
}

void DockApp::RevertBoostPowerAndFansAsync() {
    if (m_boostSessionInFlight.exchange(true)) {
        return;
    }
    const HWND replyWindow = m_window;
    std::thread([this, replyWindow]() {
        BoostSessionSnapshot snap{};
        std::wstring status = L"Tap to boost";
        try {
            snap = PerfBoost::RevertPowerAndFans();
            status = perf_boost_policy::FormatTileStatus(
                snap.active, false, false, snap.gameBoosted,
                snap.throttledCount, snap.reclaimedBytes);
            Log(L"Boost auto-reverted temporary power plan and fans.");
        } catch (...) {
            snap = PerfBoost::CurrentSessionSnapshot();
        }
        auto* reply = new BoostReply{std::move(status), true, std::move(snap), std::nullopt};
        if (replyWindow == nullptr ||
            PostMessageW(replyWindow, kBoostResultMessage, 0,
                reinterpret_cast<LPARAM>(reply)) == FALSE) {
            delete reply;
            m_boostSessionInFlight.store(false);
        }
    }).detach();
}

void DockApp::RestoreFocusedProcessIfThrottledAsync(DWORD pid) {
    if (pid == 0 || !PerfBoost::MayNeedFocusRestore(pid)) {
        return;
    }
    const HWND replyWindow = m_window;
    std::thread([pid, replyWindow]() {
        try {
            BoostSessionSnapshot snap{};
            if (!PerfBoost::RestoreProcessAndTree(pid, snap)) {
                return;
            }
            std::wstring status = perf_boost_policy::FormatTileStatus(
                snap.active, false, false, snap.gameBoosted,
                snap.throttledCount, snap.reclaimedBytes);
            auto* reply = new BoostReply{std::move(status), false, std::move(snap), std::nullopt};
            if (replyWindow == nullptr ||
                PostMessageW(replyWindow, kBoostResultMessage, 0,
                    reinterpret_cast<LPARAM>(reply)) == FALSE) {
                delete reply;
            }
        } catch (...) {
        }
    }).detach();
}

void DockApp::RefreshPerformanceBoostAsync() {
    if (!m_boostActive || m_boostSessionInFlight.exchange(true)) {
        return;
    }
    BoostSessionOptions options{};
    options.protectedForegroundPid = m_lastAppForegroundPid;
    options.detectedGamePid = CurrentDetectedGamePid();
    options.recentForegroundPids = RecentForegroundPidsSnapshot();
    options.boostPowerPlan = m_config.BoostPowerPlan();
    options.boostFans = m_config.BoostLinkFans() &&
        qs_layout::ContainsModule(m_qsOrder, QsModule::Fans);
    options.autoActivated = m_boostSession.autoActivated;

    const HWND replyWindow = m_window;
    std::thread([this, options, replyWindow]() {
        BoostSessionSnapshot snap{};
        std::wstring status;
        try {
            snap = PerfBoost::RefreshSession(options);
            status = perf_boost_policy::FormatTileStatus(
                snap.active, false, false, snap.gameBoosted,
                snap.throttledCount, snap.reclaimedBytes);
        } catch (...) {
            snap = PerfBoost::CurrentSessionSnapshot();
        }
        auto* reply = new BoostReply{std::move(status), true, std::move(snap), std::nullopt};
        if (replyWindow == nullptr ||
            PostMessageW(replyWindow, kBoostResultMessage, 0,
                reinterpret_cast<LPARAM>(reply)) == FALSE) {
            delete reply;
            m_boostSessionInFlight.store(false);
        }
    }).detach();
}

void DockApp::RunPerformanceBoost() {
    // Explicit, active-app-safe "Close Idle Apps" cleanup (decoupled from
    // reversible Boost Mode and never permanently edits Windows Startup).
    constexpr double kBoostSafeClose = 0.85;
    constexpr double kBoostIdleClose = 0.60;
    constexpr size_t kBoostMaxCloses = 20;

    if (m_boostInFlight.exchange(true)) {
        return;
    }
    UpdateLastAppForegroundPid(GetForegroundWindow());
    const DWORD protectedFgPid = m_lastAppForegroundPid;
    const DWORD detectedGamePid = CurrentDetectedGamePid();
    const bool keepBoostActiveTile = m_boostActive;
    const BoostSessionSnapshot activeSnapCopy = m_boostSession;

    if (!keepBoostActiveTile) {
        m_boostStatus = L"Scanning...";
        RepaintBoostStatus();
    } else if (IsOverflowOpen() && m_qsPage == QuickSettingsPage::Boost) {
        QueueOverflowPaint();
    }

    const std::wstring apiKey = m_config.TypeSafeApiKey();
    const HWND replyWindow = m_window;
    std::thread([this, apiKey, replyWindow, protectedFgPid, detectedGamePid,
                    keepBoostActiveTile, activeSnapCopy]() {
        auto completed = std::make_shared<std::atomic<bool>>(false);
        auto report = std::make_shared<BoostRunReport>();
        report->method = apiKey.empty() ? L"Safe local shield" : L"TypeSafe AI";
        const auto started = std::chrono::steady_clock::now();
        auto postStatus = [this, replyWindow, completed, report, started, keepBoostActiveTile,
                              activeSnapCopy](std::wstring status, bool finished) {
            if (finished) {
                completed->store(true);
            }
            std::wstring tileStatus = status;
            if (keepBoostActiveTile && finished) {
                tileStatus = perf_boost_policy::FormatTileStatus(
                    activeSnapCopy.active, false, false, activeSnapCopy.gameBoosted,
                    activeSnapCopy.throttledCount, activeSnapCopy.reclaimedBytes);
            }
            auto* reply = new BoostReply{std::move(tileStatus), finished, std::nullopt, std::nullopt};
            if (finished) {
                report->outcome = std::move(status);
                report->durationMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count());
                reply->report = *report;
            }
            if (replyWindow == nullptr ||
                PostMessageW(replyWindow, kBoostResultMessage, 0,
                    reinterpret_cast<LPARAM>(reply)) == FALSE) {
                delete reply;
                if (finished) {
                    m_boostInFlight.store(false);
                }
            }
        };
        struct EnsureBoostFinished {
            std::function<void(std::wstring, bool)> post;
            std::shared_ptr<std::atomic<bool>> completed;
            ~EnsureBoostFinished() {
                if (completed && !completed->load()) {
                    try {
                        post(L"Unavailable", true);
                    } catch (...) {
                    }
                }
            }
        } ensureFinished{postStatus, completed};

        const auto waitForJudgment = [](std::chrono::milliseconds budget,
                                          auto&& work) -> BoostResult {
            auto state = std::make_shared<std::pair<std::mutex, BoostResult>>();
            auto done = std::make_shared<std::atomic<bool>>(false);
            std::thread([state, done, work = std::forward<decltype(work)>(work)]() mutable {
                BoostResult result = work();
                {
                    std::lock_guard<std::mutex> lock(state->first);
                    state->second = std::move(result);
                }
                done->store(true);
            }).detach();
            const auto deadline = std::chrono::steady_clock::now() + budget;
            while (!done->load()) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    BoostResult timedOut;
                    timedOut.error = L"TypeSafe classification timed out.";
                    return timedOut;
                }
                Sleep(50);
            }
            std::lock_guard<std::mutex> lock(state->first);
            return state->second;
        };

        try {
            const std::vector<BoostProcess> candidates =
                PerfBoost::EnumerateClosableCandidates(protectedFgPid, detectedGamePid);
            report->processesChecked = candidates.size();
            if (candidates.empty()) {
                postStatus(L"All clear", true);
                return;
            }

            std::vector<BoostProcess> selected;
            bool allowTerminate = false;
            if (apiKey.empty()) {
                selected = PerfBoost::SelectSafeCleanupTargets(candidates);
                if (selected.empty()) {
                    report->note = L"Active, visible, audio, and gaming apps were kept untouched.";
                    postStatus(L"All clear", true);
                    return;
                }
            } else {
                if (!keepBoostActiveTile) {
                    postStatus(std::to_wstring(candidates.size()) + L" apps...", false);
                }
                std::vector<BoostCandidate> inputs;
                inputs.reserve(candidates.size());
                for (size_t index = 0; index < candidates.size(); ++index) {
                    const BoostProcess& candidate = candidates[index];
                    BoostCandidate input;
                    input.id = "p" + std::to_string(index);
                    input.name = candidate.name;
                    input.exePath = candidate.exePath;
                    input.windowTitle = candidate.windowTitle;
                    input.hasWindow = candidate.hasWindow;
                    input.isMinimized = candidate.isMinimized;
                    input.isOccluded = candidate.isOccluded;
                    input.hasActiveAudio = candidate.hasActiveAudio;
                    input.memoryMb = static_cast<double>(candidate.memoryBytes) / 1048576.0;
                    input.cpuPercent = candidate.cpuPercent;
                    input.ageSeconds = candidate.ageSeconds;
                    inputs.push_back(std::move(input));
                }
                const BoostResult judged = waitForJudgment(std::chrono::seconds(20), [&]() {
                    return TypeSafeClient::ClassifyForBoost(apiKey, inputs);
                });
                if (!judged.ok) {
                    Log(L"Boost cleanup judgment failed: " + judged.error);
                    report->method = L"Safe local shield";
                    report->note = judged.error.empty()
                        ? L"TypeSafe was unavailable, so the safe local shield chose instead."
                        : judged.error + L" The safe local shield chose instead.";
                    selected = PerfBoost::SelectSafeCleanupTargets(candidates);
                    if (selected.empty()) {
                        postStatus(L"All clear", true);
                        return;
                    }
                } else {
                    for (const BoostJudgment& judgment : judged.items) {
                        if (judgment.safe >= kBoostSafeClose && judgment.idle >= kBoostIdleClose) {
                            try {
                                const size_t index =
                                    static_cast<size_t>(std::stoul(judgment.id.substr(1)));
                                if (index < candidates.size() &&
                                    selected.size() < kBoostMaxCloses) {
                                    selected.push_back(candidates[index]);
                                }
                            } catch (...) {
                                continue;
                            }
                        }
                    }
                    Log(L"Boost cleanup judgments: " + std::to_wstring(judged.items.size()) +
                        L" judged, " + std::to_wstring(selected.size()) + L" selected.");
                    allowTerminate = true;
                    if (selected.empty()) {
                        postStatus(L"All clear", true);
                        return;
                    }
                }
            }

            if (!keepBoostActiveTile) {
                postStatus(L"Closing...", false);
            }
            const BoostCloseResult closed = PerfBoost::CloseTargets(
                selected, allowTerminate, protectedFgPid, detectedGamePid);
            for (const BoostReportItem& item : closed.items) {
                MergeBoostReportItem(report->closed, item.name, item.bytes, item.count);
            }
            report->freedBytes = closed.freedBytes;
            const size_t stayedOpen = selected.size() - std::min(selected.size(),
                static_cast<size_t>(std::max(0, closed.closed)));
            if (stayedOpen > 0) {
                std::wstring stayed = std::to_wstring(stayedOpen) +
                    (stayedOpen == 1 ? L" app stayed open." : L" apps stayed open.");
                report->note = report->note.empty() ? std::move(stayed) : report->note + L" " + stayed;
            }
            if (closed.closed <= 0) {
                postStatus(L"All clear", true);
                return;
            }
            Log(L"Boost cleanup closed " + std::to_wstring(closed.closed) + L", freed " +
                PerfBoost::FormatMegabytes(closed.freedBytes));
            postStatus(L"Freed " + PerfBoost::FormatMegabytes(closed.freedBytes), true);
        } catch (...) {
            report->note = L"Cleanup stopped after an unexpected error.";
            postStatus(L"Unavailable", true);
        }
    }).detach();
}

void DockApp::ApplyBoostResult(const std::wstring& status, bool finished) {
    if (finished) {
        m_boostInFlight.store(false);
        m_boostSessionInFlight.store(false);
    }
    if (!status.empty()) {
        m_boostStatus = status;
    }
    Log(L"Boost: " + m_boostStatus);
    RepaintBoostStatus();
}

void DockApp::RepaintBoostStatus() {
    if (!IsOverflowOpen()) {
        return;
    }
    if (m_qsPage == QuickSettingsPage::Boost) {
        // The page lists the run, so it needs a layout pass; coalesced like BT.
        m_overflowHover = -1;
        QueueOverflowPaint();
        return;
    }
    // Worker status posts used to QueueOverflowPaint -> ~100ms
    // PaintQuickSettings on the WH_MOUSE_LL thread (cursor hitch every
    // "Profiling..." / "Closing..." / "Freed N MB"). Live-fast only.
    if (m_qsPage == QuickSettingsPage::Home) {
        m_qsBoostStatusDirty = true;
        PaintOverflowLiveFast();
    }
}

void DockApp::DrainBrightnessWheel() {
    // Single-flight worker: each DDC set can block ~1 s on some monitors, so
    // bursts settle here and only the latest projected value is ever written.
    // The UI already shows the projection; this just makes the monitor follow.
    for (;;) {
        Sleep(150);
        const int target = m_brightnessTarget.exchange(-1);
        if (target >= 0) {
            if (m_tray.SetBrightnessLevel(target)) {
                QueueOverflowPaint();
            }
        }
        m_brightnessAdjustInFlight.store(false);
        if (m_brightnessTarget.load() < 0 || m_brightnessAdjustInFlight.exchange(true)) {
            return;
        }
    }
}

void DockApp::ScrollBrightness(int delta) {
    // UI thread only: project the new level instantly (fill + % repaint below)
    // and let the worker persist it in the background.
    m_brightnessWheelRemainder += delta;
    const int steps = m_brightnessWheelRemainder / WHEEL_DELTA;
    if (steps == 0) {
        return;
    }
    m_brightnessWheelRemainder %= WHEEL_DELTA;
    int target = m_brightnessTarget.load();
    if (target < 0) {
        if (!m_tray.Status().brightnessAvailable) {
            return;
        }
        target = m_tray.Status().brightnessPercent;
    }
    target = std::clamp(target + steps * 5, 0, 100);
    m_brightnessTarget.store(target);
    QueueOverflowPaint();
    if (!m_brightnessAdjustInFlight.exchange(true)) {
        std::thread([this] { DrainBrightnessWheel(); }).detach();
    }
}

void DockApp::EnsureOverflowGlyphs(UINT gearExtent, UINT tileExtent) {
    const TrayStatus& status = m_tray.Status();
    std::wstring key = std::to_wstring(gearExtent) + L"|" + std::to_wstring(tileExtent) + L"|" +
        std::to_wstring(static_cast<int>(status.network)) +
        L"|" + std::to_wstring(status.wifiBars) + L"|" + (status.volumeMuted ? L"1" : L"0") + L"|" +
        std::to_wstring(static_cast<int>(std::lround(status.volumeLevel * 100.0F))) + L"|" +
        std::to_wstring(g_flyoutInkR) + L"|" + std::to_wstring(g_flyoutInkG) + L"|" +
        std::to_wstring(g_flyoutInkB);
    if (key == m_overflowGlyphKey) {
        return;
    }
    m_overflowGlyphKey = std::move(key);
    m_overflowGlyphGear = m_tray.RasterizeSymbol(L'\uE713', gearExtent);
    m_overflowGlyphWifi = m_tray.RasterizeGlyph(TraySlot::Network, tileExtent);
    m_overflowGlyphSound = m_tray.RasterizeGlyph(TraySlot::Volume, tileExtent);
    m_overflowGlyphBrightness = m_tray.RasterizeSymbol(L'\uE706', tileExtent);
    // E945 is the Segoe MDL2 Assets lightning bolt: the Boost mark.
    m_overflowGlyphBoost = m_tray.RasterizeSymbol(L'\uE945', tileExtent);

    // Tray rasterizer bakes DOCK_INK; remap to the live adaptive chrome ink so
    // Quick Settings glyphs match Start/Search on the dock.
    RemapPremulInkColor(m_overflowGlyphGear, g_flyoutInkR, g_flyoutInkG, g_flyoutInkB);
    RemapPremulInkColor(m_overflowGlyphWifi, g_flyoutInkR, g_flyoutInkG, g_flyoutInkB);
    RemapPremulInkColor(m_overflowGlyphSound, g_flyoutInkR, g_flyoutInkG, g_flyoutInkB);
    RemapPremulInkColor(m_overflowGlyphBrightness, g_flyoutInkR, g_flyoutInkG, g_flyoutInkB);
    RemapPremulInkColor(m_overflowGlyphBoost, g_flyoutInkR, g_flyoutInkG, g_flyoutInkB);
}

void DockApp::FinishOverflowHide() noexcept {
    RemoveOverflowDismissHook();
    if (m_window != nullptr) {
        KillTimer(m_window, kBluetoothTimerId);
    }
    m_bluetooth.StopDiscovery();
    CloseDockSettings();
    if (m_overflowWindow != nullptr) {
        KillTimer(m_overflowWindow, kEnergySampleTimerId);
        KillTimer(m_overflowWindow, kQsLiveTimerId);
        KillTimer(m_overflowWindow, kQsTempsTimerId);
        KillTimer(m_overflowWindow, kQsFansAnimTimerId);
        ShowWindow(m_overflowWindow, SW_HIDE);
    }
    m_overflowVisibility = VisibilityState::Hidden;
    SyncQuickSettingsCapturePolicy(false, QuickSettingsPage::Home, m_config.HandsFree());
    if (m_overflowWindow != nullptr) {
        KillTimer(m_overflowWindow, kQsReorderTimerId);
    }
    AbortQsReorder();
    m_qsEditMode = false;
    m_overflowHover = -1;
    m_qsPage = QuickSettingsPage::Home;
    m_qsReturn = QuickSettingsPage::Home;
    m_qsDragging = false;
    m_qsFanCurveDragFan = -1;
    m_qsFanCurveDragPoint = -1;
    m_qsFanCurveHoverFan = -1;
    m_qsFanCurveHoverPoint = -1;
    m_qsFanCurveExpanded = -1;
    m_qsFanCurveAnimIndex = -1;
    m_qsFanCurveExpand = 0.0F;
    m_qsFanCurveMorphing = false;
    m_qsFansScroll = 0.0F;
    m_qsFansScrollTarget = 0.0F;
    m_qsFansMaxScroll = 0;
    m_qsFansViewportValid = false;
    m_qsFansStripDirty = true;
    m_qsFansStripWidth = 0;
    m_qsFansStripHeight = 0;
    m_qsFansCardTops.clear();
    m_qsFansCardHeights.clear();
    m_qsCache.mediaScrubPreview = -1.0F;
    ResetQsChevronFade();
    std::vector<uint8_t>().swap(m_overflowPresentBits);
    std::vector<uint8_t>().swap(m_overflowBaseBits);
    std::vector<uint8_t>().swap(m_overflowUnderlayBits);
    std::vector<uint8_t>().swap(m_overflowGlass);
    std::vector<uint8_t>().swap(m_qsContentScratch);
    std::vector<uint8_t>().swap(m_qsFansListScratch);
    std::vector<uint8_t>().swap(m_qsFansStripCache);
    std::vector<uint8_t>().swap(m_qsChevronScratch);
    std::vector<uint8_t>().swap(m_qsTrayArrowScratch);
    InvalidateOverflowGlass();
    ReleaseLayerPresentDib(m_overflowLayerDib);
    m_overflowPresentSize = {};
    m_qsMeterValid = false;
    m_qsScrubValid = false;
    m_qsTempsValid = false;
    m_qsTempsDirty = false;
    m_qsBoostStatusValid = false;
    m_qsBoostStatusDirty = false;
    m_qsBtStatusValid = false;
    m_qsBtStatusDirty = false;
    m_qsBtStatusRect = {};
    m_qsTrayStatusValid = false;
    m_qsTrayStatusDirty = false;
    m_qsTrayStatusRect = {};
    m_qsFansStatusValid = false;
    m_qsFansStatusDirty = false;
    m_qsFansStatusRect = {};
    SyncFanWorkerVisibility();
    m_qsBatteryStatusValid = false;
    m_qsBatteryStatusDirty = false;
    m_qsBatteryStatusRect = {};
    m_qsBatteryDiscRect = {};
    SyncBatteryWorkerVisibility();
    m_qsMeterRect = {};
    m_qsScrubRect = {};
    m_qsMediaLiveRect = {};
    m_qsMediaTimeRect = {};
    m_qsTempCpuRect = {};
    m_qsTempGpuRect = {};
    m_qsBoostStatusRect = {};
    m_overflowHoverPaintOnly = false;
    m_overflowHoverDirtyValid = false;
    TrimIdlePopupMemory();
    if (m_visibility == VisibilityState::Visible) {
        StartTrayTimer();
    }
}


bool DockApp::EnsureLayerPresentDib(LayerPresentDib& slot, LONG width, LONG height) noexcept
{
    if (width <= 0 || height <= 0) {
        return false;
    }
    if (slot.dc != nullptr && slot.bitmap != nullptr && slot.bits != nullptr &&
        slot.width == width && slot.height == height) {
        return true;
    }
    ReleaseLayerPresentDib(slot);
    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return false;
    }
    SetICMMode(screen, ICM_OFF);
    slot.dc = CreateCompatibleDC(screen);
    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = width;
    header.bV5Height = -height;
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00ff0000U;
    header.bV5GreenMask = 0x0000ff00U;
    header.bV5BlueMask = 0x000000ffU;
    header.bV5AlphaMask = 0xff000000U;
    void* bits = nullptr;
    slot.bitmap = CreateDIBSection(screen, reinterpret_cast<const BITMAPINFO*>(&header),
        DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (slot.dc == nullptr || slot.bitmap == nullptr || bits == nullptr) {
        ReleaseLayerPresentDib(slot);
        return false;
    }
    slot.previous = SelectObject(slot.dc, slot.bitmap);
    if (slot.previous == nullptr || slot.previous == HGDI_ERROR) {
        ReleaseLayerPresentDib(slot);
        return false;
    }
    slot.bits = bits;
    slot.width = width;
    slot.height = height;
    return true;
}

bool DockApp::EnsureLayerPresentDibAtLeast(LayerPresentDib& slot, LONG minWidth,
    LONG minHeight) noexcept
{
    if (minWidth <= 0 || minHeight <= 0) {
        return false;
    }
    if (slot.dc != nullptr && slot.bitmap != nullptr && slot.bits != nullptr &&
        slot.width >= minWidth && slot.height >= minHeight) {
        return true;
    }
    const LONG targetWidth = (std::max)(slot.width, minWidth);
    const LONG targetHeight = (std::max)(slot.height, minHeight);
    return EnsureLayerPresentDib(slot, targetWidth, targetHeight);
}

void DockApp::ReleaseLayerPresentDib(LayerPresentDib& slot) noexcept
{
    if (slot.dc != nullptr && slot.previous != nullptr && slot.previous != HGDI_ERROR) {
        SelectObject(slot.dc, slot.previous);
    }
    slot.previous = nullptr;
    if (slot.bitmap != nullptr) {
        DeleteObject(slot.bitmap);
        slot.bitmap = nullptr;
    }
    slot.bits = nullptr;
    if (slot.dc != nullptr) {
        DeleteDC(slot.dc);
        slot.dc = nullptr;
    }
    slot.width = 0;
    slot.height = 0;
    slot.contentValid = false;
}

bool DockApp::PresentLayeredBits(HWND window, const POINT& origin, LONG width, LONG height,
    const uint8_t* pixels, size_t byteCount, LayerPresentDib& slot,
    const RECT* dirty, bool preservePopupShadow, BYTE sourceAlpha) noexcept
{
    if (window == nullptr || pixels == nullptr || width <= 0 || height <= 0) {
        return false;
    }
    const size_t need = static_cast<size_t>(width) * static_cast<size_t>(height) * 4U;
    if (byteCount < need) {
        return false;
    }
    if (!EnsureLayerPresentDib(slot, width, height) || slot.bits == nullptr || slot.dc == nullptr) {
        return false;
    }
    // A dirty rect is only valid when the DIB already matches the screen except
    // for that rect. Live glass clears contentValid; clipping the composite to
    // the hover highlight would leave the rest of the plate frozen.
    const bool partial = dirty != nullptr && slot.contentValid;
    // Last gate before ULW: the panel shadow (and any stale bake) leaves
    // non-zero alpha in the square wedges. Zero them on the source so a later
    // dirty present cannot copy the dark rectangle back in. On partial presents
    // only check corners intersecting the dirty rect.
    PunchPopupSquircleWedges(window, const_cast<uint8_t*>(pixels), width, height,
        preservePopupShadow, 0.0F, partial ? dirty : nullptr);
    if (partial) {
        const LONG left = (std::max)(0L, dirty->left);
        const LONG top = (std::max)(0L, dirty->top);
        const LONG right = (std::min)(width, dirty->right);
        const LONG bottom = (std::min)(height, dirty->bottom);
        if (right > left && bottom > top) {
            const size_t rowBytes = static_cast<size_t>(right - left) * 4U;
            for (LONG y = top; y < bottom; ++y) {
                const size_t offset =
                    (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(left)) *
                    4U;
                std::memcpy(static_cast<uint8_t*>(slot.bits) + offset, pixels + offset, rowBytes);
            }
        }
    } else {
        // DWM plate opt-out is HWND state (also applied at creation); refresh it
        // on full presents only, not on every hover / meter / fade dirty rect.
        ClearPopupLayeredCorners(window);
        std::memcpy(slot.bits, pixels, need);
        slot.contentValid = true;
        // Clip the HWND to the frosted shape so DWM cannot paint black in the
        // transparent corner wedges outside the squircle (or the caret).
        ClipLayeredPopupToCoverage(window, pixels, width, height);
    }
    POINT source{0, 0};
    POINT destination{origin.x, origin.y};
    SIZE present{width, height};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, sourceAlpha, AC_SRC_ALPHA};
    int popupIndex = -1;
    if (window == m_settingsWindow) {
        popupIndex = 0;
    } else if (window == m_overflowWindow) {
        popupIndex = 1;
    } else if (window == m_contextWindow) {
        popupIndex = 2;
    } else if (window == m_searchWindow) {
        popupIndex = 3;
    }
    if (partial) {
        UPDATELAYEREDWINDOWINFO info{};
        info.cbSize = sizeof(info);
        info.pptDst = &destination;
        info.psize = &present;
        info.hdcSrc = slot.dc;
        info.pptSrc = &source;
        info.pblend = &blend;
        info.dwFlags = ULW_ALPHA;
        info.prcDirty = dirty;
        const BOOL ok = UpdateLayeredWindowIndirect(window, &info);
        if (ok != FALSE && popupIndex >= 0 && m_rendererInitialized) {
            const RECT dirtyScreen{
                origin.x + (std::max)(0L, dirty->left),
                origin.y + (std::max)(0L, dirty->top),
                origin.x + (std::min)(width, dirty->right),
                origin.y + (std::min)(height, dirty->bottom),
            };
            m_renderer.NotePopupSelfPresent(popupIndex, dirtyScreen);
        }
        return ok != FALSE;
    }
    const BOOL ok = UpdateLayeredWindow(window, nullptr, &destination, &present, slot.dc, &source, 0,
        &blend, ULW_ALPHA);
    if (ok != FALSE && popupIndex >= 0 && m_rendererInitialized) {
        const RECT fullScreen{origin.x, origin.y, origin.x + width, origin.y + height};
        m_renderer.NotePopupSelfPresent(popupIndex, fullScreen);
    }
    return ok != FALSE;
}

void DockApp::PresentOverflowLayer() noexcept {
    ProfileScope scope("PresentOverflowLayer");
    if (m_overflowWindow == nullptr || m_overflowPresentBits.empty() ||
        m_overflowPresentSize.cx <= 0 || m_overflowPresentSize.cy <= 0) {
        return;
    }
    POINT origin{};
    LONG caret = m_overflowCaretX;
    if (!OverflowScreenOrigin(origin, caret)) {
        return;
    }
    m_overflowCaretX = caret;
    const LONG width = m_overflowPresentSize.cx;
    const LONG height = m_overflowPresentSize.cy;
    if (!PresentLayeredBits(m_overflowWindow, origin, width, height, m_overflowPresentBits.data(),
            m_overflowPresentBits.size(), m_overflowLayerDib, nullptr, true)) {
        return;
    }
    // Do not call PositionDockSettings here: UpdateLayeredWindow already placed
    // the overflow window, and repositioning Dock Settings on every QS hover
    // previously stormed InvalidateSettingsGlass / full panel rebuilds.
    if (!IsWindowVisible(m_overflowWindow)) {
        ShowWindow(m_overflowWindow, SW_SHOWNA);
    }
}

void DockApp::BeginOverflowHide(bool animate) noexcept {
    static_cast<void>(animate);
    if (m_overflowVisibility == VisibilityState::Hidden) {
        return;
    }
    FinishOverflowHide();
}

void DockApp::CloseOverflowPopup() noexcept {
    BeginOverflowHide(false);
}

void DockApp::BeginOverflowShow() {
    ProfileScope scope("BeginOverflowShow");
    if (IsOverflowOpen()) {
        return;
    }
    EnsureDeferredBootServicesStarted();

    LARGE_INTEGER freq{};
    LARGE_INTEGER t0{};
    LARGE_INTEGER prev{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    prev = t0;
    static const bool logQsOpen = []() {
        wchar_t flag[8]{};
        return (GetEnvironmentVariableW(L"HOVERDOCK_LOG", flag, static_cast<DWORD>(std::size(flag))) != 0 &&
                   flag[0] != L'0') ||
            (GetEnvironmentVariableW(L"HOVERDOCK_PROFILE", flag, static_cast<DWORD>(std::size(flag))) != 0 &&
                flag[0] != L'0');
    }();
    auto qsOpenMark = [&](const wchar_t* step) {
        if (!logQsOpen) {
            return;
        }
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const double stepMs =
            (now.QuadPart - prev.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
        const double totalMs =
            (now.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
        wchar_t line[192]{};
        swprintf_s(line, L"QsOpen %-28s step=%6.2fms total=%6.2fms", step, stepMs, totalMs);
        Log(line);
        prev = now;
    };

    HideHoverLabel();
    qsOpenMark(L"HideHoverLabel");
    // First paint must not block on tray WLAN/COM/DDC or a QS cache refill.
    // Brightness DDC stays on its worker; network/audio/power fill is kicked
    // after Present from RefreshQuickSettingsCache / PaintOverflowPopup.
    RefreshBrightnessAsync();
    qsOpenMark(L"RefreshBrightnessAsync");
    m_qsPage = QuickSettingsPage::Home;
    m_qsReturn = QuickSettingsPage::Home;
    m_overflowVisibility = VisibilityState::Visible;

    bool presented = false;
    if (TryPresentOverflowFromCache()) {
        qsOpenMark(L"TryPresentOverflowFromCache");
        presented = true;
        // Cached pixels without a hit map: Settings cog / tiles would silently
        // ignore clicks. Rebuild once (warm glass) rather than leave hits empty.
        if (m_overflowHits.empty()) {
            RebuildOverflowPopup();
            qsOpenMark(L"RebuildOverflowPopup-emptyHits");
            presented = m_overflowWindow != nullptr && !m_overflowPresentBits.empty();
        }
        // Cached Home pixels are already on-screen. Do not QueueOverflowPaint -
        // a full rebuild is still ~100ms even with warm glass and would hitch
        // the cursor one message later. Live meters/temps/network refresh via
        // the usual async workers + PaintOverflowLiveFast.
        if (presented) {
            ArmOverflowLiveWorkers();
            qsOpenMark(L"ArmOverflowLiveWorkers");
            // The kept Home frame may show a stale Bluetooth / Battery status (snapshots
            // that land while QS is hidden are not painted). One rect present.
            static_cast<void>(ApplyQuickSettingsBatteries(m_qsCache));
            if (m_qsBtStatusValid || m_qsBatteryStatusValid) {
                m_qsBtStatusDirty = m_qsBtStatusValid;
                m_qsBatteryStatusDirty = m_qsBatteryStatusValid;
                PaintOverflowLiveFast();
                qsOpenMark(L"BluetoothStatusLiveFast");
            }
        }
    } else {
        RebuildOverflowPopup();
        qsOpenMark(L"RebuildOverflowPopup");
        presented = m_overflowWindow != nullptr && !m_overflowPresentBits.empty();
        // PaintOverflowPopup already PresentOverflowLayer'd - no second ULW.
    }

    if (!presented) {
        m_overflowVisibility = VisibilityState::Hidden;
        qsOpenMark(L"abort-no-present");
        return;
    }
    InstallOverflowDismissHook();
    qsOpenMark(L"InstallOverflowDismissHook");
    // Fresh tray icons for the Tray tile/page (worker; no flyout needed).
    RequestTrayIconsAsync();
    // Soft refresh for radio/ready; periodic CollectPaired only while on BT page.
    m_bluetooth.RequestRefresh(false);
    qsOpenMark(L"BluetoothRequestRefresh");
    if (m_visibility == VisibilityState::Visible) {
        RefreshTray(false);
        StartTrayTimer();
    }
    qsOpenMark(L"BeginOverflowShow-done");
}

void DockApp::ArmOverflowLiveWorkers() noexcept {
    if (m_overflowWindow == nullptr) {
        return;
    }
    SyncQuickSettingsCapturePolicy(IsOverflowOpen(), m_qsPage, m_config.HandsFree());
    const ULONGLONG now = GetTickCount64();
    if (m_qsCache.stampNetwork == 0 || now - m_qsCache.stampNetwork >= 2500ULL ||
        m_qsCache.stampNight == 0 || now - m_qsCache.stampNight >= 8000ULL) {
        RequestQuickSettingsCacheAsync(m_overflowWindow, kQsCacheResultMessage, m_qsPage);
    }
    if (m_qsPage == QuickSettingsPage::Power) {
        SetTimer(m_overflowWindow, kEnergySampleTimerId, 2000, nullptr);
        RequestEnergyAppsAsync(m_overflowWindow, kQsEnergyResultMessage);
    } else {
        KillTimer(m_overflowWindow, kEnergySampleTimerId);
    }
    if (m_qsPage == QuickSettingsPage::Home) {
        SetTimer(m_overflowWindow, kQsTempsTimerId, 500, nullptr);
        RequestQuickSettingsTemps(m_overflowWindow, kQsTempsResultMessage);
    } else {
        KillTimer(m_overflowWindow, kQsTempsTimerId);
    }
    const bool fastMeter = m_qsPage == QuickSettingsPage::Home ||
        m_qsPage == QuickSettingsPage::Microphone;
    SetTimer(m_overflowWindow, kQsLiveTimerId, fastMeter ? 40U : 500U, nullptr);
    EnsureQuickSettingsCaptureAsync();
    SyncBatteryWorkerVisibility();
}

bool DockApp::TryPresentOverflowFromCache() noexcept {
    if (m_overflowWindow == nullptr || m_overflowPresentBits.empty() ||
        m_overflowPresentSize.cx <= 0 || m_overflowPresentSize.cy <= 0 ||
        m_overflowSize.cx != m_overflowPresentSize.cx ||
        m_overflowSize.cy != m_overflowPresentSize.cy) {
        return false;
    }
    POINT origin{};
    LONG caret = m_overflowCaretX;
    if (!OverflowScreenOrigin(origin, caret)) {
        return false;
    }
    m_overflowCaretX = caret;
    PresentOverflowLayer();
    return true;
}

void DockApp::DestroyOverflowPopup() noexcept {
    ReleaseLayerPresentDib(m_overflowLayerDib);
    BeginOverflowHide(false);
    m_overflowPaintQueued = false;
    m_overflowIcons.clear();
    m_overflowIconsLoaded = false;
    m_overflowHits.clear();
    InvalidateOverflowGlass();
    DestroyOverflowFonts();
    if (m_overflowWindow != nullptr) {
        DestroyWindow(m_overflowWindow);
        m_overflowWindow = nullptr;
    }
}

bool DockApp::IsDockSettingsOpen() const noexcept {
    return m_settingsWindow != nullptr && IsWindowVisible(m_settingsWindow) != FALSE;
}

bool DockApp::IsCursorOverSettings(POINT cursor) const noexcept {
    if (!IsDockSettingsOpen()) {
        return false;
    }
    RECT bounds{};
    GetWindowRect(m_settingsWindow, &bounds);
    return IsInside(bounds, cursor.x, cursor.y);
}

void DockApp::StartUpdateTimer(UINT delayMs) noexcept {
    if (m_window != nullptr) {
        SetTimer(m_window, kUpdateTimerId, delayMs, nullptr);
    }
}

void DockApp::StopUpdateTimer() noexcept {
    if (m_window != nullptr) {
        KillTimer(m_window, kUpdateTimerId);
    }
}

void DockApp::SetUpdateStatus(const std::wstring& status) {
    m_updateStatus = status;
    Log(L"Update: " + status);
    if (IsDockSettingsOpen()) {
        QueueSettingsPaint();
    }
}

std::optional<int> DockApp::HandOffToNewerInstalledCopy() {
    // Local/dev builds report the CMake project version and would otherwise
    // hand off to the installed release on every launch. Set
    // HOVERDOCK_NO_HANDOFF=1 to run them in place.
    wchar_t noHandoff[8]{};
    if (GetEnvironmentVariableW(L"HOVERDOCK_NO_HANDOFF", noHandoff,
            static_cast<DWORD>(std::size(noHandoff))) != 0) {
        return std::nullopt;
    }
    const std::string current = Updater::CurrentVersion();
    const Updater::InstalledCopy installed = Updater::InstalledCopyInfo();
    if (installed.version.empty() || installed.exePath.empty()) {
        return std::nullopt;
    }
    if (!Updater::IsNewerVersion(installed.version, current)) {
        return std::nullopt;
    }
    const std::wstring currentExe = Updater::CurrentExecutablePath();
    if (currentExe.empty() || Updater::IsSamePath(currentExe, installed.exePath)) {
        return std::nullopt;
    }
    if (GetFileAttributesW(installed.exePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return std::nullopt;
    }
    if (!Updater::VerifyAuthenticode(installed.exePath)) {
        return std::nullopt;
    }
    std::wstring lowerPath = installed.exePath;
    std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    const bool trustedPath = lowerPath.find(L"\\programs\\hoverdock\\") != std::wstring::npos ||
        lowerPath.find(L"\\program files\\") != std::wstring::npos ||
        lowerPath.find(L"\\program files (x86)\\") != std::wstring::npos;
    if (!trustedPath) {
        return std::nullopt;
    }
    const std::wstring wideCurrent(current.begin(), current.end());
    const std::wstring wideInstalled(installed.version.begin(), installed.version.end());
    Log(L"Installed v" + wideInstalled + L" is newer than running v" + wideCurrent +
        L"; handing off to " + installed.exePath);
    // Release the single-instance lock first so the new copy does not quit on
    // startup; this process exits right after launching it.
    if (m_singleInstanceMutex != nullptr) {
        CloseHandle(m_singleInstanceMutex);
        m_singleInstanceMutex = nullptr;
    }
    const HINSTANCE launched = ShellExecuteW(nullptr, nullptr, installed.exePath.c_str(),
        nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(launched) > 32) {
        return 0;
    }
    Log(L"Hand-off to the installed copy failed; continuing with this copy.");
    {
        wchar_t mutexName[128] = L"Local\\LiquidGlassDock.SingleInstance";
        const DWORD mutexEnv = GetEnvironmentVariableW(L"HOVERDOCK_INSTANCE_MUTEX", mutexName,
            static_cast<DWORD>(std::size(mutexName)));
        if (mutexEnv == 0 || mutexEnv >= std::size(mutexName)) {
            wcsncpy_s(mutexName, L"Local\\LiquidGlassDock.SingleInstance", _TRUNCATE);
        }
        m_singleInstanceMutex = CreateMutexW(nullptr, TRUE, mutexName);
    }
    if (m_singleInstanceMutex == nullptr) {
        MessageBoxW(nullptr, L"Liquid Glass Dock could not create its single-instance lock.",
            L"Liquid Glass Dock", MB_ICONERROR | MB_OK);
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(m_singleInstanceMutex);
        m_singleInstanceMutex = nullptr;
        return 0;
    }
    return std::nullopt;
}

void DockApp::ReconcileLastUpdate() {
    const std::string current = Updater::CurrentVersion();
    const std::wstring record = m_config.LastInstalledVersion();
    if (record.empty()) {
        return;
    }
    // Version strings are ASCII (digits, dots, 'v', pre-release tags).
    std::string narrow;
    narrow.reserve(record.size());
    for (const wchar_t c : record) {
        narrow.push_back(static_cast<char>(c));
    }
    if (!Updater::IsNewerVersion(narrow, current)) {
        // The recorded install took effect (or is stale history): clear it so
        // a future mismatch is judged on its own retry budget.
        m_config.SetLastInstalledVersion(L"", 0);
        m_config.SetLastInstalledAttempts(0);
        SaveConfigNow();
        return;
    }
    // The recorded install is newer than this binary: the replace did not
    // take effect on this copy. Without a reclaim the 24 h reinstall guard
    // stays silent about it; spend one retry from a small budget so the next
    // check re-offers promptly. The budget (not the cooldown) is what still
    // protects against a systematically stale asset looping forever.
    constexpr int kMaxUpdateRetries = 2;
    const std::wstring wideCurrent(current.begin(), current.end());
    const int attempts = m_config.LastInstalledAttempts();
    if (attempts < kMaxUpdateRetries) {
        m_config.SetLastInstalledAttempts(attempts + 1);
        m_config.SetLastInstalledVersion(record, 0);
        SaveConfigNow();
        m_updateStatus = L"Update v" + record + L" didn't take effect (still v" + wideCurrent +
            L") - retrying...";
        Log(L"Last update to v" + record + L" did not take effect; retry " +
            std::to_wstring(attempts + 1));
        return;
    }
    m_updateStatus = L"Update v" + record + L" was installed but this app still reports v" +
        wideCurrent + L". Run the installer from the release page manually.";
    Log(L"Update to v" + record + L" did not take effect after retries; manual install needed.");
}

void DockApp::CheckForUpdatesAsync(bool manual) {
    if (m_updateInFlight.exchange(true)) {
        if (manual) {
            SetUpdateStatus(L"Already checking for updates...");
        }
        return;
    }
    if (manual) {
        SetUpdateStatus(L"Checking for updates...");
    }
    // Snapshot the reinstall-loop guard on the UI thread (DockConfig is not
    // thread-safe): version + time of the last launched install.
    const std::wstring lastInstalledVersion = m_config.LastInstalledVersion();
    const long long lastInstalledTime = m_config.LastInstalledTime();
    const long long checkTime = static_cast<long long>(std::time(nullptr));
    const HWND replyWindow = m_window;
    std::thread([this, replyWindow, manual, lastInstalledVersion, lastInstalledTime,
        checkTime] {
        auto postReply = [replyWindow](UpdateReply reply) {
            auto* owned = new UpdateReply(std::move(reply));
            if (replyWindow == nullptr ||
                PostMessageW(replyWindow, kUpdateResultMessage, 0,
                    reinterpret_cast<LPARAM>(owned)) == FALSE) {
                delete owned;
            }
        };

        Updater::ReleaseInfo release;
        std::wstring error;
        if (!Updater::FetchLatestRelease(release, error)) {
            UpdateReply reply;
            reply.finished = true;
            if (manual) {
                reply.status = error.empty() ? L"Update check failed."
                                             : L"Update check failed: " + error;
            } else {
                // Quiet background failure: keep the last known status, log only.
                Log(error.empty() ? L"Background update check failed."
                                  : L"Background update check failed: " + error);
                m_updateInFlight.store(false);
                return;
            }
            postReply(std::move(reply));
            return;
        }

        if (!release.hasUpdate) {
            UpdateReply reply;
            reply.finished = true;
            std::string current = Updater::CurrentVersion();
            std::wstring wide(current.begin(), current.end());
            reply.status = L"You are up to date (v" + wide + L").";
            postReply(std::move(reply));
            return;
        }

        // Reinstall-loop guard: this exact version already had its
        // installer/mover launched recently but the running build still
        // reports an older version, so the install did not take effect
        // (portable vs installed location, locked file, ...). Do not
        // download + reinstall it again; that is the observed infinite loop.
        constexpr long long kReinstallCooldownSeconds = 24LL * 60LL * 60LL;
        const std::string version = release.version;
        const std::wstring wideVersion(version.begin(), version.end());
        if (!wideVersion.empty() && wideVersion == lastInstalledVersion &&
            lastInstalledTime > 0 && checkTime >= lastInstalledTime &&
            checkTime - lastInstalledTime < kReinstallCooldownSeconds) {
            if (manual) {
                UpdateReply reply;
                reply.finished = true;
                std::string current = Updater::CurrentVersion();
                std::wstring wideCurrent(current.begin(), current.end());
                reply.status = L"Update v" + wideVersion +
                    L" was already installed but this app still reports v" + wideCurrent +
                    L". Run the installer from the release page manually.";
                postReply(std::move(reply));
            } else {
                Log(L"Background update check skipped: v" + wideVersion +
                    L" was installed recently but did not take effect.");
                m_updateInFlight.store(false);
            }
            return;
        }

        // An update is available: automatically download and stage the install.
        // The UI thread performs the final launch + exit so file locks are clean.
        {
            UpdateReply downloading;
            downloading.finished = false;
            downloading.status = L"Downloading update v" + wideVersion + L"...";
            postReply(downloading);
        }

        // Installed copies update via the Setup installer; portable copies
        // self-replace in place (see Updater::SelectAssetUrls).
        std::string url;
        bool isSetup = true;
        Updater::SelectAssetUrls(release, url, isSetup);
        if (url.empty()) {
            UpdateReply reply;
            reply.finished = true;
            reply.status = L"Release has no downloadable .exe asset.";
            postReply(std::move(reply));
            return;
        }
        std::wstring dest = Updater::DefaultDownloadPath(version, isSetup);
        bool downloaded = Updater::DownloadFile(url, dest, error);
        if (!downloaded && isSetup && !release.exeUrl.empty()) {
            // The fallback feed synthesizes conventional asset names; if the
            // Setup name drifts (or the installer asset is missing), retry the
            // portable Dock.exe before surfacing a download failure.
            error.clear();
            url = release.exeUrl;
            isSetup = false;
            dest = Updater::DefaultDownloadPath(version, isSetup);
            downloaded = Updater::DownloadFile(url, dest, error);
        }
        if (!downloaded) {
            UpdateReply reply;
            reply.finished = true;
            reply.status = error.empty() ? L"Update download failed."
                                         : L"Update download failed: " + error;
            postReply(std::move(reply));
            return;
        }

        UpdateReply ready;
        ready.finished = false;
        ready.readyToInstall = true;
        ready.isSetup = isSetup;
        ready.path = dest;
        ready.version = version;
        ready.status = L"Installing update v" + wideVersion + L"...";
        postReply(std::move(ready));
    }).detach();
}

void DockApp::ApplyUpdateResult(const UpdateReply& reply) {
    if (!reply.status.empty()) {
        SetUpdateStatus(reply.status);
    }
    if (reply.readyToInstall) {
        if (m_updateInstalling.exchange(true)) {
            m_updateInFlight.store(false);
            return;
        }
        // Defensive: a stale queued reply must never reinstall the running
        // (or an older) version over a newer build.
        if (!Updater::IsNewerVersion(reply.version, Updater::CurrentVersion())) {
            m_updateInstalling.store(false);
            m_updateInFlight.store(false);
            std::string current = Updater::CurrentVersion();
            std::wstring wide(current.begin(), current.end());
            SetUpdateStatus(L"You are up to date (v" + wide + L").");
            return;
        }
        const std::wstring prevInstalledVersion = m_config.LastInstalledVersion();
        const long long prevInstalledTime = m_config.LastInstalledTime();
        const int prevInstalledAttempts = m_config.LastInstalledAttempts();
        std::wstring wide(reply.version.begin(), reply.version.end());
        // Record the install synchronously before spawning the updater so
        // dock.ini (including any saved API keys) is atomically flushed and
        // closed before the installer or portable mover runs.
        if (prevInstalledVersion != wide) {
            m_config.SetLastInstalledAttempts(0);
        }
        m_config.SetLastInstalledVersion(
            wide, static_cast<long long>(std::time(nullptr)));
        SaveConfigNow();

        bool launched = false;
        if (reply.isSetup) {
            launched = Updater::LaunchInstallerAndExit(reply.path);
        } else {
            launched = Updater::StagePortableUpdateAndRestart(reply.path);
        }
        if (launched) {
            SetUpdateStatus(L"Restarting into v" + wide + L"...");
            Log(L"Update installer launched; exiting for replace.");
            // Stop fan control and any elevated Dock.exe --cpu-sensor sibling so
            // no second instance keeps Dock.exe mapped when Setup / mover runs.
            ShutdownFanControl();
            ShutdownPeripheralBattery();
            static_cast<void>(RequestCpuSensorShutdown(2500));
            // Give the status paint a beat, then exit cleanly so the
            // installer / mover can replace Dock.exe and reopen the build.
            if (m_window != nullptr) {
                PostMessageW(m_window, WM_CLOSE, 0, 0);
            }
            return;
        }
        m_config.SetLastInstalledVersion(prevInstalledVersion, prevInstalledTime);
        m_config.SetLastInstalledAttempts(prevInstalledAttempts);
        SaveConfigNow();
        m_updateInstalling.store(false);
        m_updateInFlight.store(false);
        SetUpdateStatus(L"Update install did not start. Try again.");
        return;
    }
    if (reply.finished) {
        m_updateInFlight.store(false);
    }
}

LRESULT CALLBACK DockApp::DockSettingsProcedure(HWND window, UINT message, WPARAM wParam,
    LPARAM lParam) {
    DockApp* app = nullptr;
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<DockApp*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    } else {
        app = reinterpret_cast<DockApp*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    }

    switch (message) {
    case WM_DESTROY:
        if (app != nullptr && app->m_settingsWindow == window) {
            app->m_settingsWindow = nullptr;
            app->m_settingsHits.clear();
            app->m_settingsHover = -1;
            app->m_settingsPaintQueued = false;
            app->m_settingsHoverPaintOnly = false;
            app->m_frostSliderDragging = false;
            app->m_revealSliderDragging = false;
            std::vector<uint8_t>().swap(app->m_settingsBaseBits);
            std::vector<uint8_t>().swap(app->m_settingsPresentBits);
            std::vector<uint8_t>().swap(app->m_settingsContentScratch);
            app->m_settingsPresentSize = {};
            app->InvalidateSettingsGlass();
            app->ReleaseLayerPresentDib(app->m_settingsLayerDib);
        }
        return 0;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_LBUTTONDOWN: {
        if (app == nullptr) {
            break;
        }
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const int downHit = app->SettingsHitIndex(point);
        if (downHit >= 0 && static_cast<size_t>(downHit) < app->m_settingsHits.size()) {
            const SettingsHitKind downKind = app->m_settingsHits[static_cast<size_t>(downHit)].kind;
            if (downKind == SettingsHitKind::Frost) {
                SetCapture(window);
                app->m_frostSliderDragging = true;
                app->ApplyFrostSliderAt(point.x);
                return 0;
            }
            if (downKind == SettingsHitKind::RevealSpeed) {
                SetCapture(window);
                app->m_revealSliderDragging = true;
                app->ApplyRevealSliderAt(point.x);
                return 0;
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (app == nullptr) {
            break;
        }
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (app->m_frostSliderDragging) {
            app->ApplyFrostSliderAt(point.x);
            return 0;
        }
        if (app->m_revealSliderDragging) {
            app->ApplyRevealSliderAt(point.x);
            return 0;
        }
        const int hover = app->SettingsHitIndex(point);
        if (hover != app->m_settingsHover) {
            app->m_settingsHover = hover;
            app->QueueSettingsPaint(true);
        }
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
        TrackMouseEvent(&track);
        return 0;
    }

    case WM_LBUTTONUP:
    case WM_RBUTTONUP: {
        if (app == nullptr) {
            break;
        }
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (app->m_frostSliderDragging) {
            app->m_frostSliderDragging = false;
            ReleaseCapture();
            app->ApplyFrostSliderAt(point.x);
            app->ScheduleConfigSave();
            return 0;
        }
        if (app->m_revealSliderDragging) {
            app->m_revealSliderDragging = false;
            ReleaseCapture();
            app->ApplyRevealSliderAt(point.x);
            app->ScheduleConfigSave();
            return 0;
        }
        const int hit = app->SettingsHitIndex(point);
        if (hit >= 0 && static_cast<size_t>(hit) < app->m_settingsHits.size()) {
            // Sliders are handled via drag above; ignore click toggles.
            const SettingsHitKind hitKind = app->m_settingsHits[static_cast<size_t>(hit)].kind;
            if (hitKind == SettingsHitKind::Frost || hitKind == SettingsHitKind::RevealSpeed) {
                return 0;
            }
            app->HandleSettingsClick(app->m_settingsHits[static_cast<size_t>(hit)], message);
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (app != nullptr &&
            (app->m_frostSliderDragging || app->m_revealSliderDragging)) {
            app->m_frostSliderDragging = false;
            app->m_revealSliderDragging = false;
            app->ScheduleConfigSave();
        }
        return 0;

    case WM_MOUSELEAVE:
        if (app != nullptr && app->m_settingsHover >= 0) {
            app->m_settingsHover = -1;
            app->QueueSettingsPaint(true);
        }
        return 0;

    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void DockApp::RefreshSettingsControls() {
    // State lives in m_config / m_updateStatus; the glass panel reads it at
    // paint time, so a refresh is just a repaint when open.
    if (IsDockSettingsOpen()) {
        QueueSettingsPaint();
    }
}

int DockApp::SettingsHitIndex(POINT point) const noexcept {
    for (size_t index = 0; index < m_settingsHits.size(); ++index) {
        if (IsInside(m_settingsHits[index].bounds, point.x, point.y)) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

bool DockApp::SettingsScreenOrigin(POINT& origin) const noexcept {
    if (m_window == nullptr || m_settingsSize.cx <= 0 || m_settingsSize.cy <= 0) {
        return false;
    }
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
    const LONG gap = std::max(8L, std::lround(10.0F * scale));
    const LONG margin = std::max(8L, std::lround(8.0F * scale));
    if (IsOverflowOpen()) {
        RECT quick{};
        GetWindowRect(m_overflowWindow, &quick);
        const LONG width = m_settingsSize.cx;
        const LONG height = m_settingsSize.cy;
        LONG x = quick.right + gap;
        LONG y = quick.top;
        // Prefer the right side; fall back to the left when there is no room.
        if (x + width > m_hostBounds.right - margin &&
            quick.left - gap - width >= m_hostBounds.left + margin) {
            x = quick.left - gap - width;
        }
        const LONG minX = m_hostBounds.left + margin;
        const LONG maxX = m_hostBounds.right - width - margin;
        if (maxX >= minX) {
            x = std::clamp(x, minX, maxX);
        } else {
            x = minX;
        }
        const LONG minY = m_hostBounds.top + margin;
        const LONG maxY = m_hostBounds.bottom - height - margin;
        if (maxY >= minY) {
            y = std::clamp(y, minY, maxY);
        } else {
            y = minY;
        }
        origin = {x, y};
        return true;
    }
    // Fallback when Quick Settings is closed: center above the dock.
    const LONG width = m_settingsSize.cx;
    const LONG height = m_settingsSize.cy;
    const LONG shadowMargin = DockShadowMarginPx(scale);
    const LONG popupMargin = std::max(1L, std::lround(DOCK_SHADOW_MARGIN_PT * scale));
    const LONG dockCenter = m_windowX + static_cast<LONG>(m_dockWidth) / 2L;
    LONG x = dockCenter - width / 2L;
    LONG y = m_currentY + shadowMargin - gap - height + popupMargin;
    const LONG minX = m_hostBounds.left + margin;
    const LONG maxX = m_hostBounds.right - width - margin;
    if (maxX >= minX) {
        x = std::clamp(x, minX, maxX);
    } else {
        x = minX;
    }
    y = std::max(m_hostBounds.top + margin, y);
    origin = {x, y};
    return true;
}

void DockApp::InvalidateSettingsGlass() noexcept {
    std::vector<uint8_t>().swap(m_settingsGlass);
    m_settingsGlassCcHash = 0;
    m_settingsGlassSize = {};
    m_settingsGlassOrigin = {};
    m_settingsGlassFrost = -1.0F;
}

bool DockApp::SettingsGlassValid(POINT origin) const noexcept {
    return !m_settingsGlass.empty() && m_settingsGlassSize.cx == m_settingsSize.cx &&
        m_settingsGlassSize.cy == m_settingsSize.cy && m_settingsGlassOrigin.x == origin.x &&
        m_settingsGlassOrigin.y == origin.y &&
        m_settingsGlass.size() ==
            static_cast<size_t>(m_settingsSize.cx) * static_cast<size_t>(m_settingsSize.cy) * 4U &&
        std::abs(m_settingsGlassFrost - m_config.FrostAmount()) < 0.001F;
}

void DockApp::QueueSettingsPaint(bool hoverOnly) {
    // Coalesce rapid hover transitions into a single repaint, mirroring the
    // Quick Settings popup path. Hover moves only need the cheap base-copy +
    // highlight overlay; full repaints rebuild the cached base frame.
    if (m_settingsWindow == nullptr) {
        return;
    }
    if (!hoverOnly) {
        m_settingsHoverPaintOnly = false;
    } else if (!m_settingsPaintQueued) {
        m_settingsHoverPaintOnly = true;
    }
    if (m_settingsPaintQueued) {
        return;
    }
    m_settingsPaintQueued = true;
    PostMessageW(m_window, kSettingsPaintMessage, 0, 0);
}

void DockApp::ApplySettingsHoverHighlight(uint8_t* pixels, int width, int height,
    const SettingsHit& hit) const {
    if (pixels == nullptr || width <= 0 || height <= 0) {
        return;
    }
    const bool macosCc = m_config.MacosControlCentreGlass();
    const uint8_t inkR = macosCc ? DOCK_CHROME_INK_R : DOCK_INK_R;
    const uint8_t inkG = macosCc ? DOCK_CHROME_INK_G : DOCK_INK_G;
    const uint8_t inkB = macosCc ? DOCK_CHROME_INK_B : DOCK_INK_B;
    switch (hit.kind) {
    case SettingsHitKind::Close: {
        if (macosCc) {
            const float h = static_cast<float>(hit.bounds.bottom - hit.bounds.top);
            const float radius = (std::max)(1.0F, 0.5F * h - 1.0F);
            const float cx = 0.5F * static_cast<float>(hit.bounds.left + hit.bounds.right);
            const float cy = 0.5F * static_cast<float>(hit.bounds.top + hit.bounds.bottom);
            FillPillColorPremul(pixels, width, height, cx, cx, cy, radius, 0.12F, inkB, inkG, inkR);
        } else {
            // Squircle behind the X, centered on the glyph rather than the wide hit.
            const UINT dpi = HostDpi();
            const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
            const float closeExtent = static_cast<float>(std::max(22L, std::lround(24.0F * scale)));
            const float cx = static_cast<float>(hit.bounds.right) - closeExtent * 0.5F - 4.0F;
            const float cy = 0.5F * static_cast<float>(hit.bounds.top + hit.bounds.bottom);
            const LONG side = std::max(8L, std::lround(closeExtent * 1.24F));
            const LONG left = std::lround(cx) - side / 2L;
            const LONG top = std::lround(cy) - side / 2L;
            const RECT bubble{left, top, left + side, top + side};
            FillSquircleColorPremul(pixels, width, height, bubble, static_cast<float>(side) * 0.5F,
                0.55F, inkB, inkG, inkR);
        }
        break;
    }
    case SettingsHitKind::CheckNow: {
        // Capsule modules: wash in the exact pill (round caps), inset 1px.
        // A squircle of the same radius bulged past the rounded ends.
        const float h = static_cast<float>(hit.bounds.bottom - hit.bounds.top);
        const float radius = (std::max)(1.0F, 0.5F * h - 1.0F);
        FillPillColorPremul(pixels, width, height, static_cast<float>(hit.bounds.left) + 0.5F * h,
            static_cast<float>(hit.bounds.right) - 0.5F * h,
            0.5F * static_cast<float>(hit.bounds.top + hit.bounds.bottom),
            radius, 0.10F, inkB, inkG, inkR);
        break;
    }
    case SettingsHitKind::RevealSpeedOverride: {
        const float scale = static_cast<float>(HostDpi() == 0 ? 96U : HostDpi()) / 96.0F;
        FillSquircleColorPremul(pixels, width, height, hit.bounds,
            ContentSquircleRadius(hit.bounds, scale), macosCc ? 0.12F : 0.09F, inkB, inkG, inkR);
        break;
    }
    case SettingsHitKind::Startup:
    case SettingsHitKind::Updates:
    case SettingsHitKind::MacosLiquidGlass:
    case SettingsHitKind::MacosControlCentreGlass:
    case SettingsHitKind::RimLight:
    case SettingsHitKind::Lensing:
    case SettingsHitKind::Dispersion:
    case SettingsHitKind::Specular:
    case SettingsHitKind::DropShadow:
    case SettingsHitKind::DepthShade:
    case SettingsHitKind::HandsFree:
    case SettingsHitKind::WindowPreviews:
    case SettingsHitKind::ScreenshotHotkey:
    case SettingsHitKind::LightPanels:
    case SettingsHitKind::AiApiKey:
    case SettingsHitKind::AiModel: {
        // Rows sit inside a group module: wash an inset chip so module corners stay clean.
        const float scale = static_cast<float>(HostDpi() == 0 ? 96U : HostDpi()) / 96.0F;
        const LONG insetX = std::lround(6.0F * scale);
        const LONG insetY = std::lround(3.0F * scale);
        const RECT chip{hit.bounds.left + insetX, hit.bounds.top + insetY, hit.bounds.right - insetX,
            hit.bounds.bottom - insetY};
        const float h = static_cast<float>(chip.bottom - chip.top);
        FillSquircleColorPremul(pixels, width, height, chip, std::min(h * 0.5F, 16.0F * scale),
            macosCc ? 0.10F : 0.09F, inkB, inkG, inkR);
        break;
    }
    case SettingsHitKind::Frost:
    case SettingsHitKind::RevealSpeed:
        break;
    case SettingsHitKind::None:
        break;
    }
}

void DockApp::PaintSettingsHoverFast() {
    POINT origin{};
    if (m_settingsBaseBits.empty() || m_settingsWindow == nullptr ||
        m_settingsPresentSize.cx <= 0 || m_settingsPresentSize.cy <= 0 ||
        m_settingsPresentSize.cx != m_settingsSize.cx ||
        m_settingsPresentSize.cy != m_settingsSize.cy ||
        !SettingsScreenOrigin(origin) || !SettingsGlassValid(origin)) {
        PaintSettingsPopup();
        return;
    }
    const int width = SaturatedInt(m_settingsPresentSize.cx);
    const int height = SaturatedInt(m_settingsPresentSize.cy);
    m_settingsPresentSize = m_settingsSize;
    if (m_settingsPresentBits.size() != m_settingsBaseBits.size()) {
        m_settingsPresentBits = m_settingsBaseBits;
        m_settingsHoverDirtyValid = false;
    }

    auto restoreRect = [&](const RECT& rect) {
        const LONG left = (std::max)(0L, rect.left);
        const LONG top = (std::max)(0L, rect.top);
        const LONG right = (std::min)(static_cast<LONG>(width), rect.right);
        const LONG bottom = (std::min)(static_cast<LONG>(height), rect.bottom);
        if (right <= left || bottom <= top) {
            return;
        }
        const size_t rowBytes = static_cast<size_t>(right - left) * 4U;
        for (LONG y = top; y < bottom; ++y) {
            const size_t offset =
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(left)) * 4U;
            std::memcpy(m_settingsPresentBits.data() + offset, m_settingsBaseBits.data() + offset,
                rowBytes);
        }
    };

    RECT dirty{};
    bool haveDirty = false;
    if (m_settingsHoverDirtyValid) {
        // Undo previous highlight from base (not full-panel memcpy).
        RECT prev = m_settingsHoverDirty;
        prev.left = (std::max)(0L, prev.left - 8);
        prev.top = (std::max)(0L, prev.top - 8);
        prev.right = (std::min)(static_cast<LONG>(width), prev.right + 8);
        prev.bottom = (std::min)(static_cast<LONG>(height), prev.bottom + 8);
        restoreRect(prev);
        dirty = prev;
        haveDirty = true;
    }

    if (m_settingsHover >= 0 && static_cast<size_t>(m_settingsHover) < m_settingsHits.size()) {
        const RECT& hit = m_settingsHits[static_cast<size_t>(m_settingsHover)].bounds;
        ApplySettingsHoverHighlight(m_settingsPresentBits.data(), width, height,
            m_settingsHits[static_cast<size_t>(m_settingsHover)]);
        RECT next = hit;
        next.left = (std::max)(0L, next.left - 8);
        next.top = (std::max)(0L, next.top - 8);
        next.right = (std::min)(static_cast<LONG>(width), next.right + 8);
        next.bottom = (std::min)(static_cast<LONG>(height), next.bottom + 8);
        if (!haveDirty) {
            dirty = next;
            haveDirty = true;
        } else {
            dirty.left = (std::min)(dirty.left, next.left);
            dirty.top = (std::min)(dirty.top, next.top);
            dirty.right = (std::max)(dirty.right, next.right);
            dirty.bottom = (std::max)(dirty.bottom, next.bottom);
        }
        m_settingsHoverDirty = hit;
        m_settingsHoverDirtyValid = true;
    } else {
        m_settingsHoverDirtyValid = false;
    }

    // PresentLayeredBits still uploads the full DIB to the pooled bitmap; dirty
    // only shrinks the UpdateLayeredWindowIndirect composition region.
    if (!PresentLayeredBits(m_settingsWindow, origin, m_settingsPresentSize.cx,
            m_settingsPresentSize.cy, m_settingsPresentBits.data(), m_settingsPresentBits.size(),
            m_settingsLayerDib, haveDirty ? &dirty : nullptr, true)) {
        return;
    }
    if (!IsWindowVisible(m_settingsWindow)) {
        ShowWindow(m_settingsWindow, SW_SHOWNA);
    }
}

void DockApp::RebuildSettingsPopup() {
    m_settingsHover = -1;
    m_settingsHoverPaintOnly = false;
    std::vector<uint8_t>().swap(m_settingsBaseBits);
    std::vector<uint8_t>().swap(m_settingsPresentBits);
    m_settingsPresentSize = {};
    InvalidateSettingsGlass();
    PaintSettingsPopup();
}


UINT DockApp::PackPopupGlassFxFlags(bool dockFace, bool popupShadow, bool allowCc) const noexcept
{
    // Same packing as the dock frame (frost<<16 | halo<<8 | fx), plus PANEL so
    // GlassPS fills the plate without the dock shadow margin. Halo slots stay 0
    // (no icons on the menu plate).
    const float frostAmount = m_config.FrostAmount();
    UINT glassFx = DOCK_FX_PANEL | DOCK_FX_TINT;
    if (dockFace) {
        glassFx |= DOCK_FX_DOCK_FACE;
    }
    if (m_config.RimLight()) {
        glassFx |= DOCK_FX_RIM;
    }
    if (m_config.Lensing()) {
        glassFx |= DOCK_FX_LENS;
    }
    if (m_config.Dispersion()) {
        glassFx |= DOCK_FX_DISPERSION;
    }
    // Dock-face popups gate blur exactly like the dock (Frost > 0); context
    // menus keep the always-on mica stack.
    if (!dockFace || frostAmount > 0.001f) {
        glassFx |= DOCK_FX_BLUR;
    }
    if (m_config.Specular()) {
        glassFx |= DOCK_FX_SPECULAR;
    }
    if (m_config.DropShadow()) {
        glassFx |= DOCK_FX_SHADOW;
    }
    if (m_config.DepthShade()) {
        glassFx |= DOCK_FX_THICKNESS;
    }
    if (popupShadow) {
        glassFx |= DOCK_FX_POPUP_SHADOW;
    }
    constexpr UINT haloSlots = 0u;
    UINT frostByte =
        static_cast<UINT>(std::lround(std::clamp(frostAmount, 0.0f, 1.0f) * 255.0f));
    if (allowCc &&
        ((popupShadow && !m_qsCcShapes.empty()) ||
            (dockFace && !popupShadow && !m_dsCcDescs.empty()) ||
            (!dockFace && !popupShadow && !m_contextCcDescs.empty()))) {
        // Quick Settings / Dock Settings / Context Menu: macOS 26 Control Centre material (own blur/lens stack).
        glassFx |= DOCK_FX_CC;
        if (m_config.MacosControlCentreGlass()) {
            glassFx |= DOCK_FX_CC_LIQUID;
        }
        frostByte = 0;
    }
    return (frostByte << 16) | (haloSlots << 8) | glassFx;
}


bool DockApp::ApplyLivePopupGlass(std::vector<uint8_t>& glassBits, SIZE size,
    std::vector<uint8_t>& cachedGlass, std::vector<uint8_t>& baseBits,
    std::vector<uint8_t>& presentBits, SIZE& presentSize)
{
    const size_t bytes = static_cast<size_t>(size.cx) * static_cast<size_t>(size.cy) * 4U;
    if (glassBits.size() != bytes || cachedGlass.size() != bytes || baseBits.size() != bytes) {
        return false;
    }
    if (std::memcmp(glassBits.data(), cachedGlass.data(), bytes) == 0) {
        // Identical glass bake: skip merge + UpdateLayeredWindow present.
        return false;
    }
    auto* oldGlass = reinterpret_cast<uint32_t*>(cachedGlass.data());
    auto* newGlass = reinterpret_cast<uint32_t*>(glassBits.data());
    auto* base = reinterpret_cast<uint32_t*>(baseBits.data());
    for (size_t i = 0, n = bytes / 4U; i < n; ++i) {
        if (base[i] == oldGlass[i]) {
            base[i] = newGlass[i];
        }
    }
    cachedGlass.swap(glassBits);
    presentBits = baseBits;
    presentSize = size;
    return true;
}

bool DockApp::ApplySettingsLiveGlass(std::vector<uint8_t>& glassBits)
{
    const int width = SaturatedInt(m_settingsSize.cx);
    const int height = SaturatedInt(m_settingsSize.cy);
    const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4U;
    if (width <= 0 || height <= 0 || glassBits.size() != bytes || m_settingsGlass.size() != bytes) {
        return false;
    }
    if (std::memcmp(glassBits.data(), m_settingsGlass.data(), bytes) == 0) {
        return false;
    }
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
    const LONG shadowMargin = std::max(1L, std::lround(DOCK_SHADOW_MARGIN_PT * scale));
    const int contentWidth = width - static_cast<int>(shadowMargin * 2L);
    const int contentHeight = height - static_cast<int>(shadowMargin * 2L);
    if (contentWidth <= 0 || contentHeight <= 0 ||
        m_settingsContentScratch.size() !=
            static_cast<size_t>(contentWidth) * static_cast<size_t>(contentHeight) * 4U) {
        return ApplyLivePopupGlass(glassBits, m_settingsSize, m_settingsGlass, m_settingsBaseBits,
            m_settingsPresentBits, m_settingsPresentSize);
    }
    m_settingsGlass.swap(glassBits);
    m_settingsBaseBits = m_settingsGlass;
    CompositePremul(m_settingsBaseBits.data(), width, height,
        static_cast<int>(shadowMargin), static_cast<int>(shadowMargin),
        m_settingsContentScratch.data(), contentWidth, contentHeight);
    m_settingsPresentBits = m_settingsBaseBits;
    m_settingsPresentSize = m_settingsSize;
    return true;
}

bool DockApp::ApplyOverflowLiveGlass(std::vector<uint8_t>& glassBits)
{
    const int width = SaturatedInt(m_overflowSize.cx);
    const int height = SaturatedInt(m_overflowSize.cy);
    const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4U;
    if (width <= 0 || height <= 0 || glassBits.size() != bytes || m_overflowGlass.size() != bytes) {
        return false;
    }
    if (std::memcmp(glassBits.data(), m_overflowGlass.data(), bytes) == 0) {
        return false;
    }
    const float scale = static_cast<float>(HostDpi()) / 96.0F;
    const LONG shadowMargin = std::max(1L, std::lround(DOCK_SHADOW_MARGIN_PT * scale));
    const int contentWidth = width - static_cast<int>(shadowMargin * 2L);
    const int contentHeight = height - static_cast<int>(shadowMargin * 2L);
    if (contentWidth <= 0 || contentHeight <= 0 ||
        m_qsContentScratch.size() !=
            static_cast<size_t>(contentWidth) * static_cast<size_t>(contentHeight) * 4U) {
        return ApplyLivePopupGlass(glassBits, m_overflowSize, m_overflowGlass, m_overflowBaseBits,
            m_overflowPresentBits, m_overflowPresentSize);
    }
    m_overflowGlass.swap(glassBits);
    m_overflowUnderlayBits = m_overflowGlass;
    CompositePremul(m_overflowUnderlayBits.data(), width, height,
        static_cast<int>(shadowMargin), static_cast<int>(shadowMargin),
        m_qsContentScratch.data(), contentWidth, contentHeight);
    m_overflowBaseBits = m_overflowUnderlayBits;
    PaintQsLiveOverlays(m_overflowBaseBits.data(), width, height, scale);
    if (m_qsPage == QuickSettingsPage::Fans && m_qsFansViewportValid) {
        PaintFansViewportInto(m_overflowBaseBits.data(), width, height, scale, false, -1);
    }
    m_overflowPresentBits = m_overflowBaseBits;
    m_overflowPresentSize = m_overflowSize;
    return true;
}

bool DockApp::ApplyContextLiveGlass(std::vector<uint8_t>& glassBits)
{
    const int width = SaturatedInt(m_contextSize.cx);
    const int height = SaturatedInt(m_contextSize.cy);
    const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4U;
    if (width <= 0 || height <= 0 || glassBits.size() != bytes || m_contextGlass.size() != bytes) {
        return false;
    }
    if (std::memcmp(glassBits.data(), m_contextGlass.data(), bytes) == 0) {
        return false;
    }
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
    const LONG shadowMargin = std::max(1L, std::lround(DOCK_SHADOW_MARGIN_PT * scale));
    const int contentWidth = width - static_cast<int>(shadowMargin * 2L);
    const int contentHeight = height - static_cast<int>(shadowMargin * 2L);
    if (contentWidth <= 0 || contentHeight <= 0 ||
        m_contextContentScratch.size() !=
            static_cast<size_t>(contentWidth) * static_cast<size_t>(contentHeight) * 4U) {
        return ApplyLivePopupGlass(glassBits, m_contextSize, m_contextGlass, m_contextBaseBits,
            m_contextPresentBits, m_contextPresentSize);
    }
    m_contextGlass.swap(glassBits);
    m_contextBaseBits = m_contextGlass;
    CompositePremul(m_contextBaseBits.data(), width, height,
        static_cast<int>(shadowMargin), static_cast<int>(shadowMargin),
        m_contextContentScratch.data(), contentWidth, contentHeight);
    m_contextPresentBits = m_contextBaseBits;
    m_contextPresentSize = m_contextSize;
    return true;
}

bool DockApp::TickLivePopupGlass()
{
    if (!m_rendererInitialized || m_frostSliderDragging) {
        return false;
    }

    const bool settingsOpen = IsDockSettingsOpen();
    const bool overflowOpen = IsOverflowOpen();
    const bool contextOpen = IsContextMenuOpen();
    const bool searchOpen = IsSearchOpen();
    if (!settingsOpen && !overflowOpen && !contextOpen && !searchOpen) {
        if (m_livePopupGlassPending >= 0) {
            m_renderer.CancelLiveGlassPanelBake();
            m_livePopupGlassPending = -1;
        }
        if (!m_liveGlassScratch.empty()) {
            std::vector<uint8_t>().swap(m_liveGlassScratch);
        }
        return false;
    }

    bool didWork = false;

    std::vector<uint8_t>& glass = m_liveGlassScratch;
    int done = -1;
    while (m_renderer.TakeLiveGlassPanelResult(glass, &done)) {
        if (done == 0 && settingsOpen && !m_settingsBaseBits.empty()) {
            POINT origin{};
            if (SettingsScreenOrigin(origin) &&
                glass.size() == m_settingsGlass.size() &&
                m_settingsGlassSize.cx == m_settingsSize.cx &&
                m_settingsGlassSize.cy == m_settingsSize.cy) {
                if (ApplySettingsLiveGlass(glass)) {
                    m_settingsLayerDib.contentValid = false;
                    m_settingsHoverDirtyValid = false;
                    PaintSettingsHoverFast();
                    didWork = true;
                } else if (m_settingsHover >= 0 || m_settingsHoverDirtyValid) {
                    PaintSettingsHoverFast();
                }
            }
        } else if (done == 1 && overflowOpen && m_qsReorderActive) {
            // The drag owns the frame; pick the new backdrop up in its rebuild.
            m_qsReorderPaintPending = true;
        } else if (done == 1 && overflowOpen && !m_overflowBaseBits.empty()) {
            if (glass.size() == m_overflowGlass.size() &&
                m_overflowGlassSize.cx == m_overflowSize.cx &&
                m_overflowGlassSize.cy == m_overflowSize.cy) {
                if (ApplyOverflowLiveGlass(glass)) {
                    m_overflowLayerDib.contentValid = false;
                    m_overflowHoverDirtyValid = false;
                    PaintOverflowHoverFast();
                    didWork = true;
                } else if (m_overflowHover >= 0 || m_overflowHoverDirtyValid) {
                    PaintOverflowHoverFast();
                }
            }
        } else if (done == 3 && searchOpen) {
            ApplySearchLiveGlass(glass);
            didWork = true;
        } else if (done == 2 && contextOpen && !m_contextBaseBits.empty()) {
            if (glass.size() == m_contextGlass.size() &&
                m_contextGlassSize.cx == m_contextSize.cx &&
                m_contextGlassSize.cy == m_contextSize.cy) {
                if (ApplyContextLiveGlass(glass)) {
                    m_contextLayerDib.contentValid = false;
                    m_contextHoverDirtyValid = false;
                    PaintContextHoverFast();
                    didWork = true;
                } else if (m_contextHover >= 0 || m_contextHoverDirtyValid) {
                    PaintContextHoverFast();
                }
            }
        }
    }

    if (!settingsOpen) {
        m_popupGlassDirty[0] = false;
    }
    if (!overflowOpen) {
        m_popupGlassDirty[1] = false;
    }
    if (!contextOpen) {
        m_popupGlassDirty[2] = false;
    }
    if (!searchOpen) {
        m_popupGlassDirty[3] = false;
    }

    const float frostAmount = m_config.FrostAmount();
    // Dock-face popups use the dock's glass alpha curve (same Frost slider).
    const float settingsAlpha = DOCK_GLASS_ALPHA + (1.0f - DOCK_GLASS_ALPHA) * frostAmount;
    const float contextAlpha =
        DOCK_PANEL_GLASS_ALPHA + (1.0f - DOCK_PANEL_GLASS_ALPHA) * frostAmount;
    const float dpiScale = static_cast<float>(HostDpi()) / 96.0F;
    const UINT dockFaceFlags = PackPopupGlassFxFlags(true);
    const UINT contextFlags = PackPopupGlassFxFlags(false);

    const UINT searchFlags = SearchGlassFxFlags();
    for (int target = 0; target < 4; ++target) {
        const UINT fxFlags = target == 1 ? PackPopupGlassFxFlags(true, true)
            : (target == 2 ? contextFlags : (target == 3 ? searchFlags : dockFaceFlags));
        const float glassAlpha = target == 2 ? contextAlpha : (target == 3 ? 1.0F : settingsAlpha);
        POINT origin{};
        LONG width = 0;
        LONG height = 0;
        bool ready = false;
        if (target == 0 && settingsOpen && !m_settingsGlass.empty() && !m_settingsBaseBits.empty()) {
            if (SettingsScreenOrigin(origin) && SettingsGlassValid(origin)) {
                width = m_settingsSize.cx;
                height = m_settingsSize.cy;
                ready = width > 0 && height > 0;
            }
        } else if (target == 1 && overflowOpen && !m_overflowGlass.empty() &&
            !m_overflowBaseBits.empty()) {
            LONG caret = 0;
            if (OverflowScreenOrigin(origin, caret) && OverflowGlassValid(origin)) {
                width = m_overflowSize.cx;
                height = m_overflowSize.cy;
                ready = width > 0 && height > 0;
            }
        } else if (target == 3 && searchOpen) {
            SIZE searchSize{};
            if (SearchGlassLiveReady(origin, searchSize)) {
                width = searchSize.cx;
                height = searchSize.cy;
                ready = width > 0 && height > 0;
            }
        } else if (target == 2 && contextOpen && !m_contextGlass.empty() &&
            !m_contextBaseBits.empty()) {
            if (ContextScreenOrigin(origin) && ContextGlassValid(origin)) {
                width = m_contextSize.cx;
                height = m_contextSize.cy;
                ready = width > 0 && height > 0;
            }
        }
        if (!ready) {
            m_popupGlassDirty[target] = false;
            continue;
        }
        const RECT screenRect{origin.x, origin.y, origin.x + width, origin.y + height};
        if (m_renderer.DesktopRegionChanged(screenRect, target)) {
            m_popupGlassDirty[target] = true;
        }
        if (!m_popupGlassDirty[target]) {
            continue;
        }
        bool unchanged = false;
        m_renderer.SetCcShapes(target == 0 ? m_dsCcDescs
                                           : (target == 1 ? m_qsCcDescs
                                                          : (target == 2 ? m_contextCcDescs
                                                                         : std::vector<Renderer::CcShapeDesc>{})));
        m_renderer.SetPanelCornerRadius(target == 3 ? DockCornerRadiusPx(dpiScale) : 0.0F);
        if (m_renderer.BeginLiveGlassPanelBake(screenRect, static_cast<UINT>(width),
                static_cast<UINT>(height), fxFlags, glassAlpha, dpiScale, m_settingsWindow,
                m_overflowWindow, target == 3 ? m_searchWindow : m_contextWindow,
                target == 3 ? m_searchLightTheme : (target != 2 && m_config.LightPanels()), target, &unchanged)) {
            m_popupGlassDirty[target] = false;
            didWork = true;
        } else if (unchanged) {
            m_popupGlassDirty[target] = false;
        } else {
            didWork = true;
        }
    }
    return didWork;
}

bool DockApp::TryBakePopupGlass(POINT origin, LONG width, LONG height, uint8_t* pixels,
    size_t byteCount, bool dockFace, bool popupShadow, HWND alsoExclude)
{
    if (!m_rendererInitialized || pixels == nullptr || width <= 0 || height <= 0) {
        return false;
    }
    if (byteCount < static_cast<size_t>(width) * static_cast<size_t>(height) * 4U) {
        return false;
    }
    const RECT screenRect{origin.x, origin.y, origin.x + width, origin.y + height};
    const float frostAmount = m_config.FrostAmount();
    const float glassAlpha = dockFace ? DOCK_GLASS_ALPHA + (1.0f - DOCK_GLASS_ALPHA) * frostAmount
                                      : DOCK_PANEL_GLASS_ALPHA +
            (1.0f - DOCK_PANEL_GLASS_ALPHA) * frostAmount;
    const float dpiScale = static_cast<float>(HostDpi()) / 96.0F;
    std::vector<uint8_t> glass;
    // Shapes are consumed at bake start; pick the set for this panel.
    m_renderer.SetCcShapes(popupShadow ? m_qsCcDescs
                                       : (dockFace ? m_dsCcDescs : m_contextCcDescs));
    if (!m_renderer.BakeGlassPanel(screenRect, static_cast<UINT>(width), static_cast<UINT>(height),
            PackPopupGlassFxFlags(dockFace, popupShadow), glassAlpha, dpiScale, m_settingsWindow,
            m_overflowWindow, alsoExclude != nullptr ? alsoExclude : m_contextWindow,
            dockFace && m_config.LightPanels(), glass)) {
        return false;
    }
    if (glass.size() != static_cast<size_t>(width) * static_cast<size_t>(height) * 4U) {
        return false;
    }
    std::memcpy(pixels, glass.data(), glass.size());
    return true;
}

void DockApp::ApplyFrostSliderAt(LONG clientX) {
    const LONG left = m_frostSliderTrack.left;
    const LONG right = m_frostSliderTrack.right;
    const LONG span = std::max(1L, right - left);
    float amount = std::clamp(static_cast<float>(clientX - left) / static_cast<float>(span), 0.0F, 1.0F);
    // Magnetic snap to clear (0), milky plate (0.5), full frost (1).
    constexpr float kFrostSnapThreshold = 0.06F;
    constexpr float kFrostSnaps[3] = {0.0F, 0.5F, 1.0F};
    for (float snap : kFrostSnaps) {
        if (std::abs(amount - snap) < kFrostSnapThreshold) {
            amount = snap;
            break;
        }
    }
    if (std::abs(amount - m_config.FrostAmount()) < 0.001F && !m_frostSliderDragging) {
        return;
    }
    m_config.SetFrostAmount(amount);
    if (m_frostSliderDragging) {
        const ULONGLONG now = GetTickCount64();
        // ~8ms cadence with non-blocking GPU waits (skipIfGpuBusy on busy frames).
        if (now - m_frostSliderLastRenderMs >= 8ULL) {
            m_frostSliderLastRenderMs = now;
            InvalidateSettingsGlass();
            InvalidateOverflowGlass();
            InvalidateContextGlass();
            QueueSettingsPaint();
            QueueOverflowPaint();
            QueueRenderFrame(false);
        } else {
            QueueSettingsPaint();
        }
        return;
    }
    // Slider released: queue full GPU GlassPS bake (do not sync-block click/hook).
    InvalidateSettingsGlass();
    InvalidateOverflowGlass();
    InvalidateContextGlass();
    QueueSettingsPaint();
    if (m_overflowWindow != nullptr && IsWindowVisible(m_overflowWindow)) {
        QueueOverflowPaint();
    }
    QueueRenderFrame();
}

void DockApp::ApplyRevealSliderAt(LONG clientX) {
    const LONG left = m_revealSliderTrack.left;
    const LONG right = m_revealSliderTrack.right;
    const LONG span = std::max(1L, right - left);
    const float fraction = std::clamp(
        static_cast<float>(clientX - left) / static_cast<float>(span), 0.0F, 1.0F);
    const int snappedMs = dockconfig::SnapRevealSliderFractionToMs(fraction);
    if (snappedMs == m_config.RevealDurationMs()) {
        return;
    }
    m_config.SetRevealDurationMs(snappedMs);
    QueueSettingsPaint();
}

void DockApp::HandleSettingsClick(const SettingsHit& hit, UINT message) {
    (void)message;
    switch (hit.kind) {
    case SettingsHitKind::None:
        break;
    case SettingsHitKind::Close:
        CloseDockSettings();
        break;
    case SettingsHitKind::Startup: {
        const bool enabled = !m_config.LaunchAtStartup();
        m_config.SetLaunchAtStartup(enabled);
        if (!Startup::SetEnabled(enabled)) {
            Log(L"Startup registry update failed.");
        }
        ScheduleConfigSave();
        QueueSettingsPaint();
        break;
    }
    case SettingsHitKind::Updates: {
        const bool enabled = !m_config.CheckForUpdates();
        m_config.SetCheckForUpdates(enabled);
        ScheduleConfigSave();
        if (!enabled) {
            std::string current = Updater::CurrentVersion();
            std::wstring wide(current.begin(), current.end());
            SetUpdateStatus(L"Version " + wide + L" - automatic updates off.");
        } else {
            QueueSettingsPaint();
            if (!m_updateInFlight.load()) {
                CheckForUpdatesAsync(false);
            }
        }
        break;
    }
    case SettingsHitKind::MacosLiquidGlass: {
        m_config.SetMacosLiquidGlass(!m_config.MacosLiquidGlass());
        ScheduleConfigSave();
        QueueSettingsPaint();
        QueueRenderFrame();
        break;
    }
    case SettingsHitKind::MacosControlCentreGlass: {
        m_config.SetMacosControlCentreGlass(!m_config.MacosControlCentreGlass());
        ScheduleConfigSave();
        InvalidateSettingsGlass();
        InvalidateOverflowGlass();
        InvalidateContextGlass();
        if (IsOverflowOpen()) {
            PaintOverflowPopup();
        }
        if (IsContextMenuOpen()) {
            PaintContextMenu();
        }
        PaintSettingsPopup();
        break;
    }
    case SettingsHitKind::RimLight: {
        const bool enabled = !m_config.RimLight();
        m_config.SetRimLight(enabled);
        ScheduleConfigSave();
        QueueSettingsPaint();
        QueueRenderFrame();
        break;
    }
    case SettingsHitKind::Lensing: {
        const bool enabled = !m_config.Lensing();
        m_config.SetLensing(enabled);
        ScheduleConfigSave();
        QueueSettingsPaint();
        QueueRenderFrame();
        break;
    }
    case SettingsHitKind::Dispersion: {
        const bool enabled = !m_config.Dispersion();
        m_config.SetDispersion(enabled);
        ScheduleConfigSave();
        QueueSettingsPaint();
        QueueRenderFrame();
        break;
    }
    case SettingsHitKind::Frost:
    case SettingsHitKind::RevealSpeed: {
        // Sliders are updated on drag (DockSettingsProcedure).
        break;
    }
    case SettingsHitKind::RevealSpeedOverride: {
        // Search owns the text entry; post so this click handler returns first.
        PostMessageW(m_window, kOpenSearchEntryMessage,
            static_cast<WPARAM>(SearchMode::RevealSpeedEntry), 0);
        break;
    }
    case SettingsHitKind::Specular: {
        const bool enabled = !m_config.Specular();
        m_config.SetSpecular(enabled);
        ScheduleConfigSave();
        QueueSettingsPaint();
        QueueRenderFrame();
        break;
    }
    case SettingsHitKind::DropShadow: {
        const bool enabled = !m_config.DropShadow();
        m_config.SetDropShadow(enabled);
        ScheduleConfigSave();
        QueueSettingsPaint();
        QueueRenderFrame();
        break;
    }
    case SettingsHitKind::DepthShade: {
        const bool enabled = !m_config.DepthShade();
        m_config.SetDepthShade(enabled);
        ScheduleConfigSave();
        QueueSettingsPaint();
        QueueRenderFrame();
        break;
    }
    case SettingsHitKind::HandsFree: {
        const bool enabled = !m_config.HandsFree();
        m_config.SetHandsFree(enabled);
        ScheduleConfigSave();
        // Non-blocking: only queues a worker job for the 111E change.
        m_bluetooth.SetHandsFree(enabled, true);
        SyncQuickSettingsCapturePolicy(IsOverflowOpen(), m_qsPage, enabled);
        if (IsOverflowOpen() && m_qsPage == QuickSettingsPage::Microphone && enabled) {
            EnsureQuickSettingsCaptureAsync();
        }
        QueueSettingsPaint();
        break;
    }
    case SettingsHitKind::WindowPreviews: {
        m_config.SetWindowPreviews(!m_config.WindowPreviews());
        ScheduleConfigSave();
        HideHoverLabel();
        QueueSettingsPaint();
        break;
    }
    case SettingsHitKind::ScreenshotHotkey: {
        const bool enabled = !m_config.ScreenshotHotkey();
        m_config.SetScreenshotHotkey(enabled);
        ScheduleConfigSave();
        if (enabled) {
            StartScreenshotHotkey();
        } else {
            m_screenshotHotkey.Stop();
        }
        QueueSettingsPaint();
        break;
    }
    case SettingsHitKind::LightPanels: {
        m_config.SetLightPanels(!m_config.LightPanels());
        ScheduleConfigSave();
        InvalidateSettingsGlass();
        InvalidateOverflowGlass();
        QueueSettingsPaint();
        if (IsOverflowOpen()) {
            QueueOverflowPaint();
        }
        break;
    }
    case SettingsHitKind::AiApiKey:
    case SettingsHitKind::AiModel:
        // Search owns the text entry; post so this click handler returns first.
        PostMessageW(m_window, kOpenSearchEntryMessage,
            static_cast<WPARAM>(hit.kind == SettingsHitKind::AiApiKey ? SearchMode::KeyEntry : SearchMode::ModelEntry),
            0);
        break;
    case SettingsHitKind::CheckNow:
        if (!m_updateInFlight.load() && !m_updateInstalling.load()) {
            CheckForUpdatesAsync(true);
        } else {
            SetUpdateStatus(L"Already checking for updates...");
        }
        break;
    }
}

void DockApp::PositionDockSettings() {
    if (m_settingsWindow == nullptr || !IsDockSettingsOpen()) {
        return;
    }
    POINT origin{};
    if (!SettingsScreenOrigin(origin)) {
        return;
    }
    // The cached glass is keyed by origin; a move needs a fresh capture.
    if (m_settingsGlassOrigin.x != origin.x || m_settingsGlassOrigin.y != origin.y) {
        InvalidateSettingsGlass();
        QueueSettingsPaint();
    }
    SetWindowPos(m_settingsWindow, HWND_TOPMOST, SaturatedInt(origin.x), SaturatedInt(origin.y),
        SaturatedInt(m_settingsSize.cx), SaturatedInt(m_settingsSize.cy), SWP_NOACTIVATE);
}

void DockApp::OpenDockSettings() {
    EnsureDeferredBootServicesStarted();
    // The settings panel lives beside Quick Settings: keep the popup open and
    // paint the panel to its right (or left when there is no room).
    HideHoverLabel();
    RebuildSettingsPopup();
    if (m_settingsWindow != nullptr && IsWindow(m_settingsWindow) != FALSE) {
        ShowWindow(m_settingsWindow, SW_SHOWNA);
        PositionDockSettings();
        // Ensure visible even if Present skipped ShowWindow on a cached path.
        if (IsWindowVisible(m_settingsWindow) == FALSE) {
            ShowWindow(m_settingsWindow, SW_SHOWNA);
        }
        Log(L"Dock Settings opened.");
    } else {
        Log(L"Dock Settings open failed (no window).");
    }
}

void DockApp::ToggleDockSettings() {
    if (IsDockSettingsOpen()) {
        CloseDockSettings();
        return;
    }
    // Cog click runs on the overflow UI thread that also services WH_MOUSE_LL.
    // RebuildSettingsPopup / PaintSettingsPopup is a full glass bake (~tens of
    // ms). Defer via the same timer OpenPerfMenus uses so the click handler
    // returns immediately and OpenDockSettings runs on the next WM_TIMER.
    if (m_window != nullptr) {
        SetTimer(m_window, kPerfOpenSettingsTimerId, 1, nullptr);
        return;
    }
    OpenDockSettings();
}

void DockApp::CloseDockSettings() noexcept {
    m_settingsHover = -1;
    m_frostSliderDragging = false;
    m_revealSliderDragging = false;
    if (m_settingsWindow != nullptr) {
        ShowWindow(m_settingsWindow, SW_HIDE);
    }
    std::vector<uint8_t>().swap(m_settingsBaseBits);
    std::vector<uint8_t>().swap(m_settingsPresentBits);
    std::vector<uint8_t>().swap(m_settingsContentScratch);
    std::vector<uint8_t>().swap(m_settingsGlass);
    ReleaseLayerPresentDib(m_settingsLayerDib);
    m_settingsPresentSize = {};
    m_settingsHoverPaintOnly = false;
    InvalidateSettingsGlass();
    TrimIdlePopupMemory();
}

void DockApp::DestroyDockSettings() noexcept {
    CloseDockSettings();
    ReleaseLayerPresentDib(m_settingsLayerDib);
    m_settingsPaintQueued = false;
    m_settingsHits.clear();
    std::vector<uint8_t>().swap(m_settingsBaseBits);
    std::vector<uint8_t>().swap(m_settingsPresentBits);
    std::vector<uint8_t>().swap(m_settingsContentScratch);
    m_settingsPresentSize = {};
    m_settingsHoverPaintOnly = false;
    InvalidateSettingsGlass();
    if (m_settingsWindow != nullptr) {
        DestroyWindow(m_settingsWindow);
        m_settingsWindow = nullptr;
    }
}

void DockApp::PaintSettingsPopup() {
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
    auto P = [&](float pt) { return static_cast<LONG>(std::lround(pt * scale)); };
    const bool macosCc = m_config.MacosControlCentreGlass();
    const LONG shadowMargin = std::max(1L, std::lround(DOCK_SHADOW_MARGIN_PT * scale));
    // macOS 26 Control Centre grid: 291pt of content between 20pt margins, 13pt
    // gutters between modules, every module a separate glass shape.
    const LONG padding = P(20.0F);
    const LONG moduleWidth = P(291.0F);
    const LONG panelWidth = padding * 2L + moduleWidth;
    const LONG radius = std::max(16L, std::lround(DOCK_CORNER_RADIUS_PT * scale));
    const LONG headerHeight = P(34.0F);
    const LONG closeExtent = P(24.0F);
    const LONG gutter = P(13.0F);
    const LONG rowHeight = P(44.0F);
    const LONG frostRowHeight = P(58.0F);
    const LONG revealRowHeight = P(74.0F);
    const LONG buttonHeight = P(44.0F);
    const LONG subHeight = P(15.0F);
    const LONG labelHeight = P(18.0F);
    const LONG switchWidth = P(44.0F);
    const LONG switchHeight = P(24.0F);
    const LONG moduleRadius = P(26.0F);

    // Switch rows live here (above the size math) so the panel always fits
    // exactly the rows it paints - adding a row never clips again.
    struct SettingsRow {
        SettingsHitKind kind;
        const wchar_t* label;
        const wchar_t* sublabel;
        bool slider;
        bool enabled;
        float amount;
        // Opens an editor (chevron) instead of toggling a switch.
        bool link = false;
        // macOS notched pill slider with clickable manual override value chip.
        bool notchedSlider = false;
    };
    const SettingsRow generalRows[] = {
        {SettingsHitKind::Startup, L"Launch at startup", L"Start Hoverdock with Windows", false,
            m_config.LaunchAtStartup(), 0.0F},
        {SettingsHitKind::Updates, L"Check for updates", L"Auto-download and install builds", false,
            m_config.CheckForUpdates(), 0.0F},
        {SettingsHitKind::HandsFree, L"Hands-free (mic) for headsets",
            L"Restore Hands-Free after Bluetooth connect", false, m_config.HandsFree(), 0.0F},
        {SettingsHitKind::WindowPreviews, L"Window previews",
            L"Show live window preview on icon hover", false, m_config.WindowPreviews(), 0.0F},
        {SettingsHitKind::ScreenshotHotkey, L"Print Screen screenshots",
            L"Replace Snipping Tool with PrtScn", false, m_config.ScreenshotHotkey(), 0.0F},
        {SettingsHitKind::RevealSpeed, L"Reveal / hide speed",
            L"0s instant to 1s \u00B7 click value for 0ms\u20132s", false, false,
            dockconfig::RevealDurationMsToSliderFraction(m_config.RevealDurationMs()), false, true},
    };
    const SettingsRow glassRows[] = {
        {SettingsHitKind::MacosLiquidGlass, L"macOS Liquid Glass",
            L"Exact macOS 26 Tahoe dock glass", false, m_config.MacosLiquidGlass(), 0.0F},
        {SettingsHitKind::MacosControlCentreGlass, L"macOS Control Centre",
            L"Exact macOS 26 Tahoe Control Centre glass", false, m_config.MacosControlCentreGlass(), 0.0F},
        {SettingsHitKind::RimLight, L"Rim light", L"Edge glow and caustic on the glass", false,
            m_config.RimLight(), 0.0F},
        {SettingsHitKind::Lensing, L"Lensing", L"Refraction warp through the bevel", false,
            m_config.Lensing(), 0.0F},
        {SettingsHitKind::Dispersion, L"Dispersion", L"Spectral fringe at glass edges", false,
            m_config.Dispersion(), 0.0F},
        {SettingsHitKind::Frost, L"Frost", L"Clear / milky plate / full frost", true, false,
            m_config.FrostAmount()},
        {SettingsHitKind::Specular, L"Speculars", L"Key and fill glints on the surface", false,
            m_config.Specular(), 0.0F},
        {SettingsHitKind::DropShadow, L"Drop shadow", L"Soft contact shade under the dock", false,
            m_config.DropShadow(), 0.0F},
        {SettingsHitKind::DepthShade, L"Depth shade", L"Inner shading at the glass edge", false,
            m_config.DepthShade(), 0.0F},
    };
    const LONG generalCount = static_cast<LONG>(sizeof(generalRows) / sizeof(generalRows[0]));
    const LONG glassCount = static_cast<LONG>(sizeof(glassRows) / sizeof(glassRows[0]));

    // AI search (Ctrl+Enter in Search): rows open a one-line editor in the Search panel.
    std::wstring aiKeySublabel;
    {
        std::wstring groqKey = m_config.GroqApiKey();
        if (m_config.GroqApiKeyFromEnvironment()) {
            aiKeySublabel = L"Using GROQ_API_KEY from the environment";
        } else if (groqKey.empty()) {
            aiKeySublabel = L"Not set \u00B7 click to add one";
        } else {
            aiKeySublabel = L"Saved \u00B7 ends in " + groqKey.substr(groqKey.size() - std::min<size_t>(4, groqKey.size()));
        }
        SecureZeroMemory(groqKey.data(), groqKey.size() * sizeof(wchar_t));
    }
    const std::wstring aiModelSublabel = m_config.AiModel() + L" \u00B7 Ctrl+Enter in Search";
    const SettingsRow aiRows[] = {
        {SettingsHitKind::AiApiKey, L"Groq API key", aiKeySublabel.c_str(), false, false, 0.0F, true},
        {SettingsHitKind::AiModel, L"AI model", aiModelSublabel.c_str(), false, false, 0.0F, true},
    };
    const LONG aiCount = static_cast<LONG>(sizeof(aiRows) / sizeof(aiRows[0]));

    const RECT headerTitleRect{padding, padding, padding + moduleWidth - headerHeight - gutter,
        padding + headerHeight};
    const RECT closeBtnRect{padding + moduleWidth - headerHeight, padding, padding + moduleWidth,
        padding + headerHeight};
    LONG contentY = padding + headerHeight + (macosCc ? gutter : P(10.0F));
    const RECT generalRect{padding, contentY, padding + moduleWidth,
        contentY + rowHeight * (generalCount - 1L) + revealRowHeight};
    contentY = generalRect.bottom + gutter;
    const RECT aiRect{padding, contentY, padding + moduleWidth, contentY + rowHeight * aiCount};
    contentY = aiRect.bottom + gutter;
    const RECT glassRect{padding, contentY, padding + moduleWidth,
        contentY + rowHeight * (glassCount - 1L) + frostRowHeight};
    contentY = glassRect.bottom + gutter;
    const RECT checkRect{padding, contentY, padding + moduleWidth, contentY + buttonHeight};
    const LONG statusTop = checkRect.bottom + gutter;
    const LONG statusCardHeight = subHeight * 2L + P(14.0F);
    const RECT statusRect{padding, statusTop, padding + moduleWidth, statusTop + statusCardHeight};
    const LONG contentHeight = macosCc ? (statusRect.bottom + padding)
                                       : (statusTop + subHeight * 2L + 6L + padding);
    m_settingsSize.cx = panelWidth + shadowMargin * 2L;
    m_settingsSize.cy = contentHeight + shadowMargin * 2L;

    // Glass shapes for the CC bake (window px, matching Quick Settings):
    // legacy mode wraps modules in outer panel shape 0; macOS Control Centre
    // liquid glass floats every module over the feathered blurred backdrop.
    uint64_t ccHash = (1469598103934665603ULL ^ (macosCc ? 1ULL : 0ULL)) * 1099511628211ULL;
    {
        m_dsCcDescs.clear();
        auto addShape = [&](const RECT& bounds, float shapeRadius) {
            Renderer::CcShapeDesc desc;
            desc.cx = 0.5F * static_cast<float>(bounds.left + bounds.right) +
                static_cast<float>(shadowMargin);
            desc.cy = 0.5F * static_cast<float>(bounds.top + bounds.bottom) +
                static_cast<float>(shadowMargin);
            desc.hw = 0.5F * static_cast<float>(bounds.right - bounds.left);
            desc.hh = 0.5F * static_cast<float>(bounds.bottom - bounds.top);
            desc.radius = shapeRadius;
            for (const float value : {desc.cx, desc.cy, desc.hw, desc.hh, desc.radius}) {
                ccHash = (ccHash ^ static_cast<uint64_t>(std::lround(value * 4.0F))) * 1099511628211ULL;
            }
            m_dsCcDescs.push_back(desc);
        };
        if (macosCc) {
            addShape(headerTitleRect, static_cast<float>(headerHeight) * 0.5F);
            addShape(closeBtnRect, static_cast<float>(headerHeight) * 0.5F);
        } else {
            addShape(RECT{0, 0, panelWidth, contentHeight}, 34.0F * scale);
        }
        addShape(generalRect, static_cast<float>(moduleRadius));
        addShape(aiRect, static_cast<float>(moduleRadius));
        addShape(glassRect, static_cast<float>(moduleRadius));
        addShape(checkRect, static_cast<float>(buttonHeight) * 0.5F);
        if (macosCc) {
            addShape(statusRect, static_cast<float>(statusCardHeight) * 0.5F);
        }
    }

    // WM_CLOSE / external destroy can kill the HWND while leaving a dangling
    // m_settingsWindow; without this check OpenDockSettings silently no-ops
    // (create is skipped) and the QS cog appears dead.
    if (m_settingsWindow != nullptr && IsWindow(m_settingsWindow) == FALSE) {
        m_settingsWindow = nullptr;
        m_settingsHits.clear();
        std::vector<uint8_t>().swap(m_settingsBaseBits);
        std::vector<uint8_t>().swap(m_settingsPresentBits);
        std::vector<uint8_t>().swap(m_settingsContentScratch);
        m_settingsPresentSize = {};
        InvalidateSettingsGlass();
        ReleaseLayerPresentDib(m_settingsLayerDib);
    }
    if (m_settingsWindow == nullptr) {
        const wchar_t className[] = L"LiquidGlassDockSettings";
        WNDCLASSEXW windowClass{sizeof(windowClass)};
        windowClass.lpfnWndProc = &DockApp::DockSettingsProcedure;
        windowClass.hInstance = m_instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = className;
        if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            Log(L"Could not register the dock settings window class.");
            return;
        }
        constexpr DWORD extendedStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED |
            WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP;
        m_settingsWindow = CreateWindowExW(extendedStyle, className, L"", WS_POPUP, 0, 0, 1, 1,
            m_window, nullptr, m_instance, this);
        if (m_settingsWindow == nullptr) {
            Log(L"Could not create the dock settings window.");
            return;
        }
        EnsureWindowCapturable(m_settingsWindow);
        ClearPopupLayeredCorners(m_settingsWindow);
    }

    POINT origin{};
    if (!SettingsScreenOrigin(origin)) {
        return;
    }

    const size_t pixelCount =
        static_cast<size_t>(m_settingsSize.cx) * static_cast<size_t>(m_settingsSize.cy);
    const size_t bytes = pixelCount * 4U;
    if (m_settingsGlassCcHash != ccHash) {
        m_settingsGlass.clear();
    }
    if (!SettingsGlassValid(origin)) {
        m_settingsGlass.resize(bytes);
        const bool gpuGlass = TryBakePopupGlass(origin, m_settingsSize.cx, m_settingsSize.cy,
            m_settingsGlass.data(), bytes, true, false, m_searchWindow);
        if (!gpuGlass) {
            HDC screen = GetDC(nullptr);
            if (screen == nullptr) {
                InvalidateSettingsGlass();
                return;
            }
            HDC memory = CreateCompatibleDC(screen);
            if (memory == nullptr) {
                ReleaseDC(nullptr, screen);
                InvalidateSettingsGlass();
                return;
            }
            BITMAPV5HEADER header{};
            header.bV5Size = sizeof(header);
            header.bV5Width = m_settingsSize.cx;
            header.bV5Height = -m_settingsSize.cy;
            header.bV5Planes = 1;
            header.bV5BitCount = 32;
            header.bV5Compression = BI_BITFIELDS;
            header.bV5RedMask = 0x00ff0000U;
            header.bV5GreenMask = 0x0000ff00U;
            header.bV5BlueMask = 0x000000ffU;
            header.bV5AlphaMask = 0xff000000U;
            void* bits = nullptr;
            HBITMAP bitmap = CreateDIBSection(screen, reinterpret_cast<const BITMAPINFO*>(&header),
                DIB_RGB_COLORS, &bits, nullptr, 0);
            if (bitmap == nullptr || bits == nullptr) {
                DeleteDC(memory);
                ReleaseDC(nullptr, screen);
                InvalidateSettingsGlass();
                return;
            }
            HGDIOBJ previousBitmap = SelectObject(memory, bitmap);
            BitBlt(memory, 0, 0, SaturatedInt(m_settingsSize.cx), SaturatedInt(m_settingsSize.cy),
                screen, SaturatedInt(origin.x), SaturatedInt(origin.y), SRCCOPY);
            ReleaseDC(nullptr, screen);
            auto* cpuPixels = static_cast<uint8_t*>(bits);
            // CPU fallback when GlassPS bake is unavailable.
            const float frostAmt = (std::max)(std::clamp(m_config.FrostAmount(), 0.0F, 1.0F),
                DOCK_TEXT_PANEL_FROST_FLOOR);
            const int frostRadius = PopupFrostRadiusPx(frostAmt, scale);
            BoxBlurRgb(cpuPixels, SaturatedInt(m_settingsSize.cx), SaturatedInt(m_settingsSize.cy),
                frostRadius);
            BoxBlurRgb(cpuPixels, SaturatedInt(m_settingsSize.cx), SaturatedInt(m_settingsSize.cy),
                frostRadius);
            BoxBlurRgb(cpuPixels, SaturatedInt(m_settingsSize.cx), SaturatedInt(m_settingsSize.cy),
                frostRadius);

            // Antialiased rounded-rect mask at 2x, then box-downsampled to
            // per-pixel coverage. No caret: this panel docks beside Quick
            // Settings rather than pointing at the dock.
            constexpr LONG kMaskSupersample = 2;
            const LONG maskW = m_settingsSize.cx * kMaskSupersample;
            const LONG maskH = m_settingsSize.cy * kMaskSupersample;
            HDC maskDc = CreateCompatibleDC(memory);
            void* maskBits = nullptr;
            HBITMAP maskBitmap = nullptr;
            if (maskDc != nullptr) {
                BITMAPV5HEADER maskHeader = header;
                maskHeader.bV5Width = maskW;
                maskHeader.bV5Height = -maskH;
                maskBitmap = CreateDIBSection(maskDc,
                    reinterpret_cast<const BITMAPINFO*>(&maskHeader), DIB_RGB_COLORS, &maskBits,
                    nullptr, 0);
            }
            if (maskDc != nullptr && maskBitmap != nullptr && maskBits != nullptr) {
                HGDIOBJ previousMask = SelectObject(maskDc, maskBitmap);
                RECT all{0, 0, maskW, maskH};
                FillRect(maskDc, &all, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                HBRUSH whiteBrush = CreateSolidBrush(RGB(255, 255, 255));
                HPEN whitePen = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
                HGDIOBJ previousBrush = SelectObject(maskDc, whiteBrush);
                HGDIOBJ previousPen = SelectObject(maskDc, whitePen);
                RoundRect(maskDc,
                    SaturatedInt(shadowMargin * kMaskSupersample),
                    SaturatedInt(shadowMargin * kMaskSupersample),
                    SaturatedInt((m_settingsSize.cx - shadowMargin) * kMaskSupersample),
                    SaturatedInt((m_settingsSize.cy - shadowMargin) * kMaskSupersample),
                    SaturatedInt(radius * 2L * kMaskSupersample),
                    SaturatedInt(radius * 2L * kMaskSupersample));
                SelectObject(maskDc, previousPen);
                SelectObject(maskDc, previousBrush);
                DeleteObject(whitePen);
                DeleteObject(whiteBrush);
                auto* mask = static_cast<uint8_t*>(maskBits);
                const LONG glassW = m_settingsSize.cx;
                const LONG glassH = m_settingsSize.cy;
                std::vector<float> coverage(pixelCount);
                const float kMaskSamples =
                    static_cast<float>(kMaskSupersample * kMaskSupersample);
                for (LONG y = 0; y < glassH; ++y) {
                    for (LONG x = 0; x < glassW; ++x) {
                        unsigned covered = 0;
                        for (LONG sampleY = 0; sampleY < kMaskSupersample; ++sampleY) {
                            const size_t maskRow = (static_cast<size_t>(y) * kMaskSupersample +
                                static_cast<size_t>(sampleY)) *
                                static_cast<size_t>(maskW);
                            for (LONG sampleX = 0; sampleX < kMaskSupersample; ++sampleX) {
                                covered += mask[(maskRow +
                                    static_cast<size_t>(x) * kMaskSupersample +
                                    static_cast<size_t>(sampleX)) *
                                    4U];
                            }
                        }
                        coverage[static_cast<size_t>(y) * glassW + x] =
                            static_cast<float>(covered) / (255.0F * kMaskSamples);
                    }
                }
                std::vector<float> blurredCoverage = coverage;
                BoxBlurFloatPlane(blurredCoverage, SaturatedInt(glassW), SaturatedInt(glassH),
                    std::max(1, static_cast<int>(std::lround(2.6F * scale))));
                // Same liquid-glass face as the dock (calibrated tone map + rim).
                ApplyLiquidGlassFace(cpuPixels, SaturatedInt(glassW), SaturatedInt(glassH), coverage,
                    blurredCoverage, m_config.FrostAmount(), true,
                    !macosCc && m_config.LightPanels());
                ApplyPopupOuterShadow(cpuPixels, SaturatedInt(glassW), SaturatedInt(glassH),
                    static_cast<int>(shadowMargin), static_cast<float>(radius), scale);
                SelectObject(maskDc, previousMask);
                DeleteObject(maskBitmap);
                DeleteDC(maskDc);
            }
            std::memcpy(m_settingsGlass.data(), cpuPixels, bytes);
            SelectObject(memory, previousBitmap);
            DeleteObject(bitmap);
            DeleteDC(memory);
        }

        m_settingsGlassSize = m_settingsSize;
        m_settingsGlassOrigin = origin;
        m_settingsGlassFrost = m_config.FrostAmount();
        m_settingsGlassCcHash = ccHash;
    }

    const int width = SaturatedInt(m_settingsSize.cx);
    const int height = SaturatedInt(m_settingsSize.cy);
    m_settingsBaseBits.resize(bytes);
    std::memcpy(m_settingsBaseBits.data(), m_settingsGlass.data(), bytes);
    uint8_t* pixels = m_settingsBaseBits.data();
    const int contentWidth = SaturatedInt(panelWidth);
    const int contentHeightInt = SaturatedInt(contentHeight);
    m_settingsContentScratch.assign(
        static_cast<size_t>(contentWidth) * static_cast<size_t>(contentHeightInt) * 4U, 0);
    uint8_t* content = m_settingsContentScratch.data();

    EnsureOverflowFonts(scale);
    HFONT titleFont = m_overflowTitleFont;
    HFONT labelFont = m_overflowLabelFont;
    HFONT statusFont = m_overflowStatusFont;
    // Hover chrome is applied after a base frame is cached so mouse moves can
    // repaint with PaintSettingsHoverFast (no text / switch redraw, mirroring
    // the Quick Settings and context menu fast paths).
    const int pendingHover = m_settingsHover;
    m_settingsHits.clear();
    auto pushHit = [this](SettingsHitKind kind, RECT bounds, int index = -1) {
        SettingsHit hit;
        hit.kind = kind;
        hit.bounds = bounds;
        hit.index = index;
        m_settingsHits.push_back(hit);
    };

    // Match Quick Settings ink and accent palette: smoked dark liquid glass
    // uses crisp light ink + macOS blue accent; legacy CC uses dark ink + default accent.
    const CcAccents pal = ResolveCcAccents(macosCc);
    const uint8_t inkR = macosCc ? DOCK_CHROME_INK_R : DOCK_INK_R;
    const uint8_t inkG = macosCc ? DOCK_CHROME_INK_G : DOCK_INK_G;
    const uint8_t inkB = macosCc ? DOCK_CHROME_INK_B : DOCK_INK_B;
    SetFlyoutChromeInk(inkR, inkG, inkB);
    g_flyoutTextHalo = false;  // text sits on the CC glass face
    const uint8_t accentR = pal.accentR;
    const uint8_t accentG = pal.accentG;
    const uint8_t accentB = pal.accentB;

    const LONG insetX = P(18.0F);
    if (macosCc) {
        RECT titleBounds{headerTitleRect.left + insetX, headerTitleRect.top,
            headerTitleRect.right - insetX, headerTitleRect.bottom};
        DrawFlyoutText(content, contentWidth, contentHeightInt, titleBounds, titleFont,
            L"Dock Settings", DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, 255);
        DrawFlyoutText(content, contentWidth, contentHeightInt, closeBtnRect, titleFont,
            L"\u00D7", DT_CENTER | DT_VCENTER | DT_SINGLELINE, 255);
        pushHit(SettingsHitKind::Close, closeBtnRect);
    } else {
        const LONG y = padding;
        RECT titleBounds{padding, y, panelWidth - padding - closeExtent - 8, y + headerHeight};
        DrawFlyoutText(content, contentWidth, contentHeightInt, titleBounds, titleFont,
            L"Dock Settings", DT_LEFT | DT_VCENTER | DT_SINGLELINE, 255);
        RECT closeBounds{panelWidth - padding - closeExtent, y + (headerHeight - closeExtent) / 2L,
            panelWidth - padding, y + (headerHeight - closeExtent) / 2L + closeExtent};
        DrawFlyoutText(content, contentWidth, contentHeightInt, closeBounds, titleFont,
            L"\u00D7", DT_CENTER | DT_VCENTER | DT_SINGLELINE, 255);
        pushHit(SettingsHitKind::Close, {closeBounds.left - 6, y, panelWidth - padding + 4,
            y + headerHeight});
    }

    auto drawRows = [&](const RECT& module, const SettingsRow* list, LONG count) {
        LONG rowTop = module.top;
        for (LONG i = 0; i < count; ++i) {
            const SettingsRow& row = list[i];
            const LONG rowH = row.notchedSlider ? revealRowHeight
                : (row.slider ? frostRowHeight : rowHeight);
            const LONG textLeft = module.left + insetX;
            if (row.notchedSlider) {
                const LONG textRight = module.right - insetX;
                const LONG chipW = P(78.0F);
                const RECT chipBounds{textRight - chipW, rowTop + P(5.0F), textRight,
                    rowTop + P(5.0F) + P(20.0F)};
                const RECT labelBounds{textLeft, rowTop + P(6.0F), chipBounds.left - P(6.0F),
                    rowTop + P(6.0F) + labelHeight};
                const RECT subBounds{textLeft, labelBounds.bottom, textRight,
                    labelBounds.bottom + subHeight};
                DrawFlyoutText(content, contentWidth, contentHeightInt, labelBounds, labelFont,
                    row.label, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS, 255);
                FillSquirclePremul(content, contentWidth, contentHeightInt, chipBounds,
                    ContentSquircleRadius(chipBounds, scale), macosCc ? 0.12F : 0.07F);
                const std::wstring valueLabel =
                    dockconfig::FormatRevealDurationLabel(m_config.RevealDurationMs()) + L" \u203A";
                DrawFlyoutText(content, contentWidth, contentHeightInt, chipBounds, statusFont,
                    valueLabel, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, 230);
                pushHit(SettingsHitKind::RevealSpeedOverride, {chipBounds.left - P(3.0F),
                    chipBounds.top - P(3.0F), chipBounds.right + P(3.0F), chipBounds.bottom + P(3.0F)});
                DrawFlyoutText(content, contentWidth, contentHeightInt, subBounds, statusFont,
                    row.sublabel, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS, 190);
                const RECT track{textLeft, rowTop + P(44.0F), textRight, rowTop + P(60.0F)};
                LONG knobMinX = track.left;
                LONG knobMaxX = track.right;
                CcDrawNotchedSlider(content, contentWidth, contentHeightInt, track, row.amount,
                    dockconfig::kRevealSliderNotchCount, scale, accentR, accentG, accentB,
                    inkR, inkG, inkB, knobMinX, knobMaxX);
                m_revealSliderTrack = {knobMinX, track.top - P(8.0F), knobMaxX,
                    track.bottom + P(10.0F)};
                pushHit(row.kind, {track.left - P(4.0F), track.top - P(8.0F), track.right + P(4.0F),
                    track.bottom + P(12.0F)});
            } else if (row.slider) {
                const LONG textRight = module.right - insetX;
                const RECT labelBounds{textLeft, rowTop + P(6.0F), textRight,
                    rowTop + P(6.0F) + labelHeight};
                const RECT subBounds{textLeft, labelBounds.bottom, textRight,
                    labelBounds.bottom + subHeight};
                DrawFlyoutText(content, contentWidth, contentHeightInt, labelBounds, labelFont,
                    row.label, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS, 255);
                DrawFlyoutText(content, contentWidth, contentHeightInt, subBounds, statusFont,
                    row.sublabel, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS, 190);
                const RECT track{textLeft, rowTop + P(40.0F), textRight, rowTop + P(54.0F)};
                if (macosCc) {
                    const float sliderCy = 0.5F * static_cast<float>(track.top + track.bottom);
                    const float pillR = std::max(2.0F, static_cast<float>(P(2.5F)));
                    CcDrawWhitePillSlider(content, contentWidth, contentHeightInt, track.left,
                        track.right, sliderCy, pillR, row.amount);
                    const LONG cap = static_cast<LONG>(std::lround(pillR));
                    m_frostSliderTrack = {track.left + cap, track.top - P(6.0F), track.right - cap,
                        track.bottom + P(6.0F)};
                } else {
                    CcDrawSlider(content, contentWidth, contentHeightInt, track, row.amount, scale,
                        accentR, accentG, accentB, inkR, inkG, inkB);
                    const LONG cap = (track.bottom - track.top) / 2L;
                    m_frostSliderTrack = {track.left + cap, track.top - P(6.0F), track.right - cap,
                        track.bottom + P(6.0F)};
                }
                pushHit(row.kind, {track.left - P(4.0F), track.top - P(8.0F), track.right + P(4.0F),
                    track.bottom + P(8.0F)});
            } else {
                const LONG textRight = module.right - insetX - switchWidth - P(10.0F);
                const LONG blockTop = rowTop + (rowH - labelHeight - subHeight) / 2L;
                const RECT labelBounds{textLeft, blockTop, textRight, blockTop + labelHeight};
                const RECT subBounds{textLeft, labelBounds.bottom, textRight,
                    labelBounds.bottom + subHeight};
                DrawFlyoutText(content, contentWidth, contentHeightInt, labelBounds, labelFont,
                    row.label, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS, 255);
                DrawFlyoutText(content, contentWidth, contentHeightInt, subBounds, statusFont,
                    row.sublabel, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS, 190);
                if (row.link) {
                    const RECT chevron{module.right - P(16.0F) - switchWidth, rowTop, module.right - P(16.0F),
                        rowTop + rowH};
                    DrawFlyoutText(content, contentWidth, contentHeightInt, chevron, titleFont,
                        L"\u203A", DT_RIGHT | DT_VCENTER | DT_SINGLELINE, 200);
                    pushHit(row.kind, {module.left, rowTop, module.right, rowTop + rowH});
                } else {
                    const float capRadius = static_cast<float>(switchHeight) * 0.5F;
                    const float right = static_cast<float>(module.right - P(16.0F));
                    CcDrawSwitch(content, contentWidth, contentHeightInt,
                        right - static_cast<float>(switchWidth) + capRadius, right - capRadius,
                        static_cast<float>(rowTop) + static_cast<float>(rowH) * 0.5F, capRadius,
                        scale, row.enabled, accentR, accentG, accentB, inkR, inkG, inkB);
                    pushHit(row.kind, {module.left, rowTop, module.right, rowTop + rowH});
                }
            }
            if (i + 1 < count) {
                FillRectPremul(content, contentWidth, contentHeightInt, {textLeft, rowTop + rowH - 1,
                    module.right - insetX, rowTop + rowH}, macosCc ? 0.14F : 0.10F);
            }
            rowTop += rowH;
        }
    };
    drawRows(generalRect, generalRows, generalCount);
    drawRows(aiRect, aiRows, aiCount);
    drawRows(glassRect, glassRows, glassCount);

    const bool checking = m_updateInFlight.load() || m_updateInstalling.load();
    DrawFlyoutText(content, contentWidth, contentHeightInt, checkRect, labelFont,
        checking ? L"Checking..." : L"Check for updates now",
        DT_CENTER | DT_VCENTER | DT_SINGLELINE, checking ? 150 : (macosCc ? 235 : 255));
    pushHit(SettingsHitKind::CheckNow, checkRect);

    std::string current = Updater::CurrentVersion();
    std::wstring wideVersion(current.begin(), current.end());
    if (macosCc) {
        const LONG textLeft = statusRect.left + insetX;
        const LONG textRight = statusRect.right - insetX;
        const LONG textBlockH = subHeight * 2L + 2L;
        const LONG textTop = statusRect.top + (statusRect.bottom - statusRect.top - textBlockH) / 2L;
        RECT versionBounds{textLeft, textTop, textRight, textTop + subHeight};
        DrawFlyoutText(content, contentWidth, contentHeightInt, versionBounds, statusFont,
            L"Hoverdock v" + wideVersion, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS, 200);
        RECT statusBounds{textLeft, versionBounds.bottom + 2, textRight,
            versionBounds.bottom + 2 + subHeight};
        DrawFlyoutText(content, contentWidth, contentHeightInt, statusBounds, statusFont,
            m_updateStatus, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS, 190);
    } else {
        RECT versionBounds{padding, statusTop, panelWidth - padding, statusTop + subHeight};
        DrawFlyoutText(content, contentWidth, contentHeightInt, versionBounds, statusFont,
            L"Hoverdock v" + wideVersion, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS, 200);
        RECT statusBounds{padding, versionBounds.bottom + 2, panelWidth - padding,
            versionBounds.bottom + 2 + subHeight + 4};
        DrawFlyoutText(content, contentWidth, contentHeightInt, statusBounds, statusFont,
            m_updateStatus, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS, 210);
    }

    CompositePremul(pixels, width, height, static_cast<int>(shadowMargin),
        static_cast<int>(shadowMargin), content, contentWidth, contentHeightInt);
    for (SettingsHit& hit : m_settingsHits) {
        OffsetRect(&hit.bounds, shadowMargin, shadowMargin);
    }
    OffsetRect(&m_frostSliderTrack, shadowMargin, shadowMargin);
    OffsetRect(&m_revealSliderTrack, shadowMargin, shadowMargin);

    g_flyoutTextHalo = false;
    m_settingsPresentBits.resize(bytes);
    std::memcpy(m_settingsPresentBits.data(), pixels, bytes);
    m_settingsPresentSize = m_settingsSize;
    m_settingsHoverDirtyValid = false;
    if (pendingHover >= 0 && static_cast<size_t>(pendingHover) < m_settingsHits.size()) {
        const SettingsHit& hit = m_settingsHits[static_cast<size_t>(pendingHover)];
        ApplySettingsHoverHighlight(m_settingsPresentBits.data(), width, height, hit);
        m_settingsHoverDirty = hit.bounds;
        m_settingsHoverDirtyValid = true;
    }
    if (!PresentLayeredBits(m_settingsWindow, origin, m_settingsPresentSize.cx,
            m_settingsPresentSize.cy, m_settingsPresentBits.data(), m_settingsPresentBits.size(),
            m_settingsLayerDib, nullptr, true)) {
        return;
    }
    if (!IsWindowVisible(m_settingsWindow)) {
        ShowWindow(m_settingsWindow, SW_SHOWNA);
    }
    PositionDockSettings();
}

bool DockApp::IsOverflowOpen() const noexcept {
    return m_overflowWindow != nullptr && m_overflowVisibility != VisibilityState::Hidden;
}

bool DockApp::IsCursorOverOverflow(POINT cursor) const noexcept {
    if (!IsOverflowOpen()) {
        return false;
    }
    RECT bounds{};
    GetWindowRect(m_overflowWindow, &bounds);
    return IsInside(bounds, cursor.x, cursor.y);
}

bool DockApp::IsCursorWithinFlyoutZone(POINT cursor) const noexcept {
    // Union of the dock and the open Quick Settings popup, inflated by a margin
    // so travelling between the two (across the gap) does not dismiss anything.
    // Leaving the zone dismisses the popup and hides the dock. With no popup
    // open there is no gap to bridge: return false so the dock hides the
    // moment the cursor leaves the pill instead of lingering through the
    // inflated dock halo.
    if (!IsOverflowOpen() && !IsDockSettingsOpen() && !IsContextMenuOpen()) {
        return false;
    }
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
    const LONG margin = std::max(24L, static_cast<LONG>(std::lround(48.0F * scale)));
    const RECT dockZone{m_windowX - margin, m_currentY - margin,
        m_windowX + static_cast<LONG>(m_dockWidth) + margin,
        m_currentY + static_cast<LONG>(m_dockHeight) + margin};
    if (IsInside(dockZone, cursor.x, cursor.y)) {
        return true;
    }
    if (IsOverflowOpen()) {
        RECT popup{};
        GetWindowRect(m_overflowWindow, &popup);
        const RECT popupZone{popup.left - margin, popup.top - margin, popup.right + margin,
            popup.bottom + margin};
        if (IsInside(popupZone, cursor.x, cursor.y)) {
            return true;
        }
    }
    if (IsDockSettingsOpen()) {
        RECT settings{};
        GetWindowRect(m_settingsWindow, &settings);
        const RECT settingsZone{settings.left - margin, settings.top - margin,
            settings.right + margin, settings.bottom + margin};
        if (IsInside(settingsZone, cursor.x, cursor.y)) {
            return true;
        }
    }
    if (IsContextMenuOpen()) {
        RECT menu{};
        GetWindowRect(m_contextWindow, &menu);
        const RECT menuZone{menu.left - margin, menu.top - margin, menu.right + margin,
            menu.bottom + margin};
        if (IsInside(menuZone, cursor.x, cursor.y)) {
            return true;
        }
    }
    return false;
}

bool DockApp::IsTrayRenderIndex(int index) const noexcept {
    return index >= 0 && static_cast<size_t>(index) < m_iconRenderData.size() &&
        (m_iconRenderData[static_cast<size_t>(index)].kind == DockIconKind::Tray ||
            m_iconRenderData[static_cast<size_t>(index)].kind == DockIconKind::Clock);
}

bool DockApp::IsWeatherRenderIndex(int index) const noexcept {
    return index >= 0 && static_cast<size_t>(index) < m_iconRenderData.size() &&
        m_iconRenderData[static_cast<size_t>(index)].kind == DockIconKind::Weather;
}

void DockApp::OnWeatherUpdated() {
    // Snapshot changed on the worker; rebuild so the glyph appears/moves and
    // re-upload the Meteocons atlas entry. Failures are soft â€” last icon stays.
    RebuildLayout(false);
    EnsureTrayIcons();
    QueueRenderFrame();
}

void DockApp::ApplyBluetoothSnapshot() {
    m_bluetooth.AllowNextNotify();
    BluetoothSnapshot next = m_bluetooth.GetSnapshot();
    {
        // TEST-ONLY phase-2 timing harness: log the state the tile would show.
        static const bool kBtSnapLog = []() {
#ifdef HOVERDOCK_ENABLE_TEST_HOOKS
            wchar_t v[8]{};
            return GetEnvironmentVariableW(L"HOVERDOCK_BT_TESTHOOK", v, 8) != 0 && v[0] != L'0';
#else
            return false;
#endif
        }();
#pragma warning(suppress:4127)
        if (kBtSnapLog) {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            bool found = false;
            for (const BluetoothDeviceInfo& d : next.paired) {
                if (d.name.find(L"AirPods") == std::wstring::npos) {
                    continue;
                }
                found = true;
                std::string status;
                for (wchar_t c : d.status) {
                    status.push_back(c < 128 ? static_cast<char>(c) : '?');
                }
                char mark[224]{};
                std::snprintf(mark, sizeof(mark), "BtTest snap connected=%d busy=%d radio=%d status=%s qpc=%lld",
                    d.connected ? 1 : 0, d.busy ? 1 : 0, next.radioOn ? 1 : 0, status.c_str(),
                    static_cast<long long>(qpc.QuadPart));
                ProfileScope::Mark(mark);
                // TEST-ONLY: mirror the tile state to %TEMP%\hoverdock-bt-phase2\tile.txt for the harness.
                wchar_t tmp[MAX_PATH]{};
                if (GetTempPathW(MAX_PATH, tmp) != 0) {
                    std::wstring path = std::wstring(tmp) + L"hoverdock-bt-phase2\\tile.txt";
                    if (FILE* tf = _wfsopen(path.c_str(), L"w", _SH_DENYNO)) {
                        std::fprintf(tf, "%d %d %d %lld\n", d.connected ? 1 : 0, d.busy ? 1 : 0, next.radioOn ? 1 : 0,
                            static_cast<long long>(qpc.QuadPart));
                        std::fclose(tf);
                    }
                }
            }
            if (!found) {
                char mark[128]{};
                std::snprintf(mark, sizeof(mark), "BtTest snap noairpods radio=%d qpc=%lld", next.radioOn ? 1 : 0,
                    static_cast<long long>(qpc.QuadPart));
                ProfileScope::Mark(mark);
            }
        }
    }
    auto deviceEqual = [](const BluetoothDeviceInfo& a, const BluetoothDeviceInfo& b) {
        return a.id == b.id && a.name == b.name && a.status == b.status && a.connected == b.connected &&
            a.busy == b.busy;
    };
    auto listEqual = [&](const std::vector<BluetoothDeviceInfo>& a,
                         const std::vector<BluetoothDeviceInfo>& b) {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            if (!deviceEqual(a[i], b[i])) {
                return false;
            }
        }
        return true;
    };
    const bool unchanged = next.ready == m_bluetoothSnapshot.ready &&
        next.radioPresent == m_bluetoothSnapshot.radioPresent &&
        next.radioOn == m_bluetoothSnapshot.radioOn &&
        next.discovering == m_bluetoothSnapshot.discovering &&
        next.hiddenPaired == m_bluetoothSnapshot.hiddenPaired &&
        next.hint == m_bluetoothSnapshot.hint && listEqual(next.paired, m_bluetoothSnapshot.paired) &&
        listEqual(next.discovered, m_bluetoothSnapshot.discovered);
    m_bluetoothSnapshot = std::move(next);
    if (!IsOverflowOpen() || unchanged) {
        return;
    }
    RepaintBluetoothStatus();
}

void DockApp::RepaintBluetoothStatus() {
    // Called on the UI thread (which also owns WH_MOUSE_LL) after a BT
    // snapshot or an optimistic toggle. Home only shows the tile status, so
    // present that one rect from the underlay; pages that list BT state
    // (Bluetooth, Airplane) coalesce a full repaint through the queue.
    if (!IsOverflowOpen()) {
        return;
    }
    // Only trigger a battery re-poll when BT radio or connected count actually
    // changed (avoids pointless wakeups on every discovery tick).
    size_t btConnectedNow = 0;
    for (const BluetoothDeviceInfo& dev : m_bluetoothSnapshot.paired) {
        if (dev.connected) {
            ++btConnectedNow;
        }
    }
    const bool btRadioNow = !m_bluetoothSnapshot.ready || !m_bluetoothSnapshot.radioPresent ||
        m_bluetoothSnapshot.radioOn;
    const bool btBatteryRelevantChange =
        btRadioNow != m_qsBatteryLastBtRadioOn || btConnectedNow != m_qsBatteryLastBtConnected;
    m_qsBatteryLastBtRadioOn = btRadioNow;
    m_qsBatteryLastBtConnected = btConnectedNow;

    switch (m_qsPage) {
    case QuickSettingsPage::Home:
        if (m_qsBtStatusValid || (m_qsBatteryStatusValid && btBatteryRelevantChange)) {
            m_qsBtStatusDirty = m_qsBtStatusValid;
            m_qsBatteryStatusDirty = m_qsBatteryStatusValid && btBatteryRelevantChange;
            PaintOverflowLiveFast();
        }
        if (m_qsBatteryStatusValid && btBatteryRelevantChange) {
            TriggerPeripheralBatteryRefresh();
        }
        break;
    case QuickSettingsPage::Battery:
        if (btBatteryRelevantChange) {
            TriggerPeripheralBatteryRefresh();
            QueueOverflowPaint();
        }
        break;
    case QuickSettingsPage::Bluetooth:
    case QuickSettingsPage::Airplane:
        m_overflowHover = -1;
        QueueOverflowPaint();
        break;
    default:
        break;
    }
}

void DockApp::RequestTrayIconsAsync() {
    if (m_window == nullptr || m_trayIconsInFlight.exchange(true)) {
        return;
    }
    const HWND reply = m_window;
    const DWORD uiTid = GetCurrentThreadId();
    std::thread([this, reply, uiTid] {
        auto* icons = new std::vector<TrayNotifyIcon>();
        try {
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            const ULONGLONG started = GetTickCount64();
            *icons = m_tray.EnumerateNotifyIcons();
            const double enumMs = static_cast<double>(GetTickCount64() - started);
            // Append UI/worker tid evidence for hitch checks (inert unless dump set).
            wchar_t dumpPath[MAX_PATH]{};
            if (GetEnvironmentVariableW(L"HOVERDOCK_TRAY_DUMP", dumpPath,
                    static_cast<DWORD>(std::size(dumpPath))) != 0) {
                FILE* file = nullptr;
                if (_wfopen_s(&file, dumpPath, L"a, ccs=UTF-8") == 0 && file != nullptr) {
                    fwprintf(file, L"request_ui_tid=%lu\nrequest_worker_tid=%lu\nrequest_enum_ms=%.2f\n",
                        uiTid, GetCurrentThreadId(), enumMs);
                    fclose(file);
                }
            }
            if (SUCCEEDED(hr)) {
                CoUninitialize();
            }
        } catch (...) {
            icons->clear();
        }
        if (PostMessageW(reply, kTrayIconsMessage, 0, reinterpret_cast<LPARAM>(icons)) == FALSE) {
            delete icons;
            m_trayIconsInFlight.store(false);
        }
    }).detach();
}

void DockApp::ApplyTrayIcons(std::vector<TrayNotifyIcon>&& icons) {
    bool same = m_overflowIconsLoaded && icons.size() == m_overflowIcons.size();
    for (size_t index = 0; same && index < icons.size(); ++index) {
        same = icons[index].tip == m_overflowIcons[index].tip &&
            icons[index].executablePath == m_overflowIcons[index].executablePath &&
            icons[index].shellButton == m_overflowIcons[index].shellButton &&
            icons[index].shellName == m_overflowIcons[index].shellName &&
            (icons[index].icon != nullptr) == (m_overflowIcons[index].icon != nullptr);
    }
    m_overflowIcons = std::move(icons);
    m_overflowIconsLoaded = true;
    if (!IsOverflowOpen()) {
        return;
    }
    if (same) {
        // Same items in the same order: the frame and row hits still match.
        return;
    }
    if (m_qsPage == QuickSettingsPage::Home) {
        // Count only: present the tile status rect, no full rebuild.
        if (m_qsTrayStatusValid) {
            m_qsTrayStatusDirty = true;
            PaintOverflowLiveFast();
        }
    } else if (m_qsPage == QuickSettingsPage::SystemTray) {
        m_overflowHover = -1;
        m_overflowHoverDirtyValid = false;
        QueueOverflowPaint();
    }
}

RECT DockApp::OverflowHoverBounds(const TrayFlyoutHit& hit) const noexcept {
    if (hit.kind == TrayFlyoutHitKind::TrayIconOptions) {
        for (const TrayFlyoutHit& other : m_overflowHits) {
            if (other.kind == TrayFlyoutHitKind::NotifyIcon && other.index == hit.index) {
                return other.bounds;
            }
        }
    }
    return hit.bounds;
}

int DockApp::AppSlotCount() const noexcept {
    return static_cast<int>(m_displayApps.size());
}

int DockApp::OverflowHitIndex(POINT point) const noexcept {
    for (size_t index = 0; index < m_overflowHits.size(); ++index) {
        if (IsInside(m_overflowHits[index].bounds, point.x, point.y)) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

bool DockApp::OverflowScreenOrigin(POINT& origin, LONG& caretX) const noexcept {
    if (m_window == nullptr || m_overflowSize.cx <= 0 || m_overflowSize.cy <= 0) {
        return false;
    }

    RECT chevron{};
    for (const DockIconRenderData& icon : m_iconRenderData) {
        if (icon.kind == DockIconKind::Tray && icon.traySlot == TraySlot::Overflow) {
            chevron = icon.bounds;
            break;
        }
    }
    POINT chevronTopLeft{chevron.left, chevron.top};
    POINT chevronBottomRight{chevron.right, chevron.bottom};
    if (ClientToScreen(m_window, &chevronTopLeft) == FALSE ||
        ClientToScreen(m_window, &chevronBottomRight) == FALSE) {
        return false;
    }

    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi) / 96.0F;
    const LONG gap = std::max(8L, std::lround(10.0F * scale));
    const LONG margin = std::max(8L, std::lround(8.0F * scale));
    const LONG shadowMargin = DockShadowMarginPx(scale);
    const LONG chevronCenter = chevronTopLeft.x + (chevronBottomRight.x - chevronTopLeft.x) / 2L;
    const LONG popupMargin = std::max(1L, std::lround(DOCK_SHADOW_MARGIN_PT * scale));
    LONG x = chevronCenter - m_overflowSize.cx / 2L;
    // Keep the inner plate anchored where the pre-margin panel lived.
    LONG y = m_currentY + shadowMargin - gap - m_overflowSize.cy + popupMargin;
    const LONG minX = m_hostBounds.left + margin;
    const LONG maxX = m_hostBounds.right - m_overflowSize.cx - margin;
    if (maxX >= minX) {
        x = std::clamp(x, minX, maxX);
    } else {
        x = minX;
    }
    y = std::max(m_hostBounds.top + margin, y);
    const LONG radius = std::max(18L, std::lround(22.0F * scale));
    caretX = std::clamp(chevronCenter - x, popupMargin + radius,
        m_overflowSize.cx - popupMargin - radius);
    origin = {x, y};
    return true;
}

void DockApp::HandleOverflowClick(const TrayFlyoutHit& hit, UINT message) {
    // Edit mode (macOS "Edit Controls"): modules only rearrange or add/remove, never act.
    if (m_qsEditMode && m_qsPage == QuickSettingsPage::Home &&
        hit.kind != TrayFlyoutHitKind::QsEditControls &&
        hit.kind != TrayFlyoutHitKind::QsAddModule &&
        hit.kind != TrayFlyoutHitKind::QsRemoveModule &&
        hit.kind != TrayFlyoutHitKind::Settings) {
        return;
    }
    switch (hit.kind) {
    case TrayFlyoutHitKind::None:
        break;
    case TrayFlyoutHitKind::QsEditControls:
        m_qsEditMode = !m_qsEditMode;
        m_overflowHover = -1;
        m_overflowHoverDirtyValid = false;
        ResetQsChevronFade();
        QueueOverflowPaint();
        break;
    case TrayFlyoutHitKind::QsAddModule:
        if (hit.index >= 0 && static_cast<size_t>(hit.index) < kQsModuleCount) {
            SyncQsModuleOrder();
            const QsModule mod = static_cast<QsModule>(hit.index);
            if (qs_layout::AddModule(m_qsOrder, mod)) {
                m_qsOrderSource = m_qsOrder == DefaultQsModuleOrder()
                    ? std::wstring{} : FormatQsModuleOrder(m_qsOrder);
                m_config.SetQsLayout(m_qsOrderSource);
                ScheduleConfigSave();
                if (mod == QsModule::Fans) {
                    LoadFanControlConfig(m_config.FanSettings());
                    SyncFanWorkerVisibility();
                } else if (mod == QsModule::Battery) {
                    SyncBatteryWorkerVisibility();
                }
                m_overflowHover = -1;
                m_overflowHoverDirtyValid = false;
                QueueOverflowPaint(false);
            }
        }
        break;
    case TrayFlyoutHitKind::QsRemoveModule:
        if (hit.index >= 0 && static_cast<size_t>(hit.index) < kQsModuleCount) {
            SyncQsModuleOrder();
            const QsModule mod = static_cast<QsModule>(hit.index);
            if (qs_layout::RemoveModule(m_qsOrder, mod)) {
                m_qsOrderSource = m_qsOrder == DefaultQsModuleOrder()
                    ? std::wstring{} : FormatQsModuleOrder(m_qsOrder);
                m_config.SetQsLayout(m_qsOrderSource);
                ScheduleConfigSave();
                if (mod == QsModule::Fans) {
                    // Hand all fans back to BIOS Auto when removing Fan Control.
                    SetAllFansMode(fan_policy::FanControlMode::Auto);
                    SyncFanWorkerVisibility();
                    SyncFanConfigToIni();
                } else if (mod == QsModule::Battery) {
                    SyncBatteryWorkerVisibility();
                }
                m_overflowHover = -1;
                m_overflowHoverDirtyValid = false;
                QueueOverflowPaint(false);
            }
        }
        break;
    case TrayFlyoutHitKind::Settings:
        // The gear is the dock's own settings (startup + updates), not
        // Windows Settings. The panel pops out beside Quick Settings, which
        // stays open; clicking the gear again dismisses it.
        ToggleDockSettings();
        break;
    case TrayFlyoutHitKind::Wifi:
        if (message == WM_RBUTTONUP) {
            CloseOverflowPopup();
            if (!SystemTray::OpenNetworkPanel()) {
                Log(L"Network panel did not open.");
            }
            break;
        }
        OpenQuickSettingsPage(QuickSettingsPage::Wifi);
        break;
    case TrayFlyoutHitKind::Sound:
        if (message == WM_RBUTTONUP) {
            CloseOverflowPopup();
            if (!SystemTray::OpenSoundMixer()) {
                Log(L"Volume mixer did not open.");
            }
            break;
        }
        OpenQuickSettingsPage(QuickSettingsPage::Sound);
        break;
    case TrayFlyoutHitKind::Brightness: {
        // Clicks project like wheel input (a click is two notches): instant
        // fill feedback, monitor persisted by the worker.
        if (m_brightnessTarget.load() < 0 && !m_tray.Status().brightnessAvailable) {
            CloseOverflowPopup();
            if (!SystemTray::OpenDisplaySettings()) {
                Log(L"Brightness did not change.");
            }
            break;
        }
        ScrollBrightness(message == WM_RBUTTONUP ? -240 : 240);
        break;
    }
    case TrayFlyoutHitKind::Boost:
        // One-tap Boost anytime: works on desktop or in games, auto-restores
        // any app on focus and auto-reverts temporary power/fan boost when idle.
        TriggerBoostNow();
        break;
    case TrayFlyoutHitKind::BoostRestore:
        // Optional "Restore All" on the Boost page (never required).
        DeactivatePerformanceBoost();
        break;
    case TrayFlyoutHitKind::BoostCleanup:
        // Boost page explicit "Close Idle Apps" action (active-app shielded).
        RunPerformanceBoost();
        break;
    case TrayFlyoutHitKind::BoostOption:
        if (hit.index == 0) {
            m_config.SetBoostAutoGame(!m_config.BoostAutoGame());
            m_autoBoostTracker.enabled = m_config.BoostAutoGame();
            SyncBoostMaintenanceTimer();
        } else if (hit.index == 1) {
            m_config.SetBoostPowerPlan(!m_config.BoostPowerPlan());
        } else if (hit.index == 2) {
            m_config.SetBoostLinkFans(!m_config.BoostLinkFans());
        }
        ScheduleConfigSave();
        QueueOverflowPaint();
        break;
    case TrayFlyoutHitKind::BluetoothRadio:
        // Home tile glyph disc or drill-in header switch. Optimistic flip, then the
        // WinRT Radio.SetStateAsync runs on the BT worker (never here).
        ProfileScope::Mark(BluetoothService::ThreadTag("UI BluetoothRadio click").c_str());
        m_lastBluetoothUiAt = QpcSeconds();
        if (message == WM_RBUTTONUP && m_qsPage == QuickSettingsPage::Home) {
            // Right-click on the tile mirrors Wi-Fi: open the system page.
            OpenSettingsPage(L"ms-settings:bluetooth");
            break;
        }
        if (!m_bluetoothSnapshot.ready || !m_bluetoothSnapshot.radioPresent) {
            break;
        }
        m_bluetoothSnapshot.radioOn = !m_bluetoothSnapshot.radioOn;
        if (!m_bluetoothSnapshot.radioOn) {
            m_bluetoothSnapshot.discovering = false;
            m_bluetoothSnapshot.discovered.clear();
            m_bluetoothSnapshot.hint.clear();
        }
        m_bluetooth.SetRadioEnabled(m_bluetoothSnapshot.radioOn);
        RepaintBluetoothStatus();
        break;
    case TrayFlyoutHitKind::BluetoothPage:
        ApplyQuickSettingsCommand(hit, message);
        break;
    case TrayFlyoutHitKind::BluetoothConnect:
        ProfileScope::Mark(BluetoothService::ThreadTag("UI BluetoothConnect click").c_str());
        m_lastBluetoothUiAt = QpcSeconds();
        if (hit.index < 0 ||
            static_cast<size_t>(hit.index) >= m_bluetoothSnapshot.paired.size()) {
            break;
        }
        {
            BluetoothDeviceInfo& device =
                m_bluetoothSnapshot.paired[static_cast<size_t>(hit.index)];
            if (!device.busy && !device.id.empty()) {
                const std::wstring id = device.id;
                const bool wasConnected = device.connected;
                device.busy = true;
                device.status = wasConnected ? L"Disconnecting..." : L"Connecting...";
                QueueOverflowPaint();
                if (wasConnected) {
                    m_bluetooth.Disconnect(id);
                } else {
                    m_bluetooth.Connect(id);
                }
            }
        }
        break;
    case TrayFlyoutHitKind::BluetoothPair:
        ProfileScope::Mark(BluetoothService::ThreadTag("UI BluetoothPair click").c_str());
        m_lastBluetoothUiAt = QpcSeconds();
        if (m_bluetooth.IsPairing() || hit.index < 0 ||
            static_cast<size_t>(hit.index) >= m_bluetoothSnapshot.discovered.size()) {
            break;
        }
        {
            const BluetoothDeviceInfo& device =
                m_bluetoothSnapshot.discovered[static_cast<size_t>(hit.index)];
            if (!device.busy && !device.id.empty()) {
                // Real pairing may raise a Windows confirm/PIN prompt that
                // needs a foreground owner; the dry-run harness never steals focus.
                if (!BluetoothService::DryRun()) {
                    SetForegroundWindow(m_window);
                }
                m_bluetooth.Pair(device.id);
            }
        }
        break;
    case TrayFlyoutHitKind::BluetoothDiscover:
        ProfileScope::Mark(BluetoothService::ThreadTag("UI BluetoothDiscover click").c_str());
        m_lastBluetoothUiAt = QpcSeconds();
        if (m_window != nullptr) {
            // Keep the 4 s refresh timer alive while a scan runs.
            SetTimer(m_window, kBluetoothTimerId, 4000, nullptr);
        }
        if (m_bluetoothSnapshot.discovering) {
            m_bluetoothSnapshot.discovering = false;
            m_bluetoothSnapshot.discovered.clear();
            m_bluetoothSnapshot.hint.clear();
            m_bluetooth.StopDiscovery();
        } else if (m_bluetoothSnapshot.radioOn) {
            m_bluetoothSnapshot.discovering = true;
            m_bluetoothSnapshot.hint = L"Searching...";
            m_bluetooth.StartDiscovery();
        }
        QueueOverflowPaint();
        break;
    case TrayFlyoutHitKind::BluetoothSettings:
        CloseOverflowPopup();
        SetForegroundWindow(m_window);
        ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case TrayFlyoutHitKind::Back:
    case TrayFlyoutHitKind::Vpn:
    case TrayFlyoutHitKind::Microphone:
    case TrayFlyoutHitKind::Display:
    case TrayFlyoutHitKind::Hdr:
    case TrayFlyoutHitKind::Power:
    case TrayFlyoutHitKind::Airplane:
    case TrayFlyoutHitKind::SystemTrayPage:
    case TrayFlyoutHitKind::VolumeSlider:
    case TrayFlyoutHitKind::BrightnessSlider:
    case TrayFlyoutHitKind::CaptureGain:
    case TrayFlyoutHitKind::Toggle:
    case TrayFlyoutHitKind::PowerMode:
    case TrayFlyoutHitKind::WifiNetwork:
    case TrayFlyoutHitKind::AudioOutput:
    case TrayFlyoutHitKind::AudioInput:
    case TrayFlyoutHitKind::VpnEntry:
    case TrayFlyoutHitKind::MoreSettings:
    case TrayFlyoutHitKind::MediaTransport:
    case TrayFlyoutHitKind::MediaSeek:
    case TrayFlyoutHitKind::WifiRadio:
    case TrayFlyoutHitKind::WifiPage:
    case TrayFlyoutHitKind::WifiOthers:
    case TrayFlyoutHitKind::BluetoothOthers:
    case TrayFlyoutHitKind::BoostPage:
    case TrayFlyoutHitKind::RefreshRate:
    case TrayFlyoutHitKind::SpeedTest:
    case TrayFlyoutHitKind::FansToggle:
    case TrayFlyoutHitKind::FansPage:
    case TrayFlyoutHitKind::BatteryPage:
    case TrayFlyoutHitKind::BatteryRefresh:
    case TrayFlyoutHitKind::FanPreset:
    case TrayFlyoutHitKind::FanModeCycle:
    case TrayFlyoutHitKind::FanIdentify:
    case TrayFlyoutHitKind::FanRescan:
    case TrayFlyoutHitKind::FanEnableElevated:
    case TrayFlyoutHitKind::FanCurveToggle:
    case TrayFlyoutHitKind::FanCurveReset:
        ApplyQuickSettingsCommand(hit, message);
        break;
    case TrayFlyoutHitKind::FanCurveGraph:
        break;
    case TrayFlyoutHitKind::TrayIconOptions:
        // Row arrow: the item's own menu (what right-click on the tray shows).
        // Quick Settings stays open so the menu stays usable.
        if (hit.index >= 0 && static_cast<size_t>(hit.index) < m_overflowIcons.size()) {
            SystemTray::InvokeNotifyIcon(m_overflowIcons[static_cast<size_t>(hit.index)], WM_RBUTTONUP);
        }
        break;
    case TrayFlyoutHitKind::NotifyIcon:
        if (hit.index >= 0 && static_cast<size_t>(hit.index) < m_overflowIcons.size()) {
            SystemTray::InvokeNotifyIcon(m_overflowIcons[static_cast<size_t>(hit.index)], message);
            // Right-click opens the tray icon's context menu; keep Quick Settings
            // open so the menu is usable. Left-click still dismisses after invoke.
            if (message != WM_RBUTTONUP) {
                CloseOverflowPopup();
            }
        }
        break;
    }
}

void DockApp::PositionOverflowPopup() {
    if (m_overflowWindow == nullptr || !IsOverflowOpen()) {
        return;
    }
    if (!m_overflowPresentBits.empty()) {
        PresentOverflowLayer();
        return;
    }
    POINT origin{};
    LONG caret = m_overflowCaretX;
    if (!OverflowScreenOrigin(origin, caret)) {
        return;
    }
    m_overflowCaretX = caret;
    SetWindowPos(m_overflowWindow, HWND_TOPMOST, SaturatedInt(origin.x), SaturatedInt(origin.y),
        SaturatedInt(m_overflowSize.cx), SaturatedInt(m_overflowSize.cy), SWP_NOACTIVATE);
    PositionDockSettings();
}


void DockApp::InvalidateOverflowGlass() noexcept {
    // Swap idiom: release the ~1 MB backing store, not just the size. It is
    // rebuilt on demand by the next paint.
    std::vector<uint8_t>().swap(m_overflowGlass);
    m_overflowGlassSize = {};
    m_overflowGlassOrigin = {};
    m_overflowGlassCaretX = 0;
    m_overflowGlassFrost = -1.0F;
}

bool DockApp::OverflowGlassValid(POINT origin) const noexcept {
    return !m_overflowGlass.empty()
        && m_overflowGlassSize.cx == m_overflowSize.cx
        && m_overflowGlassSize.cy == m_overflowSize.cy
        && m_overflowGlassOrigin.x == origin.x
        && m_overflowGlassOrigin.y == origin.y
        && m_overflowGlassCaretX == m_overflowCaretX
        && m_overflowGlass.size()
            == static_cast<size_t>(m_overflowSize.cx) * static_cast<size_t>(m_overflowSize.cy) * 4U
        && std::abs(m_overflowGlassFrost - m_config.FrostAmount()) < 0.001F;
}

void DockApp::DestroyOverflowFonts() noexcept {
    if (m_overflowTitleFont != nullptr) {
        DeleteObject(m_overflowTitleFont);
        m_overflowTitleFont = nullptr;
    }
    if (m_overflowSectionFont != nullptr) {
        DeleteObject(m_overflowSectionFont);
        m_overflowSectionFont = nullptr;
    }
    if (m_overflowLabelFont != nullptr) {
        DeleteObject(m_overflowLabelFont);
        m_overflowLabelFont = nullptr;
    }
    if (m_overflowStatusFont != nullptr) {
        DeleteObject(m_overflowStatusFont);
        m_overflowStatusFont = nullptr;
    }
    m_overflowFontScale = 0.0F;
}

void DockApp::EnsureOverflowFonts(float scale) {
    if (m_overflowTitleFont != nullptr && m_overflowSectionFont != nullptr
        && m_overflowLabelFont != nullptr && m_overflowStatusFont != nullptr
        && m_overflowFontScale == scale) {
        return;
    }
    DestroyOverflowFonts();
    m_overflowTitleFont = CreateFlyoutFont(std::max(16, static_cast<int>(std::lround(18.0F * scale))),
        FW_SEMIBOLD);
    m_overflowSectionFont = CreateFlyoutFont(std::max(13, static_cast<int>(std::lround(14.0F * scale))),
        FW_SEMIBOLD);
    m_overflowLabelFont = CreateFlyoutFont(std::max(13, static_cast<int>(std::lround(14.0F * scale))),
        FW_SEMIBOLD);
    m_overflowStatusFont = CreateFlyoutFont(std::max(11, static_cast<int>(std::lround(12.0F * scale))),
        FW_NORMAL);
    m_overflowFontScale = scale;
}

void DockApp::RebuildOverflowPopup() {
    // UIA Shell_TrayWnd scrape is expensive (~tens of ms). Home/open never
    // needs it; OpenQuickSettingsPage(SystemTray) loads icons on demand.
    // Do not InvalidateOverflowGlass here: a warm glass buffer is what keeps
    // chevron open off the BakeGlassPanel / CPU blur path.
    m_overflowHover = -1;
    PaintOverflowPopup();
}

void DockApp::ApplyOverflowHoverHighlight(uint8_t* pixels, int width, int height,
    const TrayFlyoutHit& hit) const {
    if (pixels == nullptr || width <= 0 || height <= 0) {
        return;
    }
    // Edit mode: modules are inert, so only Done and add/remove controls highlight.
    if (m_qsEditMode && m_qsPage == QuickSettingsPage::Home &&
        hit.kind != TrayFlyoutHitKind::QsEditControls &&
        hit.kind != TrayFlyoutHitKind::QsAddModule &&
        hit.kind != TrayFlyoutHitKind::QsRemoveModule) {
        return;
    }
    switch (hit.kind) {
    case TrayFlyoutHitKind::Settings:
        // The cog stays its idle size. A hover plate or scale-up covered the
        // tile underneath.
        break;
    case TrayFlyoutHitKind::WifiRadio:
    case TrayFlyoutHitKind::WifiPage:
    case TrayFlyoutHitKind::BluetoothPage:
    case TrayFlyoutHitKind::BoostPage:
    case TrayFlyoutHitKind::FansToggle:
    case TrayFlyoutHitKind::FansPage:
    case TrayFlyoutHitKind::BatteryPage:
        // The tile arrow fades separately (PaintQsTileChevrons); no plate.
        break;
    case TrayFlyoutHitKind::BluetoothRadio:
        // Home tile glyph disc: no plate, only the fading arrow. The drill-in
        // header switch keeps its subtle plate.
        if (m_qsPage == QuickSettingsPage::Home) {
            break;
        }
        [[fallthrough]];
    case TrayFlyoutHitKind::BluetoothSettings: {
        const float scale = static_cast<float>(HostDpi() == 0 ? 96U : HostDpi()) / 96.0F;
        FillSquirclePremul(pixels, width, height, hit.bounds, ContentSquircleRadius(hit.bounds, scale),
            0.12F);
        break;
    }
    case TrayFlyoutHitKind::Toggle:
        // Display page round buttons get a plate; switches elsewhere do not.
        if (m_qsPage != QuickSettingsPage::Display) {
            break;
        }
        [[fallthrough]];
    case TrayFlyoutHitKind::Boost:
        // Home glyph disc: no plate. The Boost page "Boost Now" row is a menu row.
        if (hit.kind == TrayFlyoutHitKind::Boost && m_qsPage != QuickSettingsPage::Boost) {
            break;
        }
        [[fallthrough]];
    case TrayFlyoutHitKind::BoostRestore:
    case TrayFlyoutHitKind::BoostCleanup:
    case TrayFlyoutHitKind::BoostOption:
    case TrayFlyoutHitKind::PowerMode:
    case TrayFlyoutHitKind::SpeedTest:
    case TrayFlyoutHitKind::WifiNetwork:
    case TrayFlyoutHitKind::WifiOthers:
    case TrayFlyoutHitKind::BluetoothOthers:
    case TrayFlyoutHitKind::RefreshRate:
    case TrayFlyoutHitKind::BluetoothConnect:
    case TrayFlyoutHitKind::BluetoothPair:
    case TrayFlyoutHitKind::BluetoothDiscover:
    case TrayFlyoutHitKind::FanPreset:
    case TrayFlyoutHitKind::FanModeCycle:
    case TrayFlyoutHitKind::FanIdentify:
    case TrayFlyoutHitKind::FanRescan:
    case TrayFlyoutHitKind::BatteryRefresh:
    case TrayFlyoutHitKind::FanEnableElevated:
    case TrayFlyoutHitKind::FanCurveToggle:
    case TrayFlyoutHitKind::FanCurveReset: {
        const float scale = static_cast<float>(HostDpi() == 0 ? 96U : HostDpi()) / 96.0F;
        FillSquirclePremul(pixels, width, height, hit.bounds, ContentSquircleRadius(hit.bounds, scale),
            0.10F);
        break;
    }
    case TrayFlyoutHitKind::MoreSettings: {
        const float scale = static_cast<float>(HostDpi() == 0 ? 96U : HostDpi()) / 96.0F;
        if (dock_detail::IsQsFooterSettingsLink(hit.index)) {
            const bool light = !m_config.MacosControlCentreGlass();
            const uint8_t inkR = light ? static_cast<uint8_t>(33) : static_cast<uint8_t>(245);
            const uint8_t inkG = light ? static_cast<uint8_t>(34) : static_cast<uint8_t>(245);
            const uint8_t inkB = light ? static_cast<uint8_t>(36) : static_cast<uint8_t>(247);
            const LONG insetY = (std::max)(2L, static_cast<LONG>(std::lround(3.0F * scale)));
            const RECT pill{hit.bounds.left, hit.bounds.top + insetY, hit.bounds.right,
                hit.bounds.bottom - insetY};
            const float h = static_cast<float>((std::max)(2L, pill.bottom - pill.top));
            const float r = 0.5F * h;
            const float leftCx = static_cast<float>(pill.left) + r;
            const float rightCx = (std::max)(leftCx, static_cast<float>(pill.right) - r);
            const float cy = 0.5F * static_cast<float>(pill.top + pill.bottom);
            FillPillColorPremul(pixels, width, height, leftCx, rightCx, cy, r, 0.14F, inkB, inkG,
                inkR);
        } else {
            FillSquirclePremul(pixels, width, height, hit.bounds,
                ContentSquircleRadius(hit.bounds, scale), 0.10F);
        }
        break;
    }
    case TrayFlyoutHitKind::QsEditControls:
    case TrayFlyoutHitKind::QsAddModule: {
        // Exact pill (not a squircle) inset 1px, so the shade stays inside
        // the capsule's rounded ends and glass rim.
        const float h = static_cast<float>(hit.bounds.bottom - hit.bounds.top);
        const float radius = (std::max)(1.0F, 0.5F * h - 1.0F);
        FillPillColorPremul(pixels, width, height, static_cast<float>(hit.bounds.left) + 0.5F * h,
            static_cast<float>(hit.bounds.right) - 0.5F * h, 0.5F * static_cast<float>(hit.bounds.top + hit.bounds.bottom),
            radius, 0.10F, g_flyoutInkB, g_flyoutInkG, g_flyoutInkR);
        break;
    }
    case TrayFlyoutHitKind::QsRemoveModule: {
        const float cx = 0.5F * static_cast<float>(hit.bounds.left + hit.bounds.right);
        const float cy = 0.5F * static_cast<float>(hit.bounds.top + hit.bounds.bottom);
        const float r = 0.42F * static_cast<float>((std::min)(hit.bounds.right - hit.bounds.left,
            hit.bounds.bottom - hit.bounds.top));
        FillPillColorPremul(pixels, width, height, cx, cx, cy, r, 0.22F, 255, 255, 255);
        break;
    }
    case TrayFlyoutHitKind::NotifyIcon:
    case TrayFlyoutHitKind::TrayIconOptions: {
        // Full-row plate. The row's menu arrow fades in separately
        // (PaintQsTrayArrows), like the Home tile arrows.
        const float scale = static_cast<float>(HostDpi() == 0 ? 96U : HostDpi()) / 96.0F;
        const RECT row = OverflowHoverBounds(hit);
        FillSquirclePremul(pixels, width, height, row, ContentSquircleRadius(row, scale), 0.10F);
        break;
    }
    case TrayFlyoutHitKind::Wifi:
    case TrayFlyoutHitKind::Sound:
    case TrayFlyoutHitKind::Brightness:
    case TrayFlyoutHitKind::Back:
    case TrayFlyoutHitKind::Vpn:
    case TrayFlyoutHitKind::Microphone:
    case TrayFlyoutHitKind::Display:
    case TrayFlyoutHitKind::Hdr:
    case TrayFlyoutHitKind::Power:
    case TrayFlyoutHitKind::Airplane:
    case TrayFlyoutHitKind::SystemTrayPage:
    case TrayFlyoutHitKind::VolumeSlider:
    case TrayFlyoutHitKind::BrightnessSlider:
    case TrayFlyoutHitKind::CaptureGain:
    case TrayFlyoutHitKind::AudioOutput:
    case TrayFlyoutHitKind::AudioInput:
    case TrayFlyoutHitKind::VpnEntry:
    case TrayFlyoutHitKind::MediaSeek:
    case TrayFlyoutHitKind::FanCurveGraph:
        break;
    case TrayFlyoutHitKind::MediaTransport: {
        // Hit rects are wide thirds of the module; the plate is a disc on the glyph.
        const LONG side = (std::min)(hit.bounds.right - hit.bounds.left, hit.bounds.bottom - hit.bounds.top);
        const LONG cx = (hit.bounds.left + hit.bounds.right) / 2L;
        const LONG cy = (hit.bounds.top + hit.bounds.bottom) / 2L;
        const RECT plate{cx - side / 2L, cy - side / 2L, cx + side / 2L, cy + side / 2L};
        FillSquirclePremul(pixels, width, height, plate, static_cast<float>(side) * 0.5F, 0.10F);
        break;
    }
    default:
        break;
    }
}

int DockApp::QsChevronTarget() const noexcept {
    if (m_qsPage != QuickSettingsPage::Home || m_qsEditMode || m_overflowHover < 0 ||
        static_cast<size_t>(m_overflowHover) >= m_overflowHits.size()) {
        return -1;
    }
    switch (m_overflowHits[static_cast<size_t>(m_overflowHover)].kind) {
    case TrayFlyoutHitKind::WifiRadio:
    case TrayFlyoutHitKind::WifiPage:
        return 0;
    case TrayFlyoutHitKind::BluetoothRadio:
    case TrayFlyoutHitKind::BluetoothPage:
        return 1;
    case TrayFlyoutHitKind::Boost:
    case TrayFlyoutHitKind::BoostPage:
        return 2;
    case TrayFlyoutHitKind::Power:
        return 3;
    case TrayFlyoutHitKind::Sound:
    case TrayFlyoutHitKind::VolumeSlider:
        return 4;
    case TrayFlyoutHitKind::Display:
    case TrayFlyoutHitKind::BrightnessSlider:
        return 5;
    case TrayFlyoutHitKind::SystemTrayPage:
        return 6;
    case TrayFlyoutHitKind::Microphone:
        return 7;
    case TrayFlyoutHitKind::FansToggle:
    case TrayFlyoutHitKind::FansPage:
        return 8;
    case TrayFlyoutHitKind::BatteryPage:
        return 9;
    default:
        return -1;
    }
}

void DockApp::KickQsChevronFade() noexcept {
    if (m_overflowWindow == nullptr || m_qsReorderActive) {
        return;
    }
    const int target = QsChevronTarget();
    bool moving = false;
    for (int tile = 0; tile < static_cast<int>(kQsChevronTiles) && !moving; ++tile) {
        moving = m_qsChevronAlpha[tile] != (tile == target ? 1.0F : 0.0F);
    }
    const int row = QsTrayArrowTarget();
    for (size_t index = 0; index < m_qsTrayArrowAlpha.size() && !moving; ++index) {
        moving = m_qsTrayArrowAlpha[index] != (static_cast<int>(index) == row ? 1.0F : 0.0F);
    }
    if (moving) {
        m_qsChevronFadeLastMs = GetTickCount64();
        SetTimer(m_overflowWindow, kQsChevronFadeTimerId, kQsChevronFadeIntervalMs, nullptr);
    }
}

int DockApp::QsTrayArrowTarget() const noexcept {
    if (m_qsPage != QuickSettingsPage::SystemTray || m_overflowHover < 0 ||
        static_cast<size_t>(m_overflowHover) >= m_overflowHits.size()) {
        return -1;
    }
    const TrayFlyoutHit& hit = m_overflowHits[static_cast<size_t>(m_overflowHover)];
    if (hit.kind != TrayFlyoutHitKind::NotifyIcon && hit.kind != TrayFlyoutHitKind::TrayIconOptions) {
        return -1;
    }
    return hit.index;
}

void DockApp::PaintQsTrayArrows(uint8_t* pixels, int width, int height) {
    const int extent = static_cast<int>(m_qsTrayArrowExtent);
    const size_t bytes = static_cast<size_t>(std::max(0, extent)) * static_cast<size_t>(std::max(0, extent)) * 4U;
    if (pixels == nullptr || m_qsPage != QuickSettingsPage::SystemTray || extent <= 0 ||
        m_qsTrayArrowGlyph.size() < bytes) {
        return;
    }
    for (size_t index = 0; index < m_qsTrayArrowRects.size() && index < m_qsTrayArrowAlpha.size(); ++index) {
        const float alpha = m_qsTrayArrowAlpha[index];
        if (alpha <= 0.0F) {
            continue;
        }
        // Same smoothstep fade as the Home tile arrows.
        const float eased = alpha * alpha * (3.0F - 2.0F * alpha);
        const uint32_t factor = static_cast<uint32_t>(std::lround(eased * 256.0F));
        m_qsTrayArrowScratch.resize(bytes);
        for (size_t i = 0; i < bytes; ++i) {
            m_qsTrayArrowScratch[i] = static_cast<uint8_t>((m_qsTrayArrowGlyph[i] * factor) >> 8U);
        }
        const RECT& area = m_qsTrayArrowRects[index];
        const int left = static_cast<int>((area.left + area.right) / 2L) - extent / 2;
        const int top = static_cast<int>((area.top + area.bottom) / 2L) - extent / 2;
        CompositePremul(pixels, width, height, left, top, m_qsTrayArrowScratch.data(), extent, extent);
    }
}

void DockApp::ResetQsChevronFade() noexcept {
    for (size_t tile = 0; tile < kQsChevronTiles; ++tile) {
        m_qsChevronAlpha[tile] = 0.0F;
        m_qsChevronDrawn[tile] = false;
    }
    std::fill(m_qsTrayArrowAlpha.begin(), m_qsTrayArrowAlpha.end(), 0.0F);
    if (m_overflowWindow != nullptr) {
        KillTimer(m_overflowWindow, kQsChevronFadeTimerId);
    }
}

namespace {

bool RectsOverlap(const RECT& a, const RECT& b) noexcept {
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

void UnionInto(RECT& into, const RECT& add) noexcept {
    into.left = (std::min)(into.left, add.left);
    into.top = (std::min)(into.top, add.top);
    into.right = (std::max)(into.right, add.right);
    into.bottom = (std::max)(into.bottom, add.bottom);
}

// Copy `rect` (clamped) from one full-frame BGRA buffer to another.
RECT CopyFrameRect(uint8_t* to, const uint8_t* from, LONG width, LONG height, const RECT& rect) noexcept {
    const RECT clamped{(std::max)(0L, rect.left), (std::max)(0L, rect.top), (std::min)(width, rect.right),
        (std::min)(height, rect.bottom)};
    if (clamped.right <= clamped.left || clamped.bottom <= clamped.top) {
        return RECT{};
    }
    const size_t rowBytes = static_cast<size_t>(clamped.right - clamped.left) * 4U;
    for (LONG y = clamped.top; y < clamped.bottom; ++y) {
        const size_t offset =
            (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(clamped.left)) * 4U;
        std::memcpy(to + offset, from + offset, rowBytes);
    }
    return clamped;
}

}  // namespace

RECT DockApp::QsChevronGlyphRect(size_t tile) const noexcept {
    const RECT& chevron = m_qsTileChevron[tile];
    const LONG extent = static_cast<LONG>(m_qsTileChevronExtent);
    const LONG left = (chevron.left + chevron.right) / 2L - extent / 2L;
    const LONG top = (chevron.top + chevron.bottom) / 2L - extent / 2L;
    return RECT{left, top, left + extent, top + extent};
}

void DockApp::PaintQsChevronFadeFast() {
    if (m_qsReorderActive) {
        return;
    }
    POINT origin{};
    LONG caret = m_overflowCaretX;
    if (m_overflowBaseBits.empty() || m_overflowWindow == nullptr ||
        m_overflowBaseBits.size() != m_overflowPresentBits.size() ||
        m_overflowPresentSize.cx != m_overflowSize.cx || m_overflowPresentSize.cy != m_overflowSize.cy ||
        !OverflowScreenOrigin(origin, caret)) {
        PaintOverflowHoverFast();
        return;
    }
    m_overflowCaretX = caret;
    const LONG width = m_overflowPresentSize.cx;
    const LONG height = m_overflowPresentSize.cy;
    RECT dirty{};
    bool haveDirty = false;
    unsigned tiles = 0U;
    for (size_t tile = 0; tile < kQsChevronTiles; ++tile) {
        if (!m_qsChevronDrawn[tile] && m_qsChevronAlpha[tile] <= 0.0F) {
            continue;
        }
        // Tiles have no hover plate, so the arrow-free base is the right backdrop.
        const RECT copied = CopyFrameRect(m_overflowPresentBits.data(), m_overflowBaseBits.data(), width,
            height, QsChevronGlyphRect(tile));
        if (copied.right <= copied.left) {
            continue;
        }
        tiles |= 1U << tile;
        if (!haveDirty) {
            dirty = copied;
            haveDirty = true;
        } else {
            UnionInto(dirty, copied);
        }
    }
    if (!haveDirty) {
        return;
    }
    PaintQsTileChevrons(m_overflowPresentBits.data(), static_cast<int>(width), static_cast<int>(height), tiles);
    static_cast<void>(PresentLayeredBits(m_overflowWindow, origin, width, height, m_overflowPresentBits.data(),
        m_overflowPresentBits.size(), m_overflowLayerDib, &dirty, true));
}

void DockApp::StepQsChevronFade() {
    if (IsOverflowOpen() && m_qsPage == QuickSettingsPage::SystemTray) {
        const ULONGLONG now = GetTickCount64();
        const float step = static_cast<float>(now - m_qsChevronFadeLastMs) / kQsChevronFadeMs;
        m_qsChevronFadeLastMs = now;
        const int target = QsTrayArrowTarget();
        bool settled = true;
        for (size_t index = 0; index < m_qsTrayArrowAlpha.size(); ++index) {
            const float goal = static_cast<int>(index) == target ? 1.0F : 0.0F;
            float& alpha = m_qsTrayArrowAlpha[index];
            alpha = goal > alpha ? std::min(goal, alpha + step) : std::max(goal, alpha - step);
            settled = settled && alpha == goal;
        }
        if (settled && m_overflowWindow != nullptr) {
            KillTimer(m_overflowWindow, kQsChevronFadeTimerId);
        }
        // Rows carry a hover plate under the arrow, so redraw via the hover
        // path (restore, plate, arrows) rather than the plate-free tile path.
        PaintOverflowHoverFast();
        return;
    }
    if (!IsOverflowOpen() || m_qsPage != QuickSettingsPage::Home) {
        ResetQsChevronFade();
        return;
    }
    const ULONGLONG now = GetTickCount64();
    const float step = static_cast<float>(now - m_qsChevronFadeLastMs) / kQsChevronFadeMs;
    m_qsChevronFadeLastMs = now;
    const int target = QsChevronTarget();
    bool settled = true;
    for (int tile = 0; tile < static_cast<int>(kQsChevronTiles); ++tile) {
        const float goal = tile == target ? 1.0F : 0.0F;
        float& alpha = m_qsChevronAlpha[tile];
        alpha = goal > alpha ? std::min(goal, alpha + step) : std::max(goal, alpha - step);
        settled = settled && alpha == goal;
    }
    if (settled && m_overflowWindow != nullptr) {
        KillTimer(m_overflowWindow, kQsChevronFadeTimerId);
    }
    PaintQsChevronFadeFast();
}

unsigned DockApp::ClearQsTileChevrons(RECT* dirty, const RECT* within) noexcept {
    if (m_overflowBaseBits.size() != m_overflowPresentBits.size() || m_overflowPresentSize.cx <= 0) {
        return 0U;
    }
    unsigned cleared = 0U;
    for (size_t tile = 0; tile < kQsChevronTiles; ++tile) {
        if (!m_qsChevronDrawn[tile]) {
            continue;
        }
        const RECT glyph = QsChevronGlyphRect(tile);
        if (within != nullptr && !RectsOverlap(glyph, *within)) {
            continue;
        }
        m_qsChevronDrawn[tile] = false;
        cleared |= 1U << tile;
        const RECT copied = CopyFrameRect(m_overflowPresentBits.data(), m_overflowBaseBits.data(),
            m_overflowPresentSize.cx, m_overflowPresentSize.cy, glyph);
        if (dirty != nullptr && copied.right > copied.left) {
            UnionInto(*dirty, copied);
        }
    }
    return cleared;
}

void DockApp::PaintQsTileChevrons(uint8_t* pixels, int width, int height, unsigned tiles) {
    const bool home = m_qsPage == QuickSettingsPage::Home;
    const int extent = static_cast<int>(m_qsTileChevronExtent);
    const size_t bytes = static_cast<size_t>(std::max(0, extent)) * static_cast<size_t>(std::max(0, extent)) * 4U;
    for (size_t tile = 0; tile < kQsChevronTiles; ++tile) {
        if ((tiles & (1U << tile)) == 0U) {
            continue;
        }
        m_qsChevronDrawn[tile] = false;
        const float alpha = m_qsChevronAlpha[tile];
        const std::vector<uint8_t>& glyph = m_qsTileChevronGlyph[tile];
        if (!home || pixels == nullptr || alpha <= 0.0F || extent <= 0 ||
            m_qsTileChevron[tile].right <= m_qsTileChevron[tile].left || glyph.size() < bytes) {
            continue;
        }
        // Ease the premultiplied glyph by alpha (smoothstep reads as a fade).
        const float eased = alpha * alpha * (3.0F - 2.0F * alpha);
        const uint32_t factor = static_cast<uint32_t>(std::lround(eased * 256.0F));
        m_qsChevronScratch.resize(bytes);
        for (size_t i = 0; i < bytes; ++i) {
            m_qsChevronScratch[i] = static_cast<uint8_t>((glyph[i] * factor) >> 8U);
        }
        const RECT at = QsChevronGlyphRect(tile);
        CompositePremul(pixels, width, height, static_cast<int>(at.left), static_cast<int>(at.top),
            m_qsChevronScratch.data(), extent, extent);
        m_qsChevronDrawn[tile] = true;
    }
}

void DockApp::PaintOverflowHoverFast() {
    if (m_qsReorderActive) {
        return;
    }
    POINT origin{};
    LONG caret = m_overflowCaretX;
    if (m_overflowBaseBits.empty() || m_overflowWindow == nullptr ||
        m_overflowPresentSize.cx <= 0 || m_overflowPresentSize.cy <= 0 ||
        m_overflowPresentSize.cx != m_overflowSize.cx ||
        m_overflowPresentSize.cy != m_overflowSize.cy ||
        !OverflowScreenOrigin(origin, caret)) {
        PaintOverflowPopup();
        return;
    }
    m_overflowCaretX = caret;
    const int width = SaturatedInt(m_overflowPresentSize.cx);
    const int height = SaturatedInt(m_overflowPresentSize.cy);
    m_overflowPresentSize = m_overflowSize;
    if (m_overflowPresentBits.size() != m_overflowBaseBits.size()) {
        m_overflowPresentBits = m_overflowBaseBits;
        m_overflowHoverDirtyValid = false;
    }

    auto restoreRect = [&](const RECT& rect) {
        const LONG left = (std::max)(0L, rect.left);
        const LONG top = (std::max)(0L, rect.top);
        const LONG right = (std::min)(static_cast<LONG>(width), rect.right);
        const LONG bottom = (std::min)(static_cast<LONG>(height), rect.bottom);
        if (right <= left || bottom <= top) {
            return;
        }
        const size_t rowBytes = static_cast<size_t>(right - left) * 4U;
        for (LONG y = top; y < bottom; ++y) {
            const size_t offset =
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(left)) * 4U;
            std::memcpy(m_overflowPresentBits.data() + offset, m_overflowBaseBits.data() + offset,
                rowBytes);
        }
    };

    auto expandDirty = [&](RECT rect) -> RECT {
        rect.left = (std::max)(0L, rect.left - 8);
        rect.top = (std::max)(0L, rect.top - 8);
        rect.right = (std::min)(static_cast<LONG>(width), rect.right + 8);
        rect.bottom = (std::min)(static_cast<LONG>(height), rect.bottom + 8);
        return rect;
    };

    auto gearDirty = [&]() -> RECT {
        // Gear hover scales ~30% about its center; dirty must cover the wipe.
        constexpr float kGearHoverScale = 1.30F;
        const int idle = static_cast<int>(m_overflowGearExtent);
        const int hoverExt = std::max(1, static_cast<int>(std::lround(
            static_cast<float>(idle) * kGearHoverScale)));
        const int half = (std::max)(idle, hoverExt) / 2 + 4;
        const int centerX = m_overflowGearX + idle / 2;
        const int centerY = m_overflowGearY + idle / 2;
        RECT r{
            static_cast<LONG>((std::max)(0, centerX - half)),
            static_cast<LONG>((std::max)(0, centerY - half)),
            static_cast<LONG>((std::min)(width, centerX + half + 1)),
            static_cast<LONG>((std::min)(height, centerY + half + 1))};
        return r;
    };

    RECT dirty{};
    bool haveDirty = false;
    if (m_overflowHoverDirtyValid) {
        restoreRect(m_overflowHoverDirty);
        dirty = m_overflowHoverDirty;
        haveDirty = true;
    }

    RECT chevronDirty[kQsChevronTiles]{};
    for (size_t tile = 0; tile < kQsChevronTiles; ++tile) {
        if (m_qsChevronDrawn[tile] || m_qsChevronAlpha[tile] > 0.0F) {
            chevronDirty[tile] = QsChevronGlyphRect(tile);
            restoreRect(chevronDirty[tile]);
        }
    }
    // System Tray row arrows: cleared from the arrow-free base before the
    // hover plate is re-applied, then faded back in on top of it.
    const bool trayArrows = m_qsPage == QuickSettingsPage::SystemTray && !m_qsTrayArrowRects.empty();
    if (trayArrows) {
        for (const RECT& area : m_qsTrayArrowRects) {
            restoreRect(area);
        }
    }

    if (m_overflowHover >= 0 && static_cast<size_t>(m_overflowHover) < m_overflowHits.size()) {
        const TrayFlyoutHit& hit = m_overflowHits[static_cast<size_t>(m_overflowHover)];
        ApplyOverflowHoverHighlight(m_overflowPresentBits.data(), width, height, hit);
        RECT next = (hit.kind == TrayFlyoutHitKind::Settings && m_overflowGearExtent > 0U)
            ? gearDirty()
            : expandDirty(OverflowHoverBounds(hit));
        if (!haveDirty) {
            dirty = next;
            haveDirty = true;
        } else {
            dirty.left = (std::min)(dirty.left, next.left);
            dirty.top = (std::min)(dirty.top, next.top);
            dirty.right = (std::max)(dirty.right, next.right);
            dirty.bottom = (std::max)(dirty.bottom, next.bottom);
        }
        m_overflowHoverDirty = next;
        m_overflowHoverDirtyValid = true;
    } else {
        m_overflowHoverDirtyValid = false;
    }

    PaintQsTileChevrons(m_overflowPresentBits.data(), width, height);
    if (trayArrows) {
        PaintQsTrayArrows(m_overflowPresentBits.data(), width, height);
        for (const RECT& area : m_qsTrayArrowRects) {
            if (!haveDirty) {
                dirty = area;
                haveDirty = true;
            } else {
                UnionInto(dirty, area);
            }
        }
    }
    for (const RECT& next : chevronDirty) {
        if (next.right <= next.left) {
            continue;
        }
        if (!haveDirty) {
            dirty = next;
            haveDirty = true;
        } else {
            dirty.left = (std::min)(dirty.left, next.left);
            dirty.top = (std::min)(dirty.top, next.top);
            dirty.right = (std::max)(dirty.right, next.right);
            dirty.bottom = (std::max)(dirty.bottom, next.bottom);
        }
    }

    if (!PresentLayeredBits(m_overflowWindow, origin, m_overflowPresentSize.cx,
            m_overflowPresentSize.cy, m_overflowPresentBits.data(), m_overflowPresentBits.size(),
            m_overflowLayerDib, haveDirty ? &dirty : nullptr, true)) {
        return;
    }
    if (!IsWindowVisible(m_overflowWindow)) {
        ShowWindow(m_overflowWindow, SW_SHOWNA);
    }
}

void DockApp::PaintOverflowLiveFast() {
    if (m_qsReorderActive) {
        m_qsReorderPaintPending = true;
        return;
    }
    POINT origin{};
    LONG caret = m_overflowCaretX;
    if (m_overflowUnderlayBits.empty() || m_overflowWindow == nullptr ||
        m_overflowPresentSize.cx <= 0 || m_overflowPresentSize.cy <= 0 ||
        m_overflowPresentSize.cx != m_overflowSize.cx ||
        m_overflowPresentSize.cy != m_overflowSize.cy ||
        (!m_qsMeterValid && !m_qsScrubValid && !m_qsTempsValid &&
            !m_qsBoostStatusValid && !m_qsBtStatusValid && !m_qsTrayStatusValid &&
            !m_qsFansStatusValid && !m_qsBatteryStatusValid) ||
        m_overflowUnderlayBits.size() != m_overflowPresentBits.size() ||
        !OverflowScreenOrigin(origin, caret)) {
        PaintOverflowPopup();
        return;
    }
    m_overflowCaretX = caret;
    const int width = SaturatedInt(m_overflowPresentSize.cx);
    const int height = SaturatedInt(m_overflowPresentSize.cy);
    const float scale = static_cast<float>(HostDpi()) / 96.0F;

    auto restoreRect = [&](const RECT& rect) {
        const LONG left = (std::max)(0L, rect.left);
        const LONG top = (std::max)(0L, rect.top);
        const LONG right = (std::min)(static_cast<LONG>(width), rect.right);
        const LONG bottom = (std::min)(static_cast<LONG>(height), rect.bottom);
        if (right <= left || bottom <= top) {
            return;
        }
        const size_t rowBytes = static_cast<size_t>(right - left) * 4U;
        for (LONG y = top; y < bottom; ++y) {
            const size_t offset =
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(left)) * 4U;
            std::memcpy(m_overflowPresentBits.data() + offset, m_overflowUnderlayBits.data() + offset,
                rowBytes);
            if (m_overflowBaseBits.size() == m_overflowPresentBits.size()) {
                std::memcpy(m_overflowBaseBits.data() + offset, m_overflowUnderlayBits.data() + offset,
                    rowBytes);
            }
        }
    };

    auto expandDirty = [&](RECT rect) -> RECT {
        rect.left = (std::max)(0L, rect.left - 10);
        rect.top = (std::max)(0L, rect.top - 10);
        rect.right = (std::min)(static_cast<LONG>(width), rect.right + 10);
        rect.bottom = (std::min)(static_cast<LONG>(height), rect.bottom + 10);
        return rect;
    };

    // Only elements whose drawn output changed are restored and presented: a
    // mic-level tick no longer drags the scrub (rows away) into the dirty box.
    int64_t meterSig = -1;
    int64_t scrubSig = -1;
    QsLiveSignatures(meterSig, scrubSig);
    const bool meter = m_qsMeterValid && meterSig != m_qsMeterPaintedSig;
    const bool scrub = m_qsScrubValid && scrubSig != m_qsScrubPaintedSig;
    const int64_t mediaTimeSig = QsMediaTimeSignature();
    const bool mediaTime = m_qsScrubValid && mediaTimeSig != m_qsMediaTimePaintedSig;
    // Temperature values only when a new reading arrived; mic-meter frames
    // leave those rects (and their text) untouched.
    const bool temps = m_qsTempsValid && m_qsTempsDirty;
    m_qsTempsDirty = false;
    const bool boost = m_qsBoostStatusValid && m_qsBoostStatusDirty;
    m_qsBoostStatusDirty = false;
    const bool bluetooth = m_qsBtStatusValid && m_qsBtStatusDirty;
    m_qsBtStatusDirty = false;
    const bool tray = m_qsTrayStatusValid && m_qsTrayStatusDirty;
    m_qsTrayStatusDirty = false;
    const bool fans = m_qsFansStatusValid && m_qsFansStatusDirty;
    m_qsFansStatusDirty = false;
    const bool battery = m_qsBatteryStatusValid && m_qsBatteryStatusDirty;
    m_qsBatteryStatusDirty = false;

    RECT targets[11]{};
    size_t targetCount = 0;
    auto target = [&](bool use, const RECT& rect) {
        if (use && rect.right > rect.left && rect.bottom > rect.top) {
            targets[targetCount++] = expandDirty(rect);
        }
    };
    target(meter, m_qsMeterRect);
    target(scrub, m_qsMediaLiveRect);
    target(mediaTime, m_qsMediaTimeRect);
    target(temps, m_qsTempCpuRect);
    target(temps, m_qsTempGpuRect);
    target(boost, m_qsBoostStatusRect);
    target(bluetooth, m_qsBtStatusRect);
    target(tray, m_qsTrayStatusRect);
    target(fans, m_qsFansStatusRect);
    target(battery, m_qsBatteryDiscRect);
    target(battery, m_qsBatteryStatusRect);
    if (targetCount == 0) {
        return;
    }
    RECT dirty = targets[0];
    for (size_t index = 1; index < targetCount; ++index) {
        UnionInto(dirty, targets[index]);
    }
    // The base sync below copies the whole dirty box from present to base, so
    // hover chrome and tile arrows inside it are first reset from the clean
    // base and re-applied once afterwards (re-applying without the reset
    // stacked the hover plate on every tick).
    bool hoverReset = false;
    if (m_overflowHoverDirtyValid && RectsOverlap(m_overflowHoverDirty, dirty) &&
        m_overflowBaseBits.size() == m_overflowPresentBits.size()) {
        const RECT copied = CopyFrameRect(m_overflowPresentBits.data(), m_overflowBaseBits.data(), width, height,
            m_overflowHoverDirty);
        if (copied.right > copied.left) {
            UnionInto(dirty, copied);
        }
        hoverReset = true;
    }
    const unsigned chevrons = ClearQsTileChevrons(&dirty, &dirty);
    for (size_t index = 0; index < targetCount; ++index) {
        restoreRect(targets[index]);
    }

    // includeBoost / includeBluetooth only when their rect was restored;
    // otherwise meter ticks would DrawFlyoutText over existing glyphs
    // (fake-bold regression from PR #26).
    PaintQsLiveOverlays(m_overflowPresentBits.data(), width, height, scale, temps, boost, bluetooth, meter, scrub,
        tray, mediaTime, fans, battery);
    if (meter) {
        m_qsMeterPaintedSig = meterSig;
    }
    if (scrub) {
        m_qsScrubPaintedSig = scrubSig;
    }
    if (mediaTime) {
        m_qsMediaTimePaintedSig = mediaTimeSig;
    }
    if (m_overflowBaseBits.size() == m_overflowPresentBits.size()) {
        // Keep base in sync so hover-fast restores still show live meters.
        static_cast<void>(CopyFrameRect(m_overflowBaseBits.data(), m_overflowPresentBits.data(), width, height,
            dirty));
    }
    if (hoverReset && m_overflowHover >= 0 && static_cast<size_t>(m_overflowHover) < m_overflowHits.size()) {
        ApplyOverflowHoverHighlight(m_overflowPresentBits.data(), width, height,
            m_overflowHits[static_cast<size_t>(m_overflowHover)]);
    }
    PaintQsTileChevrons(m_overflowPresentBits.data(), width, height, chevrons);

    if (!PresentLayeredBits(m_overflowWindow, origin, m_overflowPresentSize.cx,
            m_overflowPresentSize.cy, m_overflowPresentBits.data(), m_overflowPresentBits.size(),
            m_overflowLayerDib, &dirty, true)) {
        return;
    }
    if (!IsWindowVisible(m_overflowWindow)) {
        ShowWindow(m_overflowWindow, SW_SHOWNA);
    }
}

void DockApp::PaintOverflowPopup() {
    if (m_qsReorderActive) {
        // The drag owns the frame; rebuild once it settles.
        m_qsReorderPaintPending = true;
        return;
    }
    ProfileScope scope("PaintOverflowPopup");
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi) / 96.0F;
    const LONG padding = std::max(16L, std::lround(18.0F * scale));
    const LONG caretHeight = std::max(10L, std::lround(12.0F * scale));
    const LONG caretWidth = std::max(16L, std::lround(18.0F * scale));
    const LONG radius =
        std::max(16L, std::lround(DOCK_CORNER_RADIUS_PT * scale));
    const LONG shadowMargin = std::max(1L, std::lround(DOCK_SHADOW_MARGIN_PT * scale));
    const LONG gearSize = std::max(18L, std::lround(22.0F * scale));
    const LONG headerHeight = std::max(gearSize, std::max(28L, std::lround(32.0F * scale)));
    RefreshQuickSettingsCache();
    LONG panelWidth = 0;
    LONG contentHeight = 0;
    MeasureQuickSettings(scale, padding, gearSize, headerHeight, panelWidth, contentHeight);
    // Reserve a transparent device-pixel ring outside the actual panel. The
    // panel layout remains the same size; only its layered HWND grows.
    m_overflowSize.cx = panelWidth + shadowMargin * 2L;
    m_overflowSize.cy = contentHeight + caretHeight + shadowMargin * 2L;
    // Hand the layout's glass shapes (window px) to the renderer.
    uint64_t ccHash = (1469598103934665603ULL ^
        (m_config.MacosControlCentreGlass() ? 1ULL : 0ULL)) * 1099511628211ULL;
    {
        std::vector<Renderer::CcShapeDesc> ccShapes;
        ccShapes.reserve(m_qsCcShapes.size());
        for (const QsCcShape& shape : m_qsCcShapes) {
            Renderer::CcShapeDesc desc;
            desc.cx = 0.5F * static_cast<float>(shape.bounds.left + shape.bounds.right) +
                static_cast<float>(shadowMargin);
            desc.cy = 0.5F * static_cast<float>(shape.bounds.top + shape.bounds.bottom) +
                static_cast<float>(shadowMargin);
            desc.hw = 0.5F * static_cast<float>(shape.bounds.right - shape.bounds.left);
            desc.hh = 0.5F * static_cast<float>(shape.bounds.bottom - shape.bounds.top);
            desc.radius = shape.radius;
            for (const float value : {desc.cx, desc.cy, desc.hw, desc.hh, desc.radius}) {
                ccHash = (ccHash ^ static_cast<uint64_t>(std::lround(value * 4.0F))) * 1099511628211ULL;
            }
            ccShapes.push_back(desc);
        }
        m_qsCcDescs = ccShapes;
        m_renderer.SetCcShapes(ccShapes);
    }

    if (m_overflowWindow == nullptr) {
        const wchar_t className[] = L"LiquidGlassDockOverflow";
        WNDCLASSEXW windowClass{sizeof(windowClass)};
        windowClass.lpfnWndProc = &DockApp::OverflowWindowProcedure;
        windowClass.hInstance = m_instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = className;
        if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            Log(L"Could not register the tray overflow window class.");
            return;
        }
        constexpr DWORD extendedStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED |
            WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP;
        m_overflowWindow = CreateWindowExW(extendedStyle, className, L"", WS_POPUP, 0, 0, 1, 1,
            m_window, nullptr, m_instance, this);
        if (m_overflowWindow == nullptr) {
            Log(L"Could not create the tray overflow window.");
            return;
        }
        EnsureWindowCapturable(m_overflowWindow);
        ClearPopupLayeredCorners(m_overflowWindow);
    }

    POINT origin{};
    if (!OverflowScreenOrigin(origin, m_overflowCaretX)) {
        return;
    }

    if (m_overflowSize.cx <= 0 || m_overflowSize.cy <= 0) {
        return;
    }
    if (!EnsureLayerPresentDib(m_overflowLayerDib, m_overflowSize.cx, m_overflowSize.cy) ||
        m_overflowLayerDib.dc == nullptr) {
        return;
    }
    const size_t pixelCount =
        static_cast<size_t>(m_overflowSize.cx) * static_cast<size_t>(m_overflowSize.cy);
    const size_t bytes = pixelCount * 4U;
    m_overflowPresentBits.resize(bytes);
    uint8_t* pixels = m_overflowPresentBits.data();
    HDC memory = m_overflowLayerDib.dc;

    if (m_overflowGlassCcHash != ccHash) {
        m_overflowGlass.clear();
    }
    if (OverflowGlassValid(origin)) {
        ProfileScope scopeGlassHit("OverflowGlass-cache-hit");
        std::memcpy(pixels, m_overflowGlass.data(), bytes);
    } else {
        ProfileScope scopeGlassMiss("OverflowGlass-bake");
        std::memset(pixels, 0, bytes);
        const bool gpuGlass = TryBakePopupGlass(origin, m_overflowSize.cx, m_overflowSize.cy, pixels,
            bytes, true, true, m_searchWindow);
        if (!gpuGlass) {
            HDC screen = GetDC(nullptr);
            if (screen == nullptr) {
                return;
            }
            HDC cpuDc = CreateCompatibleDC(screen);
            if (cpuDc == nullptr) {
                ReleaseDC(nullptr, screen);
                return;
            }
            BITMAPV5HEADER header{};
            header.bV5Size = sizeof(header);
            header.bV5Width = m_overflowSize.cx;
            header.bV5Height = -m_overflowSize.cy;
            header.bV5Planes = 1;
            header.bV5BitCount = 32;
            header.bV5Compression = BI_BITFIELDS;
            header.bV5RedMask = 0x00ff0000U;
            header.bV5GreenMask = 0x0000ff00U;
            header.bV5BlueMask = 0x000000ffU;
            header.bV5AlphaMask = 0xff000000U;
            void* cpuBits = nullptr;
            HBITMAP cpuBitmap = CreateDIBSection(screen, reinterpret_cast<const BITMAPINFO*>(&header),
                DIB_RGB_COLORS, &cpuBits, nullptr, 0);
            if (cpuBitmap == nullptr || cpuBits == nullptr) {
                DeleteDC(cpuDc);
                ReleaseDC(nullptr, screen);
                return;
            }
            HGDIOBJ previousBitmap = SelectObject(cpuDc, cpuBitmap);
            BitBlt(cpuDc, 0, 0, SaturatedInt(m_overflowSize.cx), SaturatedInt(m_overflowSize.cy), screen,
                SaturatedInt(origin.x), SaturatedInt(origin.y), SRCCOPY);
            ReleaseDC(nullptr, screen);
            auto* cpuPixels = static_cast<uint8_t*>(cpuBits);
            // CPU fallback when GlassPS bake is unavailable.
            const float frostAmt = (std::max)(std::clamp(m_config.FrostAmount(), 0.0F, 1.0F),
                DOCK_TEXT_PANEL_FROST_FLOOR);
            const int frostRadius = PopupFrostRadiusPx(frostAmt, scale);
            BoxBlurRgb(cpuPixels, SaturatedInt(m_overflowSize.cx), SaturatedInt(m_overflowSize.cy),
                frostRadius);
            BoxBlurRgb(cpuPixels, SaturatedInt(m_overflowSize.cx), SaturatedInt(m_overflowSize.cy),
                frostRadius);
            BoxBlurRgb(cpuPixels, SaturatedInt(m_overflowSize.cx), SaturatedInt(m_overflowSize.cy),
                frostRadius);

            // Antialiased shape mask: rasterize the rounded body + caret triangle at
            // 2x with GDI, then box-downsample to per-pixel coverage. A 1x GDI mask
            // has hard stair-stepped edges; supersampling smooths them.
            constexpr LONG kMaskSupersample = 2;
            const LONG maskW = m_overflowSize.cx * kMaskSupersample;
            const LONG maskH = m_overflowSize.cy * kMaskSupersample;
            HDC maskDc = CreateCompatibleDC(cpuDc);
            void* maskBits = nullptr;
            HBITMAP maskBitmap = nullptr;
            if (maskDc != nullptr) {
                BITMAPV5HEADER maskHeader = header;
                maskHeader.bV5Width = maskW;
                maskHeader.bV5Height = -maskH;
                maskBitmap = CreateDIBSection(maskDc, reinterpret_cast<const BITMAPINFO*>(&maskHeader),
                    DIB_RGB_COLORS, &maskBits, nullptr, 0);
            }
            if (maskDc != nullptr && maskBitmap != nullptr && maskBits != nullptr) {
                HGDIOBJ previousMask = SelectObject(maskDc, maskBitmap);
                RECT all{0, 0, maskW, maskH};
                FillRect(maskDc, &all, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                HBRUSH whiteBrush = CreateSolidBrush(RGB(255, 255, 255));
                HPEN whitePen = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
                HGDIOBJ previousBrush = SelectObject(maskDc, whiteBrush);
                HGDIOBJ previousPen = SelectObject(maskDc, whitePen);
                const LONG bodyBottom = m_overflowSize.cy - shadowMargin - caretHeight;
                const LONG bodyLeft = shadowMargin;
                const LONG bodyRight = m_overflowSize.cx - shadowMargin;
                RoundRect(maskDc, SaturatedInt(bodyLeft * kMaskSupersample),
                    SaturatedInt(shadowMargin * kMaskSupersample),
                    SaturatedInt(bodyRight * kMaskSupersample),
                    SaturatedInt(bodyBottom * kMaskSupersample),
                    SaturatedInt(radius * 2L * kMaskSupersample),
                    SaturatedInt(radius * 2L * kMaskSupersample));
                POINT triangle[3] = {
                    {(m_overflowCaretX - caretWidth / 2L) * kMaskSupersample,
                        bodyBottom * kMaskSupersample - kMaskSupersample},
                    {(m_overflowCaretX + caretWidth / 2L) * kMaskSupersample,
                        bodyBottom * kMaskSupersample - kMaskSupersample},
                    {m_overflowCaretX * kMaskSupersample,
                        (m_overflowSize.cy - shadowMargin) * kMaskSupersample - kMaskSupersample},
                };
                Polygon(maskDc, triangle, 3);
                SelectObject(maskDc, previousPen);
                SelectObject(maskDc, previousBrush);
                DeleteObject(whitePen);
                DeleteObject(whiteBrush);
                auto* mask = static_cast<uint8_t*>(maskBits);
                const LONG glassW = m_overflowSize.cx;
                const LONG glassH = m_overflowSize.cy;
                // 1. Per-pixel shape coverage from the supersampled mask.
                std::vector<float> coverage(pixelCount);
                const float kMaskSamples =
                    static_cast<float>(kMaskSupersample * kMaskSupersample);
                for (LONG y = 0; y < glassH; ++y) {
                    for (LONG x = 0; x < glassW; ++x) {
                        unsigned covered = 0;
                        for (LONG sampleY = 0; sampleY < kMaskSupersample; ++sampleY) {
                            const size_t maskRow = (static_cast<size_t>(y) * kMaskSupersample +
                                static_cast<size_t>(sampleY)) *
                                static_cast<size_t>(maskW);
                            for (LONG sampleX = 0; sampleX < kMaskSupersample; ++sampleX) {
                                covered += mask[(maskRow + static_cast<size_t>(x) * kMaskSupersample +
                                    static_cast<size_t>(sampleX)) *
                                    4U];
                            }
                        }
                        coverage[static_cast<size_t>(y) * glassW + x] =
                            static_cast<float>(covered) / (255.0F * kMaskSamples);
                    }
                }
                // 2. Rim-light field: blurred coverage minus coverage forms an inner
                // edge band, mirroring the shader's exp(-distance/2.6dpi) rim.
                std::vector<float> blurredCoverage = coverage;
                BoxBlurFloatPlane(blurredCoverage, SaturatedInt(glassW), SaturatedInt(glassH),
                    std::max(1, static_cast<int>(std::lround(2.6F * scale))));
                // 3. Dock glass recipe per pixel: tint mix, polish lerp, rim light,
                // gradient-noise dither, shape mask, premultiplied alpha. Constants
                // shared with GlassPS via DockTheme.hlsli.
                // Same liquid-glass face as the dock (calibrated tone map + rim).
                ApplyLiquidGlassFace(cpuPixels, SaturatedInt(glassW), SaturatedInt(glassH), coverage,
                    blurredCoverage, m_config.FrostAmount(), true, m_config.LightPanels());
                ApplyPopupOuterShadow(cpuPixels, SaturatedInt(glassW), SaturatedInt(glassH),
                    static_cast<int>(shadowMargin), static_cast<float>(radius), scale);
                SelectObject(maskDc, previousMask);
                DeleteObject(maskBitmap);
                DeleteDC(maskDc);
            }
            std::memcpy(pixels, cpuPixels, bytes);
            SelectObject(cpuDc, previousBitmap);
            DeleteObject(cpuBitmap);
            DeleteDC(cpuDc);
        } // !gpuGlass

        m_overflowGlass.assign(pixels, pixels + bytes);
        m_overflowGlassSize = m_overflowSize;
        m_overflowGlassOrigin = origin;
        m_overflowGlassCaretX = m_overflowCaretX;
        m_overflowGlassFrost = m_config.FrostAmount();
        m_overflowGlassCcHash = ccHash;
    }
    const int width = SaturatedInt(m_overflowSize.cx);
    const int height = SaturatedInt(m_overflowSize.cy);
    EnsureOverflowFonts(scale);
    HFONT titleFont = m_overflowTitleFont;
    HFONT sectionFont = m_overflowSectionFont;
    HFONT labelFont = m_overflowLabelFont;
    HFONT statusFont = m_overflowStatusFont;
    // Hover chrome is applied after a base frame is cached so mouse moves can
    // repaint with PaintOverflowHoverFast (no blur / text / icon redraw).
    const int pendingHover = m_overflowHover;
    m_overflowHits.clear();

    // Underlay pass: meter/scrub tracks at empty levels. Live overlays then paint
    // real peaks/progress so meters can update via UpdateLayeredWindowIndirect.
    m_qsPaintUnderlayPass = true;
    {
        ProfileScope scopeQs("PaintQuickSettings");
        PaintQuickSettings(pixels, width, height, memory, scale, padding, panelWidth, gearSize,
            headerHeight, titleFont, sectionFont, labelFont, statusFont);
    }
    m_qsPaintUnderlayPass = false;
    m_qsTempsDirty = false;

    m_overflowUnderlayBits.resize(bytes);
    std::memcpy(m_overflowUnderlayBits.data(), pixels, bytes);
    PaintQsLiveOverlays(pixels, width, height, scale);
    if (m_qsPage == QuickSettingsPage::Fans && m_qsFansViewportValid) {
        PaintFansViewportInto(pixels, width, height, scale, true, -1);
    }
    QsLiveSignatures(m_qsMeterPaintedSig, m_qsScrubPaintedSig);
    m_qsMediaTimePaintedSig = QsMediaTimeSignature();

    m_overflowBaseBits.resize(bytes);
    std::memcpy(m_overflowBaseBits.data(), pixels, bytes);
    m_overflowHoverDirtyValid = false;
    if (pendingHover >= 0 && static_cast<size_t>(pendingHover) < m_overflowHits.size()) {
        const TrayFlyoutHit& hit = m_overflowHits[static_cast<size_t>(pendingHover)];
        ApplyOverflowHoverHighlight(pixels, width, height, hit);
        // Same box PaintOverflowHoverFast records, so the next hover change
        // restores this plate instead of leaving it behind.
        const RECT hoverBounds = OverflowHoverBounds(hit);
        m_overflowHoverDirty = RECT{(std::max)(0L, hoverBounds.left - 8), (std::max)(0L, hoverBounds.top - 8),
            (std::min)(static_cast<LONG>(width), hoverBounds.right + 8),
            (std::min)(static_cast<LONG>(height), hoverBounds.bottom + 8)};
        m_overflowHoverDirtyValid = true;
    }
    PaintQsTileChevrons(pixels, width, height);
    PaintQsTrayArrows(pixels, width, height);
    m_overflowPresentSize = m_overflowSize;
    PresentOverflowLayer();
    if (m_overflowWindow != nullptr) {
        // Window now exists: kick (or re-arm) the network/COM cache worker.
        // RefreshQuickSettingsCache may have run before CreateWindow on first open.
        const ULONGLONG now = GetTickCount64();
        if (m_qsCache.stampNetwork == 0 || now - m_qsCache.stampNetwork >= 2500ULL ||
            m_qsCache.stampNight == 0 || now - m_qsCache.stampNight >= 8000ULL) {
            RequestQuickSettingsCacheAsync(m_overflowWindow, kQsCacheResultMessage, m_qsPage);
        }
        if (m_qsPage == QuickSettingsPage::Power) {
            SetTimer(m_overflowWindow, kEnergySampleTimerId, 2000, nullptr);
            RequestEnergyAppsAsync(m_overflowWindow, kQsEnergyResultMessage);
        } else {
            KillTimer(m_overflowWindow, kEnergySampleTimerId);
        }
        if (m_qsPage == QuickSettingsPage::Home) {
            // Temperature worker keep-alive; the worker itself polls every ~500 ms.
            SetTimer(m_overflowWindow, kQsTempsTimerId, 500, nullptr);
            RequestQuickSettingsTemps(m_overflowWindow, kQsTempsResultMessage);
        } else {
            KillTimer(m_overflowWindow, kQsTempsTimerId);
        }
        // UI live timer only publishes background peak / rate-limited media; keep
        // ~40 ms on meter pages so the underlay present stays smooth.
        const bool fastMeter = m_qsPage == QuickSettingsPage::Home ||
            m_qsPage == QuickSettingsPage::Microphone;
        SetTimer(m_overflowWindow, kQsLiveTimerId, fastMeter ? 40U : 500U, nullptr);
    }
}

UINT DockApp::DesiredTrayIntervalMs() const noexcept {
    if (IsOverflowOpen()) {
        return kTrayIntervalMs;
    }
    // No-seconds clock: wake just after the next minute instead of a fixed idle poll.
    SYSTEMTIME localTime{};
    GetLocalTime(&localTime);
    const UINT msIntoMinute =
        static_cast<UINT>(localTime.wSecond) * 1000U + static_cast<UINT>(localTime.wMilliseconds);
    const UINT msToBoundary = (msIntoMinute >= 60000U) ? 1000U : (60000U - msIntoMinute);
    // Small pad so GetTimeFormatEx sees the new minute; clamp away from 0.
    return std::clamp(msToBoundary + 75U, 200U, 60000U);
}

void DockApp::StartTrayTimer() noexcept {
    if (m_window != nullptr &&
        !wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        SetTimer(m_window, kTrayTimerId, DesiredTrayIntervalMs(), nullptr);
    }
}

void DockApp::StopTrayTimer() noexcept {
    if (m_window != nullptr) {
        KillTimer(m_window, kTrayTimerId);
    }
}

void DockApp::UpdatePrimaryMonitor() {
    const HMONITOR primary = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO information{sizeof(information)};
    if (GetMonitorInfoW(primary, &information) == FALSE) {
        throw std::runtime_error("GetMonitorInfoW for primary monitor failed.");
    }
    if (m_primaryBounds.left != information.rcMonitor.left ||
        m_primaryBounds.top != information.rcMonitor.top ||
        m_primaryBounds.right != information.rcMonitor.right ||
        m_primaryBounds.bottom != information.rcMonitor.bottom) {
        m_workAreaExpanded = false;
    }
    m_primaryBounds = information.rcMonitor;

    RECT hostBounds{};
    if (m_hostMonitor != nullptr && MonitorRect(m_hostMonitor, hostBounds)) {
        m_hostBounds = hostBounds;
    } else {
        m_hostMonitor = primary;
        m_hostBounds = m_primaryBounds;
    }
    RefreshDisplayTopologyCache();
}

void DockApp::RefreshDisplayTopologyCache() noexcept {
    m_cachedMonitors.clear();
    EnumDisplayMonitors(nullptr, nullptr, &CollectMonitorBounds,
        reinterpret_cast<LPARAM>(&m_cachedMonitors));
    UINT dpi = 96;
    if (m_hostMonitor != nullptr) {
        UINT dpiX = 96;
        UINT dpiY = 96;
        if (SUCCEEDED(GetDpiForMonitor(m_hostMonitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX > 0) {
            dpi = dpiX;
        }
    } else if (m_window != nullptr) {
        dpi = std::max(GetDpiForWindow(m_window), 96U);
    }
    m_cachedHostDpi = dpi;
    m_fgBorderlessValid = false;
    m_searchHotkeyLastMonitor = nullptr;
    m_searchHotkeyLastMonitorRect = {};
    RefreshTemporaryFullscreenMonitors(false);
    UpdatePillScreenBounds();
}

void DockApp::UpdatePillScreenBounds() noexcept {
    const float scale = static_cast<float>(HostDpi()) / 96.0F;
    const LONG inset = DockShadowMarginPx(scale);
    const LONG left = m_windowX + inset;
    const LONG top = m_currentY + inset;
    const LONG right = m_windowX + static_cast<LONG>(m_dockWidth) - inset;
    const LONG bottom = m_currentY + static_cast<LONG>(m_dockHeight) - inset;
    if (right <= left || bottom <= top) {
        m_pillScreenBounds = {m_windowX, m_currentY,
            m_windowX + static_cast<LONG>(m_dockWidth),
            m_currentY + static_cast<LONG>(m_dockHeight)};
    } else {
        m_pillScreenBounds = {left, top, right, bottom};
    }
}

void DockApp::TrimIdlePopupMemory() noexcept {
    if (!m_rendererInitialized) {
        return;
    }
    if (!IsOverflowOpen() && !IsDockSettingsOpen() && !IsContextMenuOpen() && !IsSearchOpen()) {
        m_renderer.TrimIdlePanelResources();
        static_cast<void>(_heapmin());
    }
}

void DockApp::NoteHostRefreshHz() noexcept {
    UINT hz = 0;
    if (m_hostMonitor != nullptr) {
        MONITORINFOEXW information{};
        information.cbSize = sizeof(information);
        if (GetMonitorInfoW(m_hostMonitor, &information) != FALSE) {
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (EnumDisplaySettingsW(information.szDevice, ENUM_CURRENT_SETTINGS, &mode) != FALSE &&
                mode.dmDisplayFrequency >= 30 && mode.dmDisplayFrequency <= 500) {
                hz = mode.dmDisplayFrequency;
            }
        }
    }
    if (hz == 0) {
        DWM_TIMING_INFO timing{};
        timing.cbSize = sizeof(timing);
        if (SUCCEEDED(DwmGetCompositionTimingInfo(m_window, &timing)) &&
            timing.rateRefresh.uiDenominator != 0) {
            hz = static_cast<UINT>((timing.rateRefresh.uiNumerator +
                                       timing.rateRefresh.uiDenominator / 2) /
                timing.rateRefresh.uiDenominator);
        }
    }
    if (hz < 30 || hz > 500) {
        hz = 60;
    }
    m_hostRefreshHz = hz;
}

UINT DockApp::BackdropFrameIntervalMs() const noexcept {
    const UINT hz = m_hostRefreshHz >= 30 ? m_hostRefreshHz : 60;
    return std::max(1u, 1000u / hz);
}

UINT DockApp::HostDpi() const noexcept {
    return m_cachedHostDpi != 0 ? m_cachedHostDpi : 96U;
}

bool DockApp::AdoptMonitorForCursor(POINT cursor) {
    if (m_hostMonitor != nullptr && active_dock_policy::PointInRect(cursor, m_hostBounds)) {
        return false;
    }
    const HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    RECT bounds{};
    if (!MonitorRect(monitor, bounds)) {
        return false;
    }
    if (m_hostMonitor == monitor && RectsEqual(m_hostBounds, bounds)) {
        return false;
    }

    const UINT previousDpi = HostDpi();
    m_hostMonitor = monitor;
    m_hostBounds = bounds;
    RefreshDisplayTopologyCache();
    NoteHostRefreshHz();
    RebuildLayout(previousDpi != HostDpi());
    PositionOverlayWindows();
    if (IsOverflowOpen()) {
        InvalidateOverflowGlass();
        PaintOverflowPopup();
    }
    if (IsDockSettingsOpen()) {
        InvalidateSettingsGlass();
        PaintSettingsPopup();
    }
    if (m_visibility == VisibilityState::Visible) {
        static_cast<void>(CaptureLiveBackdrop());
        QueueRenderFrame();
    } else if (m_visibility == VisibilityState::Showing) {
        const RECT captureBounds{m_windowX, m_visibleY,
            m_windowX + static_cast<LONG>(m_dockWidth),
            m_visibleY + static_cast<LONG>(m_dockHeight)};
        static_cast<void>(m_renderer.CaptureBackdrop(captureBounds));
        QueueRenderFrame();
    }
    return true;
}

bool DockApp::CaptureLiveBackdrop() {
    ProfileScope scope("CaptureLiveBackdrop");
    if (m_shellFlyoutHold || !m_rendererInitialized || m_visibility == VisibilityState::Hidden) {
        return false;
    }
    // Always BitBlt while visible: GetDC(nullptr)+SRCCOPY reads the composed
    // desktop (wallpaper / windows behind the dock strip) and does not need
    // UIPI access to an elevated foreground app. Skipping here when Task
    // Manager was FG left frost/lensing blank or frozen for the whole session.
    // Elevated-FG cursor lag is handled by the 33 ms watch + WinEvent sync, not
    // by starving the glass timer.
    const RECT captureBounds{m_windowX, m_currentY,
        m_windowX + static_cast<LONG>(m_dockWidth),
        m_currentY + static_cast<LONG>(m_dockHeight)};

    // Affinity stays WDA_NONE so a recording sees the dock. CaptureBackdrop
    // omits this HWND from the glass sample without toggling that.
    bool changed = true;
    const bool captured = m_renderer.CaptureBackdrop(captureBounds, &changed);
    return captured && changed;
}

void DockApp::PumpCatalogMessages(bool waitIfIdle) {
    bool dispatched = false;
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE | PM_QS_SENDMESSAGE) != FALSE) {
        DispatchMessageW(&message);
        dispatched = true;
    }
    const UINT messages[] = {kRefreshApplyMessage, kLayoutApplyMessage, kPinIconMessage};
    for (const UINT messageId : messages) {
        while (PeekMessageW(&message, m_window, messageId, messageId, PM_REMOVE) != FALSE) {
            DispatchMessageW(&message);
            dispatched = true;
        }
    }
    if (waitIfIdle && !dispatched && m_refreshInFlight.load(std::memory_order_relaxed)) {
        Sleep(1);
    }
}

void DockApp::FlushPendingLayout() {
    const bool layout = m_layoutApplyPending;
    const bool tray = m_trayIconsApplyPending;
    if (!layout && !tray) {
        return;
    }
    m_layoutApplyPending = false;
    m_trayIconsApplyPending = false;
    if (layout) {
        UpdateInputRegion();
        PositionOverlayWindows();
        if (m_rendererInitialized) {
            m_renderer.Resize(m_dockWidth, m_dockHeight);
        }
    }
    if (tray) {
        EnsureTrayIcons();
        QueueRenderFrame();
    }
}

void DockApp::CatchUpHiddenCatalog() {
    const double now = QpcSeconds();
    const double budget = wake_policy::CatalogCatchUpBudgetSeconds(now, m_postWakeUntil);
    const bool dirty = m_hiddenCatalogDirty.load(std::memory_order_relaxed);
    const bool stale = !dirty && m_shellHookRegistered &&
        (now - m_lastCatalogCompletedAt.load(std::memory_order_relaxed)) >= 0.4;
    if ((dirty || stale) && !m_refreshInFlight.load(std::memory_order_relaxed)) {
        m_lastWindowRefresh = 0.0;
        RefreshRunningWindows(true);
    }
    if (dirty && budget > 0.0 && m_refreshInFlight.load(std::memory_order_relaxed)) {
        const double deadline = QpcSeconds() + budget;
        while (m_refreshInFlight.load(std::memory_order_relaxed) && QpcSeconds() < deadline) {
            PumpCatalogMessages(true);
        }
    }
    PumpCatalogMessages(false);

    UINT pendingGeneration = 0;
    bool havePending = false;
    {
        const std::lock_guard lock(m_refreshSnapshotMutex);
        if (m_refreshSnapshot.has_value() &&
            m_refreshSnapshot->refreshGeneration == m_refreshGeneration.load()) {
            pendingGeneration = m_refreshSnapshot->refreshGeneration;
            havePending = true;
        }
    }
    if (havePending) {
        ApplyBackgroundRefresh(pendingGeneration);
    }
    FlushPendingLayout();
}

void DockApp::BeginShow() {
    ProfileScope scope("BeginShow");
    if (m_shellFlyoutHold || m_visibility == VisibilityState::Showing ||
        m_visibility == VisibilityState::Visible) {
        return;
    }
    if (!m_rendererInitialized) {
        m_showPendingRenderer = true;
        return;
    }

    HideHoverLabel();
    ++m_showSessionId;
    m_inBeginShow = true;
    struct BeginShowGuard {
        DockApp* app;
        ~BeginShowGuard() { app->m_inBeginShow = false; }
    } beginShowGuard{this};
    if (m_visibility == VisibilityState::Hiding) {
        // Catch-up rebuilds layout. Doing that while Hiding retargets the slide
        // downward; this reveal owns the animation from here.
        m_visibility = VisibilityState::Hidden;
    }
    if (m_layoutDirtyAfterExclusiveFullscreen) {
        m_layoutDirtyAfterExclusiveFullscreen = false;
        RebuildLayout(true);
    }
    CatchUpHiddenCatalog();

    // Fresh desktop under the dock before the first painted frame. The prior
    // hot-path diet started the slide on the cached backdrop and let the timer
    // catch up, which left a few frames of stale frost after the user hid the
    // dock, scrolled, and revealed again. Capture while still SW_HIDE at the
    // visible rect (~6ms typical), including when an elevated app (Task Manager)
    // is FG - desktop BitBlt does not require UIPI into that process.
    m_renderer.InvalidateBackdrop();
    if (m_rendererInitialized) {
        const RECT captureBounds{m_windowX, m_visibleY,
            m_windowX + static_cast<LONG>(m_dockWidth),
            m_visibleY + static_cast<LONG>(m_dockHeight)};
        static_cast<void>(m_renderer.CaptureBackdrop(captureBounds));
    }

    // Tray COM/IPC refresh stays deferred (can be 2-12ms); first paint only
    // needs the backdrop above.
    m_visibility = VisibilityState::Showing;
    m_badges.SetActive(true);
    // Park the renderer over the slide before it is shown, so capture sees the
    // reveal instead of a moving HWND. Clear the position cache because hidden
    // moves keep SWP_NOZORDER; showing must re-assert HWND_TOPMOST.
    m_overlayPosValid = false;
    PositionOverlayWindows();
    ShowWindow(m_window, SW_SHOWNOACTIVATE);
    ShowWindow(m_inputWindow, SW_SHOWNOACTIVATE);
    m_animationFromY = m_currentY;
    m_animationToY = m_visibleY;
    m_animationStartedAt = QpcSeconds();
    StartCursorWatch();
    QueueRenderFrame(false);
}

void DockApp::BeginHide() {
    ProfileScope scope("BeginHide");
    if (m_visibility == VisibilityState::Hidden || m_visibility == VisibilityState::Hiding) {
        return;
    }

    ++m_showSessionId;
    ++m_refreshGeneration;
    m_renderQueued = false;
    StopShellFlyoutWatch();
    CancelDeferredRefresh();
    if (GetCapture() == m_inputWindow) {
        ReleaseCapture();
    }
    ClearPressState();
    m_dropPresentPending = false;
    HideDragGhost();
    HideHoverLabel();
    BeginOverflowHide(false);
    CloseContextMenu();
    StopRefreshTimer();
    StopTrayTimer();
    StopBackdropTimer();
    StopGlint();
    m_badges.SetActive(false);
    m_visibility = VisibilityState::Hiding;
    ShowWindow(m_inputWindow, SW_HIDE);
    // Grow the renderer downward before the first tick so the slide is an
    // offset inside a stationary window.
    PositionOverlayWindows();
    m_animationFromY = m_currentY;
    m_animationToY = m_hiddenY;
    m_animationStartedAt = QpcSeconds();
}

void DockApp::AdvanceAnimation() {
    ProfileScope scope("AdvanceAnimation");
    const double duration = m_config.RevealDurationSeconds();
    const double elapsed = SecondsSinceAnimationStarted();
    const double linear = duration <= 0.0
        ? 1.0
        : std::clamp(elapsed / duration, 0.0, 1.0);
    const double eased = linear * linear * (3.0 - 2.0 * linear);
    m_currentY = std::lround(static_cast<double>(m_animationFromY) +
        static_cast<double>(m_animationToY - m_animationFromY) * eased);
    if (!(m_visibility == VisibilityState::Hiding && linear >= 1.0)) {
        PositionOverlayWindows();
        RenderFrame();
    }

    if (linear < 1.0) {
        return;
    }

    if (m_visibility == VisibilityState::Showing) {
        m_visibility = VisibilityState::Visible;
        m_currentY = m_visibleY;
        PositionOverlayWindows();
        StartRefreshTimer();
        StartTrayTimer();
        StartBackdropTimer();
        ScheduleDeferredRefresh();
        UpdateHoverLabel();
        UpdateGlintTarget(m_lastCursor);
        PostMessageW(m_window, kBeginShowDeferredMessage, static_cast<WPARAM>(m_showSessionId), 0);
        return;
    }

    m_visibility = VisibilityState::Hidden;
    m_currentY = m_hiddenY;
    StopBackdropTimer();
    StopGlint();
    // Hidden catalog updates are event-driven (0 Hz timer when hooks are active).
    StartRefreshTimer();
    StopTrayTimer();
    BeginOverflowHide(false);
    CloseContextMenu();
    ClearPressState();
    HideHoverLabel();
    ClearHoverLabelCache(true);
    ReleaseLayerPresentDib(m_hoverLabelDib);
    ShowWindow(m_inputWindow, SW_HIDE);
    ShowWindow(m_window, SW_HIDE);
    PositionOverlayWindows();
    if (m_rendererInitialized && !IsSearchOpen()) {
        m_renderer.ReleaseHiddenResources();
        static_cast<void>(_heapmin());
    }
    SyncCursorWatchInterval();
}

void DockApp::QueueRenderFrame(bool allowBlockingGpuWait) {
    // Sticky non-blocking: once any coalesced request opts out of the vsync/GPU
    // wait, the shared frame stays non-blocking until it is consumed.
    if (!allowBlockingGpuWait) {
        m_renderAllowBlockingGpuWait = false;
    }
    if (m_renderQueued || !m_rendererInitialized || m_visibility == VisibilityState::Hidden) {
        return;
    }
    m_renderQueued = true;
    PostMessageW(m_window, kRenderMessage, 0, 0);
}

bool DockApp::RenderFrame(bool allowBlockingGpuWait) {
    ProfileScope scope("RenderFrame");
    if (!m_rendererInitialized || m_visibility == VisibilityState::Hidden) {
        return false;
    }

    const bool hideDraggedSlot = m_dragAnim.IsDragOrSettling() && m_dragGhostBitmap != nullptr &&
        m_draggedIcon >= 0;
    for (size_t index = 0; index < m_iconRenderData.size(); ++index) {
        DockIconRenderData& icon = m_iconRenderData[index];
        const int idx = static_cast<int>(index);
        icon.hovered = !IsDragActive() && idx == m_hoveredIcon;
        icon.dragged = idx == m_draggedIcon;
        // Reuse the pressed 50% darken path for Trash OLE drag-over feedback.
        icon.pressed = !IsDragActive() &&
            (idx == m_pressedIcon ||
                (m_trashDragOver && idx == m_trashIndex));
        if (hideDraggedSlot && idx == m_draggedIcon) {
            icon.offsetX = -32000.0F;
            icon.offsetY = -32000.0F;
            icon.runningDotAlpha = 0.0F;
        } else {
            icon.offsetX = m_dragAnim.IconOffsetX(idx);
            icon.offsetY = 0.0F;
            icon.runningDotAlpha = m_dragAnim.RunningDotAlphaFor(idx);
        }
    }

    DockRenderState state;
    state.width = m_dockWidth;
    state.height = m_dockHeight;
    // FrostAmount 0 = clear glass (legacy toggle off): translucent optics.
    // FrostAmount 1 = full mica (legacy toggle on): opaque frosted plate.
    // In between, alpha and blur strength track the slider continuously.
    const float frostAmount = m_config.FrostAmount();
    const bool macosLiquidGlass = m_config.MacosLiquidGlass();
    state.macosLiquidGlass = macosLiquidGlass;
    state.glassAlpha = macosLiquidGlass
        ? 1.0f
        : (DOCK_GLASS_ALPHA + (1.0f - DOCK_GLASS_ALPHA) * frostAmount);
    UINT glassFx = 0;
    if (m_config.RimLight()) {
        glassFx |= DOCK_FX_RIM;
    }
    if (m_config.Lensing()) {
        glassFx |= DOCK_FX_LENS;
    }
    if (m_config.Dispersion()) {
        glassFx |= DOCK_FX_DISPERSION;
    }
    if (frostAmount > 0.001f) {
        glassFx |= DOCK_FX_BLUR;
    }
    // Tint is no longer a settings toggle Ã¢â‚¬â€ the calibrated face tone map is
    // always applied; keep the FX bit set so older shader paths stay armed.
    glassFx |= DOCK_FX_TINT;
    if (m_config.Specular()) {
        glassFx |= DOCK_FX_SPECULAR;
    }
    if (m_config.DropShadow()) {
        glassFx |= DOCK_FX_SHADOW;
    }
    if (m_config.DepthShade()) {
        glassFx |= DOCK_FX_THICKNESS;
    }
    // Pack live icon count in bits 8-13 (halos) and frost amount 0..255 in
    // bits 16-23 so the glass/blur shaders can scale mica continuously.
    // Low 8 bits stay the DOCK_FX_* toggle mask.
    const UINT haloSlots = std::min(static_cast<UINT>(m_iconRenderData.size()), 63u);
    const UINT frostByte = static_cast<UINT>(std::lround(std::clamp(frostAmount, 0.0f, 1.0f) * 255.0f));
    state.fxFlags = (frostByte << 16) | (haloSlots << 8) | glassFx;
    state.dockScale = m_dockScale;
    if (m_config.Specular() && m_glintStrength > 0.001F) {
        state.glintX = m_glintX;
        state.glintY = m_glintY;
        state.glintStrength = m_glintStrength;
    }
    state.pillHalfWidthInsetPx = m_dragAnim.PillHalfWidthInsetPx();
    state.showDevBounds = m_config.ShowDevBounds();
    UpdateChromeInkTarget();
    state.chromeDarkInk = m_chromeInk;
    // Glint and drag-reorder animation frames are cosmetic: drop one rather
    // than wait on the GPU (the settle frame in TickGlint is allowed to wait).
    const bool dragOrDotAnim = IsDragActive() || m_dragAnim.IsDotFadingIn();
    state.skipIfGpuBusy = m_dropPresentPending || dragOrDotAnim ||
        (m_glintTimerRunning && !IsAnimating());
    state.allowBlockingGpuWait = allowBlockingGpuWait && !IsAnimating() && !dragOrDotAnim &&
        !m_dropPresentPending;
    if (m_dockBadges.empty()) {
        state.icons = m_iconRenderData;
    } else {
        // Badges draw after every icon so neighbours never cover them; bounds
        // and sub-pixel offsets follow the live icon animation.
        m_frameIcons.assign(m_iconRenderData.begin(), m_iconRenderData.end());
        for (const DockBadge& badge : m_dockBadges) {
            if (!badge.ready || badge.iconIndex >= m_iconRenderData.size()) {
                continue;
            }
            if (hideDraggedSlot && static_cast<int>(badge.iconIndex) == m_draggedIcon) {
                continue;
            }
            const DockIconRenderData& parent = m_iconRenderData[badge.iconIndex];
            DockIconRenderData data;
            data.kind = DockIconKind::Badge;
            data.textureIndex = badge.textureIndex;
            data.bounds = BadgeBounds(parent.bounds, badge.width, badge.height);
            data.offsetX = parent.offsetX;
            data.offsetY = parent.offsetY;
            m_frameIcons.push_back(data);
        }
        state.icons = m_frameIcons;
    }
    return m_renderer.Render(state);
}

void DockApp::OnBackdropTick() {
    if (m_visibility == VisibilityState::Hidden ||
        m_visibility == VisibilityState::Hiding ||
        wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        StopBackdropTimer();
        return;
    }
    bool active = false;
    if (m_rendererInitialized) {
        m_renderer.PollDesktopChanges(m_hostMonitor);
    }
    if (m_visibility == VisibilityState::Visible && !IsDragActive() &&
        QpcSeconds() >= m_suppressBackdropUntil) {
        if (CaptureLiveBackdrop()) {
            QueueRenderFrame(false);
            active = true;
        }
    }
    if (TickLivePopupGlass() || (m_rendererInitialized && m_renderer.IsLiveGlassPanelPending())) {
        active = true;
    }
    if (m_rendererInitialized) {
        if (m_renderer.HadDesktopActivity()) {
            active = true;
        }
        m_renderer.FinishDesktopChangePoll();
    }
    const active_dock_policy::BackdropCadence nextCadence =
        active_dock_policy::NextBackdropCadence(active, m_backdropIdleStreak);
    SyncBackdropTimerInterval(nextCadence);
}

void DockApp::StartBackdropTimer() noexcept {
    if (wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        StopBackdropTimer();
        return;
    }
    m_backdropIdleStreak = 0;
    m_backdropTimerAppliedMs = 0;
    NoteHostRefreshHz();
    if (m_backdropFastArmed) {
        DisarmBackdropFastTimer();
    }
    SyncBackdropTimerInterval(active_dock_policy::BackdropCadence::Fast);
}

void DockApp::PromoteBackdropTimer() noexcept {
    if (wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff) ||
        m_visibility == VisibilityState::Hidden ||
        m_visibility == VisibilityState::Hiding) {
        return;
    }
    m_backdropIdleStreak = 0;
    SyncBackdropTimerInterval(active_dock_policy::BackdropCadence::Fast);
}

void DockApp::StopBackdropTimer() noexcept {
    m_backdropTimerAppliedMs = 0;
    m_backdropIdleStreak = 0;
    DisarmBackdropFastTimer();
    if (m_window != nullptr) {
        KillTimer(m_window, kBackdropTimerId);
    }
}

bool DockApp::ArmBackdropFastTimer() noexcept {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    const UINT period = BackdropFrameIntervalMs();
    if (m_backdropWaitable == nullptr) {
        m_backdropWaitable = CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    if (m_backdropWaitable == nullptr) {
        return false;
    }
    LARGE_INTEGER due{};
    due.QuadPart = -static_cast<LONGLONG>(period) * 10000LL;
    if (SetWaitableTimer(m_backdropWaitable, &due, period, nullptr, nullptr, FALSE) == FALSE) {
        return false;
    }
    if (m_backdropFastPeriodMs != period) {
        Log(L"Backdrop cadence " + std::to_wstring(m_hostRefreshHz) + L" Hz.");
    }
    m_backdropFastPeriodMs = period;
    m_backdropFastArmed = true;
    return true;
}

void DockApp::DisarmBackdropFastTimer() noexcept {
    if (m_backdropWaitable != nullptr) {
        CancelWaitableTimer(m_backdropWaitable);
    }
    m_backdropFastArmed = false;
}

void DockApp::SyncBackdropTimerInterval(active_dock_policy::BackdropCadence cadence) noexcept {
    if (m_window == nullptr) {
        return;
    }
    if (cadence == active_dock_policy::BackdropCadence::Fast) {
        const UINT period = BackdropFrameIntervalMs();
        if (m_backdropFastArmed && m_backdropFastPeriodMs == period) {
            return;
        }
        KillTimer(m_window, kBackdropTimerId);
        m_backdropTimerAppliedMs = period;
        if (!ArmBackdropFastTimer()) {
            m_backdropFastArmed = false;
            const UINT timerPeriod = std::max(period, 1u);
            SetTimer(m_window, kBackdropTimerId, timerPeriod, nullptr);
        }
        return;
    }
    if (m_backdropFastArmed) {
        DisarmBackdropFastTimer();
        m_backdropTimerAppliedMs = 0;
    }
    const UINT desired = cadence == active_dock_policy::BackdropCadence::Resting
        ? kBackdropRestingIntervalMs
        : kBackdropIdleIntervalMs;
    if (desired == m_backdropTimerAppliedMs) {
        return;
    }
    m_backdropTimerAppliedMs = desired;
    SetTimer(m_window, kBackdropTimerId, desired, nullptr);
}

void DockApp::HandlePointer(POINT cursor) {
    const double now = QpcSeconds();
    if (cursor.x != m_lastCursor.x || cursor.y != m_lastCursor.y) {
        m_lastPointerMotionAt = now;
        if (m_visibility == VisibilityState::Visible && !m_overlayHiddenForFlyout &&
            m_backdropTimerAppliedMs == kBackdropIdleIntervalMs) {
            PromoteBackdropTimer();
        }
    }
    m_lastCursor = cursor;
    m_lastHookEventCount = m_mouseHookService.EventCount();
    m_lastPointerSampleAt = now;
    UpdateGlintTarget(cursor);
    if (IsDragActive()) {
        if (m_draggedIcon >= 0) {
            UpdateDrag(cursor);
        }
        return;
    }
    if (m_shellFlyoutHold || m_screenshot.IsSelectionActive()) {
        return;
    }

    const bool inHotZone = IsCursorInBottomHotZone(cursor);

    if (m_visibility == VisibilityState::Hidden) {
        HideHoverLabel();
        if (inHotZone && !IsForegroundBorderlessFullscreenAt(cursor)) {
            static_cast<void>(AdoptMonitorForCursor(cursor));
            BeginShow();
        } else if (!m_deviceRecovery.IsPending() || !IsCursorOverDock(cursor)) {
            m_showPendingRenderer = false;
        }
        return;
    }

    if (m_visibility == VisibilityState::Hiding) {
        if (inHotZone && !IsForegroundBorderlessFullscreenAt(cursor)) {
            static_cast<void>(AdoptMonitorForCursor(cursor));
            BeginShow();
        }
        return;
    }

    if (inHotZone && !IsForegroundBorderlessFullscreenAt(cursor)) {
        static_cast<void>(AdoptMonitorForCursor(cursor));
    }

    // If a borderless fullscreen game/app took focus while the dock was up,
    // slide away unless the user is actively over the dock or a flyout.
    // Evaluate fullscreen lazily only when the cursor is outside dock/flyouts.
    const bool showingOrVisible =
        m_visibility == VisibilityState::Showing || m_visibility == VisibilityState::Visible;
    if (showingOrVisible && !IsSearchOpen() && !IsCursorOverDock(cursor) &&
        !IsCursorWithinFlyoutZone(cursor) && !IsOverflowOpen()) {
        if (!IsDockSettingsOpen() && !IsContextMenuOpen() &&
            IsForegroundBorderlessFullscreenAt(cursor)) {
            BeginHide();
            return;
        }
        if (!inHotZone) {
            const size_t monIdx =
                active_dock_policy::FindNearestMonitorIndex(cursor, m_cachedMonitors);
            const HMONITOR cursorMon = (monIdx != static_cast<size_t>(-1) && monIdx < m_cachedMonitors.size())
                ? m_cachedMonitors[monIdx].first
                : MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
            if (cursor.y < m_visibleY + DockShadowMarginPx(static_cast<float>(HostDpi()) / 96.0F) ||
                cursorMon != m_hostMonitor) {
                // Quick Settings stays up when a drill-in resizes out from under the
                // cursor. Dismiss is an outside click, Escape, or Back - not mouse-leave.
                BeginHide();
                return;
            }
        }
    }

    const int hovered = IconAtScreenPoint(cursor);
    const int hoveredDivider = DividerAtScreenPoint(cursor);
    if (hovered == m_hoveredIcon && hoveredDivider == m_hoveredDivider) {
        return;
    }
    // Commit both hits before the label decision. Unpinned icons sit past the
    // separator, so the event that enters one still had the divider hovered;
    // UpdateHoverLabel bails while that flag is set, and a later event with
    // the same icon never retries.
    m_hoveredIcon = hovered;
    m_hoveredDivider = hoveredDivider;
    UpdateHoverLabel();
}

LONGLONG DockApp::GlintFrameInterval100ns() const noexcept {
    const UINT hz = m_hostRefreshHz >= 30 ? m_hostRefreshHz : 60;
    return (std::max)(10000LL, 10000000LL / static_cast<LONGLONG>(hz));
}

void DockApp::ArmGlintTimer() noexcept {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    if (m_glintWaitable == nullptr) {
        m_glintWaitable = CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    if (m_glintWaitable != nullptr) {
        LARGE_INTEGER due{};
        due.QuadPart = -GlintFrameInterval100ns();
        if (SetWaitableTimer(m_glintWaitable, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
            m_glintWaitableArmed = true;
            return;
        }
    }
    m_glintWaitableArmed = false;
    if (m_window != nullptr) {
        SetTimer(m_window, kGlintTimerId, BackdropFrameIntervalMs(), nullptr);
    }
}

void DockApp::DisarmGlintTimer() noexcept {
    if (m_glintWaitable != nullptr) {
        CancelWaitableTimer(m_glintWaitable);
    }
    m_glintWaitableArmed = false;
    if (m_window != nullptr) {
        KillTimer(m_window, kGlintTimerId);
    }
}

void DockApp::UpdateGlintTarget(POINT cursor) {
    // Visible only: the show/hide slide renders every frame itself and must
    // never share the thread or frame-skip policy with glint easing.
    const bool active = m_visibility == VisibilityState::Visible && !IsDragActive() &&
        m_config.Specular() && IsCursorOverDock(cursor);
    if (active) {
        const POINT client = ClientFromDockOrigin(cursor, m_windowX, m_currentY);
        m_glintTargetX = static_cast<float>(client.x);
        m_glintTargetY = static_cast<float>(client.y);
        if (m_glintStrength <= 0.001F) {
            // Fade in at the cursor instead of sliding from the last exit point.
            m_glintX = m_glintTargetX;
            m_glintY = m_glintTargetY;
        }
    }
    m_glintTargetStrength = active ? 1.0F : 0.0F;
    const bool fadedOut = m_glintTargetStrength <= 0.0F && m_glintStrength <= 0.001F;
    const bool atTarget = std::abs(m_glintTargetX - m_glintX) < 0.5F &&
        std::abs(m_glintTargetY - m_glintY) < 0.5F &&
        std::abs(m_glintTargetStrength - m_glintStrength) < 0.004F;
    if (fadedOut || atTarget || m_glintTimerRunning || m_window == nullptr ||
        !m_rendererInitialized) {
        return;
    }
    m_glintLastTickAt = QpcSeconds();
    m_glintTimerRunning = true;
    ArmGlintTimer();
}

void DockApp::TickGlint() {
    if (m_visibility != VisibilityState::Visible) {
        StopGlint();
        return;
    }
    const double now = QpcSeconds();
    const float dt = static_cast<float>(std::clamp(now - m_glintLastTickAt, 0.0, 0.1));
    m_glintLastTickAt = now;
    // Exponential easing: the glint trails the cursor slightly (liquid feel)
    // and fades in/out over ~0.2 s.
    constexpr float kFollowSeconds = 0.06F;
    constexpr float kFadeSeconds = 0.18F;
    const float follow = 1.0F - std::exp(-dt / kFollowSeconds);
    const float fade = 1.0F - std::exp(-dt / kFadeSeconds);
    m_glintX += (m_glintTargetX - m_glintX) * follow;
    m_glintY += (m_glintTargetY - m_glintY) * follow;
    m_glintStrength += (m_glintTargetStrength - m_glintStrength) * fade;

    const bool positionSettled = (m_glintTargetStrength <= 0.0F && m_glintStrength < 0.004F) ||
        (std::abs(m_glintTargetX - m_glintX) < 0.5F && std::abs(m_glintTargetY - m_glintY) < 0.5F);
    const bool strengthSettled = std::abs(m_glintTargetStrength - m_glintStrength) < 0.004F;
    if (positionSettled && strengthSettled) {
        m_glintX = m_glintTargetX;
        m_glintY = m_glintTargetY;
        m_glintStrength = m_glintTargetStrength;
        DisarmGlintTimer();
        m_glintTimerRunning = false;
    } else if (m_glintWaitableArmed) {
        ArmGlintTimer();
    }
    QueueRenderFrame(false);
}

void DockApp::UpdateChromeInkTarget() {
    // macOS Tahoe menu bar: items over a light backdrop turn black, over a
    // dark one white, judged on what is directly behind that part of the bar
    // (not the whole bar), with hysteresis so mid-grey does not flicker, and
    // a short crossfade. Here the region is the tray glyphs + clock.
    const uint64_t serial = m_renderer.BackdropChangeSerial();
    if (m_chromeInkKnown && serial == m_chromeInkBackdropSerial) {
        return;
    }
    RECT region{};
    bool any = false;
    for (const DockIconRenderData& icon : m_iconRenderData) {
        if (!icon.adaptiveInk || (icon.kind != DockIconKind::Tray && icon.kind != DockIconKind::Clock)) {
            continue;
        }
        if (!any) {
            region = icon.bounds;
            any = true;
        } else {
            region.left = (std::min)(region.left, icon.bounds.left);
            region.top = (std::min)(region.top, icon.bounds.top);
            region.right = (std::max)(region.right, icon.bounds.right);
            region.bottom = (std::max)(region.bottom, icon.bounds.bottom);
        }
    }
    float luma = 0.0F;
    if (!any || !m_renderer.SampleBackdropLuma(region, luma)) {
        return;
    }
    m_chromeInkBackdropSerial = serial;
    constexpr float kToBlack = 0.58F;
    constexpr float kToWhite = 0.42F;
    if (!m_chromeInkKnown) {
        // First sample: snap, no fade-in from the wrong ink.
        m_chromeInkTarget = luma >= 0.5F ? 1.0F : 0.0F;
        m_chromeInk = m_chromeInkTarget;
        m_chromeInkKnown = true;
        return;
    }
    if (luma >= kToBlack) {
        m_chromeInkTarget = 1.0F;
    } else if (luma <= kToWhite) {
        m_chromeInkTarget = 0.0F;
    }
    if (m_chromeInk != m_chromeInkTarget && !m_chromeInkTimerRunning && m_window != nullptr) {
        m_chromeInkLastTickAt = QpcSeconds();
        m_chromeInkTimerRunning = true;
        SetTimer(m_window, kChromeInkTimerId, kGlintIntervalMs, nullptr);
    }
}

void DockApp::TickChromeInk() {
    const double now = QpcSeconds();
    const float dt = static_cast<float>(std::clamp(now - m_chromeInkLastTickAt, 0.0, 0.1));
    m_chromeInkLastTickAt = now;
    // Linear 0.25 s ramp; the shader applies smoothstep for an ease-in-out.
    constexpr float kFadeSeconds = 0.25F;
    const float step = dt / kFadeSeconds;
    if (m_chromeInk < m_chromeInkTarget) {
        m_chromeInk = (std::min)(m_chromeInkTarget, m_chromeInk + step);
    } else {
        m_chromeInk = (std::max)(m_chromeInkTarget, m_chromeInk - step);
    }
    if (m_chromeInk == m_chromeInkTarget || m_visibility != VisibilityState::Visible) {
        m_chromeInk = m_chromeInkTarget;
        KillTimer(m_window, kChromeInkTimerId);
        m_chromeInkTimerRunning = false;
    }
    QueueRenderFrame(false);
}

void DockApp::StopChromeInk() noexcept {
    if (m_chromeInkTimerRunning && m_window != nullptr) {
        KillTimer(m_window, kChromeInkTimerId);
    }
    m_chromeInkTimerRunning = false;
}

void DockApp::StopGlint() noexcept {
    if (m_glintTimerRunning || m_glintWaitableArmed) {
        DisarmGlintTimer();
    }
    m_glintTimerRunning = false;
    m_glintStrength = 0.0F;
    m_glintTargetStrength = 0.0F;
}

void DockApp::UpdateDividerScaleDrag(POINT screenCursor) {
    const UINT dpi = GetDpiForWindow(m_window);
    const float dpiScale = dpi == 0 ? 1.0F : static_cast<float>(dpi) / 96.0F;
    const float deltaY = static_cast<float>(m_scaleDragStartY - screenCursor.y);
    const float deltaScale = deltaY / (250.0F * dpiScale);
    const float newScale = std::clamp(m_scaleDragStartValue + deltaScale, kMinDockScale, kMaxDockScale);
    if (std::abs(newScale - m_dockScale) < 0.001F) {
        return;
    }

    m_dockScale = newScale;
    m_config.SetDockScale(m_dockScale);
    RebuildLayout(false);
    QueueRenderFrame();
}

std::vector<DockApp::ContextItem> DockApp::BuildContextItems(int icon, DisplayApp& outApp,
    bool& outHasApp, bool& outIsSpecial) const {
    std::vector<ContextItem> items;
    outApp = {};
    outHasApp = icon >= 0 && static_cast<size_t>(icon) < m_displayApps.size() &&
        !IsLayoutOnlyTarget(m_displayApps[static_cast<size_t>(icon)].app.target) &&
        !IsTrayRenderIndex(icon) && !IsTrashRenderIndex(icon);
    outIsSpecial = outHasApp && IsSpecialDockTarget(m_displayApps[static_cast<size_t>(icon)].app.target);
    const bool showBounds = m_config.ShowDevBounds();
    if (IsTrashRenderIndex(icon)) {
        ContextItem open;
        open.command = kContextTrashOpen;
        open.label = L"Open";
        open.glyph = L'\uE8A7';
        items.push_back(std::move(open));
        ContextItem empty;
        empty.command = kContextTrashEmpty;
        empty.label = L"Empty Recycle Bin";
        empty.glyph = L'\uE74D';
        empty.disabled = m_trashState.isEmpty || m_trashState.itemCount == 0;
        items.push_back(std::move(empty));
        ContextItem props;
        props.command = kContextTrashProperties;
        props.label = L"Properties";
        props.glyph = L'\uE90F';
        props.separatorBefore = true;
        items.push_back(std::move(props));
        return items;
    }
    if (outHasApp) {
        outApp = m_displayApps[static_cast<size_t>(icon)];
        if (outIsSpecial) {
            ContextItem open;
            open.command = kContextOpen;
            open.label = L"Open";
            open.glyph = L'\uE8A7';
            items.push_back(std::move(open));
        } else {
            const bool running = outApp.IsRunning();
            ContextItem pin;
            if (outApp.persistentPinIndex >= 0) {
                pin.command = kContextUnpin;
                pin.label = L"Unpin from taskbar";
                pin.glyph = L'\uE719';
            } else {
                pin.command = kContextPin;
                pin.label = L"Pin to taskbar";
                pin.glyph = L'\uE718';
            }
            items.push_back(std::move(pin));
            if (running) {
                ContextItem end;
                end.command = kContextEndTask;
                end.label = L"End task";
                end.glyph = L'\uE71A';
                items.push_back(std::move(end));
                if (outApp.runningWindow != nullptr) {
                    ContextItem close;
                    close.command = kContextClose;
                    close.label = L"Close window";
                    close.glyph = L'\uE8BB';
                    items.push_back(std::move(close));
                }
            }
            if (outApp.app.target.rfind(L"shell:", 0) != 0) {
                ContextItem location;
                location.command = kContextOpenLocation;
                location.label = L"Open location";
                location.glyph = L'\uE825';
                location.separatorBefore = true;
                items.push_back(std::move(location));
            }
        }
    } else {
        ContextItem foreground;
        foreground.command = kContextPinForeground;
        foreground.label = L"Pin foreground application";
        foreground.glyph = L'\uE718';
        items.push_back(std::move(foreground));
    }
    ContextItem bounds;
    bounds.command = kContextToggleBounds;
    bounds.label = showBounds ? L"Hide developer bounds" : L"Show developer bounds";
    bounds.glyph = L'\uE943';
    bounds.separatorBefore = true;
    items.push_back(std::move(bounds));
    return items;
}

void DockApp::HandleContextMenu(POINT screenPoint) {
    const int icon = IconAtScreenPoint(screenPoint);
    // Toggle: right-clicking while the menu is open for the same spot just
    // re-anchors; a plain re-open keeps hover state sane.
    ShowContextMenu(screenPoint, icon);
}

void DockApp::ShowContextMenu(POINT screenPoint, int icon) {
    DisplayApp app;
    bool hasApp = false;
    bool isSpecial = false;
    std::vector<ContextItem> items = BuildContextItems(icon, app, hasApp, isSpecial);

    // Anchor to the clicked icon's screen center so the menu sits above it
    // like the concept; fall back to the cursor for empty glass.
    POINT anchor = screenPoint;
    if (icon >= 0 && static_cast<size_t>(icon) < m_iconRenderData.size()) {
        RECT bounds = m_iconRenderData[static_cast<size_t>(icon)].bounds;
        POINT topLeft{bounds.left, bounds.top};
        POINT bottomRight{bounds.right, bounds.bottom};
        if (ClientToScreen(m_window, &topLeft) != FALSE &&
            ClientToScreen(m_window, &bottomRight) != FALSE) {
            anchor.x = topLeft.x + (bottomRight.x - topLeft.x) / 2L;
            anchor.y = topLeft.y;
        }
    }

    CloseContextMenu();
    BeginOverflowHide(false);
    CloseDockSettings();
    m_contextItems = std::move(items);
    m_contextApp = app;
    m_contextHasApp = hasApp;
    m_contextIsSpecial = isSpecial;
    m_contextIsTrash = IsTrashRenderIndex(icon);
    m_contextAnchor = anchor;
    m_contextHover = -1;
    InvalidateContextGlass();
    HideHoverLabel();
    PaintContextMenu();
    SyncCursorWatchInterval();
}

void DockApp::CloseContextMenu() noexcept {
    m_contextHover = -1;
    m_contextIsTrash = false;
    m_contextPaintQueued = false;
    m_contextHoverPaintOnly = false;
    m_contextHoverDirtyValid = false;
    if (m_contextWindow != nullptr) {
        ShowWindow(m_contextWindow, SW_HIDE);
    }
    InvalidateContextGlass();
    std::vector<uint8_t>().swap(m_contextBaseBits);
    std::vector<uint8_t>().swap(m_contextPresentBits);
    std::vector<uint8_t>().swap(m_contextContentScratch);
    std::vector<uint8_t>().swap(m_contextGlass);
    m_contextCcDescs.clear();
    ReleaseLayerPresentDib(m_contextLayerDib);
    m_contextPresentSize = {};
    TrimIdlePopupMemory();
    SyncCursorWatchInterval();
}

void DockApp::DestroyContextMenu() noexcept {
    ReleaseLayerPresentDib(m_contextLayerDib);
    CloseContextMenu();
    m_contextItems.clear();
    m_contextHits.clear();
    if (m_contextWindow != nullptr) {
        DestroyWindow(m_contextWindow);
        m_contextWindow = nullptr;
    }
}

void DockApp::PositionContextMenu() {
    if (m_contextWindow == nullptr || !IsContextMenuOpen()) {
        return;
    }
    // The menu floats above the dock, so slide animation must carry it along.
    // Recompute the origin from the current dock Y; a move needs fresh glass.
    const POINT previous = m_contextOrigin;
    POINT origin{};
    if (!ContextScreenOrigin(origin)) {
        return;
    }
    if (origin.x != previous.x || origin.y != previous.y) {
        InvalidateContextGlass();
        PaintContextMenu();
        return;
    }
    if (!m_contextPresentBits.empty()) {
        PaintContextHoverFast();
        return;
    }
    SetWindowPos(m_contextWindow, HWND_TOPMOST, SaturatedInt(origin.x), SaturatedInt(origin.y),
        SaturatedInt(m_contextSize.cx), SaturatedInt(m_contextSize.cy), SWP_NOACTIVATE);
}

bool DockApp::ContextScreenOrigin(POINT& origin) const {
    if (m_contextSize.cx <= 0 || m_contextSize.cy <= 0) {
        return false;
    }
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
    const LONG gap = std::max(8L, std::lround(10.0F * scale));
    const LONG margin = std::max(8L, std::lround(8.0F * scale));
    const LONG shadowMargin = DockShadowMarginPx(scale);
    const LONG popupMargin = std::max(1L, std::lround(DOCK_SHADOW_MARGIN_PT * scale));
    LONG x = m_contextAnchor.x - m_contextSize.cx / 2L;
    // Keep the visible glass plate anchored `gap` px above the dock glass
    // (compensating for the transparent outer shadowMargin ring, matching
    // OverflowScreenOrigin and SettingsScreenOrigin).
    LONG y = m_currentY + shadowMargin - gap - m_contextSize.cy + popupMargin;
    // If the dock geometry is not ready yet, fall back above the cursor.
    if (m_currentY == 0) {
        y = m_contextAnchor.y - gap - m_contextSize.cy + popupMargin;
    }
    const LONG minX = m_hostBounds.left + margin;
    const LONG maxX = m_hostBounds.right - m_contextSize.cx - margin;
    if (maxX >= minX) {
        x = std::clamp(x, minX, maxX);
    } else {
        x = minX;
    }
    y = std::max(m_hostBounds.top + margin, y);
    origin = {x, y};
    // Remember for the glass cache + layered present.
    const_cast<DockApp*>(this)->m_contextOrigin = origin;
    return true;
}

int DockApp::ContextHitIndex(POINT point) const noexcept {
    for (size_t index = 0; index < m_contextHits.size(); ++index) {
        if (IsInside(m_contextHits[index].bounds, point.x, point.y)) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

bool DockApp::IsContextMenuOpen() const noexcept {
    return m_contextWindow != nullptr && IsWindowVisible(m_contextWindow) != FALSE &&
        !m_contextItems.empty();
}

bool DockApp::IsCursorOverContextMenu(POINT cursor) const noexcept {
    if (!IsContextMenuOpen()) {
        return false;
    }
    RECT bounds{};
    GetWindowRect(m_contextWindow, &bounds);
    return IsInside(bounds, cursor.x, cursor.y);
}

void DockApp::InvalidateContextGlass() noexcept {
    std::vector<uint8_t>().swap(m_contextGlass);
    m_contextGlassCcHash = 0;
    m_contextGlassSize = {};
    m_contextGlassOrigin = {};
    m_contextGlassFrost = -1.0F;
}

bool DockApp::ContextGlassValid(POINT origin) const noexcept {
    return !m_contextGlass.empty() && m_contextGlassSize.cx == m_contextSize.cx &&
        m_contextGlassSize.cy == m_contextSize.cy && m_contextGlassOrigin.x == origin.x &&
        m_contextGlassOrigin.y == origin.y &&
        m_contextGlass.size() ==
            static_cast<size_t>(m_contextSize.cx) * static_cast<size_t>(m_contextSize.cy) * 4U &&
        std::abs(m_contextGlassFrost - m_config.FrostAmount()) < 0.001F;
}

void DockApp::QueueContextPaint(bool hoverOnly) {
    if (m_contextWindow == nullptr || !IsContextMenuOpen()) {
        return;
    }
    if (!hoverOnly) {
        m_contextHoverPaintOnly = false;
    } else if (!m_contextPaintQueued) {
        m_contextHoverPaintOnly = true;
    }
    if (m_contextPaintQueued) {
        return;
    }
    m_contextPaintQueued = true;
    PostMessageW(m_window, kContextPaintMessage, 0, 0);
}

void DockApp::ApplyContextHoverHighlight(uint8_t* pixels, int width, int height,
    const ContextHit& hit) const {
    if (pixels == nullptr || width <= 0 || height <= 0) {
        return;
    }
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
    const bool macosCc = m_config.MacosControlCentreGlass();
    const uint8_t inkR = macosCc ? DOCK_CHROME_INK_R : DOCK_INK_R;
    const uint8_t inkG = macosCc ? DOCK_CHROME_INK_G : DOCK_INK_G;
    const uint8_t inkB = macosCc ? DOCK_CHROME_INK_B : DOCK_INK_B;
    FillSquircleColorPremul(pixels, width, height, hit.bounds,
        ContentSquircleRadius(hit.bounds, scale), macosCc ? 0.12F : 0.09F, inkB, inkG, inkR);
}

void DockApp::PaintContextHoverFast() {
    POINT origin{};
    if (m_contextBaseBits.empty() || m_contextWindow == nullptr ||
        m_contextPresentSize.cx <= 0 || m_contextPresentSize.cy <= 0 ||
        m_contextPresentSize.cx != m_contextSize.cx ||
        m_contextPresentSize.cy != m_contextSize.cy ||
        !ContextScreenOrigin(origin) || !ContextGlassValid(origin)) {
        PaintContextMenu();
        return;
    }
    const int width = SaturatedInt(m_contextPresentSize.cx);
    const int height = SaturatedInt(m_contextPresentSize.cy);
    m_contextPresentSize = m_contextSize;
    if (m_contextPresentBits.size() != m_contextBaseBits.size()) {
        m_contextPresentBits = m_contextBaseBits;
        m_contextHoverDirtyValid = false;
    }

    auto restoreRect = [&](const RECT& rect) {
        const LONG left = (std::max)(0L, rect.left);
        const LONG top = (std::max)(0L, rect.top);
        const LONG right = (std::min)(static_cast<LONG>(width), rect.right);
        const LONG bottom = (std::min)(static_cast<LONG>(height), rect.bottom);
        if (right <= left || bottom <= top) {
            return;
        }
        const size_t rowBytes = static_cast<size_t>(right - left) * 4U;
        for (LONG y = top; y < bottom; ++y) {
            const size_t offset =
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(left)) * 4U;
            std::memcpy(m_contextPresentBits.data() + offset, m_contextBaseBits.data() + offset,
                rowBytes);
        }
    };

    RECT dirty{};
    bool haveDirty = false;
    if (m_contextHoverDirtyValid) {
        RECT prev = m_contextHoverDirty;
        prev.left = (std::max)(0L, prev.left - 8);
        prev.top = (std::max)(0L, prev.top - 8);
        prev.right = (std::min)(static_cast<LONG>(width), prev.right + 8);
        prev.bottom = (std::min)(static_cast<LONG>(height), prev.bottom + 8);
        restoreRect(prev);
        dirty = prev;
        haveDirty = true;
    }

    if (m_contextHover >= 0 && static_cast<size_t>(m_contextHover) < m_contextHits.size() &&
        static_cast<size_t>(m_contextHover) < m_contextItems.size() &&
        !m_contextItems[static_cast<size_t>(m_contextHover)].disabled) {
        const ContextHit& hit = m_contextHits[static_cast<size_t>(m_contextHover)];
        ApplyContextHoverHighlight(m_contextPresentBits.data(), width, height, hit);
        RECT next = hit.bounds;
        next.left = (std::max)(0L, next.left - 8);
        next.top = (std::max)(0L, next.top - 8);
        next.right = (std::min)(static_cast<LONG>(width), next.right + 8);
        next.bottom = (std::min)(static_cast<LONG>(height), next.bottom + 8);
        if (!haveDirty) {
            dirty = next;
            haveDirty = true;
        } else {
            dirty.left = (std::min)(dirty.left, next.left);
            dirty.top = (std::min)(dirty.top, next.top);
            dirty.right = (std::max)(dirty.right, next.right);
            dirty.bottom = (std::max)(dirty.bottom, next.bottom);
        }
        m_contextHoverDirty = hit.bounds;
        m_contextHoverDirtyValid = true;
    } else {
        m_contextHoverDirtyValid = false;
    }

    if (!PresentLayeredBits(m_contextWindow, origin, m_contextPresentSize.cx, m_contextPresentSize.cy,
            m_contextPresentBits.data(), m_contextPresentBits.size(), m_contextLayerDib,
            haveDirty ? &dirty : nullptr, true)) {
        return;
    }
    if (!IsWindowVisible(m_contextWindow)) {
        ShowWindow(m_contextWindow, SW_SHOWNA);
    }
}

void DockApp::PaintContextMenu() {
    if (m_contextItems.empty()) {
        return;
    }
    const UINT dpi = HostDpi();
    const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
    auto P = [&](float pt) { return static_cast<LONG>(std::lround(pt * scale)); };
    const bool macosCc = m_config.MacosControlCentreGlass();
    const LONG shadowMargin = std::max(1L, std::lround(DOCK_SHADOW_MARGIN_PT * scale));
    EnsureOverflowFonts(scale);
    HFONT labelFont = m_overflowLabelFont;
    HFONT fallbackFont = m_overflowStatusFont != nullptr ? m_overflowStatusFont : labelFont;
    const LONG outerPad = std::max(8L, P(10.0F));
    const LONG rowHeight = std::max(36L, P(40.0F));
    const LONG rowInset = std::max(6L, P(8.0F));
    const LONG discRadiusPx = std::max(11L, P(13.0F));
    const LONG discDiameter = discRadiusPx * 2L;
    const LONG iconGap = std::max(8L, P(10.0F));
    const LONG sepGap = std::max(4L, P(5.0F));
    const LONG sepThickness = std::max(1L, P(1.0F));

    // Measure the longest label so the menu hugs its content cleanly.
    LONG maxText = 0;
    {
        HDC screen = GetDC(nullptr);
        if (screen != nullptr) {
            if (labelFont != nullptr) {
                HGDIOBJ previous = SelectObject(screen, labelFont);
                for (const ContextItem& item : m_contextItems) {
                    SIZE extent{};
                    if (GetTextExtentPoint32W(screen, item.label.c_str(),
                            static_cast<int>(item.label.size()), &extent) != FALSE) {
                        maxText = std::max(maxText, extent.cx);
                    }
                }
                SelectObject(screen, previous);
            }
            ReleaseDC(nullptr, screen);
        }
    }
    if (maxText <= 0) {
        maxText = P(160.0F);
    }
    const LONG textBreath = std::max(6L, P(6.0F));
    LONG panelWidth = outerPad * 2L + rowInset + discDiameter + iconGap + maxText + textBreath + rowInset;
    panelWidth = std::clamp(panelWidth, std::max(200L, P(220.0F)), std::max(280L, P(320.0F)));

    LONG contentHeight = outerPad;
    for (const ContextItem& item : m_contextItems) {
        if (item.separatorBefore) {
            contentHeight += sepGap * 2L + sepThickness;
        }
        contentHeight += rowHeight;
    }
    contentHeight += outerPad;
    m_contextSize.cx = panelWidth + shadowMargin * 2L;
    m_contextSize.cy = contentHeight + shadowMargin * 2L;

    // Concentric with outerPad (10pt) + inner row hover squircle radius (12pt),
    // matching Quick Settings drill-in menus and Dock Settings modules.
    const float shapeRadius = (std::min)(22.0F * scale,
        0.5F * static_cast<float>((std::min)(panelWidth, contentHeight)));
    const LONG fallbackRadius = std::max(12L, static_cast<LONG>(std::lround(shapeRadius)));

    uint64_t ccHash = (1469598103934665603ULL ^ (macosCc ? 1ULL : 0ULL)) * 1099511628211ULL;
    {
        m_contextCcDescs.clear();
        Renderer::CcShapeDesc desc;
        desc.cx = 0.5F * static_cast<float>(panelWidth) + static_cast<float>(shadowMargin);
        desc.cy = 0.5F * static_cast<float>(contentHeight) + static_cast<float>(shadowMargin);
        desc.hw = 0.5F * static_cast<float>(panelWidth);
        desc.hh = 0.5F * static_cast<float>(contentHeight);
        desc.radius = shapeRadius;
        for (const float value : {desc.cx, desc.cy, desc.hw, desc.hh, desc.radius}) {
            ccHash = (ccHash ^ static_cast<uint64_t>(std::lround(value * 4.0F))) * 1099511628211ULL;
        }
        m_contextCcDescs.push_back(desc);
    }

    if (m_contextWindow != nullptr && IsWindow(m_contextWindow) == FALSE) {
        m_contextWindow = nullptr;
        m_contextHits.clear();
        std::vector<uint8_t>().swap(m_contextBaseBits);
        std::vector<uint8_t>().swap(m_contextPresentBits);
        std::vector<uint8_t>().swap(m_contextContentScratch);
        m_contextPresentSize = {};
        InvalidateContextGlass();
        ReleaseLayerPresentDib(m_contextLayerDib);
    }
    if (m_contextWindow == nullptr) {
        const wchar_t className[] = L"LiquidGlassDockContextMenu";
        WNDCLASSEXW windowClass{sizeof(windowClass)};
        windowClass.lpfnWndProc = &DockApp::ContextWindowProcedure;
        windowClass.hInstance = m_instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = className;
        if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            Log(L"Could not register the context menu window class.");
            return;
        }
        constexpr DWORD extendedStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED |
            WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP;
        m_contextWindow = CreateWindowExW(extendedStyle, className, L"", WS_POPUP, 0, 0, 1, 1,
            m_window, nullptr, m_instance, this);
        if (m_contextWindow == nullptr) {
            Log(L"Could not create the context menu window.");
            return;
        }
        EnsureWindowCapturable(m_contextWindow);
        ClearPopupLayeredCorners(m_contextWindow);
    }

    POINT origin{};
    if (!ContextScreenOrigin(origin)) {
        return;
    }

    const size_t pixelCount =
        static_cast<size_t>(m_contextSize.cx) * static_cast<size_t>(m_contextSize.cy);
    const size_t bytes = pixelCount * 4U;
    if (m_contextGlassCcHash != ccHash) {
        m_contextGlass.clear();
    }
    if (!ContextGlassValid(origin)) {
        m_contextGlass.resize(bytes);
        std::memset(m_contextGlass.data(), 0, bytes);
        const bool gpuGlass = TryBakePopupGlass(origin, m_contextSize.cx, m_contextSize.cy,
            m_contextGlass.data(), bytes, false, false, nullptr);
        if (!gpuGlass) {
            HDC screen = GetDC(nullptr);
            if (screen == nullptr) {
                InvalidateContextGlass();
                return;
            }
            HDC memory = CreateCompatibleDC(screen);
            if (memory == nullptr) {
                ReleaseDC(nullptr, screen);
                InvalidateContextGlass();
                return;
            }
            BITMAPV5HEADER header{};
            header.bV5Size = sizeof(header);
            header.bV5Width = m_contextSize.cx;
            header.bV5Height = -m_contextSize.cy;
            header.bV5Planes = 1;
            header.bV5BitCount = 32;
            header.bV5Compression = BI_BITFIELDS;
            header.bV5RedMask = 0x00ff0000U;
            header.bV5GreenMask = 0x0000ff00U;
            header.bV5BlueMask = 0x000000ffU;
            header.bV5AlphaMask = 0xff000000U;
            void* bits = nullptr;
            HBITMAP bitmap = CreateDIBSection(screen, reinterpret_cast<const BITMAPINFO*>(&header),
                DIB_RGB_COLORS, &bits, nullptr, 0);
            if (bitmap == nullptr || bits == nullptr) {
                DeleteDC(memory);
                ReleaseDC(nullptr, screen);
                InvalidateContextGlass();
                return;
            }
            HGDIOBJ previousBitmap = SelectObject(memory, bitmap);
            BitBlt(memory, 0, 0, SaturatedInt(m_contextSize.cx), SaturatedInt(m_contextSize.cy),
                screen, SaturatedInt(origin.x), SaturatedInt(origin.y), SRCCOPY);
            ReleaseDC(nullptr, screen);
            auto* cpuPixels = static_cast<uint8_t*>(bits);
            const float frostAmt = (std::max)(std::clamp(m_config.FrostAmount(), 0.0F, 1.0F),
                DOCK_TEXT_PANEL_FROST_FLOOR);
            const int frostRadius = PopupFrostRadiusPx(frostAmt, scale);
            const int glassWInt = SaturatedInt(m_contextSize.cx);
            const int glassHInt = SaturatedInt(m_contextSize.cy);
            BoxBlurRgb(cpuPixels, glassWInt, glassHInt, frostRadius);
            BoxBlurRgb(cpuPixels, glassWInt, glassHInt, frostRadius);
            BoxBlurRgb(cpuPixels, glassWInt, glassHInt, frostRadius);

            constexpr LONG kMaskSupersample = 2;
            const LONG maskW = m_contextSize.cx * kMaskSupersample;
            const LONG maskH = m_contextSize.cy * kMaskSupersample;
            HDC maskDc = CreateCompatibleDC(memory);
            void* maskBits = nullptr;
            HBITMAP maskBitmap = nullptr;
            if (maskDc != nullptr) {
                BITMAPV5HEADER maskHeader = header;
                maskHeader.bV5Width = maskW;
                maskHeader.bV5Height = -maskH;
                maskBitmap = CreateDIBSection(maskDc,
                    reinterpret_cast<const BITMAPINFO*>(&maskHeader), DIB_RGB_COLORS, &maskBits,
                    nullptr, 0);
            }
            if (maskDc != nullptr && maskBitmap != nullptr && maskBits != nullptr) {
                HGDIOBJ previousMask = SelectObject(maskDc, maskBitmap);
                RECT all{0, 0, maskW, maskH};
                FillRect(maskDc, &all, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                HBRUSH whiteBrush = CreateSolidBrush(RGB(255, 255, 255));
                HPEN whitePen = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
                HGDIOBJ previousBrush = SelectObject(maskDc, whiteBrush);
                HGDIOBJ previousPen = SelectObject(maskDc, whitePen);
                RoundRect(maskDc,
                    SaturatedInt(shadowMargin * kMaskSupersample),
                    SaturatedInt(shadowMargin * kMaskSupersample),
                    SaturatedInt((m_contextSize.cx - shadowMargin) * kMaskSupersample),
                    SaturatedInt((m_contextSize.cy - shadowMargin) * kMaskSupersample),
                    SaturatedInt(fallbackRadius * 2L * kMaskSupersample),
                    SaturatedInt(fallbackRadius * 2L * kMaskSupersample));
                SelectObject(maskDc, previousPen);
                SelectObject(maskDc, previousBrush);
                DeleteObject(whitePen);
                DeleteObject(whiteBrush);
                auto* mask = static_cast<uint8_t*>(maskBits);
                const LONG glassW = m_contextSize.cx;
                const LONG glassH = m_contextSize.cy;
                std::vector<float> coverage(pixelCount);
                const float kMaskSamples =
                    static_cast<float>(kMaskSupersample * kMaskSupersample);
                for (LONG y = 0; y < glassH; ++y) {
                    for (LONG x = 0; x < glassW; ++x) {
                        unsigned covered = 0;
                        for (LONG sampleY = 0; sampleY < kMaskSupersample; ++sampleY) {
                            const size_t maskRow = (static_cast<size_t>(y) * kMaskSupersample +
                                static_cast<size_t>(sampleY)) *
                                static_cast<size_t>(maskW);
                            for (LONG sampleX = 0; sampleX < kMaskSupersample; ++sampleX) {
                                covered += mask[(maskRow +
                                    static_cast<size_t>(x) * kMaskSupersample +
                                    static_cast<size_t>(sampleX)) *
                                    4U];
                            }
                        }
                        coverage[static_cast<size_t>(y) * glassW + x] =
                            static_cast<float>(covered) / (255.0F * kMaskSamples);
                    }
                }
                std::vector<float> blurredCoverage = coverage;
                BoxBlurFloatPlane(blurredCoverage, glassWInt, glassHInt,
                    std::max(1, static_cast<int>(std::lround(2.6F * scale))));
                ApplyLiquidGlassFace(cpuPixels, glassWInt, glassHInt, coverage, blurredCoverage,
                    m_config.FrostAmount(), true, !macosCc);
                ApplyPopupOuterShadow(cpuPixels, glassWInt, glassHInt,
                    static_cast<int>(shadowMargin), shapeRadius, scale);
                SelectObject(maskDc, previousMask);
                DeleteObject(maskBitmap);
                DeleteDC(maskDc);
            }
            std::memcpy(m_contextGlass.data(), cpuPixels, bytes);
            SelectObject(memory, previousBitmap);
            DeleteObject(bitmap);
            DeleteDC(memory);
        }
        m_contextGlassSize = m_contextSize;
        m_contextGlassOrigin = origin;
        m_contextGlassFrost = m_config.FrostAmount();
        m_contextGlassCcHash = ccHash;
    }

    const int width = SaturatedInt(m_contextSize.cx);
    const int height = SaturatedInt(m_contextSize.cy);
    m_contextBaseBits.resize(bytes);
    std::memcpy(m_contextBaseBits.data(), m_contextGlass.data(), bytes);
    const int contentWidth = SaturatedInt(panelWidth);
    const int contentHeightInt = SaturatedInt(contentHeight);
    m_contextContentScratch.assign(
        static_cast<size_t>(contentWidth) * static_cast<size_t>(contentHeightInt) * 4U, 0);
    uint8_t* content = m_contextContentScratch.data();

    const int pendingHover = m_contextHover;
    m_contextHits.clear();

    // Match Quick Settings and Dock Settings ink palette: smoked dark liquid
    // glass uses crisp light ink; legacy Control Centre glass uses dark ink.
    const uint8_t inkR = macosCc ? DOCK_CHROME_INK_R : DOCK_INK_R;
    const uint8_t inkG = macosCc ? DOCK_CHROME_INK_G : DOCK_INK_G;
    const uint8_t inkB = macosCc ? DOCK_CHROME_INK_B : DOCK_INK_B;
    const uint8_t dimR = macosCc ? static_cast<uint8_t>(168) : static_cast<uint8_t>(128);
    const uint8_t dimG = macosCc ? static_cast<uint8_t>(170) : static_cast<uint8_t>(130);
    const uint8_t dimB = macosCc ? static_cast<uint8_t>(176) : static_cast<uint8_t>(134);
    SetFlyoutChromeInk(inkR, inkG, inkB);
    g_flyoutTextHalo = false;

    const UINT glyphExtent = static_cast<UINT>(std::max(13L, P(15.0F)));
    const float discRadius = static_cast<float>(discRadiusPx);

    LONG y = outerPad;
    for (size_t index = 0; index < m_contextItems.size(); ++index) {
        const ContextItem& item = m_contextItems[index];
        if (item.separatorBefore) {
            const LONG lineY = y + sepGap;
            FillRectColorPremul(content, contentWidth, contentHeightInt,
                {outerPad + rowInset, lineY, panelWidth - outerPad - rowInset,
                    lineY + sepThickness},
                macosCc ? 0.14F : 0.10F, inkB, inkG, inkR);
            y += sepGap * 2L + sepThickness;
        }
        const RECT rowBounds{outerPad, y, panelWidth - outerPad, y + rowHeight};
        m_contextHits.push_back({item.command, rowBounds});

        const float discCx = static_cast<float>(rowBounds.left + rowInset) + discRadius;
        const float discCy = 0.5F * static_cast<float>(rowBounds.top + rowBounds.bottom);
        FillPillColorPremul(content, contentWidth, contentHeightInt, discCx, discCx, discCy,
            discRadius, item.disabled ? 0.08F : 0.14F, inkB, inkG, inkR);

        std::vector<uint8_t> glyph;
        if (item.glyph != 0) {
            glyph = m_tray.RasterizeSymbol(item.glyph, glyphExtent);
            if (!glyph.empty()) {
                RemapPremulInkColor(glyph,
                    item.disabled ? dimR : inkR,
                    item.disabled ? dimG : inkG,
                    item.disabled ? dimB : inkB);
            }
        }
        if (!glyph.empty()) {
            const LONG glyphLeft =
                static_cast<LONG>(std::lround(discCx - static_cast<float>(glyphExtent) * 0.5F));
            const LONG glyphTop =
                static_cast<LONG>(std::lround(discCy - static_cast<float>(glyphExtent) * 0.5F));
            CompositePremul(content, contentWidth, contentHeightInt, SaturatedInt(glyphLeft),
                SaturatedInt(glyphTop), glyph.data(), SaturatedInt(glyphExtent),
                SaturatedInt(glyphExtent));
        } else if (item.command == kContextToggleBounds) {
            RECT fallback{rowBounds.left + rowInset, rowBounds.top,
                rowBounds.left + rowInset + discDiameter, rowBounds.bottom};
            DrawFlyoutText(content, contentWidth, contentHeightInt, fallback, fallbackFont,
                L"</>", DT_CENTER | DT_VCENTER | DT_SINGLELINE,
                item.disabled ? static_cast<uint8_t>(130) : static_cast<uint8_t>(235));
        }

        const LONG textLeft = rowBounds.left + rowInset + discDiameter + iconGap;
        RECT labelBounds{textLeft, rowBounds.top, rowBounds.right - rowInset, rowBounds.bottom};
        const uint8_t labelAlpha = item.disabled ? static_cast<uint8_t>(130)
                                                 : static_cast<uint8_t>(255);
        DrawFlyoutText(content, contentWidth, contentHeightInt, labelBounds, labelFont, item.label,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, labelAlpha);
        y += rowHeight;
    }

    CompositePremul(m_contextBaseBits.data(), width, height, static_cast<int>(shadowMargin),
        static_cast<int>(shadowMargin), content, contentWidth, contentHeightInt);
    for (ContextHit& hit : m_contextHits) {
        OffsetRect(&hit.bounds, shadowMargin, shadowMargin);
    }

    m_contextPresentBits.resize(bytes);
    std::memcpy(m_contextPresentBits.data(), m_contextBaseBits.data(), bytes);
    m_contextPresentSize = m_contextSize;
    m_contextHoverDirtyValid = false;
    if (pendingHover >= 0 && static_cast<size_t>(pendingHover) < m_contextHits.size() &&
        static_cast<size_t>(pendingHover) < m_contextItems.size() &&
        !m_contextItems[static_cast<size_t>(pendingHover)].disabled) {
        const ContextHit& hit = m_contextHits[static_cast<size_t>(pendingHover)];
        ApplyContextHoverHighlight(m_contextPresentBits.data(), width, height, hit);
        m_contextHoverDirty = hit.bounds;
        m_contextHoverDirtyValid = true;
    }

    if (!PresentLayeredBits(m_contextWindow, origin, m_contextPresentSize.cx,
            m_contextPresentSize.cy, m_contextPresentBits.data(), m_contextPresentBits.size(),
            m_contextLayerDib, nullptr, true)) {
        return;
    }
    if (!IsWindowVisible(m_contextWindow)) {
        ShowWindow(m_contextWindow, SW_SHOWNA);
    }
}

void DockApp::ExecuteContextCommand(UINT command) {
    if (!IsContextMenuOpen()) {
        return;
    }
    const DisplayApp app = m_contextApp;
    const bool hasApp = m_contextHasApp;
    const bool isSpecial = m_contextIsSpecial;
    const bool isTrash = m_contextIsTrash;
    CloseContextMenu();

    if (command == 0) {
        return;
    }

    if (isTrash || command == kContextTrashOpen || command == kContextTrashEmpty ||
        command == kContextTrashProperties) {
        if (command == kContextTrashOpen) {
            OpenTrash();
        } else if (command == kContextTrashEmpty) {
            EmptyTrashWithConfirm();
        } else if (command == kContextTrashProperties) {
            ShowTrashProperties();
        }
        return;
    }

    bool configChanged = false;
    bool actionSucceeded = true;
    if (command == kContextOpen && hasApp) {
        if (app.app.target == kSearchTarget) {
            actionSucceeded = OpenSearch();
        } else if (isSpecial) {
            actionSucceeded = OpenStartMenuFromDock();
        } else {
            actionSucceeded = m_windows.ActivateOrLaunch(app.app, app.runningWindow);
        }
    } else if (command == kContextOpenLocation && hasApp && !isSpecial) {
        actionSucceeded = m_windows.OpenLocation(app.app);
    } else if (command == kContextEndTask && hasApp && !isSpecial) {
        actionSucceeded = m_windows.EndTask(app.app, app.runningWindow);
    } else if (command == kContextClose && hasApp && !isSpecial) {
        actionSucceeded = m_windows.Close(app.app, app.runningWindow);
    } else if (command == kContextUnpin && !isSpecial && app.persistentPinIndex >= 0 &&
        static_cast<size_t>(app.persistentPinIndex) < m_config.Pins().size()) {
        m_config.Pins().erase(m_config.Pins().begin() + app.persistentPinIndex);
        configChanged = true;
    } else if (command == kContextPin && !isSpecial && app.persistentPinIndex < 0) {
        const bool alreadyPinned = std::ranges::any_of(m_config.Pins(), [&app](const PinnedApp& pin) {
            return WindowCatalog::TargetsMatch(pin.target, app.app.target);
        });
        if (!alreadyPinned) {
            m_config.Pins().push_back(app.app);
            configChanged = true;
        }
    } else if (command == kContextPinForeground) {
        configChanged = m_windows.AddForegroundApplication(m_config.Pins());
    } else if (command == kContextToggleBounds) {
        m_config.SetShowDevBounds(!m_config.ShowDevBounds());
        configChanged = true;
    }

    if (!actionSucceeded) {
        Log(L"Dock context action did not complete.");
    }
    if (configChanged) {
        m_config.StopFollowingTaskbarPins();
        ScheduleConfigSave();
        ++m_refreshGeneration;
        ApplyPinUnpinLayoutChange();
        m_lastWindowRefresh = QpcSeconds();
        ScheduleDeferredRefresh();
    } else {
        RefreshRunningWindows();
    }
    QueueRenderFrame();
}

void DockApp::ActivatePressedApp() {
    if (m_pressedIcon < 0 || static_cast<size_t>(m_pressedIcon) >= m_iconRenderData.size()) {
        return;
    }
    if (IsTrashRenderIndex(m_pressedIcon)) {
        m_suppressDragUntilRelease = true;
        ClearPressState();
        OpenTrash();
        return;
    }
    if (IsWeatherRenderIndex(m_pressedIcon)) {
        m_suppressDragUntilRelease = true;
        ClearPressState();
        m_weather.RequestRefresh();
        return;
    }
    if (IsTrayRenderIndex(m_pressedIcon)) {
        const TraySlot slot = m_iconRenderData[static_cast<size_t>(m_pressedIcon)].traySlot;
        m_suppressDragUntilRelease = true;
        ClearPressState();
        OpenTraySlot(slot);
        return;
    }
    if (static_cast<size_t>(m_pressedIcon) >= m_displayApps.size()) {
        return;
    }

    const DisplayApp app = m_displayApps[static_cast<size_t>(m_pressedIcon)];
    // Clear press before launch so nested ShellExecute message pumps cannot start a drag.
    m_suppressDragUntilRelease = true;
    m_launchClickInProgress = true;
    ClearPressState();
    // Release capture only AFTER ClearPressState (ReleaseCapture synchronously
    // sends WM_CAPTURECHANGED, which would clear m_pressedIcon if called earlier).
    if (GetCapture() == m_inputWindow) {
        ReleaseCapture();
    }
    struct LaunchClickGuard {
        DockApp* app;
        ~LaunchClickGuard() { app->m_launchClickInProgress = false; }
    } launchGuard{this};

    if (app.app.target == kSearchTarget) {
        ToggleSearch();
        return;
    }
    if (IsSearchOpen() && app.app.target != kStartTarget) {
        CloseSearch(false);
    }
    if (IsSpecialDockTarget(app.app.target)) {
        static_cast<void>(OpenStartMenuFromDock());
        return;
    }

    // Activate on the UI thread; ShellExecuteEx launches go to a worker so WH_MOUSE_LL stays responsive.
    // No preferred window: macOS-style activation brings every window forward
    // with the frontmost focused. Pass app.runningWindow only as fallback when
    // FindWindowsFor returns empty (e.g. freshly pinned app before profile sync).
    if (m_windows.TryActivate(app.app, nullptr, app.runningWindow)) {
        m_lastWindowRefresh = 0.0;
        ScheduleDeferredRefresh();
        return;
    }
    const PinnedApp launchApp = app.app;
    std::thread([launchApp]() {
        if (!WindowCatalog::LaunchApp(launchApp)) {
            OutputDebugStringW(L"Application did not launch.\n");
        }
    }).detach();
    m_lastWindowRefresh = 0.0;
    // Defer refresh so Settings' window storm does not rebuild the dock mid-click.
    ScheduleDeferredRefresh();
}

std::vector<DockApp::LaunchTarget> DockApp::CollectLaunchTargets(
    const std::vector<DisplayApp>& displayApps, const std::vector<RunningWindow>& runningWindows) const {
    std::vector<LaunchTarget> targets;
    size_t nextId = 0;
    const auto assignId = [&nextId](LaunchTarget& target) {
        target.id = "c" + std::to_string(nextId);
        ++nextId;
    };

    LaunchTarget start;
    start.app = {L"Start", kStartTarget, L"", L""};
    start.isStart = true;
    assignId(start);
    targets.push_back(std::move(start));

    const auto sameApp = [](const LaunchTarget& target, const std::wstring& launchTarget,
        const std::wstring& aumid, const std::wstring& executablePath) {
        if (target.isStart) {
            return false;
        }
        if (!launchTarget.empty() && WindowCatalog::TargetsMatch(target.app.target, launchTarget)) {
            return true;
        }
        if (!aumid.empty() && !target.aumid.empty() && EqualInsensitiveWide(target.aumid, aumid)) {
            return true;
        }
        if (!executablePath.empty() && !target.executablePath.empty() &&
            WindowCatalog::TargetsMatch(target.executablePath, executablePath)) {
            return true;
        }
        return false;
    };

    const auto findExisting = [&targets, &sameApp](const std::wstring& launchTarget,
        const std::wstring& aumid, const std::wstring& executablePath) -> LaunchTarget* {
        for (LaunchTarget& target : targets) {
            if (sameApp(target, launchTarget, aumid, executablePath)) {
                return &target;
            }
        }
        return nullptr;
    };

    const auto takeIfEmpty = [](std::wstring& dest, const std::wstring& source) {
        if (dest.empty() && !source.empty()) {
            dest = source;
        }
    };

    auto addInstalled = [&](InstalledApp app) {
        LaunchTarget* existing = findExisting(app.launch.target, app.aumid, app.executablePath);
        if (existing != nullptr) {
            takeIfEmpty(existing->shortcutName, app.shortcutName);
            takeIfEmpty(existing->executableName, app.executableName);
            takeIfEmpty(existing->executablePath, app.executablePath);
            takeIfEmpty(existing->aumid, app.aumid);
            takeIfEmpty(existing->description, app.description);
            takeIfEmpty(existing->productName, app.productName);
            takeIfEmpty(existing->publisher, app.publisher);
            takeIfEmpty(existing->startMenuFolder, app.startMenuFolder);
            takeIfEmpty(existing->comment, app.comment);
            takeIfEmpty(existing->app.name, app.launch.name);
            return;
        }
        LaunchTarget target;
        target.app = std::move(app.launch);
        target.shortcutName = std::move(app.shortcutName);
        target.executableName = std::move(app.executableName);
        target.executablePath = std::move(app.executablePath);
        target.aumid = std::move(app.aumid);
        target.description = std::move(app.description);
        target.productName = std::move(app.productName);
        target.publisher = std::move(app.publisher);
        target.startMenuFolder = std::move(app.startMenuFolder);
        target.comment = std::move(app.comment);
        assignId(target);
        targets.push_back(std::move(target));
    };

    for (InstalledApp& app : m_installedApps.Snapshot()) {
        addInstalled(std::move(app));
    }

    for (const DisplayApp& app : displayApps) {
        if (IsSpecialDockTarget(app.app.target) || IsLayoutOnlyTarget(app.app.target)) {
            continue;
        }
        InstalledApp installed;
        installed.launch = app.app;
        addInstalled(std::move(installed));
    }

    for (const RunningWindow& window : runningWindows) {
        LaunchTarget* existing = findExisting(window.executablePath, window.appUserModelId,
            window.executablePath);
        if (existing != nullptr) {
            if (existing->runningWindow == nullptr) {
                existing->runningWindow = window.handle;
            }
            if (existing->windowTitle.empty()) {
                existing->windowTitle = window.title;
            } else if (!window.title.empty() &&
                existing->windowTitle.find(window.title) == std::wstring::npos) {
                existing->windowTitle += L" | ";
                existing->windowTitle += window.title;
            }
            takeIfEmpty(existing->executableName, window.executableName);
            takeIfEmpty(existing->executablePath, window.executablePath);
            takeIfEmpty(existing->aumid, window.appUserModelId);
            continue;
        }
        LaunchTarget target;
        target.app.name = window.executableName;
        target.app.target = window.executablePath;
        target.runningWindow = window.handle;
        target.executableName = window.executableName;
        target.executablePath = window.executablePath;
        target.aumid = window.appUserModelId;
        target.windowTitle = window.title;
        assignId(target);
        targets.push_back(std::move(target));
    }

    for (LaunchTarget& target : targets) {
        if (target.isStart || target.runningWindow != nullptr) {
            continue;
        }
        for (const RunningWindow& window : runningWindows) {
            if ((!target.executablePath.empty() &&
                    WindowCatalog::TargetsMatch(target.executablePath, window.executablePath)) ||
                (!target.aumid.empty() && EqualInsensitiveWide(target.aumid, window.appUserModelId)) ||
                WindowCatalog::TargetsMatch(target.app.target, window.executablePath)) {
                target.runningWindow = window.handle;
                target.windowTitle = window.title;
                takeIfEmpty(target.executableName, window.executableName);
                takeIfEmpty(target.executablePath, window.executablePath);
                takeIfEmpty(target.aumid, window.appUserModelId);
                break;
            }
        }
    }

    return targets;
}

bool DockApp::ActivateLaunchTarget(const LaunchTarget& target) {
    if (target.isStart) {
        return OpenStartMenuFromDock();
    }
    // Same split as ActivatePressedApp: activate synchronously, launch off the
    // UI thread so the low-level mouse hook keeps pumping and the cursor never
    // freezes while a heavy app starts.
    if (m_windows.TryActivate(target.app, target.runningWindow)) {
        m_lastWindowRefresh = 0.0;
        RefreshRunningWindows();
        return true;
    }
    const PinnedApp launchApp = target.app;
    std::thread([launchApp]() {
        if (!WindowCatalog::LaunchApp(launchApp)) {
            OutputDebugStringW(L"Application did not launch.\n");
        }
    }).detach();
    m_lastWindowRefresh = 0.0;
    RefreshRunningWindows();
    return true;
}

void DockApp::CacheLayoutSlotBounds() {
    m_layoutSlotBounds.clear();
    m_layoutSlotBounds.reserve(m_iconRenderData.size());
    for (const DockIconRenderData& icon : m_iconRenderData) {
        m_layoutSlotBounds.push_back(icon.bounds);
    }
}

void DockApp::EnsureDragGhostWindow() {
    if (m_dragGhostWindow != nullptr) {
        return;
    }

    const wchar_t dragGhostClassName[] = L"LiquidGlassDockDragGhost";
    WNDCLASSEXW dragGhostClass{sizeof(dragGhostClass)};
    dragGhostClass.lpfnWndProc = &DockApp::DragGhostWindowProcedure;
    dragGhostClass.hInstance = m_instance;
    dragGhostClass.lpszClassName = dragGhostClassName;
    if (RegisterClassExW(&dragGhostClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        Log(L"Could not register the drag ghost window class.");
        return;
    }

    constexpr DWORD extendedStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED |
        WS_EX_TRANSPARENT | WS_EX_TOPMOST;
    m_dragGhostWindow = CreateWindowExW(extendedStyle, dragGhostClassName, L"", WS_POPUP, 0, 0, 1,
        1, nullptr, nullptr, m_instance, nullptr);
    if (m_dragGhostWindow == nullptr) {
        Log(L"Could not create the drag ghost window.");
        return;
    }
    EnsureWindowCapturable(m_dragGhostWindow);
}

void DockApp::UpdateDragGhostContent() {
    if (m_dragGhostWindow == nullptr || m_draggedIcon < 0 ||
        static_cast<size_t>(m_draggedIcon) >= m_displayApps.size()) {
        return;
    }

    if (m_dragGhostBitmap != nullptr) {
        if (m_dragGhostMemoryDc != nullptr && m_dragGhostPreviousBitmap != nullptr &&
            m_dragGhostPreviousBitmap != HGDI_ERROR) {
            SelectObject(m_dragGhostMemoryDc, m_dragGhostPreviousBitmap);
            m_dragGhostPreviousBitmap = nullptr;
        }
        DeleteObject(m_dragGhostBitmap);
        m_dragGhostBitmap = nullptr;
        m_dragGhostSize = {};
    }

    const UINT extent = IconPixelExtent();
    const std::wstring cacheKey =
        WindowCatalog::IconCacheKey(m_displayApps[static_cast<size_t>(m_draggedIcon)].app);
    if (const std::vector<uint8_t> cached = m_renderer.ReadIconPixels(cacheKey);
        !cached.empty()) {
        m_dragGhostBitmap = CreateDragGhostBitmapFromPixels(cached, extent);
    }
    if (m_dragGhostBitmap == nullptr) {
        m_dragGhostBitmap = CreateDragGhostBitmap(m_displayApps[static_cast<size_t>(m_draggedIcon)].app,
            m_displayApps[static_cast<size_t>(m_draggedIcon)].runningWindow, extent);
    }
    if (m_dragGhostBitmap == nullptr) {
        return;
    }

    m_dragGhostSize.cx = static_cast<LONG>(extent);
    m_dragGhostSize.cy = static_cast<LONG>(extent);
    m_dragGhostStateValid = false;
}

void DockApp::FinishDropPresent(bool presented) {
    ProfileScope scope("FinishDropPresent");
    if (!m_dropPresentPending) {
        return;
    }
    if (presented) {
        HideDragGhost();
        m_dropPresentPending = false;
        return;
    }
    QueueRenderFrame();
}

void DockApp::UpdateDragGhostVisual(float screenLeft, float screenTop, float opacity) {
    ProfileScope scope("UpdateDragGhostVisual");
    if (m_dragGhostWindow == nullptr || m_dragGhostBitmap == nullptr ||
        m_dragGhostSize.cx <= 0 || m_dragGhostSize.cy <= 0) {
        return;
    }

    POINT destination{std::lround(screenLeft), std::lround(screenTop)};
    const BYTE alpha = static_cast<BYTE>(
        std::clamp(std::lround(std::clamp(opacity, 0.0F, 1.0F) * 255.0F), 0L, 255L));
    if (m_dragGhostStateValid &&
        destination.x == m_dragGhostLastPos.x &&
        destination.y == m_dragGhostLastPos.y &&
        alpha == m_dragGhostLastAlpha) {
        return;
    }

    if (m_dragGhostMemoryDc == nullptr) {
        HDC screen = GetDC(nullptr);
        if (screen == nullptr) {
            return;
        }
        m_dragGhostMemoryDc = CreateCompatibleDC(screen);
        ReleaseDC(nullptr, screen);
        if (m_dragGhostMemoryDc == nullptr) {
            return;
        }
    }

    HGDIOBJ previousBitmap = SelectObject(m_dragGhostMemoryDc, m_dragGhostBitmap);
    if (previousBitmap == nullptr || previousBitmap == HGDI_ERROR) {
        return;
    }
    m_dragGhostPreviousBitmap = previousBitmap;

    POINT source{0L, 0L};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
    const BOOL updated = UpdateLayeredWindow(m_dragGhostWindow, nullptr, &destination,
        &m_dragGhostSize, m_dragGhostMemoryDc, &source, 0, &blend, ULW_ALPHA);
    if (updated == FALSE) {
        Log(L"Could not update the drag ghost window.");
        return;
    }
    m_dragGhostLastPos = destination;
    m_dragGhostLastAlpha = alpha;
    m_dragGhostStateValid = true;
}

void DockApp::BringDragGhostToFront() {
    ProfileScope scope("BringDragGhostToFront");
    if (m_dragGhostWindow == nullptr || m_dragGhostBitmap == nullptr ||
        m_dragGhostSize.cx <= 0 || m_dragGhostSize.cy <= 0) {
        return;
    }

    RECT bounds{};
    if (GetWindowRect(m_dragGhostWindow, &bounds) == FALSE) {
        return;
    }

    if (SetWindowPos(m_dragGhostWindow, HWND_TOPMOST, bounds.left, bounds.top,
            bounds.right - bounds.left, bounds.bottom - bounds.top,
            SWP_NOACTIVATE | SWP_SHOWWINDOW) == FALSE) {
        Log(L"Could not raise the drag ghost window.");
    }
}

void DockApp::HideDragGhost() noexcept {
    m_dragGhostStateValid = false;
    if (m_dragGhostWindow != nullptr) {
        ShowWindow(m_dragGhostWindow, SW_HIDE);
    }
}

void DockApp::DestroyDragGhostWindow() {
    HideDragGhost();
    if (m_dragGhostMemoryDc != nullptr) {
        if (m_dragGhostPreviousBitmap != nullptr && m_dragGhostPreviousBitmap != HGDI_ERROR) {
            SelectObject(m_dragGhostMemoryDc, m_dragGhostPreviousBitmap);
        }
        DeleteDC(m_dragGhostMemoryDc);
        m_dragGhostMemoryDc = nullptr;
        m_dragGhostPreviousBitmap = nullptr;
    }
    if (m_dragGhostBitmap != nullptr) {
        DeleteObject(m_dragGhostBitmap);
        m_dragGhostBitmap = nullptr;
        m_dragGhostSize = {};
    }
    if (m_dragGhostWindow != nullptr) {
        if (DestroyWindow(m_dragGhostWindow) == FALSE) {
            Log(L"Could not destroy the drag ghost window.");
        }
        m_dragGhostWindow = nullptr;
    }
}

void DockApp::ArmDragAnimTimer() noexcept {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    if (m_dragAnimWaitable == nullptr) {
        m_dragAnimWaitable = CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    if (m_dragAnimWaitable != nullptr) {
        LARGE_INTEGER due{};
        due.QuadPart = -GlintFrameInterval100ns();
        if (SetWaitableTimer(m_dragAnimWaitable, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
            m_dragAnimWaitableArmed = true;
            return;
        }
    }
    m_dragAnimWaitableArmed = false;
    if (m_window != nullptr) {
        SetTimer(m_window, kDragAnimTimerId, BackdropFrameIntervalMs(), nullptr);
    }
}

void DockApp::StartDragAnimTimer() noexcept {
    if (m_dragAnimTimerRunning) {
        return;
    }
    m_dragAnimLastTickAt = QpcSeconds();
    m_dragAnimTimerRunning = true;
    ArmDragAnimTimer();
}

void DockApp::StopDragAnimTimer() noexcept {
    if (m_dragAnimWaitable != nullptr) {
        CancelWaitableTimer(m_dragAnimWaitable);
    }
    m_dragAnimWaitableArmed = false;
    m_dragAnimTimerRunning = false;
    if (m_window != nullptr) {
        KillTimer(m_window, kDragAnimTimerId);
    }
}

dockreorder::LayoutMetrics DockApp::BuildDragLayoutMetrics() const {
    dockreorder::LayoutMetrics layout;
    layout.totalIcons = static_cast<int>(m_layoutSlotBounds.size());
    layout.firstReorderSlot = 2;  // Start and Search stay fixed at the left.
    const int appCount = AppSlotCount();
    const int pinnedEnd = m_dividerIndex >= 0 ? m_dividerIndex : appCount;
    layout.reorderEnd = std::clamp(pinnedEnd, layout.firstReorderSlot, layout.totalIcons);

    const UINT dpi = HostDpi();
    const float layoutScale = (static_cast<float>(dpi) / 96.0F) * m_dockScale;
    const LONG iconSizePx = std::lround(56.0F * layoutScale);
    const LONG gapPx = std::lround(0.321F * static_cast<float>(iconSizePx));
    layout.iconSize = static_cast<float>(std::max(1L, iconSizePx));
    layout.pitch = static_cast<float>(std::max(1L, iconSizePx + gapPx));

    if (layout.reorderEnd - layout.firstReorderSlot >= 2) {
        const float measuredPitch = static_cast<float>(
            m_layoutSlotBounds[static_cast<size_t>(layout.firstReorderSlot + 1)].left -
            m_layoutSlotBounds[static_cast<size_t>(layout.firstReorderSlot)].left);
        if (measuredPitch > 1.0F) {
            layout.pitch = measuredPitch;
        }
    }
    if (layout.firstReorderSlot < layout.totalIcons) {
        const RECT& sample = m_layoutSlotBounds[static_cast<size_t>(layout.firstReorderSlot)];
        const float measuredSize = static_cast<float>(sample.right - sample.left);
        if (measuredSize > 1.0F) {
            layout.iconSize = measuredSize;
        }
        layout.originTopClient = static_cast<float>(sample.top);
    }

    layout.dockWindowX = static_cast<float>(m_windowX);
    layout.dockWindowY = static_cast<float>(m_currentY);
    layout.pillScreenBounds = {
        static_cast<float>(m_pillScreenBounds.left),
        static_cast<float>(m_pillScreenBounds.top),
        static_cast<float>(m_pillScreenBounds.right),
        static_cast<float>(m_pillScreenBounds.bottom),
    };
    layout.slotLefts.reserve(m_layoutSlotBounds.size());
    for (const RECT& slot : m_layoutSlotBounds) {
        layout.slotLefts.push_back(static_cast<float>(slot.left));
    }
    return layout;
}

void DockApp::BeginDrag(POINT screenCursor) {
    ProfileScope scope("BeginDrag");
    if (m_suppressDragUntilRelease || m_launchClickInProgress || m_pressedIcon < 0 ||
        !IsPersistentDisplayIcon(m_pressedIcon)) {
        return;
    }
    // ShellExecute can pump messages; do not start a drag if the button is already up.
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
        ClearPressState();
        m_suppressDragUntilRelease = true;
        return;
    }
    if (QpcSeconds() - m_pressedAtTime < kMinDragPressSeconds) {
        return;
    }

    m_dragAnim.CancelDotFadeIn();
    StopDragAnimTimer();
    CacheLayoutSlotBounds();
    m_draggedIcon = m_pressedIcon;
    m_draggedTarget = m_pressedTarget;
    if (m_draggedTarget.empty() && static_cast<size_t>(m_draggedIcon) < m_displayApps.size()) {
        m_draggedTarget = m_displayApps[static_cast<size_t>(m_draggedIcon)].app.target;
    }
    m_dragOriginBounds = m_iconRenderData[static_cast<size_t>(m_draggedIcon)].bounds;

    // Same origin as hit-testing (m_windowX/m_currentY); keep press pixel under the cursor.
    const POINT iconTopLeft =
        ScreenFromDockClient({m_dragOriginBounds.left, m_dragOriginBounds.top}, m_windowX,
            m_currentY);
    m_dragGrabOffset = {m_pressedAt.x - iconTopLeft.x, m_pressedAt.y - iconTopLeft.y};
    // Slot bounds include running dots; ghost is the square icon face.
    const LONG iconFace = std::max(1L, m_dragOriginBounds.right - m_dragOriginBounds.left);
    m_dragGrabOffset.x = std::clamp(m_dragGrabOffset.x, 0L, iconFace - 1L);
    m_dragGrabOffset.y = std::clamp(m_dragGrabOffset.y, 0L, iconFace - 1L);

    if (!m_dragAnim.Begin(BuildDragLayoutMetrics(), m_draggedIcon,
            static_cast<float>(m_dragGrabOffset.x), static_cast<float>(m_dragGrabOffset.y),
            static_cast<float>(screenCursor.x), static_cast<float>(screenCursor.y))) {
        ClearPressState();
        return;
    }
    m_dragInsertion = m_dragAnim.InsertionIndex();

    HideHoverLabel();
    EnsureDragGhostWindow();
    UpdateDragGhostContent();
    UpdateDragGhostVisual(m_dragAnim.GhostScreenLeft(), m_dragAnim.GhostScreenTop(),
        m_dragAnim.GhostOpacity());
    BringDragGhostToFront();
    if (m_dragAnim.HasUnsettledSprings()) {
        StartDragAnimTimer();
    }
    RenderFrame(false);
}

void DockApp::UpdateDrag(POINT screenCursor) {
    ProfileScope scope("UpdateDrag");
    if (m_draggedIcon < 0 || !m_dragAnim.IsDragging()) {
        return;
    }

    m_lastCursor = screenCursor;
    const bool needsTick = m_dragAnim.UpdatePointer(
        static_cast<float>(screenCursor.x), static_cast<float>(screenCursor.y));
    m_dragInsertion = m_dragAnim.InsertionIndex();
    UpdateDragGhostVisual(m_dragAnim.GhostScreenLeft(), m_dragAnim.GhostScreenTop(),
        m_dragAnim.GhostOpacity());
    if (needsTick) {
        StartDragAnimTimer();
    }
}

void DockApp::CancelDragWithSnapBack(POINT releaseCursor) {
    if (m_draggedIcon < 0 || !m_dragAnim.IsDragging()) {
        return;
    }

    m_lastCursor = releaseCursor;
    m_dragAnim.Cancel();
    m_dragInsertion = -1;
    m_suppressBackdropUntil = QpcSeconds() + 0.35;
    StartDragAnimTimer();
    TickDragAnimation();
}

void DockApp::TickDragAnimation() {
    ProfileScope scope("TickDragAnimation");
    if (m_visibility != VisibilityState::Visible ||
        m_dragAnim.CurrentPhase() == dockreorder::Phase::Idle) {
        StopDragAnimTimer();
        return;
    }

    const double now = QpcSeconds();
    const float dt = static_cast<float>(std::clamp(now - m_dragAnimLastTickAt, 0.0, 0.05));
    m_dragAnimLastTickAt = now;
    const dockreorder::StepResult step = m_dragAnim.Step(dt);

    if (m_dragAnim.IsDragOrSettling()) {
        UpdateDragGhostVisual(m_dragAnim.GhostScreenLeft(), m_dragAnim.GhostScreenTop(),
            m_dragAnim.GhostOpacity());
        RenderFrame(false);
        if (step.needsMoreFrames) {
            ArmDragAnimTimer();
        } else {
            StopDragAnimTimer();
        }
        return;
    }

    if (step.commitReady || step.cancelReady) {
        StopDragAnimTimer();
        const int landedSlot = step.landedSlot;
        if (step.commitReady && landedSlot >= 0) {
            m_dragInsertion = landedSlot > m_draggedIcon ? (landedSlot + 1) : landedSlot;
            CompleteDrag();
        }
        // Keep the drag ghost pinned over the destination slot until the
        // swapchain frame presenting the landed icon succeeds (zero flicker).
        ClearPressState(false);
        if (landedSlot >= 0 && static_cast<size_t>(landedSlot) < m_iconRenderData.size() &&
            m_iconRenderData[static_cast<size_t>(landedSlot)].running) {
            m_dragAnim.BeginDotFadeIn(landedSlot);
            StartDragAnimTimer();
        }
        m_dropPresentPending = true;
        m_suppressBackdropUntil = QpcSeconds() + 0.35;
        FinishDropPresent(RenderFrame(false));
        return;
    }

    // Running-dot fade-in after landing.
    if (step.needsMoreFrames) {
        FinishDropPresent(RenderFrame(false));
        ArmDragAnimTimer();
    } else {
        StopDragAnimTimer();
        const bool presented = RenderFrame(false);
        FinishDropPresent(presented);
        if (!presented) {
            QueueRenderFrame(false);
        }
    }
}

void DockApp::FinishDrag(POINT screenCursor) {
    ProfileScope scope("FinishDrag");
    if (m_draggedIcon < 0 || !m_dragAnim.IsDragging()) {
        return;
    }

    m_lastCursor = screenCursor;
    m_dragAnim.Release(static_cast<float>(screenCursor.x), static_cast<float>(screenCursor.y));
    m_dragInsertion = m_dragAnim.InsertionIndex();
    m_suppressBackdropUntil = QpcSeconds() + 0.35;
    StartDragAnimTimer();
    TickDragAnimation();
}

void DockApp::CompleteDrag() {
    ProfileScope scope("CompleteDrag");
    if (m_draggedIcon < 0 || m_dragInsertion < 0 || !IsPersistentDisplayIcon(m_draggedIcon) ||
        static_cast<size_t>(m_draggedIcon) >= m_displayApps.size()) {
        return;
    }

    const int draggedPin = m_displayApps[static_cast<size_t>(m_draggedIcon)].persistentPinIndex;
    if (draggedPin < 0 || static_cast<size_t>(draggedPin) >= m_config.Pins().size()) {
        return;
    }

    const int maxInsertion = m_dividerIndex >= 0 ? m_dividerIndex : static_cast<int>(m_displayApps.size());
    const int insertion = std::clamp(m_dragInsertion, 0, maxInsertion);
    int target = 0;
    for (int index = 0; index < insertion; ++index) {
        if (m_displayApps[static_cast<size_t>(index)].persistentPinIndex >= 0) {
            ++target;
        }
    }
    if (target == draggedPin || target == draggedPin + 1) {
        return;
    }

    std::vector<PinnedApp>& pins = m_config.Pins();
    PinnedApp app = std::move(pins[static_cast<size_t>(draggedPin)]);
    pins.erase(pins.begin() + draggedPin);
    if (target > draggedPin) {
        --target;
    }
    target = std::clamp(target, 0, static_cast<int>(pins.size()));
    pins.insert(pins.begin() + target, std::move(app));
    ScheduleConfigSave();

    DisplayApp dragged = std::move(m_displayApps[static_cast<size_t>(m_draggedIcon)]);
    m_displayApps.erase(m_displayApps.begin() + m_draggedIcon);
    int displayTarget = insertion;
    if (displayTarget > m_draggedIcon) {
        --displayTarget;
    }
    displayTarget = std::clamp(displayTarget, 0, static_cast<int>(m_displayApps.size()));
    m_displayApps.insert(m_displayApps.begin() + displayTarget, std::move(dragged));
    int pinIndex = 0;
    for (DisplayApp& displayApp : m_displayApps) {
        if (displayApp.persistentPinIndex >= 0) {
            displayApp.persistentPinIndex = pinIndex++;
        }
    }
    m_dividerIndex = DividerIndexFromDisplayApps(m_displayApps);
    ++m_refreshGeneration;
    {
        const std::lock_guard lock(m_refreshSnapshotMutex);
        m_refreshSnapshot.reset();
    }
    RebuildLayout(false);
    m_lastWindowRefresh = QpcSeconds();
}

void DockApp::ClearPressState(bool hideGhost) noexcept {
    const bool wasDrag = m_draggedIcon >= 0 || m_dragAnim.IsDragOrSettling();
    StopDragAnimTimer();
    m_dragAnim.Reset();
    m_pressedIcon = -1;
    m_draggedIcon = -1;
    m_dragInsertion = -1;
    m_dragOriginBounds = {};
    m_dragGrabOffset = {};
    m_pressedAt = {};
    m_pressedAtTime = 0.0;
    m_pressedTarget.clear();
    m_draggedTarget.clear();
    m_scalingDivider = false;
    m_hoveredDivider = -1;
    if (wasDrag) {
        if (hideGhost) {
            HideDragGhost();
        }
        for (DockIconRenderData& icon : m_iconRenderData) {
            icon.offsetX = 0.0F;
            icon.offsetY = 0.0F;
            icon.runningDotAlpha = 1.0F;
        }
    }
}

void DockApp::StartRefreshTimer() noexcept {
    if (m_window == nullptr ||
        wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        return;
    }
    const UINT interval = m_visibility == VisibilityState::Hidden
        ? wake_policy::DesiredHiddenCatalogTimerMs(m_shellHookRegistered,
              perf_boost_policy::DesiredHiddenRefreshMs(m_boostActive, kHiddenRefreshIntervalMs))
        : kRefreshIntervalMs;
    if (interval == 0U) {
        KillTimer(m_window, kRefreshTimerId);
    } else {
        SetTimer(m_window, kRefreshTimerId, interval, nullptr);
    }
}

void DockApp::ScheduleDeferredRefresh() noexcept {
    if (m_window == nullptr) {
        return;
    }
    SetTimer(m_window, kDeferredRefreshTimerId, kDeferredRefreshDelayMs, nullptr);
}

void DockApp::CancelDeferredRefresh() noexcept {
    if (m_window != nullptr) {
        KillTimer(m_window, kDeferredRefreshTimerId);
    }
}

void DockApp::StopRefreshTimer() noexcept {
    if (m_window != nullptr) {
        KillTimer(m_window, kRefreshTimerId);
    }
    CancelDeferredRefresh();
}


void DockApp::ApplyPinUnpinLayoutChange() {
    ProfileScope scope("ApplyPinUnpinLayoutChange");
    // CRITICAL: do NOT call RebuildDisplayApps/BuildDisplayAppsSnapshot on the UI
    // thread. After a pin change, pin profiles are stale, so MatchesAnyPin misses and
    // the ResolveLauncherProcessPath fallback walks every window Ãƒâ€” pin via COM/.lnk Ã¢â‚¬â€
    // that stalls WH_MOUSE_LL (same thread) and freezes the system cursor.
    // Optimistically splice m_displayApps from the already-updated pin list instead.
    const std::wstring pressedTarget = m_pressedTarget;
    const std::wstring draggedTarget = m_draggedTarget;

    std::vector<DisplayApp> byReuse;
    byReuse.reserve(m_displayApps.size());
    for (DisplayApp& entry : m_displayApps) {
        if (IsSpecialDockTarget(entry.app.target) || IsLayoutOnlyTarget(entry.app.target)) {
            continue;
        }
        byReuse.push_back(std::move(entry));
    }

    const auto takeMatching = [&byReuse](const PinnedApp& pin) -> DisplayApp {
        for (auto it = byReuse.begin(); it != byReuse.end(); ++it) {
            if (WindowCatalog::TargetsMatch(it->app.target, pin.target)) {
                DisplayApp found = std::move(*it);
                byReuse.erase(it);
                found.app = pin;
                return found;
            }
        }
        return DisplayApp{pin, nullptr, -1};
    };

    std::vector<DisplayApp> next;
    next.reserve(m_config.Pins().size() + byReuse.size() + 3U);
    next.push_back({{L"Start", kStartTarget, L"", L""}, nullptr, -1});
    next.push_back({{L"Search", kSearchTarget, L"", L""}, nullptr, -1});

    int pinIndex = 0;
    for (const PinnedApp& pin : m_config.Pins()) {
        if (IsSpecialDockTarget(pin.target) || IsLayoutOnlyTarget(pin.target)) {
            continue;
        }
        DisplayApp entry = takeMatching(pin);
        entry.persistentPinIndex = pinIndex++;
        next.push_back(std::move(entry));
    }

    std::vector<DisplayApp> unpinned;
    unpinned.reserve(byReuse.size());
    for (DisplayApp& entry : byReuse) {
        entry.persistentPinIndex = -1;
        if (entry.runningWindow != nullptr) {
            unpinned.push_back(std::move(entry));
        }
    }
    if (!unpinned.empty()) {
        next.push_back({{L"", kDividerTarget, L"", L""}, nullptr, -1});
        next.insert(next.end(), std::make_move_iterator(unpinned.begin()),
            std::make_move_iterator(unpinned.end()));
    }

    m_displayApps = std::move(next);
    m_dividerIndex = DividerIndexFromDisplayApps(m_displayApps);
    RemapInteractionAfterLayoutChange(pressedTarget, draggedTarget);

    if (IconPixelExtent() != m_loadedIconExtent) {
        ScheduleDeferredRefresh();
        RebuildLayout(false);
        return;
    }
    RebuildLayout(false);
    EnsureMissingPinIconsAsync();
}

void DockApp::RemapInteractionAfterLayoutChange(const std::wstring& pressedTarget,
    const std::wstring& draggedTarget) {
    if (m_dragAnim.IsSettling()) {
        ClearPressState();
        return;
    }
    if (m_dragAnim.IsDotFadingIn()) {
        m_dragAnim.CancelDotFadeIn();
        StopDragAnimTimer();
    }
    const auto indexOfTarget = [this](const std::wstring& target) -> int {
        if (target.empty()) {
            return -1;
        }
        for (size_t index = 0; index < m_displayApps.size(); ++index) {
            if (WindowCatalog::TargetsMatch(m_displayApps[index].app.target, target)) {
                return static_cast<int>(index);
            }
        }
        return -1;
    };

    if (!pressedTarget.empty() || m_pressedIcon >= 0) {
        const int remapped = indexOfTarget(pressedTarget);
        const bool keepTarget = remapped >= 0 &&
            static_cast<size_t>(remapped) < m_displayApps.size() &&
            !IsLayoutOnlyTarget(m_displayApps[static_cast<size_t>(remapped)].app.target);
        if (!keepTarget) {
            if (GetCapture() == m_inputWindow) {
                ReleaseCapture();
            }
            ClearPressState();
            m_suppressDragUntilRelease = true;
            HideDragGhost();
            return;
        }
        m_pressedIcon = remapped;
        m_pressedTarget = m_displayApps[static_cast<size_t>(remapped)].app.target;
    }

    if (!draggedTarget.empty() || m_draggedIcon >= 0) {
        const int remapped = indexOfTarget(draggedTarget.empty() ? pressedTarget : draggedTarget);
        if (remapped < 0 || !IsPersistentDisplayIcon(remapped)) {
            if (GetCapture() == m_inputWindow) {
                ReleaseCapture();
            }
            ClearPressState();
            m_suppressDragUntilRelease = true;
            HideDragGhost();
            return;
        }
        m_draggedIcon = remapped;
        m_draggedTarget = m_displayApps[static_cast<size_t>(remapped)].app.target;
        if (static_cast<size_t>(remapped) < m_iconRenderData.size()) {
            m_dragOriginBounds = m_iconRenderData[static_cast<size_t>(remapped)].bounds;
        }
    }
}

void DockApp::ScheduleConfigSave() noexcept {
    m_configSavePending = true;
    ++g_configSaveGeneration;
    if (m_window != nullptr) {
        SetTimer(m_window, kConfigSaveTimerId, 400, nullptr);
    }
}

void DockApp::SaveConfigNow() noexcept {
    if (m_window != nullptr) {
        KillTimer(m_window, kConfigSaveTimerId);
    }
    m_configSavePending = false;
    ++g_configSaveGeneration;
    try {
        std::lock_guard<std::mutex> lock(g_configSaveMutex);
        static_cast<void>(m_config.Save());
    } catch (...) {
    }
}

void DockApp::FlushConfigSave() noexcept {
    if (m_configSavePending) {
        SaveConfigNow();
    } else if (m_window != nullptr) {
        KillTimer(m_window, kConfigSaveTimerId);
    }
}

DockApp::RefreshSnapshot DockApp::BuildDisplayAppsSnapshot(const WindowCatalog& windows,
    const std::vector<PinnedApp>& pins, const std::vector<DockApp::DisplayApp>& currentApps) {
    DockApp::RefreshSnapshot snapshot;
    std::vector<DockApp::DisplayApp>& displayApps = snapshot.displayApps;
    displayApps.reserve(pins.size() + windows.RunningWindows().size() + 3U);
    std::vector<DockApp::DisplayApp> unpinnedApps;
    unpinnedApps.reserve(windows.RunningWindows().size());

    displayApps.push_back({{L"Start", kStartTarget, L"", L""}, nullptr, -1});
    displayApps.push_back({{L"Search", kSearchTarget, L"", L""}, nullptr, -1});

    for (size_t index = 0; index < pins.size(); ++index) {
        const PinnedApp& pin = pins[index];
        if (IsSpecialDockTarget(pin.target) || IsLayoutOnlyTarget(pin.target)) {
            continue;
        }
        DockApp::DisplayApp entry{pin, windows.FindWindowFor(pin), static_cast<int>(index)};
        entry.runningInBackground =
            entry.runningWindow == nullptr && windows.IsRunningInBackground(pin);
        displayApps.push_back(std::move(entry));
    }

    std::unordered_set<HWND> representedHandles;
    representedHandles.reserve(displayApps.size() + windows.RunningWindows().size());
    for (const DockApp::DisplayApp& app : displayApps) {
        if (app.runningWindow != nullptr) {
            representedHandles.insert(app.runningWindow);
        }
    }

    const auto alreadyRepresentedWindow = [&displayApps, &unpinnedApps, &windows,
                                           &representedHandles](const RunningWindow& window) {
        if (representedHandles.contains(window.handle)) {
            return true;
        }
        if (windows.MatchesAnyPin(window)) {
            return true;
        }
        // No ResolveLauncherProcessPath here: background refresh already rebuilt pin
        // profiles, and MatchesAnyPin/MatchesPin/FindWindowFor cover matching. The
        // COM/.lnk resolve fallback froze WH_MOUSE_LL when this ran on the UI thread
        // via optimistic pin RebuildDisplayApps.
        const auto referencesWindow = [&window, &windows](const DockApp::DisplayApp& app) {
            if (app.runningWindow == window.handle) {
                return true;
            }
            if (app.persistentPinIndex >= 0) {
                return windows.MatchesPin(app.app, window) ||
                    WindowCatalog::TargetsMatch(app.app.target, window.executablePath);
            }
            return WindowCatalog::TargetsMatch(app.app.target, window.executablePath);
        };
        return std::ranges::any_of(displayApps, referencesWindow) ||
            std::ranges::any_of(unpinnedApps, referencesWindow);
    };

    for (const DockApp::DisplayApp& existing : currentApps) {
        if (IsSpecialDockTarget(existing.app.target) || IsLayoutOnlyTarget(existing.app.target) ||
            existing.persistentPinIndex >= 0) {
            continue;
        }
        const auto matchingWindow = std::ranges::find_if(windows.RunningWindows(),
            [&existing, &windows](const RunningWindow& running) {
                return windows.MatchesPin(existing.app, running) ||
                    WindowCatalog::TargetsMatch(existing.app.target, running.executablePath);
            });
        if (matchingWindow == windows.RunningWindows().end() || alreadyRepresentedWindow(*matchingWindow)) {
            continue;
        }
        unpinnedApps.push_back({existing.app, matchingWindow->handle, -1});
        representedHandles.insert(matchingWindow->handle);
    }

    for (const RunningWindow& window : windows.RunningWindows()) {
        if (alreadyRepresentedWindow(window)) {
            continue;
        }

        PinnedApp app;
        app.target = window.executablePath;
        app.name = WindowCatalog::DisplayNameForApp(app, window.handle);
        unpinnedApps.push_back({std::move(app), window.handle, -1});
        representedHandles.insert(window.handle);
    }

    if (!unpinnedApps.empty()) {
        displayApps.push_back({{L"", kDividerTarget, L"", L""}, nullptr, -1});
        displayApps.insert(displayApps.end(), unpinnedApps.begin(), unpinnedApps.end());
    }

    snapshot.layoutChanged = displayApps.size() != currentApps.size() ||
        !std::equal(displayApps.begin(), displayApps.end(), currentApps.begin(),
            [](const DockApp::DisplayApp& left, const DockApp::DisplayApp& right) {
                return left.persistentPinIndex == right.persistentPinIndex &&
                    left.app.target == right.app.target;
            });
    snapshot.runningChanged = !snapshot.layoutChanged &&
        !std::equal(displayApps.begin(), displayApps.end(), currentApps.begin(),
            [](const DockApp::DisplayApp& left, const DockApp::DisplayApp& right) {
                return left.persistentPinIndex == right.persistentPinIndex &&
                    left.app.target == right.app.target &&
                    left.runningWindow == right.runningWindow &&
                    left.runningInBackground == right.runningInBackground;
            });
    return snapshot;
}

int DockApp::DividerIndexFromDisplayApps(const std::vector<DockApp::DisplayApp>& displayApps) {
    for (size_t index = 0; index < displayApps.size(); ++index) {
        if (IsLayoutOnlyTarget(displayApps[index].app.target)) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

void DockApp::RefreshRunningWindows(bool force) {
    BeginBackgroundRefresh(force);
}

void DockApp::BeginBackgroundRefresh(bool force) {
    // Wait until D3D12 initialization finishes so the catalog worker never
    // races icon/atlas state before initial upload.
    if (!m_rendererInitialized) {
        return;
    }
    // Still refresh while Hidden so an app that opens off-screen updates
    // m_displayApps / layout before the next reveal (no width flash). Skip
    // while Hiding (BeginHide owns the slide) or while locked / display off.
    if (m_visibility == VisibilityState::Hiding ||
        (!force && wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff))) {
        return;
    }

    const double now = QpcSeconds();
    const UINT minimumMs = m_visibility == VisibilityState::Hidden
        ? kHiddenRefreshIntervalMs
        : kRefreshIntervalMs;
    // 50 ms of slack so a timer that fires slightly early still runs.
    if (!force && now - m_lastWindowRefresh + 0.05 < static_cast<double>(minimumMs) / 1000.0) {
        return;
    }

    // A pin whose icon extraction failed once (file mid-update, shell handler
    // hiccup) is retried on a backoff, even when nothing else changed.
    bool retryIcons = false;
    if (m_rendererInitialized && now - m_lastIconRetry >= m_iconRetryDelay) {
        for (const DisplayApp& app : m_displayApps) {
            if (app.app.target == kDividerTarget || IsLayoutOnlyTarget(app.app.target)) {
                continue;
            }
            if (!m_renderer.HasCachedIconPixels(WindowCatalog::IconCacheKey(app.app))) {
                retryIcons = true;
                break;
            }
        }
        if (retryIcons) {
            m_lastIconRetry = now;
            m_iconRetryDelay = std::min(m_iconRetryDelay * 2.0, 60.0);
        } else {
            m_iconRetryDelay = 4.0;
        }
    }

    if (m_refreshInFlight.exchange(true)) {
        return;
    }

    const UINT generation = m_refreshGeneration.load();
    const auto& currentPins = m_config.Pins();
    const bool pinsChanged = m_cachedPinsSnapshot == nullptr ||
        m_cachedPinsSnapshot->size() != currentPins.size() ||
        !std::equal(currentPins.begin(), currentPins.end(), m_cachedPinsSnapshot->begin(),
            [](const PinnedApp& a, const PinnedApp& b) {
                return a.name == b.name && a.target == b.target &&
                    a.arguments == b.arguments && a.workingDirectory == b.workingDirectory;
            });
    if (pinsChanged) {
        m_cachedPinsSnapshot = std::make_shared<std::vector<PinnedApp>>(currentPins);
    }

    const bool appsChanged = m_cachedAppsSnapshot == nullptr ||
        m_cachedAppsSnapshot->size() != m_displayApps.size() ||
        !std::equal(m_displayApps.begin(), m_displayApps.end(), m_cachedAppsSnapshot->begin(),
            [](const DisplayApp& a, const DisplayApp& b) {
                return a.persistentPinIndex == b.persistentPinIndex &&
                    a.runningWindow == b.runningWindow &&
                    a.runningInBackground == b.runningInBackground &&
                    a.app.target == b.app.target &&
                    a.app.name == b.app.name &&
                    a.app.arguments == b.app.arguments &&
                    a.app.workingDirectory == b.app.workingDirectory;
            });
    if (appsChanged) {
        m_cachedAppsSnapshot = std::make_shared<std::vector<DisplayApp>>(m_displayApps);
    }

    const uint64_t iconSerial = m_renderer.IconCacheSerial();
    if (m_cachedIconKeysSnapshot == nullptr || m_cachedIconKeysSerial != iconSerial) {
        m_cachedIconKeysSnapshot =
            std::make_shared<std::vector<std::wstring>>(m_renderer.CachedIconTargetKeys());
        m_cachedIconKeysSerial = iconSerial;
    }

    const UINT iconPixelExtent = m_loadedIconExtent != 0 ? m_loadedIconExtent : IconPixelExtent();
    std::shared_ptr<const std::vector<PinnedApp>> pinsSnapshot = m_cachedPinsSnapshot;
    std::shared_ptr<const std::vector<DisplayApp>> appsSnapshot = m_cachedAppsSnapshot;
    std::shared_ptr<const std::vector<std::wstring>> iconKeysSnapshot = m_cachedIconKeysSnapshot;

    m_catalogWorker.Post([this, force, retryIcons, generation,
                             pinsSnapshot = std::move(pinsSnapshot),
                             appsSnapshot = std::move(appsSnapshot), iconPixelExtent,
                             iconKeysSnapshot = std::move(iconKeysSnapshot)]() {
        struct RefreshScope {
            DockApp* app;
            ~RefreshScope() {
                app->m_refreshInFlight = false;
            }
        } refreshScope{this};

        const std::vector<PinnedApp>& pins = *pinsSnapshot;
        const std::vector<DisplayApp>& currentApps = *appsSnapshot;
        const std::vector<std::wstring>& cachedIconTargets = *iconKeysSnapshot;

        // Persistent worker catalog: RebuildPinProfiles only re-reads COM
        // shortcuts when pins or .lnk/Squirrel mtimes changed, and Refresh
        // compares against the previous window snapshot before enriching.
        const UINT catalogEpoch = m_hiddenCatalogEpoch.load(std::memory_order_relaxed);
        auto finishNoChange = [&]() noexcept {
            m_lastCatalogCompletedAt.store(QpcSeconds(), std::memory_order_relaxed);
            if (m_hiddenCatalogEpoch.load(std::memory_order_relaxed) == catalogEpoch) {
                m_hiddenCatalogDirty.store(false, std::memory_order_relaxed);
            }
        };
        const bool profilesChanged = m_workerWindows.RebuildPinProfiles(pins);
        if (!m_workerWindows.Refresh() && !profilesChanged && !force && !retryIcons) {
            finishNoChange();
            return;
        }

        RefreshSnapshot snapshot = DockApp::BuildDisplayAppsSnapshot(m_workerWindows, pins, currentApps);
        snapshot.catalogEpoch = catalogEpoch;
        snapshot.refreshGeneration = generation;
        if (!snapshot.layoutChanged && !snapshot.runningChanged && !profilesChanged && !retryIcons) {
            finishNoChange();
            return;
        }
        m_lastCatalogCompletedAt.store(QpcSeconds(), std::memory_order_relaxed);
        snapshot.windows = m_workerWindows;

        if (snapshot.layoutChanged || snapshot.runningChanged || retryIcons) {
            snapshot.missingIconTargets.clear();
            snapshot.missingIconPixels.clear();
            size_t extracted = 0;
            for (const DisplayApp& app : snapshot.displayApps) {
                if (app.app.target == kDividerTarget) {
                    continue;
                }
                if (!IsSpecialDockTarget(app.app.target)) {
                    // Warm display-name cache off the UI thread so first hover
                    // never hits cold-disk GetFileVersionInfoW / Shell COM.
                    static_cast<void>(WindowCatalog::DisplayNameForApp(app.app, app.runningWindow));
                }
                const std::wstring key = WindowCatalog::IconCacheKey(app.app);
                if (generation != m_refreshGeneration.load()) {
                    return;
                }
                const bool alreadyCached = std::ranges::any_of(cachedIconTargets,
                    [&key](const std::wstring& cached) {
                        return cached == key;
                    });
                if (alreadyCached) {
                    continue;
                }
                if (extracted >= kMaxMissingIconsPerRefresh) {
                    break;
                }
                snapshot.missingIconTargets.push_back(key);
                std::vector<uint8_t> extractedPixels = Renderer::ExtractIconPixels(
                    WindowCatalog::IconResolutionCandidates(app.app, app.runningWindow), iconPixelExtent);
                if (extractedPixels.empty()) {
                    // Primary chain failed: fall back to the matching Start Menu shortcut.
                    extractedPixels = Renderer::ExtractIconPixels(
                        WindowCatalog::IconFallbackCandidates(app.app), iconPixelExtent);
                }
                snapshot.missingIconPixels.push_back(std::move(extractedPixels));
                ++extracted;
            }
        }

        if (generation != m_refreshGeneration.load()) {
            return;
        }

        {
            const std::lock_guard lock(m_refreshSnapshotMutex);
            m_refreshSnapshot = std::move(snapshot);
        }
        PostMessageW(m_window, kRefreshApplyMessage, static_cast<WPARAM>(generation), 0);
    });
}

void DockApp::ApplyBackgroundRefresh(UINT generation) {
    ProfileScope scope("ApplyBackgroundRefresh");
    if (generation != m_refreshGeneration.load()) {
        return;
    }
    // Apply while Hidden too: RebuildLayout + icon uploads update the dormant
    // dock so BeginShow already has the correct width/icons. QueueRenderFrame
    // no-ops when Hidden. Skip Hiding so we do not fight the slide.
    if (m_visibility == VisibilityState::Hiding) {
        return;
    }

    DockApp::RefreshSnapshot snapshot;
    {
        const std::lock_guard lock(m_refreshSnapshotMutex);
        if (!m_refreshSnapshot.has_value()) {
            return;
        }
        snapshot = std::move(*m_refreshSnapshot);
        m_refreshSnapshot.reset();
    }

    if (m_hiddenCatalogEpoch.load(std::memory_order_relaxed) == snapshot.catalogEpoch) {
        m_hiddenCatalogDirty.store(false, std::memory_order_relaxed);
    }

    m_lastWindowRefresh = QpcSeconds();
    m_windows = std::move(snapshot.windows);
    m_displayApps = std::move(snapshot.displayApps);
    m_dividerIndex = DividerIndexFromDisplayApps(m_displayApps);

    if (snapshot.layoutChanged) {
        // Prefer remapping by app.target; if the pressed/dragged app vanished or is
        // no longer a persistent pin, cancel so a Settings tile cannot follow the cursor.
        const std::wstring pressedTarget = m_pressedTarget;
        const std::wstring draggedTarget = m_draggedTarget;
        RemapInteractionAfterLayoutChange(pressedTarget, draggedTarget);
        RebuildLayout(false);
        if (m_visibility == VisibilityState::Hidden && !m_inBeginShow) {
            FlushPendingLayout();
            OutputDebugStringW(L"Hidden catalog updated dock layout.\n");
            // Resize blocks this thread, so a hot-zone move during the flush
            // never posts. Sample the cursor now or the dock stays hidden.
            POINT cursor{};
            if (GetCursorPos(&cursor) != FALSE) {
                HandlePointer(cursor);
            }
        } else if (m_visibility == VisibilityState::Hidden) {
            FlushPendingLayout();
        }
    }

    if (m_rendererInitialized && !snapshot.missingIconTargets.empty()) {
        try {
            m_renderer.AppendMissingIcons(snapshot.missingIconTargets, snapshot.missingIconPixels);
        } catch (const std::exception&) {
            if (!m_renderer.IsDeviceLost()) {
                Log(L"Incremental icon upload failed; reloading icons.");
                try {
                    LoadIconTextures();
                } catch (const std::exception&) {
                    Log(L"Full icon reload after incremental upload failure failed.");
                }
            }
        }
        if (m_renderer.IsDeviceLost()) {
            return;
        }
        AssignIconTextureIndices();
        QueueRenderFrame();
        // Refresh worker only extracts a few icons per wave; finish the rest
        // on the dedicated pin-icon worker so first-open storms stay frame-budgeted.
        EnsureMissingPinIconsAsync();
        if (!snapshot.runningChanged) {
            return;
        }
    } else if (snapshot.layoutChanged) {
        AssignIconTextureIndices();
        EnsureMissingPinIconsAsync();
        QueueRenderFrame();
        return;
    }

    if (snapshot.runningChanged) {
        bool runningVisualChanged = false;
        const size_t iconCount = LesserOf(m_iconRenderData.size(), m_displayApps.size());
        for (size_t index = 0; index < iconCount; ++index) {
            const bool running = m_displayApps[index].IsRunning();
            if (m_iconRenderData[index].running != running) {
                m_iconRenderData[index].running = running;
                runningVisualChanged = true;
            }
        }
        // A window appearing or closing changes which AUMID a dock entry
        // answers to (unpinned and packaged apps match by window AUMID).
        if (RefreshBadgeAssignments()) {
            runningVisualChanged = true;
        }
        if (runningVisualChanged) {
            QueueRenderFrame();
        }
        if (m_hoverLabelIcon >= 0) {
            UpdateHoverLabel(true);
        }
    }
}

bool DockApp::RebuildDisplayApps(bool* structureChanged) {
    RefreshSnapshot snapshot = BuildDisplayAppsSnapshot(m_windows, m_config.Pins(), m_displayApps);
    if (structureChanged != nullptr) {
        *structureChanged = snapshot.layoutChanged;
    }
    m_displayApps = std::move(snapshot.displayApps);
    m_dividerIndex = DividerIndexFromDisplayApps(m_displayApps);
    return snapshot.layoutChanged || snapshot.runningChanged;
}

void DockApp::EnsureMissingPinIconsAsync(bool forceAll) {
    if (!m_rendererInitialized || m_window == nullptr) {
        return;
    }
    // Collect only the icons absent from the GPU pixel cache (typically zero
    // for unpin, one for pin), unless forceAll refreshes an extent change.
    struct MissingIcon {
        std::wstring key;
        std::vector<std::wstring> candidates;
    };
    std::vector<MissingIcon> missing;
    missing.reserve(2);
    for (const DisplayApp& app : m_displayApps) {
        if (IsLayoutOnlyTarget(app.app.target) ||
            (forceAll && IsSpecialDockTarget(app.app.target))) {
            continue;
        }
        const std::wstring key = WindowCatalog::IconCacheKey(app.app);
        if (!forceAll && m_renderer.HasCachedIconPixels(key)) {
            continue;
        }
        missing.push_back(
            {key, WindowCatalog::IconResolutionCandidates(app.app, app.runningWindow)});
    }
    const bool needTrashEmpty = forceAll || !m_renderer.HasCachedIconPixels(RecycleBin::kEmptyTarget);
    const bool needTrashFull = forceAll || !m_renderer.HasCachedIconPixels(RecycleBin::kFullTarget);
    if (missing.empty() && !needTrashEmpty && !needTrashFull) {
        return;
    }

    const UINT extent =
        m_loadedIconExtent != 0 ? m_loadedIconExtent : IconPixelExtent();
    const UINT activeGen = m_pinIconActiveGen.load(std::memory_order_acquire);
    if (!forceAll && activeGen != 0 &&
        activeGen == m_pinIconGeneration.load(std::memory_order_acquire) &&
        extent == m_pinIconInFlightExtent &&
        (!needTrashEmpty || m_pinIconInFlightTrashEmpty) &&
        (!needTrashFull || m_pinIconInFlightTrashFull)) {
        const bool allCovered = std::ranges::all_of(missing, [this](const MissingIcon& icon) {
            return std::ranges::find(m_pinIconInFlightKeys, icon.key) !=
                m_pinIconInFlightKeys.end();
        });
        if (allCovered) {
            return;
        }
    }

    if (needTrashEmpty || needTrashFull) {
        m_trashIconsLoading = true;
    }

    const UINT generation = ++m_pinIconGeneration;
    m_pinIconActiveGen.store(generation, std::memory_order_release);
    m_pinIconInFlightExtent = extent;
    m_pinIconInFlightTrashEmpty = needTrashEmpty;
    m_pinIconInFlightTrashFull = needTrashFull;
    m_pinIconInFlightKeys.clear();
    m_pinIconInFlightKeys.reserve(missing.size());
    for (const MissingIcon& icon : missing) {
        m_pinIconInFlightKeys.push_back(icon.key);
    }

    const UINT trashExtent = m_renderer.IconAtlasPixelExtent();
    const HWND replyWindow = m_window;
    {
        const std::lock_guard lock(m_pinIconMutex);
        m_pinIconPending.reset();
    }
    std::thread([this, generation, replyWindow, extent, trashExtent, needTrashEmpty, needTrashFull,
                    work = std::move(missing)]() {
        struct ActiveGenGuard {
            std::atomic<UINT>& activeGen;
            UINT gen;
            ~ActiveGenGuard() {
                UINT expected = gen;
                activeGen.compare_exchange_strong(expected, 0U, std::memory_order_acq_rel);
            }
        } activeGenGuard{m_pinIconActiveGen, generation};
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        struct ComGuard {
            bool owned = false;
            ~ComGuard() {
                if (owned) {
                    CoUninitialize();
                }
            }
        } comGuard{comHr == S_OK};

        PinIconResult result;
        result.generation = generation;
        result.targets.reserve(work.size() + (needTrashEmpty ? 1U : 0U) + (needTrashFull ? 1U : 0U));
        result.pixels.reserve(result.targets.capacity());
        for (const MissingIcon& icon : work) {
            if (generation != m_pinIconGeneration.load()) {
                return;
            }
            result.targets.push_back(icon.key);
            result.pixels.push_back(
                Renderer::ExtractIconPixels(icon.candidates, extent));
        }
        if ((needTrashEmpty || needTrashFull) && trashExtent > 0) {
            if (generation != m_pinIconGeneration.load()) {
                return;
            }
            std::vector<uint8_t> emptyPixels =
                needTrashEmpty ? RecycleBin::IconPixels(false, trashExtent) : std::vector<uint8_t>{};
            std::vector<uint8_t> fullPixels =
                needTrashFull ? RecycleBin::IconPixels(true, trashExtent) : std::vector<uint8_t>{};
            if ((needTrashEmpty && emptyPixels.empty()) || (needTrashFull && fullPixels.empty())) {
                const std::vector<std::wstring> fallbackCandidates = {L"shell:RecycleBinFolder"};
                const std::vector<uint8_t> fallback =
                    Renderer::ExtractIconPixels(fallbackCandidates, trashExtent);
                if (needTrashEmpty && emptyPixels.empty()) {
                    emptyPixels = fallback;
                }
                if (needTrashFull && fullPixels.empty()) {
                    fullPixels = fallback;
                }
            }
            if (needTrashEmpty && !emptyPixels.empty()) {
                result.targets.emplace_back(RecycleBin::kEmptyTarget);
                result.pixels.push_back(std::move(emptyPixels));
            }
            if (needTrashFull && !fullPixels.empty()) {
                result.targets.emplace_back(RecycleBin::kFullTarget);
                result.pixels.push_back(std::move(fullPixels));
            }
        }
        if (generation != m_pinIconGeneration.load()) {
            return;
        }
        {
            const std::lock_guard lock(m_pinIconMutex);
            m_pinIconPending = std::move(result);
        }
        if (IsWindow(replyWindow) != FALSE) {
            PostMessageW(replyWindow, kPinIconMessage, static_cast<WPARAM>(generation), 0);
        }
    }).detach();
}

void DockApp::ApplyPinIcons(UINT generation) {
    if (generation != m_pinIconGeneration.load()) {
        return;
    }
    PinIconResult result;
    {
        const std::lock_guard lock(m_pinIconMutex);
        if (!m_pinIconPending.has_value() || m_pinIconPending->generation != generation) {
            return;
        }
        result = std::move(*m_pinIconPending);
        m_pinIconPending.reset();
    }
    m_trashIconsLoading = false;
    m_pinIconInFlightKeys.clear();
    m_pinIconInFlightTrashEmpty = false;
    m_pinIconInFlightTrashFull = false;
    std::vector<std::wstring> targets;
    std::vector<std::vector<uint8_t>> pixels;
    targets.reserve(result.targets.size());
    pixels.reserve(result.pixels.size());
    bool updatedTrash = false;
    for (size_t i = 0; i < result.targets.size() && i < result.pixels.size(); ++i) {
        if (result.pixels[i].empty() && m_renderer.HasCachedIconPixels(result.targets[i])) {
            continue;
        }
        if (result.targets[i] == RecycleBin::kEmptyTarget ||
            result.targets[i] == RecycleBin::kFullTarget) {
            updatedTrash = true;
        }
        targets.push_back(std::move(result.targets[i]));
        pixels.push_back(std::move(result.pixels[i]));
    }
    if (targets.empty()) {
        return;
    }
    std::vector<std::pair<std::wstring, std::vector<uint8_t>>> cacheUpdates;
    cacheUpdates.reserve(targets.size());
    for (size_t i = 0; i < targets.size() && i < pixels.size(); ++i) {
        if (!pixels[i].empty() && !IsSpecialDockTarget(targets[i])) {
            cacheUpdates.emplace_back(targets[i], pixels[i]);
        }
    }
    try {
        m_renderer.UpdateCachedIcons(targets, pixels);
    } catch (const std::exception&) {
        if (!m_renderer.IsDeviceLost()) {
            Log(L"Incremental pin icon upload failed; reloading icons.");
            try {
                LoadIconTextures();
            } catch (const std::exception&) {
                Log(L"Full icon reload after pin icon upload failure failed.");
            }
        }
        return;
    }
    if (m_renderer.IsDeviceLost()) {
        return;
    }
    if (updatedTrash && m_renderer.HasIconForTarget(RecycleBin::kEmptyTarget) &&
        m_renderer.HasIconForTarget(RecycleBin::kFullTarget)) {
        m_loadedTrashExtent = m_renderer.IconAtlasPixelExtent();
    }
    AssignIconTextureIndices();
    QueueRenderFrame(false);
    PersistPinIconDiskCacheAsync(m_renderer.IconAtlasPixelExtent(), std::move(cacheUpdates));
}

void DockApp::BeginPinIconDiskCacheLoad() {
    if (m_bootIconCacheFuture.valid()) {
        return;
    }
    const UINT atlasExtent = Renderer::IconAtlasExtentForDisplay(IconPixelExtent());
    m_bootIconCacheExtent = atlasExtent;
    m_bootIconCacheFuture = std::async(std::launch::async, [atlasExtent]() {
        std::unordered_map<std::wstring, std::vector<uint8_t>> icons;
        const std::wstring path = PinIconCachePath();
        if (path.empty()) {
            return icons;
        }
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return icons;
        }
        LARGE_INTEGER fileSize{};
        if (GetFileSizeEx(file, &fileSize) == FALSE || fileSize.QuadPart <= 0 ||
            static_cast<size_t>(fileSize.QuadPart) > icon_disk_cache::kMaxCacheBytes) {
            CloseHandle(file);
            return icons;
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(fileSize.QuadPart));
        DWORD readBytes = 0;
        const BOOL ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &readBytes,
            nullptr);
        CloseHandle(file);
        if (ok == FALSE || readBytes != static_cast<DWORD>(bytes.size())) {
            return icons;
        }
        static_cast<void>(icon_disk_cache::Deserialize(bytes, atlasExtent, icons));
        return icons;
    });
}

void DockApp::PersistPinIconDiskCacheAsync(UINT atlasExtent,
    std::vector<std::pair<std::wstring, std::vector<uint8_t>>> updates) {
    if (atlasExtent == 0 || updates.empty()) {
        return;
    }
    // Keep only current pinned app keys + Trash so unpinned apps do not grow
    // the cache unboundedly across months of use.
    std::unordered_set<std::wstring> keepKeys;
    keepKeys.reserve(m_displayApps.size() + 2U);
    for (const DisplayApp& app : m_displayApps) {
        if (!IsLayoutOnlyTarget(app.app.target) && !IsSpecialDockTarget(app.app.target)) {
            keepKeys.insert(WindowCatalog::IconCacheKey(app.app));
        }
    }
    keepKeys.emplace(RecycleBin::kEmptyTarget);
    keepKeys.emplace(RecycleBin::kFullTarget);

    const uint64_t generation = ++g_iconCacheSaveGeneration;
    std::thread([atlasExtent, generation, updates = std::move(updates),
                    keepKeys = std::move(keepKeys)]() mutable {
        const std::wstring path = PinIconCachePath();
        if (path.empty()) {
            return;
        }
        const std::lock_guard lock(g_iconCacheSaveMutex);
        if (generation != g_iconCacheSaveGeneration.load(std::memory_order_acquire)) {
            return;
        }

        // Merge updates into any existing same-extent cache on disk off the UI
        // thread (zero GPU readback or Flush on the UI thread).
        std::unordered_map<std::wstring, std::vector<uint8_t>> merged;
        {
            HANDLE existing = CreateFileW(path.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (existing != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER fileSize{};
                if (GetFileSizeEx(existing, &fileSize) != FALSE && fileSize.QuadPart > 0 &&
                    static_cast<size_t>(fileSize.QuadPart) <= icon_disk_cache::kMaxCacheBytes) {
                    std::vector<uint8_t> existingBytes(static_cast<size_t>(fileSize.QuadPart));
                    DWORD readBytes = 0;
                    if (ReadFile(existing, existingBytes.data(),
                            static_cast<DWORD>(existingBytes.size()), &readBytes, nullptr) !=
                            FALSE &&
                        readBytes == static_cast<DWORD>(existingBytes.size())) {
                        static_cast<void>(
                            icon_disk_cache::Deserialize(existingBytes, atlasExtent, merged));
                    }
                }
                CloseHandle(existing);
            }
        }
        for (auto& [key, pix] : updates) {
            if (!key.empty() && !pix.empty()) {
                merged[std::move(key)] = std::move(pix);
            }
        }

        std::vector<icon_disk_cache::Entry> entries;
        entries.reserve(merged.size());
        for (auto& [key, pix] : merged) {
            if (keepKeys.contains(key)) {
                entries.push_back({key, std::move(pix)});
            }
        }
        std::vector<uint8_t> bytes;
        if (!icon_disk_cache::Serialize(atlasExtent, entries, bytes)) {
            return;
        }

        const std::wstring tempPath = path + L".tmp";
        HANDLE file = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return;
        }
        DWORD written = 0;
        const auto totalBytes = static_cast<DWORD>(bytes.size());
        const bool ok =
            WriteFile(file, bytes.data(), totalBytes, &written, nullptr) != FALSE &&
            written == totalBytes;
        CloseHandle(file);
        if (!ok || MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == FALSE) {
            DeleteFileW(tempPath.c_str());
        }
    }).detach();
}

void DockApp::WarmDisplayNameAsync(const PinnedApp& app, HWND runningWindow) {
    if (m_window == nullptr) {
        return;
    }
    const HWND reply = m_window;
    m_catalogWorker.Post([app, runningWindow, reply]() {
        static_cast<void>(WindowCatalog::DisplayNameForApp(app, runningWindow));
        if (IsWindow(reply) != FALSE) {
            PostMessageW(reply, kHoverLabelWarmMessage, 0, 0);
        }
    });
}

void DockApp::EnqueueTaskbarAppBarSuppress(std::vector<std::pair<HWND, RECT>> collapseTargets,
    std::vector<std::pair<HWND, RECT>> removeSecondaryTargets, bool checkAutoHide,
    bool coalesceIfBusy) {
    if (collapseTargets.empty() && removeSecondaryTargets.empty() && !checkAutoHide) {
        return;
    }
    if (coalesceIfBusy && m_taskbarPendingJobs.load(std::memory_order_acquire) > 0) {
        return;
    }
    m_taskbarPendingJobs.fetch_add(1, std::memory_order_acq_rel);
    m_taskbarWorker.Post([this, collapseTargets = std::move(collapseTargets),
                             removeSecondaryTargets = std::move(removeSecondaryTargets),
                             checkAutoHide]() {
        struct JobGuard {
            std::atomic<int>& counter;
            ~JobGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
        } guard{m_taskbarPendingJobs};

        if (checkAutoHide) {
            // Establish ITaskbarList2 on the worker thread before collapsing
            // the AppBar (HrInit can fail once the taskbar is already hidden).
            EnsureTaskbarListOnWorker();
            const UINT taskbarState = GetTaskbarAppBarState();
            if (!m_taskbarStateSaved.exchange(true, std::memory_order_acq_rel)) {
                m_savedTaskbarState.store(taskbarState, std::memory_order_release);
            }
            if ((taskbarState & ABS_AUTOHIDE) != 0) {
                SetTaskbarAppBarState(taskbarState & ~ABS_AUTOHIDE);
            }
        }
        for (const auto& [tray, monitorBounds] : collapseTargets) {
            if (tray == nullptr || IsWindow(tray) == FALSE) {
                continue;
            }
            APPBARDATA data{};
            data.cbSize = sizeof(data);
            data.hWnd = tray;
            data.uEdge = ABE_BOTTOM;
            data.rc = {monitorBounds.left, monitorBounds.bottom, monitorBounds.right,
                monitorBounds.bottom};
            SHAppBarMessage(ABM_QUERYPOS, &data);
            data.rc.top = data.rc.bottom;
            SHAppBarMessage(ABM_SETPOS, &data);
            SHAppBarMessage(ABM_WINDOWPOSCHANGED, &data);
            SetWindowPos(tray, HWND_BOTTOM, monitorBounds.left, monitorBounds.bottom,
                monitorBounds.right - monitorBounds.left, 0,
                SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_ASYNCWINDOWPOS);
        }
        for (const auto& [tray, monitorBounds] : removeSecondaryTargets) {
            if (tray == nullptr || IsWindow(tray) == FALSE) {
                continue;
            }
            APPBARDATA data{};
            data.cbSize = sizeof(data);
            data.hWnd = tray;
            SHAppBarMessage(ABM_REMOVE, &data);
            HideTaskbarWindow(tray);
            SetWindowPos(tray, HWND_BOTTOM, monitorBounds.left, monitorBounds.bottom,
                monitorBounds.right - monitorBounds.left, 0,
                SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_ASYNCWINDOWPOS);
        }
    });
}

void DockApp::HideTaskbar() {
    SuppressNativeTaskbar();
    StartTaskbarMonitor();
}

void DockApp::RestoreTaskbar() {
    m_shellFlyoutHold = false;
    m_shellFlyoutHoldUntil = 0.0;
    m_shellFlyoutSeen = false;
    StopTaskbarMonitor();
    {
        std::vector<std::pair<HWND, bool>> unmarks;
        unmarks.reserve(m_fullscreenClaims.size());
        for (const FullscreenClaim& claim : m_fullscreenClaims) {
            if (claim.window != nullptr) {
                unmarks.emplace_back(claim.window, false);
            }
        }
        EnqueueTaskbarFullscreenMarks(std::move(unmarks), true);
    }
    m_taskbarWorker.Stop();
    ClearWakeLayout();
    DestroyFullscreenClaimWindows();
    if (m_taskbarStateSaved.exchange(false, std::memory_order_acq_rel)) {
        SetTaskbarAppBarState(m_savedTaskbarState.load(std::memory_order_acquire));
    }

    std::vector<HWND> taskbars;
    EnumWindows(&DockApp::FindTaskbarWindow, reinterpret_cast<LPARAM>(&taskbars));
    for (HWND taskbar : taskbars) {
        // Re-register placement first: a bare SHOWWINDOW is ignored while the
        // appbar is still collapsed to a zero rect from suppression.
        for (const auto& [knownWindow, knownRect] : m_hiddenTaskbarRects) {
            if (knownWindow == taskbar && knownRect.bottom > knownRect.top &&
                knownRect.right > knownRect.left) {
                APPBARDATA data{};
                data.cbSize = sizeof(data);
                data.hWnd = taskbar;
                data.uEdge = ABE_BOTTOM;
                data.rc = {knownRect.left, knownRect.top, knownRect.right, knownRect.bottom};
                SHAppBarMessage(ABM_QUERYPOS, &data);
                SHAppBarMessage(ABM_SETPOS, &data);
                SHAppBarMessage(ABM_WINDOWPOSCHANGED, &data);
                break;
            }
        }
        SetWindowPos(taskbar, HWND_BOTTOM, 0, 0, 0, 0,
            SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }
    if (m_taskbarHidden) {
        Log(L"Native taskbar restored.");
    }
    m_taskbarHidden = false;
    m_hiddenTaskbars.clear();
    m_hiddenTaskbarRects.clear();
}

void DockApp::SuppressNativeTaskbar() {
    // Offload SHAppBarMessage(ABM_GETSTATE/ABM_SETSTATE) and ITaskbarList2
    // initialization to m_taskbarWorker so a busy Explorer at logon never
    // stalls the UI thread.
    EnqueueTaskbarAppBarSuppress({}, {}, true, false);

    std::vector<HWND> visibleCheck;
    EnumWindows(&DockApp::FindTaskbarWindow, reinterpret_cast<LPARAM>(&visibleCheck));
    const bool anyTaskbarVisible = std::ranges::any_of(visibleCheck, [](HWND taskbar) {
        return IsWindowVisible(taskbar) != FALSE;
    });
    if (!m_workAreaSaved) {
        if (anyTaskbarVisible &&
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &m_savedWorkArea, 0) != FALSE) {
            // Normal case: capture the reserved area while it exists.
        } else {
            // Abnormal case (previous session ended with the taskbar hidden):
            // persisting the unreserved area would make restoration impossible
            // (Explorer vetoes SHOW while nothing is reserved), so derive it.
            const UINT dpi = HostDpi();
            const float scale = static_cast<float>(dpi == 0 ? 96U : dpi) / 96.0F;
            LONG strip = std::max(40L, static_cast<LONG>(std::lround(48.0F * scale)));
            for (const auto& [knownWindow, knownRect] : m_hiddenTaskbarRects) {
                const LONG height = knownRect.bottom - knownRect.top;
                if (height > 0 && height <= m_primaryBounds.bottom - m_primaryBounds.top) {
                    strip = height;
                    break;
                }
            }
            m_savedWorkArea = m_primaryBounds;
            m_savedWorkArea.bottom -= strip;
        }
        m_workAreaSaved = true;
    }

    m_hiddenTaskbars.clear();
    EnumWindows(&DockApp::FindTaskbarWindow, reinterpret_cast<LPARAM>(&m_hiddenTaskbars));
    for (HWND taskbar : m_hiddenTaskbars) {
        RECT bounds{};
        if (GetWindowRect(taskbar, &bounds) != FALSE &&
            bounds.right > bounds.left && bounds.bottom > bounds.top) {
            auto existing = std::ranges::find_if(m_hiddenTaskbarRects,
                [taskbar](const auto& entry) { return entry.first == taskbar; });
            if (existing != m_hiddenTaskbarRects.end()) {
                existing->second = bounds;
            } else {
                m_hiddenTaskbarRects.emplace_back(taskbar, bounds);
            }
        }
    }
    m_collapsedTaskbars.clear();
    // Collapse the AppBar BEFORE hiding the taskbar HWND so CollapseNativeTaskbarAppBar
    // observes WS_VISIBLE when Explorer re-showed the bar on wake.
    static_cast<void>(CollapseNativeTaskbarAppBar(true));
    for (HWND taskbar : m_hiddenTaskbars) {
        HideTaskbarWindow(taskbar);
    }
    DisableMultiMonitorTaskbars();
    EnsureFullscreenClaimWindows();

    const bool found = !m_hiddenTaskbars.empty();
    if (found != m_taskbarHidden) {
        Log(found ? L"Native taskbar hidden." : L"Native taskbar was not found.");
    }
    m_taskbarHidden = found;
    static_cast<void>(ExpandPrimaryWorkArea(!m_workAreaExpanded));
    static_cast<void>(ExpandSecondaryMonitorWorkAreas(true));
}

bool DockApp::ExpandPrimaryWorkArea(bool notify) {
    if (m_primaryBounds.right <= m_primaryBounds.left ||
        m_primaryBounds.bottom <= m_primaryBounds.top) {
        return false;
    }
    if (IsExclusiveFullscreenShellDeferActive(false)) {
        m_deferredTaskbarSuppressAfterFullscreen = true;
        return false;
    }
    RECT livePrimary{};
    if (!MonitorRect(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), livePrimary) ||
        !RectsEqual(livePrimary, m_primaryBounds)) {
        return false;
    }

    RECT work{};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0) == FALSE) {
        return false;
    }
    if (work.left == m_primaryBounds.left && work.top == m_primaryBounds.top &&
        work.right == m_primaryBounds.right && work.bottom == m_primaryBounds.bottom) {
        m_workAreaExpanded = true;
        m_hasLastObservedWorkArea = true;
        m_lastObservedWorkArea = work;
        return false;
    }

    // Explorer often leaves the same non-full work area in place. Retrying the
    // set is fine, but reporting "corrected" every pass pinned the monitor at
    // 100 ms and re-enumerated every top-level window for the life of the process.
    const bool repeat =
        m_hasLastObservedWorkArea && RectsEqual(work, m_lastObservedWorkArea);
    m_hasLastObservedWorkArea = true;
    m_lastObservedWorkArea = work;

    RECT full = m_primaryBounds;
    // Update kernel rcWork with flags = 0 (no synchronous HWND_BROADCAST stall
    // and no WM_SETTINGCHANGE delivered to Shell_TrayWnd), then notify app windows.
    if (SystemParametersInfoW(SPI_SETWORKAREA, 0, &full, 0) != FALSE && notify) {
        SyncWorkAreaWindows(true);
        Log(L"Desktop work area expanded.");
    }
    m_workAreaExpanded = true;
    return !repeat;
}

void DockApp::NotifyExplorerTraySettings() noexcept {
    SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
        reinterpret_cast<LPARAM>(L"TraySettings"));
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (tray != nullptr) {
        SendNotifyMessageW(tray, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"TraySettings"));
        PostMessageW(tray, 0x05B4, 0, 0);
    }
}

void DockApp::DisableMultiMonitorTaskbars() {
    DWORD current = 1;
    if (ReadDwordValue(kMultiMonTaskbarValue, current) && current == 0) {
        return;
    }

    WriteDwordValue(kMultiMonTaskbarValue, 0);
    NotifyExplorerTraySettings();
}

void DockApp::CollectTaskbarWindows(std::vector<HWND>& taskbars) {
    taskbars.clear();
    for (HWND wnd = nullptr; (wnd = FindWindowExW(nullptr, wnd, L"Shell_TrayWnd", nullptr)) != nullptr;) {
        taskbars.push_back(wnd);
    }
    for (HWND wnd = nullptr;
         (wnd = FindWindowExW(nullptr, wnd, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr;) {
        taskbars.push_back(wnd);
    }
}

bool DockApp::ExpandSecondaryMonitorWorkAreas(bool force) {
    CollectTaskbarWindows(m_taskbarEnumScratch);
    const std::vector<HWND>& taskbars = m_taskbarEnumScratch;

    m_monitorEnumScratch.clear();
    EnumDisplayMonitors(nullptr, nullptr, &CollectMonitorBounds,
        reinterpret_cast<LPARAM>(&m_monitorEnumScratch));
    const std::vector<std::pair<HMONITOR, RECT>>& monitors = m_monitorEnumScratch;
    bool changed = false;
    std::vector<std::pair<HWND, RECT>> removeSecondaryTargets;
    for (const auto& [monitor, bounds] : monitors) {
        MONITORINFO information{sizeof(information)};
        if (GetMonitorInfoW(monitor, &information) == FALSE) {
            continue;
        }
        if ((information.dwFlags & MONITORINFOF_PRIMARY) != 0) {
            continue;
        }
        if (RectsEqual(information.rcWork, information.rcMonitor)) {
            continue;
        }

        for (HWND tray : taskbars) {
            wchar_t className[64]{};
            if (GetClassNameW(tray, className, static_cast<int>(std::size(className))) == 0) {
                continue;
            }
            if (std::wstring_view(className) != L"Shell_SecondaryTrayWnd") {
                continue;
            }
            if (MonitorFromWindow(tray, MONITOR_DEFAULTTONEAREST) != monitor) {
                continue;
            }

            // Already collapsed in steady polling: another SHAppBarMessage every
            // pass kept the monitor at 100 ms on any secondary display Explorer
            // would not give a full work area. On wake/display-change, force
            // ABM_REMOVE again because Explorer re-registers the secondary bar.
            RECT trayRect{};
            GetWindowRect(tray, &trayRect);
            if (!force && IsWindowVisible(tray) == FALSE &&
                trayRect.bottom - trayRect.top <= 0 &&
                trayRect.top >= information.rcMonitor.bottom) {
                continue;
            }

            removeSecondaryTargets.emplace_back(tray, information.rcMonitor);
            HideTaskbarWindow(tray);
            SetWindowPos(tray, HWND_BOTTOM, information.rcMonitor.left, information.rcMonitor.bottom,
                information.rcMonitor.right - information.rcMonitor.left, 0,
                SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_ASYNCWINDOWPOS);
            changed = true;
        }
    }
    if (!removeSecondaryTargets.empty()) {
        EnqueueTaskbarAppBarSuppress({}, std::move(removeSecondaryTargets), false, !force);
    }
    return changed;
}

void DockApp::EnsureTaskbarListOnWorker() {
    if (m_taskbarList2 != nullptr) {
        return;
    }
    HRESULT created = CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&m_taskbarList2));
    if (FAILED(created)) {
        m_taskbarList2 = nullptr;
        return;
    }
    const HRESULT initialized = m_taskbarList2->HrInit();
    if (FAILED(initialized)) {
        m_taskbarList2->Release();
        m_taskbarList2 = nullptr;
    }
}

void DockApp::EnqueueTaskbarFullscreenMarks(std::vector<std::pair<HWND, bool>> marks,
    bool releaseTaskbarList) {
    if (marks.empty() && !releaseTaskbarList) {
        return;
    }
    m_taskbarWorker.Post([this, marks = std::move(marks), releaseTaskbarList]() {
        if (!marks.empty()) {
            EnsureTaskbarListOnWorker();
            if (m_taskbarList2 != nullptr) {
                for (const auto& [window, fullscreen] : marks) {
                    if (window != nullptr && IsWindow(window) != FALSE) {
                        static_cast<void>(m_taskbarList2->MarkFullscreenWindow(
                            window, fullscreen ? TRUE : FALSE));
                    }
                }
            }
        }
        if (releaseTaskbarList && m_taskbarList2 != nullptr) {
            m_taskbarList2->Release();
            m_taskbarList2 = nullptr;
        }
    });
}

void DockApp::EnsureFullscreenClaimWindows() {
    const wchar_t className[] = L"LiquidGlassDockFullscreenClaim";
    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = &FullscreenClaimProcedure;
    windowClass.hInstance = m_instance;
    windowClass.lpszClassName = className;
    if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        Log(L"Could not register the fullscreen claim window class.");
        return;
    }

    std::vector<std::pair<HMONITOR, RECT>> monitors;
    EnumDisplayMonitors(nullptr, nullptr, &CollectMonitorBounds, reinterpret_cast<LPARAM>(&monitors));
    if (monitors.empty()) {
        return;
    }

    for (size_t index = 0; index < m_fullscreenClaims.size();) {
        FullscreenClaim& claim = m_fullscreenClaims[index];
        const bool stillPresent = std::ranges::any_of(monitors, [&](const auto& entry) {
            return entry.first == claim.monitor;
        });
        if (stillPresent) {
            ++index;
            continue;
        }
        if (claim.window != nullptr) {
            DestroyWindow(claim.window);
        }
        m_fullscreenClaims.erase(m_fullscreenClaims.begin() + static_cast<std::ptrdiff_t>(index));
    }

    std::vector<std::pair<HWND, bool>> marks;
    marks.reserve(monitors.size());
    constexpr DWORD extendedStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED |
        WS_EX_TRANSPARENT;
    for (const auto& [monitor, bounds] : monitors) {
        const int width = bounds.right - bounds.left;
        const int height = bounds.bottom - bounds.top;
        if (width <= 0 || height <= 0) {
            continue;
        }

        FullscreenClaim* claim = nullptr;
        for (FullscreenClaim& existing : m_fullscreenClaims) {
            if (existing.monitor == monitor) {
                claim = &existing;
                break;
            }
        }
        if (claim == nullptr) {
            HWND window = CreateWindowExW(extendedStyle, className, L"", WS_POPUP, bounds.left,
                bounds.top, width, height, nullptr, nullptr, m_instance, nullptr);
            if (window == nullptr) {
                Log(L"Could not create a fullscreen claim window.");
                continue;
            }
            SetLayeredWindowAttributes(window, 0, 0, LWA_ALPHA);
            m_fullscreenClaims.push_back({monitor, bounds, window});
            claim = &m_fullscreenClaims.back();
        } else if (!RectsEqual(claim->bounds, bounds)) {
            claim->bounds = bounds;
        }

        SetWindowPos(claim->window, HWND_BOTTOM, bounds.left, bounds.top, width, height,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        marks.emplace_back(claim->window, true);
    }
    if (!marks.empty()) {
        m_fullscreenClaimsMarked = true;
        EnqueueTaskbarFullscreenMarks(std::move(marks));
    }
}

void DockApp::SuspendFullscreenClaimWindowsForExclusiveFullscreen() noexcept {
    // Hide the invisible full-monitor claim HWNDs without sending synchronous
    // ITaskbarList2 COM RPCs to Explorer during a fullscreen mode switch, so
    // stale native-res claim windows never overlap a 4:3 exclusive display or
    // spill onto an adjacent monitor.
    for (FullscreenClaim& claim : m_fullscreenClaims) {
        if (claim.window != nullptr && IsWindowVisible(claim.window) != FALSE) {
            ShowWindow(claim.window, SW_HIDE);
        }
    }
}

void DockApp::SnapHideForExclusiveFullscreen() {
    const bool hadUiOpen = m_visibility != VisibilityState::Hidden ||
        IsOverflowOpen() || IsDockSettingsOpen() || IsContextMenuOpen() ||
        m_hoverLabelIcon >= 0;
    if (!hadUiOpen) {
        if (m_rendererInitialized && !IsSearchOpen()) {
            m_renderer.ReleaseHiddenResources();
        }
        return;
    }
    ++m_showSessionId;
    ++m_refreshGeneration;
    m_renderQueued = false;
    StopShellFlyoutWatch();
    CancelDeferredRefresh();
    if (GetCapture() == m_inputWindow) {
        ReleaseCapture();
    }
    ClearPressState();
    m_dropPresentPending = false;
    HideDragGhost();
    HideHoverLabel();
    ClearHoverLabelCache(true);
    ReleaseLayerPresentDib(m_hoverLabelDib);
    if (IsOverflowOpen()) {
        BeginOverflowHide(false);
    }
    if (IsDockSettingsOpen()) {
        CloseDockSettings();
    }
    if (IsContextMenuOpen()) {
        CloseContextMenu();
    }
    StopBackdropTimer();
    StopTrayTimer();
    StopGlint();
    m_badges.SetActive(false);
    m_visibility = VisibilityState::Hidden;
    m_currentY = m_hiddenY;
    if (m_inputWindow != nullptr) {
        ShowWindow(m_inputWindow, SW_HIDE);
    }
    if (m_window != nullptr) {
        ShowWindow(m_window, SW_HIDE);
    }
    m_overlayPosValid = false;
    if (m_rendererInitialized && !IsSearchOpen()) {
        m_renderer.ReleaseHiddenResources();
    }
    StartRefreshTimer();
    SyncCursorWatchInterval();
}

void DockApp::ResumeDeferredFullscreenWorkIfReady() {
    if (m_layoutDirtyAfterExclusiveFullscreen) {
        m_layoutDirtyAfterExclusiveFullscreen = false;
        RebuildLayout(true);
    }
    if (m_deferredTaskbarSuppressAfterFullscreen && !m_shellFlyoutHold) {
        m_deferredTaskbarSuppressAfterFullscreen = false;
        SuppressNativeTaskbar();
    }
}

void DockApp::DestroyFullscreenClaimWindows() noexcept {
    for (FullscreenClaim& claim : m_fullscreenClaims) {
        if (claim.window != nullptr) {
            DestroyWindow(claim.window);
        }
    }
    m_fullscreenClaims.clear();
    m_fullscreenClaimsMarked = false;
}

bool DockApp::CollapseNativeTaskbarAppBar(bool force) {
    CollectTaskbarWindows(m_taskbarEnumScratch);
    const std::vector<HWND>& taskbars = m_taskbarEnumScratch;
    bool collapsed = false;
    std::vector<std::pair<HWND, RECT>> collapseTargets;
    m_collapsedTaskbarScratch.clear();
    if (m_collapsedTaskbarScratch.capacity() < taskbars.size()) {
        m_collapsedTaskbarScratch.reserve(taskbars.size());
    }
    for (HWND tray : taskbars) {
        RECT trayRect{};
        GetWindowRect(tray, &trayRect);
        const HMONITOR trayMonitor = MonitorFromWindow(tray, MONITOR_DEFAULTTONEAREST);
        MONITORINFO monitorInfo{sizeof(monitorInfo)};
        RECT monitorBounds = m_primaryBounds;
        bool monitorWorkAreaFull = PrimaryWorkAreaIs(m_primaryBounds);
        if (trayMonitor != nullptr && GetMonitorInfoW(trayMonitor, &monitorInfo) != FALSE) {
            monitorBounds = monitorInfo.rcMonitor;
            monitorWorkAreaFull = RectsEqual(monitorInfo.rcWork, monitorInfo.rcMonitor);
        }

        const bool visible = IsWindowVisible(tray) != FALSE;
        const RECT* lastCollapsedPtr = nullptr;
        for (const auto& [knownWindow, knownRect] : m_collapsedTaskbars) {
            if (knownWindow == tray) {
                lastCollapsedPtr = &knownRect;
                break;
            }
        }

        // Avoid synchronous SHAppBarMessage(ABM_GETTASKBARPOS) on the UI thread;
        // local window rect + work-area state already detect uncollapsed bars.
        if (!wake_policy::ShouldCollapseTaskbarAppBar(force, visible,
                trayRect, monitorBounds, monitorWorkAreaFull,
                false, RECT{}, lastCollapsedPtr)) {
            if (lastCollapsedPtr != nullptr) {
                m_collapsedTaskbarScratch.emplace_back(tray, *lastCollapsedPtr);
            }
            continue;
        }

        collapseTargets.emplace_back(tray, monitorBounds);
        SetWindowPos(tray, HWND_BOTTOM, monitorBounds.left, monitorBounds.bottom,
            monitorBounds.right - monitorBounds.left, 0,
            SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_ASYNCWINDOWPOS);
        RECT collapsedRect = trayRect;
        GetWindowRect(tray, &collapsedRect);
        m_collapsedTaskbarScratch.emplace_back(tray, collapsedRect);
        collapsed = true;
    }
    m_collapsedTaskbars.swap(m_collapsedTaskbarScratch);
    if (!collapseTargets.empty()) {
        EnqueueTaskbarAppBarSuppress(std::move(collapseTargets), {}, false, !force);
    }
    return collapsed;
}

bool DockApp::MaintainNativeTaskbarSuppression() {
    if (m_shellFlyoutHold) {
        CollectTaskbarWindows(m_taskbarEnumScratch);
        for (HWND taskbar : m_taskbarEnumScratch) {
            if (IsWindowVisible(taskbar) != FALSE) {
                HideTaskbarWindow(taskbar);
            }
        }
        // Adaptive hold for the Win+N calendar/notifications panel (plus the
        // Start island, same as before). The old code held a blind 2.5 s from
        // click and only tracked Start, so a quickly-dismissed panel â€” or one
        // Explorer refused â€” kept the dock hidden for seconds after it was
        // gone. Instead: wait briefly for the panel to appear, hold while it
        // is visible, then release after a short slide-out grace.
        static constexpr double kFlyoutCloseGraceSeconds = 0.35;
        if (IsAnyShellFlyoutVisible()) {
            m_shellFlyoutSeen = true;
            m_shellFlyoutHoldUntil = 0.0;
            return true;
        }
        const double now = QpcSeconds();
        if (m_shellFlyoutSeen) {
            if (m_shellFlyoutHoldUntil == 0.0) {
                m_shellFlyoutHoldUntil = now + kFlyoutCloseGraceSeconds;
            }
            if (now < m_shellFlyoutHoldUntil) {
                return true;
            }
        } else if (m_shellFlyoutHoldUntil > 0.0 && now < m_shellFlyoutHoldUntil) {
            return true;
        }
        ReleaseShellFlyoutHold();
        return true;
    }

    const bool refreshDisplayModes =
        m_displayModesDirty || !m_temporaryFullscreenMonitors.empty();
    if (IsExclusiveFullscreenShellDeferActive(refreshDisplayModes)) {
        m_deferredTaskbarSuppressAfterFullscreen = true;
        SuspendFullscreenClaimWindowsForExclusiveFullscreen();
        return false;
    }
    if (m_deferredTaskbarSuppressAfterFullscreen) {
        m_deferredTaskbarSuppressAfterFullscreen = false;
        SuppressNativeTaskbar();
        return true;
    }

    bool corrected = false;
    EnqueueTaskbarAppBarSuppress({}, {}, true, true);

    corrected = CollapseNativeTaskbarAppBar() || corrected;
    CollectTaskbarWindows(m_taskbarEnumScratch);
    for (HWND taskbar : m_taskbarEnumScratch) {
        if (IsWindowVisible(taskbar) != FALSE) {
            HideTaskbarWindow(taskbar);
            corrected = true;
        }
    }
    corrected = ExpandPrimaryWorkArea(false) || corrected;
    corrected = ExpandSecondaryMonitorWorkAreas() || corrected;
    return corrected;
}

void DockApp::StartTaskbarMonitor() noexcept {
    if (wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        StopTaskbarMonitor();
        return;
    }
    if (!m_taskbarHidden) {
        // Early logon: Dock.exe started before Explorer finished creating
        // Shell_TrayWnd. Poll fast until it appears so it is hidden immediately
        // instead of waiting 5 seconds.
        m_taskbarMonitorQuietPasses = 0;
        m_taskbarMonitorFast = true;
        m_taskbarStartupSearchPasses = 0;
        if (m_window != nullptr) {
            SetTimer(m_window, kTaskbarMonitorTimerId, kTaskbarMonitorIntervalMs, nullptr);
        }
        return;
    }
    // HideTaskbar() already applied suppression synchronously; start calm and
    // promote to 100 ms only while MaintainNativeTaskbarSuppression fights Explorer.
    m_taskbarMonitorQuietPasses = kTaskbarMonitorCalmPasses;
    m_taskbarMonitorFast = false;
    if (m_window != nullptr) {
        SetTimer(m_window, kTaskbarMonitorTimerId, kTaskbarMonitorSlowIntervalMs, nullptr);
    }
}

void DockApp::StopTaskbarMonitor() noexcept {
    if (m_window != nullptr) {
        KillTimer(m_window, kTaskbarMonitorTimerId);
    }
}

void DockApp::StartCursorWatch() noexcept {
    m_cursorWatchArmed = true;
    m_cursorWatchAppliedMs = 0;
    SyncCursorWatchInterval();
}

void DockApp::StopCursorWatch() noexcept {
    m_cursorWatchArmed = false;
    m_cursorWatchAppliedMs = 0;
    m_cursorWatchTimerRunning = false;
    if (m_window != nullptr) {
        KillTimer(m_window, kCursorWatchTimerId);
    }
}

void DockApp::EnsureMouseHook() noexcept {
    if (m_mouseHookService.IsMouseInstalled() || m_instance == nullptr || m_sessionLocked ||
        m_mouseHookSuspendedForBoost || m_mouseHookSuspendedForExclusiveFullscreen) {
        return;
    }
    PublishMouseHookSnapshot();
    m_mouseHookService.SetMouseEnabled(true);
    m_lastHookEventCount = m_mouseHookService.EventCount();
}

void DockApp::ReinstallMouseHook() noexcept {
    if (m_instance == nullptr || m_sessionLocked ||
        m_mouseHookSuspendedForBoost || m_mouseHookSuspendedForExclusiveFullscreen) {
        m_mouseHookService.SetMouseEnabled(false);
        return;
    }
    PublishMouseHookSnapshot();
    m_mouseHookService.ReinstallMouse();
    m_lastHookEventCount = m_mouseHookService.EventCount();
}

UINT DockApp::DesiredCursorWatchIntervalMs() const noexcept {
    if (wake_policy::ShouldSuspendBackgroundWork(m_sessionLocked, m_displayOff)) {
        return kCursorWatchHiddenIntervalMs;
    }
    // Fast poll while interacting, when the LL hook is missing, during the
    // post-wake recovery window, or when an elevated foreground window may
    // UIPI-block WH_MOUSE_LL. When Hidden with a healthy hook outside wake,
    // return 0: no timer — hot-zone entry arrives via the hook; FG changes
    // arrive via WinEvent.
    const bool hasHook = m_mouseHookService.IsMouseInstalled();
    if (m_visibility == VisibilityState::Hidden) {
        if (m_mouseHookSuspendedForBoost || m_mouseHookSuspendedForExclusiveFullscreen) {
            return kCursorWatchHiddenIntervalMs;
        }
        if (!hasHook ||
            wake_policy::ShouldUsePostWakeCursorWatch(
                true, m_sessionLocked, QpcSeconds(), m_postWakeUntil)) {
            return kCursorWatchIntervalMs;
        }
        if (IsElevatedForeground()) {
            return wake_policy::DesiredHiddenElevatedWatchMs(hasHook,
                m_elevatedFgHookCountAtFocus,
                m_mouseHookService.EventCount(),
                m_cursorWatchCalm, kCursorWatchIntervalMs, kCursorWatchCalmIntervalMs);
        }
        return kCursorWatchHiddenIntervalMs;
    }
    if (m_visibility == VisibilityState::Visible && m_cursorWatchCalm && !IsDragActive() &&
        !IsContextMenuOpen()) {
        if (hasHook && !IsElevatedForeground() &&
            !wake_policy::ShouldUsePostWakeCursorWatch(
                true, m_sessionLocked, QpcSeconds(), m_postWakeUntil)) {
            return active_dock_policy::kCalmHealthyHookWatchMs;
        }
        return kCursorWatchCalmIntervalMs;
    }
    return kCursorWatchIntervalMs;
}

void DockApp::SyncCursorWatchInterval() noexcept {
    if (m_window == nullptr || !m_cursorWatchArmed) {
        return;
    }
    const UINT interval = DesiredCursorWatchIntervalMs();
    if (interval == 0) {
        if (m_cursorWatchTimerRunning) {
            KillTimer(m_window, kCursorWatchTimerId);
            m_cursorWatchTimerRunning = false;
            m_cursorWatchAppliedMs = 0;
        }
        return;
    }
    if (m_cursorWatchTimerRunning && interval == m_cursorWatchAppliedMs) {
        return;
    }
    m_cursorWatchAppliedMs = interval;
    m_cursorWatchTimerRunning = true;
    SetTimer(m_window, kCursorWatchTimerId, interval, nullptr);
}

void DockApp::RegisterForegroundWatch() noexcept {
    if (m_foregroundHook != nullptr) {
        return;
    }
    m_foregroundHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
        &DockApp::ForegroundWinEventProc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (m_foregroundHook == nullptr) {
        Log(L"Foreground WinEvent hook unavailable; elevated FG uses timer/taskbar sync only.");
    }
    // Top-level shell window notifications only (zero child-control/caret/UIA wakeups).
    if (m_window != nullptr && !m_shellHookRegistered) {
        m_shellHookMessage = RegisterWindowMessageW(L"SHELLHOOK");
        m_shellHookRegistered = m_shellHookMessage != 0 &&
            RegisterShellHookWindow(m_window) != FALSE;
        if (!m_shellHookRegistered) {
            Log(L"Shell window hook unavailable; hidden layout uses the catalog timer only.");
        }
    }
    m_cloakHook = SetWinEventHook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr,
        &DockApp::CatalogWinEventProc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    m_minimizeHook = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr,
        &DockApp::CatalogWinEventProc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
}

void DockApp::UnregisterForegroundWatch() noexcept {
    if (m_shellHookRegistered && m_window != nullptr) {
        DeregisterShellHookWindow(m_window);
    }
    m_shellHookRegistered = false;
    for (HWINEVENTHOOK* hook : {&m_foregroundHook, &m_cloakHook, &m_minimizeHook}) {
        if (*hook != nullptr) {
            UnhookWinEvent(*hook);
            *hook = nullptr;
        }
    }
}

void CALLBACK DockApp::ForegroundWinEventProc(HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD, DWORD) {
    if (s_instance == nullptr || s_instance->m_window == nullptr) {
        return;
    }
    if (hwnd != nullptr) {
        s_instance->UpdateLastAppForegroundPid(hwnd);
        PostMessageW(s_instance->m_window, kBadgeSeenMessage, reinterpret_cast<WPARAM>(hwnd), 0);
    }
    if (s_instance->m_visibility != VisibilityState::Hidden) {
        s_instance->m_renderer.RequestBackdropRefresh();
    }
    s_instance->SyncSearchHotkeyForFullscreen();
    if (s_instance->m_visibility == VisibilityState::Hidden ||
        s_instance->m_visibility == VisibilityState::Hiding) {
        s_instance->m_hiddenCatalogEpoch.fetch_add(1, std::memory_order_relaxed);
        s_instance->m_hiddenCatalogDirty.store(true, std::memory_order_relaxed);
        if (s_instance->m_visibility == VisibilityState::Hidden) {
            PostMessageW(s_instance->m_window, kHiddenCatalogMessage, 0, 0);
        }
    }
    PostMessageW(s_instance->m_window, kCursorWatchSyncMessage, 0, 0);
}

void CALLBACK DockApp::CatalogWinEventProc(HWINEVENTHOOK, DWORD, HWND hwnd, LONG idObject,
    LONG idChild, DWORD, DWORD) {
    if (s_instance == nullptr || s_instance->m_window == nullptr || hwnd == nullptr) {
        return;
    }
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) {
        return;
    }
    const VisibilityState visibility = s_instance->m_visibility;
    if (visibility != VisibilityState::Hidden && visibility != VisibilityState::Hiding) {
        return;
    }
    const LONG extended = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if ((extended & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0) {
        return;
    }
    s_instance->m_hiddenCatalogEpoch.fetch_add(1, std::memory_order_relaxed);
    s_instance->m_hiddenCatalogDirty.store(true, std::memory_order_relaxed);
    if (visibility == VisibilityState::Hidden) {
        PostMessageW(s_instance->m_window, kHiddenCatalogMessage, 0, 0);
    }
}

bool DockApp::IsElevatedForeground() const noexcept {
    const HWND foreground = GetForegroundWindow();
    if (m_elevatedForegroundValid && foreground == m_elevatedForegroundHwnd) {
        return m_elevatedForegroundCached;
    }
    m_elevatedForegroundHwnd = foreground;
    m_elevatedForegroundCached = IsWindowProcessElevated(foreground);
    m_elevatedForegroundValid = true;
    return m_elevatedForegroundCached;
}

void DockApp::PumpCursorWatch() {
    EnsureMouseHook();
    SyncCursorWatchInterval();
    if (IsDragActive()) {
        return;
    }
    POINT cursor{};
    if (GetCursorPos(&cursor) == FALSE) {
        return;
    }
    NoteCursorMonitorForSearchHotkey(cursor);
    const double now = QpcSeconds();
    // Large dt between samples (including the 250 ms calm watch cadence) can
    // mean the UI thread hitched or the cursor was stationary; suppress drag so
    // post-stall jitter cannot start a reorder, without dropping the click.
    if (m_pressedIcon >= 0 && m_lastPointerSampleAt > 0.0 &&
        now - m_lastPointerSampleAt > kMaxPointerStallSeconds) {
        m_suppressDragUntilRelease = true;
    }
    m_lastPointerSampleAt = now;
    if (cursor.x == m_lastCursor.x && cursor.y == m_lastCursor.y) {
        if ((m_visibility == VisibilityState::Visible || m_visibility == VisibilityState::Hidden) &&
            !IsDragActive()) {
            if (m_cursorWatchStationaryPumps < 0xFFFFu) {
                ++m_cursorWatchStationaryPumps;
            }
            // ~330 ms of stillness at 33 ms before calming (reduces idle wakes).
            if (!m_cursorWatchCalm && m_cursorWatchStationaryPumps >= 10) {
                m_cursorWatchCalm = true;
                SyncCursorWatchInterval();
            }
        }
        return;
    }
    if (m_cursorWatchCalm || m_cursorWatchStationaryPumps != 0) {
        m_cursorWatchCalm = false;
        m_cursorWatchStationaryPumps = 0;
        SyncCursorWatchInterval();
    }
    const uint64_t hookEvents = m_mouseHookService.EventCount();
    if (wake_policy::ShouldReinstallDeadMouseHook(m_mouseHookService.IsMouseInstalled(),
            IsElevatedForeground(), m_sessionLocked, true,
            m_lastHookEventCount, hookEvents)) {
        Log(L"Cursor watch detected silent mouse-hook eviction; reinstalling.");
        ReinstallMouseHook();
        SyncCursorWatchInterval();
    } else {
        m_lastHookEventCount = hookEvents;
    }
    HandlePointer(cursor);
}


void DockApp::RegisterSystemResumeNotifications() {
    if (m_window == nullptr) {
        return;
    }

    if (m_suspendNotify == nullptr) {
        m_suspendNotify = RegisterSuspendResumeNotification(m_window, DEVICE_NOTIFY_WINDOW_HANDLE);
        if (m_suspendNotify == nullptr) {
            Log(L"Suspend/resume notification registration failed.");
        }
    }
    if (m_monitorNotify == nullptr) {
        m_monitorNotify =
            RegisterPowerSettingNotification(m_window, &kMonitorPowerOnGuid, DEVICE_NOTIFY_WINDOW_HANDLE);
        if (m_monitorNotify == nullptr) {
            Log(L"Monitor power notification registration failed.");
        }
    }
    if (!m_sessionNotifyRegistered) {
        m_sessionNotifyRegistered = WTSRegisterSessionNotification(m_window, NOTIFY_FOR_THIS_SESSION) != FALSE;
        if (!m_sessionNotifyRegistered) {
            Log(L"Session notification registration failed.");
        }
    }
}

void DockApp::UnregisterSystemResumeNotifications() noexcept {
    if (m_suspendNotify != nullptr) {
        UnregisterSuspendResumeNotification(m_suspendNotify);
        m_suspendNotify = nullptr;
    }
    if (m_monitorNotify != nullptr) {
        UnregisterPowerSettingNotification(m_monitorNotify);
        m_monitorNotify = nullptr;
    }
    if (m_sessionNotifyRegistered) {
        if (m_window != nullptr && IsWindow(m_window) != FALSE) {
            WTSUnRegisterSessionNotification(m_window);
        }
        m_sessionNotifyRegistered = false;
    }
}

LRESULT DockApp::HandlePowerBroadcast(WPARAM wParam, LPARAM lParam) {
    if (wParam == PBT_APMSUSPEND) {
        CaptureWakeLayout();
        SuspendBackgroundWork();
        return TRUE;
    }
    if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND ||
        wParam == PBT_APMRESUMECRITICAL) {
        m_displayOff = false;
        OnSystemWake(false);
        return TRUE;
    }
    if (wParam == PBT_POWERSETTINGCHANGE) {
        const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
        if (setting != nullptr && setting->DataLength >= sizeof(DWORD) &&
            IsEqualGUID(setting->PowerSetting, kMonitorPowerOnGuid)) {
            if (*reinterpret_cast<const DWORD*>(setting->Data) != 0) {
                m_displayOff = false;
                OnSystemWake(false);
            } else {
                CaptureWakeLayout();
                m_displayOff = true;
                SuspendBackgroundWork();
            }
        }
        return TRUE;
    }
    return TRUE;
}

bool DockApp::OpenStartMenuFromDock() {
    // The dock stays visible on a Start click: it hides only via the normal
    // cursor-above-threshold rule in HandlePointer/BeginHide. Do not set the
    // shell-flyout hold or hide the overlay here (that froze pointer handling
    // and dropped the dock immediately on click).
    // Still unmark the fullscreen claims first: while marked, Explorer treats
    // the dock's claim windows as fullscreen apps and can refuse the menu.
    // Primary path is WM_SYSCOMMAND / SC_TASKLIST to Shell_TrayWnd (bypasses
    // UIPI when an elevated window is foreground and serializes behind
    // MarkFullscreenWindow(FALSE)). A short one-shot timer verifies that Start
    // actually toggled and escalates to Win / Ctrl+Esc only if needed.
    StopShellFlyoutWatch();
    if (GetCapture() != nullptr) {
        ReleaseCapture();
    }
    UnmarkFullscreenClaims();

    const bool wasVisible = IsStartLauncherVisible();
    m_startMenuExpectedVisible = !wasVisible;
    m_startMenuPrevForeground = GetForegroundWindow();

    bool dispatched = TriggerStartViaSysCommand(m_window);
    uint8_t nextStage = 1U;
    if (!dispatched) {
        dispatched = InjectStartHotkey(false);
        nextStage = 2U;
    }
    if (!dispatched) {
        Log(L"Start menu did not accept input.");
        return false;
    }
    if (m_window != nullptr) {
        m_startMenuRetryStage = nextStage;
        SetTimer(m_window, kStartMenuTimerId, 120, nullptr);
    }
    return true;
}

void DockApp::HandleStartMenuRetryTimer() {
    if (m_window != nullptr) {
        KillTimer(m_window, kStartMenuTimerId);
    }
    const uint8_t stage = m_startMenuRetryStage;
    m_startMenuRetryStage = 0;
    if (stage == 0U) {
        return;
    }

    // Check visibility and foreground change before querying process elevation
    // (OpenProcess + OpenProcessToken) so the happy path does minimal syscalls.
    const bool nowVisible = IsStartLauncherVisible();
    if (nowVisible == m_startMenuExpectedVisible) {
        return;
    }
    HWND foreground = GetForegroundWindow();
    const bool foregroundChanged = foreground != nullptr &&
        foreground != m_startMenuPrevForeground &&
        foreground != m_window &&
        foreground != m_inputWindow &&
        foreground != FindWindowW(L"Shell_TrayWnd", nullptr);
    if (m_startMenuExpectedVisible && foregroundChanged) {
        return;
    }

    const bool foregroundElevated = IsWindowProcessElevated(foreground);
    const active_dock_policy::StartMenuAction action =
        active_dock_policy::NextStartMenuAction(
            stage, nowVisible, m_startMenuExpectedVisible, foregroundChanged, foregroundElevated);
    if (action == active_dock_policy::StartMenuAction::None) {
        return;
    }

    UnmarkFullscreenClaims();
    switch (action) {
    case active_dock_policy::StartMenuAction::SysCommand:
        if (!TriggerStartViaSysCommand(m_window)) {
            Log(L"Start menu retry via SC_TASKLIST did not accept input.");
        }
        break;
    case active_dock_policy::StartMenuAction::WinKey:
        if (InjectStartHotkey(false) && m_window != nullptr) {
            m_startMenuRetryStage = 2U;
            SetTimer(m_window, kStartMenuTimerId, 140, nullptr);
        }
        break;
    case active_dock_policy::StartMenuAction::CtrlEsc:
        if (!InjectStartHotkey(true)) {
            Log(L"Start menu Ctrl+Esc fallback did not accept input.");
        }
        break;
    case active_dock_policy::StartMenuAction::None:
        break;
    }
}

void DockApp::UnmarkFullscreenClaims() {
    if (!m_fullscreenClaimsMarked) {
        return;
    }
    m_fullscreenClaimsMarked = false;
    std::vector<std::pair<HWND, bool>> marks;
    marks.reserve(m_fullscreenClaims.size());
    for (const FullscreenClaim& claim : m_fullscreenClaims) {
        if (claim.window != nullptr) {
            marks.emplace_back(claim.window, false);
        }
    }
    EnqueueTaskbarFullscreenMarks(std::move(marks));
}

void DockApp::PrepareShellForStartMenu() {
    if (GetCapture() != nullptr) {
        ReleaseCapture();
    }
    m_shellFlyoutHold = true;
    // Wait budget for the panel to appear (adaptive hold takes over from
    // there); keeps a refused/missed panel to a sub-second hide.
    m_shellFlyoutHoldUntil = QpcSeconds() + 0.8;
    m_shellFlyoutSeen = false;
    // The taskbar monitor idles at a 5 s cadence when steady; without an
    // immediate promotion the hold release would wait up to 5 s for the next
    // tick.
    m_taskbarMonitorQuietPasses = 0;
    if (!m_taskbarMonitorFast && m_window != nullptr) {
        m_taskbarMonitorFast = true;
        SetTimer(m_window, kTaskbarMonitorTimerId, kTaskbarMonitorIntervalMs, nullptr);
    }
    HideOverlayForShellFlyout();
}

void DockApp::HideOverlayForShellFlyout() {
    m_overlayHiddenForFlyout = true;
    StopBackdropTimer();
    HideHoverLabel();
    CloseOverflowPopup();
    CloseContextMenu();
    if (m_window != nullptr) {
        ShowWindow(m_window, SW_HIDE);
    }
    if (m_inputWindow != nullptr) {
        ShowWindow(m_inputWindow, SW_HIDE);
    }
}

void DockApp::RestoreOverlayAfterShellFlyout() {
    if (!m_overlayHiddenForFlyout) {
        return;
    }
    m_overlayHiddenForFlyout = false;
    if (m_visibility != VisibilityState::Visible && m_visibility != VisibilityState::Showing) {
        return;
    }
    ShowWindow(m_window, SW_SHOWNOACTIVATE);
    if (m_inputWindow != nullptr) {
        ShowWindow(m_inputWindow, SW_SHOWNOACTIVATE);
    }
    PositionOverlayWindows();
    StartBackdropTimer();
    QueueRenderFrame();
}

void DockApp::ReleaseShellFlyoutHold() {
    if (!m_shellFlyoutHold) {
        return;
    }
    m_shellFlyoutHold = false;
    m_shellFlyoutHoldUntil = 0.0;
    m_shellFlyoutSeen = false;
    RestoreOverlayAfterShellFlyout();
    SuppressNativeTaskbar();
    // The panel just closed: sample now so a cursor already sitting in the
    // hot zone reveals instantly instead of waiting for the next mouse move
    // (when Hidden the cursor timer is off and the hook only posts on
    // movement) or the next foreground event.
    if (!IsDragActive() && m_window != nullptr) {
        POINT cursor{};
        if (GetCursorPos(&cursor) != FALSE) {
            HandlePointer(cursor);
        }
    }
    SyncCursorWatchInterval();
}

void DockApp::StopShellFlyoutWatch() noexcept {
    m_startMenuRetryStage = 0;
    if (m_window != nullptr) {
        KillTimer(m_window, kStartMenuTimerId);
    }
}

void DockApp::LogInputMouse(UINT message, POINT screenPoint, int icon) const {
    wchar_t flag[8]{};
    if (GetEnvironmentVariableW(L"HOVERDOCK_LOG", flag, static_cast<DWORD>(std::size(flag))) == 0 ||
        flag[0] == L'0') {
        return;
    }

    std::wstring event;
    switch (message) {
    case WM_LBUTTONDOWN:
        event = L"WM_LBUTTONDOWN";
        break;
    case WM_LBUTTONUP:
        event = L"WM_LBUTTONUP";
        break;
    case WM_RBUTTONUP:
        event = L"WM_RBUTTONUP";
        break;
    default:
        return;
    }
    Log(L"Input " + event + L" at (" + std::to_wstring(screenPoint.x) + L", " +
        std::to_wstring(screenPoint.y) + L"), icon " + std::to_wstring(icon));
}

void DockApp::Log(const std::wstring& message) const {
    const std::wstring directory = ConfigDirectory(m_config.Path());
    if (directory.empty()) {
        OutputDebugStringW((message + L"\n").c_str());
        return;
    }

    std::wofstream log(directory + L"\\dock.log", std::ios::app);
    if (log) {
        log << message << L'\n';
    }
    OutputDebugStringW((message + L"\n").c_str());
}

HWND DockApp::ForegroundAppWindow(
    HWND foreground, wchar_t* classNameOut, size_t classNameCap, int& classNameLenOut) const noexcept {
    classNameLenOut = 0;
    if (foreground == nullptr || IsWindowVisible(foreground) == FALSE ||
        IsIconic(foreground) != FALSE) {
        return nullptr;
    }
    if (foreground == m_window || foreground == m_inputWindow ||
        foreground == m_hoverLabelWindow || foreground == m_hoverPreviewWindow ||
        foreground == m_dragGhostWindow ||
        foreground == m_searchWindow || foreground == m_overflowWindow ||
        foreground == m_settingsWindow || foreground == m_contextWindow) {
        return nullptr;
    }
    if (classNameOut != nullptr && classNameCap > 0) {
        classNameLenOut = GetClassNameW(foreground, classNameOut, static_cast<int>(classNameCap));
        if (classNameLenOut > 0) {
            // All dock-owned windows use the LiquidGlassDock* class prefix.
            if (_wcsnicmp(classNameOut, L"LiquidGlassDock", 15) == 0) {
                return nullptr;
            }
            // Explorer desktop hosts (Progman / WorkerW / DefView) are popup-sized to
            // the virtual desktop with no caption. Treating them as borderless
            // fullscreen permanently suppressed edge-show after a desktop right-click
            // (FG stays on Progman once the context menu closes).
            if (_wcsicmp(classNameOut, L"Progman") == 0 ||
                _wcsicmp(classNameOut, L"WorkerW") == 0 ||
                _wcsicmp(classNameOut, L"SHELLDLL_DefView") == 0) {
                return nullptr;
            }
        }
    }
    return foreground;
}

namespace {

bool IsDesktopLauncherWindow(HWND window) noexcept {
    if (window == nullptr) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == 0) {
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr) {
        return false;
    }
    wchar_t path[1024]{};
    DWORD length = static_cast<DWORD>(std::size(path));
    const BOOL ok = QueryFullProcessImageNameW(process, 0, path, &length);
    CloseHandle(process);
    if (ok == FALSE || length == 0) {
        return false;
    }
    std::wstring_view view(path, length);
    const size_t slash = view.find_last_of(L"\\/");
    if (slash != std::wstring_view::npos) {
        view.remove_prefix(slash + 1);
    }
    return active_dock_policy::IsDesktopLauncherExecutable(view);
}

active_dock_policy::ForegroundWindowSnapshot CaptureForegroundSnapshot(
    HWND foreground, std::wstring_view className, bool queryNotificationState, HMONITOR* monitor) noexcept {
    active_dock_policy::ForegroundWindowSnapshot s{};
    if (queryNotificationState) {
        QUERY_USER_NOTIFICATION_STATE state{};
        if (SHQueryUserNotificationState(&state) == S_OK) {
            s.d3dFullscreen = state == QUNS_RUNNING_D3D_FULL_SCREEN;
            s.qunsBusy = state == QUNS_BUSY;
        }
    }
    if (foreground == nullptr) {
        return s;
    }
    s.hasForeground = true;
    s.hasCaptionOrThickFrame =
        (GetWindowLongPtrW(foreground, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME)) != 0;
    s.isZoomed = IsZoomed(foreground) != FALSE;
    if (!className.empty()) {
        s.isGameWindowClass = active_dock_policy::IsGameWindowClass(className);
    }

    RECT wr{};
    if (GetWindowRect(foreground, &wr) == FALSE) {
        return s;
    }
    if (const HMONITOR mon = MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST); mon != nullptr) {
        if (monitor != nullptr) {
            *monitor = mon;
        }
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(mon, &mi) != FALSE) {
            const RECT& m = mi.rcMonitor;
            s.coversMonitor = wr.left <= m.left + 4 && wr.top <= m.top + 4 &&
                wr.right >= m.right - 4 && wr.bottom >= m.bottom - 4;
            s.fillsHalfMonitor = (wr.right - wr.left) >= (m.right - m.left) / 2 &&
                (wr.bottom - wr.top) >= (m.bottom - m.top) / 2;
        }
    }
    if (s.coversMonitor || queryNotificationState) {
        RECT cr{};
        if (GetClientRect(foreground, &cr) != FALSE) {
            s.noChrome = (wr.right - wr.left) - (cr.right - cr.left) <= 8 &&
                (wr.bottom - wr.top) - (cr.bottom - cr.top) <= 8;
        }
    }
    if ((s.isGameWindowClass || s.coversMonitor || s.d3dFullscreen || s.qunsBusy) &&
        IsDesktopLauncherWindow(foreground)) {
        s.isDesktopLauncher = true;
        s.isGameWindowClass = false;
    }
    if (!active_dock_policy::ShouldSuppressDockForForeground(s)) {
        RECT clip{};
        if (GetClipCursor(&clip) != FALSE) {
            const LONG vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            const LONG vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            const RECT vscreen{vx, vy, vx + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                vy + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
            s.cursorClippedToWindow = active_dock_policy::IsCursorClippedToWindow(clip, wr, vscreen);
        }
    }
    return s;
}

}  // namespace

bool DockApp::IsForegroundBorderlessFullscreen(HMONITOR* monitor) const noexcept {
    const double now = QpcSeconds();
    const HWND currentFg = GetForegroundWindow();
    constexpr double kBorderlessCacheSeconds = 0.15;
    if (m_fgBorderlessValid && currentFg == m_fgBorderlessHwnd &&
        (now - m_fgBorderlessCheckedAt) < kBorderlessCacheSeconds) {
        if (m_fgBorderlessCached && monitor != nullptr) {
            *monitor = m_fgBorderlessMonitor;
        }
        return m_fgBorderlessCached;
    }
    HMONITOR resolvedMonitor = nullptr;
    wchar_t cls[64]{};
    int clsLen = 0;
    const HWND appFg = ForegroundAppWindow(currentFg, cls, std::size(cls), clsLen);
    const std::wstring_view clsView =
        clsLen > 0 ? std::wstring_view(cls, static_cast<size_t>(clsLen)) : std::wstring_view{};
    const bool result = active_dock_policy::ShouldSuppressDockForForeground(
        CaptureForegroundSnapshot(appFg, clsView, false, &resolvedMonitor));
    m_fgBorderlessHwnd = currentFg;
    m_fgBorderlessCached = result;
    m_fgBorderlessMonitor = result ? resolvedMonitor : nullptr;
    m_fgBorderlessCheckedAt = now;
    m_fgBorderlessValid = true;
    if (result && monitor != nullptr) {
        *monitor = resolvedMonitor;
    }
    return result;
}

HMONITOR DockApp::MonitorAtPoint(POINT cursor, RECT* boundsOut) const noexcept {
    const size_t monIdx =
        active_dock_policy::FindNearestMonitorIndex(cursor, m_cachedMonitors);
    if (monIdx != static_cast<size_t>(-1) && monIdx < m_cachedMonitors.size()) {
        if (boundsOut != nullptr) {
            *boundsOut = m_cachedMonitors[monIdx].second;
        }
        return m_cachedMonitors[monIdx].first;
    }
    const HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    if (boundsOut != nullptr) {
        MONITORINFO mi{sizeof(mi)};
        if (mon != nullptr && GetMonitorInfoW(mon, &mi) != FALSE) {
            *boundsOut = mi.rcMonitor;
        } else {
            *boundsOut = {};
        }
    }
    return mon;
}

bool DockApp::IsForegroundAppFullscreen(HMONITOR* monitor,
    active_dock_policy::ForegroundWindowSnapshot* snapshotOut) const noexcept {
    wchar_t cls[64]{};
    int clsLen = 0;
    const HWND appFg = ForegroundAppWindow(GetForegroundWindow(), cls, std::size(cls), clsLen);
    const std::wstring_view clsView =
        clsLen > 0 ? std::wstring_view(cls, static_cast<size_t>(clsLen)) : std::wstring_view{};
    HMONITOR resolvedMonitor = nullptr;
    const active_dock_policy::ForegroundWindowSnapshot snapshot =
        CaptureForegroundSnapshot(appFg, clsView, true, &resolvedMonitor);
    const bool result = active_dock_policy::ShouldSuppressSearchHotkeyForForeground(snapshot);
    if (monitor != nullptr) {
        *monitor = result ? resolvedMonitor : nullptr;
    }
    if (snapshotOut != nullptr) {
        *snapshotOut = snapshot;
    }
    return result;
}

bool DockApp::IsForegroundAppFullscreenAt(POINT cursor) const noexcept {
    HMONITOR fgMonitor = nullptr;
    active_dock_policy::ForegroundWindowSnapshot snapshot{};
    if (!IsForegroundAppFullscreen(&fgMonitor, &snapshot)) {
        return false;
    }
    const HMONITOR cursorMon = MonitorAtPoint(cursor);
    const bool cursorOnForegroundMonitor =
        fgMonitor == nullptr || cursorMon == nullptr || cursorMon == fgMonitor;
    return active_dock_policy::ShouldSuppressSearchHotkeyAtCursor(
        snapshot, cursorOnForegroundMonitor);
}

void DockApp::RefreshTemporaryFullscreenMonitors(bool hasFullscreenOrGameForeground) noexcept {
    m_temporaryFullscreenMonitors.clear();
    const bool isRemote = GetSystemMetrics(SM_REMOTESESSION) != 0;
    for (const auto& [monitor, bounds] : m_cachedMonitors) {
        static_cast<void>(bounds);
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoW(monitor, &info) == FALSE) {
            continue;
        }
        DEVMODEW currentMode{};
        currentMode.dmSize = sizeof(currentMode);
        DEVMODEW registryMode{};
        registryMode.dmSize = sizeof(registryMode);
        const bool currentOk =
            EnumDisplaySettingsExW(info.szDevice, ENUM_CURRENT_SETTINGS, &currentMode, 0) != FALSE;
        const bool registryOk =
            EnumDisplaySettingsExW(info.szDevice, ENUM_REGISTRY_SETTINGS, &registryMode, 0) != FALSE;
        if (!currentOk || !registryOk || currentMode.dmPelsWidth == 0 ||
            currentMode.dmPelsHeight == 0 || registryMode.dmPelsWidth == 0 ||
            registryMode.dmPelsHeight == 0) {
            continue;
        }
        const std::wstring_view deviceName(info.szDevice);
        const bool matchesRegistry =
            currentMode.dmPelsWidth == registryMode.dmPelsWidth &&
            currentMode.dmPelsHeight == registryMode.dmPelsHeight;
        bool sawMatch = std::ranges::any_of(m_registryMatchedDisplayDevices,
            [deviceName](const std::wstring& known) {
                return active_dock_policy::EqualsIgnoreCaseAscii(known, deviceName);
            });
        if (matchesRegistry && !isRemote && !sawMatch) {
            if (m_registryMatchedDisplayDevices.size() < 32U) {
                try {
                    m_registryMatchedDisplayDevices.emplace_back(deviceName);
                } catch (...) {
                }
            }
            sawMatch = true;
        }
        active_dock_policy::DisplayModeMatchInput input{};
        input.valid = true;
        input.isRemoteSession = isRemote;
        input.currentWidth = currentMode.dmPelsWidth;
        input.currentHeight = currentMode.dmPelsHeight;
        input.registryWidth = registryMode.dmPelsWidth;
        input.registryHeight = registryMode.dmPelsHeight;
        input.sawRegistryMatchOnDesktop = sawMatch;
        input.hasFullscreenOrGameForeground = hasFullscreenOrGameForeground;
        if (active_dock_policy::IsTemporaryFullscreenDisplayMode(input)) {
            try {
                m_temporaryFullscreenMonitors.push_back(monitor);
            } catch (...) {
            }
        }
    }
}

bool DockApp::IsMonitorInTemporaryFullscreenMode(HMONITOR monitor) const noexcept {
    if (monitor == nullptr) {
        return false;
    }
    return std::ranges::find(m_temporaryFullscreenMonitors, monitor) !=
        m_temporaryFullscreenMonitors.end();
}

bool DockApp::IsExclusiveFullscreenShellDeferActive(bool refreshDisplayModes,
    bool* d3dFullscreenOut, bool* anyTempModeOut) noexcept {
    bool d3dFullscreen = false;
    QUERY_USER_NOTIFICATION_STATE state{};
    if (SHQueryUserNotificationState(&state) == S_OK) {
        d3dFullscreen = state == QUNS_RUNNING_D3D_FULL_SCREEN;
    }
    if (refreshDisplayModes) {
        const bool fgFullscreenOrGame = d3dFullscreen || IsForegroundBorderlessFullscreen();
        RefreshTemporaryFullscreenMonitors(fgFullscreenOrGame);
        m_displayModesDirty = false;
    }
    const bool anyTempMode = !m_temporaryFullscreenMonitors.empty();
    if (d3dFullscreenOut != nullptr) {
        *d3dFullscreenOut = d3dFullscreen;
    }
    if (anyTempModeOut != nullptr) {
        *anyTempModeOut = anyTempMode;
    }
    return active_dock_policy::ShouldDeferShellWorkAreaForFullscreen(anyTempMode, d3dFullscreen);
}

bool DockApp::IsForegroundBorderlessFullscreenAt(POINT cursor) const noexcept {
    const HMONITOR cursorMon = MonitorAtPoint(cursor);
    if (IsMonitorInTemporaryFullscreenMode(cursorMon)) {
        return true;
    }
    HMONITOR monitor = nullptr;
    if (!IsForegroundBorderlessFullscreen(&monitor)) {
        return false;
    }
    return cursorMon == monitor;
}

void DockApp::SyncSearchHotkeyForFullscreen() noexcept {
    if (!m_searchHotkey.Running()) {
        m_searchHotkeyTrackMonitor = false;
        m_searchHotkeyLastMonitor = nullptr;
        m_searchHotkeyLastMonitorRect = {};
        return;
    }
    if (IsSearchOpen()) {
        m_searchHotkeyTrackMonitor = false;
        m_searchHotkeyLastMonitor = nullptr;
        m_searchHotkeyLastMonitorRect = {};
        m_searchHotkey.SetSuspended(false);
        return;
    }
    HMONITOR fgMonitor = nullptr;
    active_dock_policy::ForegroundWindowSnapshot snapshot{};
    if (!IsForegroundAppFullscreen(&fgMonitor, &snapshot)) {
        m_searchHotkeyTrackMonitor = false;
        m_searchHotkeyLastMonitor = nullptr;
        m_searchHotkeyLastMonitorRect = {};
        m_searchHotkey.SetSuspended(false);
        return;
    }
    POINT cursor{};
    const bool haveCursor = GetCursorPos(&cursor) != FALSE;
    RECT cursorMonRect{};
    const HMONITOR cursorMon = haveCursor ? MonitorAtPoint(cursor, &cursorMonRect) : nullptr;
    const bool cursorOnForegroundMonitor =
        !haveCursor || fgMonitor == nullptr || cursorMon == nullptr || cursorMon == fgMonitor;
    const bool suppress = active_dock_policy::ShouldSuppressSearchHotkeyAtCursor(
        snapshot, cursorOnForegroundMonitor);

    if (active_dock_policy::ShouldTrackCursorMonitorForSearchHotkey(
            snapshot, m_cachedMonitors.size(), fgMonitor != nullptr)) {
        m_searchHotkeyTrackMonitor = true;
        m_searchHotkeyLastMonitor = cursorMon;
        m_searchHotkeyLastMonitorRect = cursorMonRect;
    } else {
        m_searchHotkeyTrackMonitor = false;
        m_searchHotkeyLastMonitor = nullptr;
        m_searchHotkeyLastMonitorRect = {};
    }
    m_searchHotkey.SetSuspended(suppress);
}

void DockApp::NoteCursorMonitorForSearchHotkey(POINT cursor) noexcept {
    if (!m_searchHotkeyTrackMonitor) {
        return;
    }
    if (active_dock_policy::DidCursorCrossMonitor(
            cursor, m_cachedMonitors, m_searchHotkeyLastMonitor, m_searchHotkeyLastMonitorRect) &&
        m_window != nullptr) {
        PostMessageW(m_window, kSearchHotkeySyncMessage, 0, 0);
    }
}

void DockApp::StartScreenshotHotkey() {
    m_screenshot.SetGlassBaker(
        [this](const RECT& screenRect, float cornerRadiusPx, float dpiScale,
            HWND excludeWindow, std::vector<uint8_t>& outBgra, bool& outDarkInk) -> bool {
            const LONG width = screenRect.right - screenRect.left;
            const LONG height = screenRect.bottom - screenRect.top;
            if (!m_rendererInitialized || width <= 0 || height <= 0) {
                return false;
            }
            m_renderer.SetCcShapes({});
            m_renderer.SetPanelCornerRadius(cornerRadiusPx);
            m_renderer.SetPanelMacosLiquidGlass(m_config.MacosLiquidGlass());
            if (!m_renderer.BakeGlassPanel(screenRect, static_cast<UINT>(width),
                    static_cast<UINT>(height), PackPopupGlassFxFlags(true, true, false),
                    1.0F, dpiScale, excludeWindow, m_settingsWindow, m_overflowWindow,
                    false, outBgra)) {
                return false;
            }
            outDarkInk = m_renderer.LastPanelUsesDarkInk();
            return true;
        });
    if (!m_config.ScreenshotHotkey()) {
        return;
    }
    if (!m_screenshotHotkey.Start(m_window, kScreenshotHotkeyMessage)) {
        Log(L"Screenshots: could not register Print Screen hotkey.");
    }
}

void DockApp::StopScreenshotServices() noexcept {
    m_screenshotHotkey.Stop();
    m_screenshot.Shutdown();
}

bool DockApp::IsCursorInBottomHotZone(POINT cursor) const noexcept {
    return active_dock_policy::IsPointInMonitorBottomHotZone(
        cursor, m_cachedMonitors, m_hostBounds, kBottomHotZonePixels);
}

int DockApp::IconAtScreenPoint(POINT cursor) const noexcept {
    const POINT clientCursor = ClientFromDockOrigin(cursor, m_windowX, m_currentY);
    for (size_t index = 0; index < m_iconRenderData.size(); ++index) {
        if (m_iconRenderData[index].kind == DockIconKind::Divider ||
            m_iconRenderData[index].kind == DockIconKind::TrayDivider) {
            continue;
        }
        RECT hit = m_iconRenderData[index].bounds;
        if (m_iconRenderData[index].kind == DockIconKind::Tray ||
            m_iconRenderData[index].kind == DockIconKind::Clock ||
            m_iconRenderData[index].kind == DockIconKind::Weather ||
            m_iconRenderData[index].kind == DockIconKind::Trash) {
            hit.top = 0;
            hit.bottom = static_cast<LONG>(m_dockHeight);
        }
        if (IsInside(hit, clientCursor.x, clientCursor.y)) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

int DockApp::DividerAtScreenPoint(POINT cursor) const noexcept {
    if (m_dividerIndex < 0 || static_cast<size_t>(m_dividerIndex) >= m_iconRenderData.size()) {
        return -1;
    }

    const POINT clientCursor = ClientFromDockOrigin(cursor, m_windowX, m_currentY);
    const RECT& slotBounds = m_iconRenderData[static_cast<size_t>(m_dividerIndex)].bounds;
    const LONG slotWidth = std::max(1L, slotBounds.right - slotBounds.left);
    const LONG slotPadding = std::max(8L, slotWidth);
    const RECT hitBounds{slotBounds.left - slotPadding, 0, slotBounds.right + slotPadding,
        static_cast<LONG>(m_dockHeight)};
    if (IsInside(hitBounds, clientCursor.x, clientCursor.y)) {
        return m_dividerIndex;
    }
    return -1;
}

bool DockApp::IsCursorOverDock(POINT cursor) const noexcept {
    return active_dock_policy::PointInRect(cursor, m_pillScreenBounds);
}

bool DockApp::NeedsHookPointerPost(POINT cursor) const noexcept {
    if (m_shellFlyoutHold) {
        return false;
    }
    const bool hiddenOrHiding =
        m_visibility == VisibilityState::Hidden || m_visibility == VisibilityState::Hiding;
    if (hiddenOrHiding) {
        const bool inHotZone = IsCursorInBottomHotZone(cursor);
        return active_dock_policy::ShouldPostHookPointer(true, inHotZone,
            inHotZone && IsForegroundBorderlessFullscreenAt(cursor), false, false, false);
    }
    if (m_visibility != VisibilityState::Showing && m_visibility != VisibilityState::Visible) {
        return false;
    }
    const bool overPill = IsCursorOverDock(cursor);
    if (overPill) {
        return false;
    }
    const bool holdPopupOpen = IsSearchOpen() || IsOverflowOpen();
    const bool hasDockHoverOrGlint =
        m_hoveredIcon >= 0 || m_hoveredDivider >= 0 || m_glintTargetStrength > 0.0F;
    return active_dock_policy::ShouldPostHookPointer(
        false, false, false, false, holdPopupOpen, hasDockHoverOrGlint);
}

bool DockApp::IsDragActive() const noexcept {
    return m_draggedIcon >= 0 || m_dragAnim.IsDragOrSettling() || m_scalingDivider;
}

bool DockApp::HasCrossedDragThreshold(POINT cursor) const noexcept {
    UINT dpi = GetDpiForWindow(m_inputWindow == nullptr ? m_window : m_inputWindow);
    if (dpi == 0) {
        dpi = 96;
    }
    const double threshold = kDragThresholdLogicalPixels * static_cast<double>(dpi) / 96.0;
    const double deltaX = static_cast<double>(cursor.x) - static_cast<double>(m_pressedAt.x);
    const double deltaY = static_cast<double>(cursor.y) - static_cast<double>(m_pressedAt.y);
    return deltaX * deltaX + deltaY * deltaY >= threshold * threshold;
}

bool DockApp::IsPersistentDisplayIcon(int icon) const noexcept {
    return icon >= 0 && static_cast<size_t>(icon) < m_displayApps.size() &&
        !IsSpecialDockTarget(m_displayApps[static_cast<size_t>(icon)].app.target) &&
        !IsLayoutOnlyTarget(m_displayApps[static_cast<size_t>(icon)].app.target) &&
        m_displayApps[static_cast<size_t>(icon)].persistentPinIndex >= 0;
}

bool DockApp::IsAnimating() const noexcept {
    return m_visibility == VisibilityState::Showing || m_visibility == VisibilityState::Hiding ||
        m_dragAnim.IsSettling();
}

double DockApp::SecondsSinceAnimationStarted() const noexcept {
    return QpcSeconds() - m_animationStartedAt;
}

double DockApp::QpcSeconds() {
    static const LARGE_INTEGER frequency = [] {
        LARGE_INTEGER result{};
        QueryPerformanceFrequency(&result);
        return result;
    }();
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) / static_cast<double>(frequency.QuadPart);
}

UINT DockApp::IconPixelExtent() const noexcept {
    const UINT dpi = m_window == nullptr ? 96U : std::max(GetDpiForWindow(m_window), 96U);
    return std::max(1U, static_cast<UINT>(
        std::lround(56.0F * static_cast<float>(dpi) / 96.0F * m_dockScale)));
}

void DockApp::ReloadIconsIfExtentChanged() {
    if (!m_rendererInitialized || m_window == nullptr) {
        return;
    }
    const UINT targetExtent = IconPixelExtent();
    if (!wake_policy::ShouldReloadIconsForExtent(targetExtent, m_loadedIconExtent)) {
        return;
    }
    const UINT oldAtlas = m_renderer.IconAtlasPixelExtent();
    const UINT newAtlas =
        std::min(256U, std::max(1U, targetExtent > 128U ? 256U : targetExtent * 2U));
    ++m_refreshGeneration;
    const IconLoadRequest request = PrepareIconLoad();
    const std::vector<std::vector<uint8_t>> previousPixels =
        m_renderer.ReadIconPixelsBatch(request.cacheKeys);
    if (m_renderer.IsDeviceLost()) {
        return;
    }
    std::vector<std::vector<uint8_t>> seed(request.cacheKeys.size());
    for (size_t i = 0; i < request.cacheKeys.size(); ++i) {
        if (!request.candidates[i].empty() && IsSpecialDockTarget(request.candidates[i][0])) {
            seed[i] = Renderer::ExtractIconPixels(request.candidates[i], request.extent);
        } else if (i < previousPixels.size() &&
                   previousPixels[i].size() >= static_cast<size_t>(oldAtlas) * oldAtlas * 4U) {
            seed[i] = BoxDownsamplePremultiplied(previousPixels[i], oldAtlas, newAtlas);
        }
    }
    ApplyIconLoad(request, seed);
    if (m_renderer.IsDeviceLost()) {
        return;
    }
    AssignIconTextureIndices();
    QueueRenderFrame(false);
    EnsureMissingPinIconsAsync(true);
}
