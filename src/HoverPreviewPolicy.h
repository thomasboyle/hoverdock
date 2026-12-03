#pragma once

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <string>
#include <string_view>

namespace hover_preview_policy {

inline constexpr float kMaxThumbWidthPt = 220.0F;
inline constexpr float kMaxThumbHeightPt = 132.0F;
inline constexpr float kMinThumbExtentPt = 32.0F;
inline constexpr float kMinCardWidthPt = 148.0F;

struct HoverPreviewLayout {
    long thumbWidth = 0;
    long thumbHeight = 0;
    long cardWidth = 0;
    long bodyHeight = 0;
    long tailHeight = 0;
    long tailBase = 0;
    long totalHeight = 0;
    long shadow = 0;
    long cornerRadius = 0;
    long padX = 0;
    long padTop = 0;
    long padBottom = 0;
    long headerHeight = 0;
    long headerGap = 0;
    long outerWidth = 0;
    long outerHeight = 0;
    long outerLeft = 0;
    long outerTop = 0;
    long thumbLocalX = 0;
    long thumbLocalY = 0;
    long thumbScreenLeft = 0;
    long thumbScreenTop = 0;
    long thumbScreenRight = 0;
    long thumbScreenBottom = 0;
    float tailCenterX = 0.0F;
    bool valid = false;
};

[[nodiscard]] constexpr bool ShouldShowWindowPreview(bool settingEnabled, bool isAppIcon,
    bool isSpecialOrLayoutTarget, bool hasLiveWindow) noexcept {
    return settingEnabled && isAppIcon && !isSpecialOrLayoutTarget && hasLiveWindow;
}

[[nodiscard]] inline std::wstring SelectPreviewTitle(std::wstring_view windowTitle,
    std::wstring_view appDisplayName) {
    auto clean = [](std::wstring_view raw) {
        size_t first = 0;
        while (first < raw.size() && std::iswspace(static_cast<wint_t>(raw[first])) != 0) {
            ++first;
        }
        size_t last = raw.size();
        while (last > first && std::iswspace(static_cast<wint_t>(raw[last - 1])) != 0) {
            --last;
        }
        std::wstring result;
        result.reserve(last - first);
        for (size_t i = first; i < last; ++i) {
            const wchar_t ch = raw[i];
            if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
                result.push_back(L' ');
            } else {
                result.push_back(ch);
            }
        }
        return result;
    };

    std::wstring title = clean(windowTitle);
    if (!title.empty()) {
        return title;
    }
    return clean(appDisplayName);
}

[[nodiscard]] inline HoverPreviewLayout ComputeHoverPreviewLayout(long sourceWidth,
    long sourceHeight, float scale, long minHeaderHeight, long iconCenterX, long glassTopY,
    long monitorLeft, long monitorTop, long monitorRight, long monitorBottom) noexcept {
    HoverPreviewLayout layout{};
    if (sourceWidth <= 0 || sourceHeight <= 0) {
        return layout;
    }

    const float safeScale = std::max(0.5F, scale);
    auto scaled = [safeScale](float pt, long floorVal) noexcept -> long {
        return std::max(floorVal, static_cast<long>(std::lround(pt * safeScale)));
    };

    const long maxThumbW = scaled(kMaxThumbWidthPt, 120L);
    const long maxThumbH = scaled(kMaxThumbHeightPt, 72L);
    const long minThumb = scaled(kMinThumbExtentPt, 24L);

    const float scaleX = static_cast<float>(maxThumbW) / static_cast<float>(sourceWidth);
    const float scaleY = static_cast<float>(maxThumbH) / static_cast<float>(sourceHeight);
    // Preserve native pixels for small windows instead of upscaling them blurry.
    const float fitScale = std::min(1.0F, std::min(scaleX, scaleY));

    long thumbW = static_cast<long>(std::lround(static_cast<float>(sourceWidth) * fitScale));
    long thumbH = static_cast<long>(std::lround(static_cast<float>(sourceHeight) * fitScale));
    thumbW = std::clamp(thumbW, std::min(minThumb, maxThumbW), maxThumbW);
    thumbH = std::clamp(thumbH, std::min(minThumb, maxThumbH), maxThumbH);

    layout.thumbWidth = thumbW;
    layout.thumbHeight = thumbH;
    layout.padX = scaled(8.0F, 6L);
    layout.padTop = scaled(6.0F, 4L);
    layout.padBottom = scaled(8.0F, 6L);
    layout.headerHeight = std::max(scaled(20.0F, 18L), minHeaderHeight);
    layout.headerGap = scaled(4.0F, 3L);
    layout.tailHeight = scaled(8.0F, 6L);
    layout.tailBase = scaled(16.0F, 12L);
    layout.shadow = scaled(10.0F, 8L);
    layout.cornerRadius = scaled(12.0F, 8L);

    const long minCardW = scaled(kMinCardWidthPt, 120L);
    layout.cardWidth = std::max(minCardW, layout.thumbWidth + layout.padX * 2L);
    layout.bodyHeight =
        layout.padTop + layout.headerHeight + layout.headerGap + layout.thumbHeight + layout.padBottom;
    layout.totalHeight = layout.bodyHeight + layout.tailHeight;
    layout.outerWidth = layout.cardWidth + layout.shadow * 2L;
    layout.outerHeight = layout.totalHeight + layout.shadow * 2L;

    const long gap = scaled(8.0F, 4L);
    const long screenMargin = scaled(8.0F, 6L);
    long cardLeft = iconCenterX - layout.cardWidth / 2L;
    if (monitorRight > monitorLeft) {
        const long minX = monitorLeft + screenMargin;
        const long maxX = monitorRight - screenMargin - layout.cardWidth;
        if (maxX >= minX) {
            cardLeft = std::clamp(cardLeft, minX, maxX);
        } else {
            cardLeft = minX;
        }
    }

    long cardTop = glassTopY - gap - layout.totalHeight;
    if (monitorBottom > monitorTop) {
        const long minY = monitorTop + screenMargin;
        if (cardTop < minY) {
            cardTop = minY;
        }
    }

    layout.outerLeft = cardLeft - layout.shadow;
    layout.outerTop = cardTop - layout.shadow;

    const float tailMinX =
        static_cast<float>(layout.cornerRadius) + static_cast<float>(layout.tailBase) * 0.5F + 2.0F;
    const float tailMaxX = static_cast<float>(layout.cardWidth) - tailMinX;
    if (tailMaxX >= tailMinX) {
        layout.tailCenterX =
            std::clamp(static_cast<float>(iconCenterX - cardLeft), tailMinX, tailMaxX);
    } else {
        layout.tailCenterX = static_cast<float>(layout.cardWidth) * 0.5F;
    }

    layout.thumbLocalX = (layout.cardWidth - layout.thumbWidth) / 2L;
    layout.thumbLocalY = layout.padTop + layout.headerHeight + layout.headerGap;
    layout.thumbScreenLeft = cardLeft + layout.thumbLocalX;
    layout.thumbScreenTop = cardTop + layout.thumbLocalY;
    layout.thumbScreenRight = layout.thumbScreenLeft + layout.thumbWidth;
    layout.thumbScreenBottom = layout.thumbScreenTop + layout.thumbHeight;
    layout.valid = true;
    return layout;
}

// Antialiased SDF coverage for a rounded preview card with a downward pointer
// tail centered at `tailCenterX` in card-local coordinates [0..width].
[[nodiscard]] inline float HoverPreviewCardCoverage(float x, float y, float width, float bodyH,
    float cornerRadius, float tailCenterX, float tailH, float tailBase) noexcept {
    const float cx = width * 0.5F;
    const float radius = std::min(cornerRadius, std::min(bodyH * 0.5F, width * 0.5F));
    const float dx = std::fabs(x - cx) - std::max(0.0F, width * 0.5F - radius);
    const float dy = std::fabs(y - bodyH * 0.5F) - std::max(0.0F, bodyH * 0.5F - radius);
    const float ax = std::max(dx, 0.0F);
    const float ay = std::max(dy, 0.0F);
    const float card = std::sqrt(ax * ax + ay * ay) + std::min(std::max(dx, dy), 0.0F) - radius;

    float tail = 1.0e6F;
    const float baseY = bodyH - 1.5F;
    const float tipY = bodyH + tailH;
    if (y >= baseY && y <= tipY && tipY > baseY) {
        const float v = (y - baseY) / (tipY - baseY);
        tail = std::fabs(x - tailCenterX) - tailBase * 0.5F * (1.0F - v);
    } else if (y > tipY) {
        tail = y - tipY;
    }
    return std::clamp(0.5F - std::min(card, tail), 0.0F, 1.0F);
}

}  // namespace hover_preview_policy
