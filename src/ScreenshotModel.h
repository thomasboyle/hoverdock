#pragma once

// Portable screenshot state, geometry, non-destructive markup document, and
// software BGRA rasterizer for Hoverdock's Print Screen replacement.
// Keeps all math, layout, undo/redo, and pixel compositing free of Win32
// headers so it can be unit-tested on any platform.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define SCREENSHOT_SIMD_NEON 1
#elif defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#define SCREENSHOT_SIMD_SSE2 1
#endif

namespace screenshot {

struct PointI {
    int x = 0;
    int y = 0;
};

struct PointF {
    float x = 0.0F;
    float y = 0.0F;
};

struct SizeI {
    int width = 0;
    int height = 0;
};

struct RectI {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    [[nodiscard]] constexpr int Width() const noexcept { return right - left; }
    [[nodiscard]] constexpr int Height() const noexcept { return bottom - top; }
    [[nodiscard]] constexpr bool Empty() const noexcept { return right <= left || bottom <= top; }
    [[nodiscard]] constexpr bool Contains(int x, int y) const noexcept {
        return x >= left && x < right && y >= top && y < bottom;
    }
};

struct ColorRgba {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 255;

    [[nodiscard]] constexpr bool operator==(const ColorRgba&) const noexcept = default;
};

// Curated macOS/UI-suited annotation palette: high-contrast callout colors plus
// deep ink and pure white for both dark-mode and light-mode UI screenshots.
inline constexpr std::array<ColorRgba, 7> kUiPalette = {{
    {255, 59, 48, 255},   // Signal Red (#FF3B30)
    {255, 149, 0, 255},   // Amber Orange (#FF9500)
    {255, 214, 10, 255},  // Sunshine Yellow (#FFD60A)
    {52, 199, 89, 255},   // Emerald Green (#34C759)
    {10, 132, 255, 255},  // System Blue (#0A84FF)
    {20, 20, 22, 255},    // Ink Black (#141416)
    {255, 255, 255, 255}, // Pure White (#FFFFFF)
}};

inline constexpr size_t kDefaultPencilColorIndex = 0;  // Signal Red
inline constexpr size_t kDefaultRedactColorIndex = 5;  // Ink Black

enum class CaptureMode : uint8_t {
    Area,
    Window,
    FullScreen,
};

enum class AnnotationTool : uint8_t {
    Pencil,
    Redact,
};

enum class RedactStyle : uint8_t {
    Solid,
    Mosaic,
};

enum class StrokeWidthPreset : uint8_t {
    Thin = 0,
    Medium = 1,
    Thick = 2,
};

inline constexpr int kMinSelectionExtentPx = 4;

// Pure state machine for Print Screen (VK_SNAPSHOT) interception.
// Handles standard keydown+keyup, auto-repeat suppression, WM_KEYUP-only
// drivers/RDP, stuck-keydown recovery, modifier passthrough (Alt/Win+PrtScn),
// and dedup between WH_KEYBOARD_LL and RegisterHotKey (elevated-window fallback).
struct PrintScreenKeyFilter {
    static constexpr uint64_t kDedupWindowMs = 200ULL;
    static constexpr uint64_t kStuckDownResetMs = 2000ULL;

    struct Decision {
        bool swallow = false;
        bool trigger = false;
    };

    bool swallowedDown = false;
    uint64_t downTickMs = 0;
    uint64_t lastTriggerMs = 0;

    void Reset() noexcept {
        swallowedDown = false;
        downTickMs = 0;
        lastTriggerMs = 0;
    }

    [[nodiscard]] Decision OnKeyEvent(
        bool isKeyDown, bool anyModifierDown, uint64_t nowMs) noexcept {
        if (isKeyDown) {
            if (swallowedDown && (nowMs - downTickMs) < kStuckDownResetMs) {
                return {true, false};  // swallow hardware auto-repeat
            }
            if (anyModifierDown) {
                return {false, false};  // preserve Alt+PrtScn / Win+PrtScn
            }
            swallowedDown = true;
            downTickMs = nowMs;
            const bool fire = lastTriggerMs == 0 || (nowMs - lastTriggerMs) >= kDedupWindowMs;
            if (fire) {
                lastTriggerMs = nowMs;
            }
            return {true, fire};
        }

        // Key-up event.
        if (swallowedDown) {
            swallowedDown = false;
            return {true, false};
        }
        if (anyModifierDown) {
            return {false, false};
        }
        // Some keyboard drivers and RDP sessions emit WM_KEYUP for VK_SNAPSHOT
        // without a preceding WM_KEYDOWN; swallow and trigger cleanly.
        const bool fire = lastTriggerMs == 0 || (nowMs - lastTriggerMs) >= kDedupWindowMs;
        if (fire) {
            lastTriggerMs = nowMs;
        }
        return {true, fire};
    }

    [[nodiscard]] bool OnHotkeyMessage(uint64_t nowMs) noexcept {
        if (lastTriggerMs != 0 && (nowMs - lastTriggerMs) < kDedupWindowMs) {
            return false;
        }
        lastTriggerMs = nowMs;
        return true;
    }
};

[[nodiscard]] inline float EaseOutCubic(float t) noexcept {
    const float c = std::clamp(t, 0.0F, 1.0F);
    const float inv = 1.0F - c;
    return 1.0F - inv * inv * inv;
}

[[nodiscard]] inline float EaseInCubic(float t) noexcept {
    const float c = std::clamp(t, 0.0F, 1.0F);
    return c * c * c;
}

// Clamps a rectangle into `bounds` (if bounds is non-empty).
[[nodiscard]] inline RectI ClampRectToBounds(RectI rect, RectI bounds) noexcept {
    if (bounds.Empty()) {
        return rect;
    }
    rect.left = std::clamp(rect.left, bounds.left, bounds.right);
    rect.right = std::clamp(rect.right, bounds.left, bounds.right);
    rect.top = std::clamp(rect.top, bounds.top, bounds.bottom);
    rect.bottom = std::clamp(rect.bottom, bounds.top, bounds.bottom);
    return rect;
}

[[nodiscard]] inline RectI UnionRectI(RectI a, RectI b) noexcept {
    if (a.Empty()) {
        return b;
    }
    if (b.Empty()) {
        return a;
    }
    return RectI{
        std::min(a.left, b.left),
        std::min(a.top, b.top),
        std::max(a.right, b.right),
        std::max(a.bottom, b.bottom),
    };
}

[[nodiscard]] inline RectI ExpandRectI(RectI r, int pad) noexcept {
    if (r.Empty()) {
        return r;
    }
    return RectI{r.left - pad, r.top - pad, r.right + pad, r.bottom + pad};
}

// Normalizes a drag from `anchor` to `current` inside `bounds`.
// When `lockSquare` is true (Shift held), constrains width == height toward the
// cursor quadrant while staying within `bounds`.
[[nodiscard]] inline RectI NormalizeSelectionRect(
    PointI anchor, PointI current, RectI bounds, bool lockSquare) noexcept {
    if (!bounds.Empty()) {
        anchor.x = std::clamp(anchor.x, bounds.left, bounds.right);
        anchor.y = std::clamp(anchor.y, bounds.top, bounds.bottom);
        current.x = std::clamp(current.x, bounds.left, bounds.right);
        current.y = std::clamp(current.y, bounds.top, bounds.bottom);
    }

    int dx = current.x - anchor.x;
    int dy = current.y - anchor.y;
    if (lockSquare) {
        const int side = std::max(std::abs(dx), std::abs(dy));
        const int sx = dx >= 0 ? 1 : -1;
        const int sy = dy >= 0 ? 1 : -1;
        int maxSide = side;
        if (!bounds.Empty()) {
            const int maxX = sx > 0 ? (bounds.right - anchor.x) : (anchor.x - bounds.left);
            const int maxY = sy > 0 ? (bounds.bottom - anchor.y) : (anchor.y - bounds.top);
            maxSide = std::min(side, std::min(maxX, maxY));
        }
        dx = sx * maxSide;
        dy = sy * maxSide;
    }

    const int x1 = anchor.x;
    const int y1 = anchor.y;
    const int x2 = anchor.x + dx;
    const int y2 = anchor.y + dy;
    return ClampRectToBounds(
        RectI{std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2)}, bounds);
}

// Repositions an existing selection rectangle by (dx, dy) (macOS Space-drag),
// preserving its exact dimensions while keeping it inside `bounds`.
[[nodiscard]] inline RectI MoveSelectionRect(RectI rect, int dx, int dy, RectI bounds) noexcept {
    const int w = rect.Width();
    const int h = rect.Height();
    if (w <= 0 || h <= 0) {
        return rect;
    }
    int left = rect.left + dx;
    int top = rect.top + dy;
    if (!bounds.Empty()) {
        const int maxLeft = std::max(bounds.left, bounds.right - w);
        const int maxTop = std::max(bounds.top, bounds.bottom - h);
        left = std::clamp(left, bounds.left, maxLeft);
        top = std::clamp(top, bounds.top, maxTop);
    }
    return RectI{left, top, left + w, top + h};
}

[[nodiscard]] inline bool IsMeaningfulSelection(RectI rect) noexcept {
    return rect.Width() >= kMinSelectionExtentPx && rect.Height() >= kMinSelectionExtentPx;
}

// Places the floating macOS coordinate / dimension pill near `anchor` (bottom-right
// by default), flipping left or up when it would overflow `monitorBounds`.
[[nodiscard]] inline PointI ComputeBadgeOrigin(
    PointI anchor, SizeI badgeSize, RectI monitorBounds, int offsetPx, int marginPx) noexcept {
    int x = anchor.x + offsetPx;
    int y = anchor.y + offsetPx;
    if (x + badgeSize.width + marginPx > monitorBounds.right) {
        x = anchor.x - offsetPx - badgeSize.width;
    }
    if (y + badgeSize.height + marginPx > monitorBounds.bottom) {
        y = anchor.y - offsetPx - badgeSize.height;
    }
    const int maxX = std::max(monitorBounds.left + marginPx,
        monitorBounds.right - marginPx - badgeSize.width);
    const int maxY = std::max(monitorBounds.top + marginPx,
        monitorBounds.bottom - marginPx - badgeSize.height);
    x = std::clamp(x, monitorBounds.left + marginPx, maxX);
    y = std::clamp(y, monitorBounds.top + marginPx, maxY);
    return PointI{x, y};
}

// Places the macOS-style floating capture mode pill centered near the bottom of
// the active monitor.
[[nodiscard]] inline RectI ComputeOverlayToolbarRect(
    RectI monitorBounds, SizeI toolbarSize, int bottomMarginPx) noexcept {
    const int left = monitorBounds.left + (monitorBounds.Width() - toolbarSize.width) / 2;
    const int top = monitorBounds.bottom - bottomMarginPx - toolbarSize.height;
    return RectI{left, top, left + toolbarSize.width, top + toolbarSize.height};
}

// Layout of the floating bottom-right screenshot preview thumbnail (macOS style).
struct PreviewLayout {
    bool valid = false;
    int outerLeft = 0;
    int outerTop = 0;
    int outerWidth = 0;
    int outerHeight = 0;
    int shadowMargin = 0;
    RectI cardRect{};     // local to layered window
    RectI thumbRect{};    // local to layered window
    RectI closeRect{};    // local to layered window (top-right hover button)
    float cardRadius = 0.0F;
    float thumbRadius = 0.0F;
};

[[nodiscard]] inline PreviewLayout ComputePreviewLayout(
    SizeI imageSize, RectI monitorWorkArea, float scale) noexcept {
    PreviewLayout layout;
    if (imageSize.width <= 0 || imageSize.height <= 0 || monitorWorkArea.Empty()) {
        return layout;
    }
    const float s = std::max(0.75F, scale);
    auto P = [&](float pt) noexcept -> int { return static_cast<int>(std::lround(pt * s)); };

    const int maxThumbW = P(248.0F);
    const int maxThumbH = P(156.0F);
    const int minCardW = P(148.0F);
    const int minCardH = P(98.0F);
    const int pad = P(10.0F);
    // Exact match to Dock27MarginPx(dpi) in Shaders.hlsl (DOCK_SHADOW_MARGIN_PT = 18pt)
    // so the main dock's D3D12 Liquid Glass shader aligns pixel-for-pixel with cardRect.
    const float shaderDpi = std::max(s, 1.0F);
    const int shadow = static_cast<int>(std::floor(18.0F * shaderDpi + 0.5F));
    const int edgeMarginX = P(24.0F);
    const int edgeMarginY = P(26.0F);

    const float aspect = static_cast<float>(imageSize.width) / static_cast<float>(imageSize.height);
    int thumbW = std::min(imageSize.width, maxThumbW);
    int thumbH = static_cast<int>(std::lround(static_cast<float>(thumbW) / aspect));
    if (thumbH > maxThumbH) {
        thumbH = maxThumbH;
        thumbW = static_cast<int>(std::lround(static_cast<float>(thumbH) * aspect));
    }
    thumbW = std::clamp(thumbW, P(48.0F), maxThumbW);
    thumbH = std::clamp(thumbH, P(36.0F), maxThumbH);

    const int cardW = std::max(minCardW, thumbW + pad * 2);
    const int cardH = std::max(minCardH, thumbH + pad * 2);

    layout.shadowMargin = shadow;
    layout.outerWidth = cardW + shadow * 2;
    layout.outerHeight = cardH + shadow * 2;
    layout.cardRect = RectI{shadow, shadow, shadow + cardW, shadow + cardH};

    const int thumbX = layout.cardRect.left + (cardW - thumbW) / 2;
    const int thumbY = layout.cardRect.top + (cardH - thumbH) / 2;
    layout.thumbRect = RectI{thumbX, thumbY, thumbX + thumbW, thumbY + thumbH};

    const int closeExtent = P(22.0F);
    const int closeInset = P(8.0F);
    layout.closeRect = RectI{
        layout.cardRect.right - closeInset - closeExtent,
        layout.cardRect.top + closeInset,
        layout.cardRect.right - closeInset,
        layout.cardRect.top + closeInset + closeExtent,
    };

    layout.cardRadius = 20.0F * shaderDpi;  // matches DOCK_CORNER_RADIUS_PT
    layout.thumbRadius = 11.0F * s;

    const int desiredCardLeft = monitorWorkArea.right - edgeMarginX - cardW;
    const int desiredCardTop = monitorWorkArea.bottom - edgeMarginY - cardH;
    const int clampedCardLeft = std::clamp(desiredCardLeft, monitorWorkArea.left + P(8.0F),
        std::max(monitorWorkArea.left + P(8.0F), monitorWorkArea.right - P(8.0F) - cardW));
    const int clampedCardTop = std::clamp(desiredCardTop, monitorWorkArea.top + P(8.0F),
        std::max(monitorWorkArea.top + P(8.0F), monitorWorkArea.bottom - P(8.0F) - cardH));

    layout.outerLeft = clampedCardLeft - shadow;
    layout.outerTop = clampedCardTop - shadow;
    layout.valid = true;
    return layout;
}

// Layout of the lean Liquid Glass annotation editor window and image-to-canvas
// coordinate mapping. Matches the dock's DOCK_SHADOW_MARGIN_PT (18pt) ring and
// DOCK_CORNER_RADIUS_PT (20pt) squircle so the main dock's D3D12 Liquid Glass
// shader aligns pixel-for-pixel with `panelRect`.
struct EditorCanvasLayout {
    bool valid = false;
    int shadowMargin = 0;
    RectI windowRect{};   // screen coordinates of layered window (includes shadow ring)
    RectI panelRect{};    // client coordinates of the Liquid Glass panel
    RectI toolbarRect{};  // client coordinates inside panelRect
    RectI canvasRect{};   // client coordinates inside panelRect
    RectI imageRect{};    // client coordinates where the screenshot is drawn
    float panelRadius = 0.0F;
    float imageRadius = 0.0F;
    float imageScale = 1.0F;
};

[[nodiscard]] inline EditorCanvasLayout ComputeEditorLayout(
    SizeI imageSize, RectI monitorWorkArea, float scale) noexcept {
    EditorCanvasLayout layout;
    if (imageSize.width <= 0 || imageSize.height <= 0 || monitorWorkArea.Empty()) {
        return layout;
    }
    const float s = std::max(0.75F, scale);
    const float shaderDpi = std::max(s, 1.0F);
    auto P = [&](float pt) noexcept -> int { return static_cast<int>(std::lround(pt * s)); };

    const int shadow = static_cast<int>(std::floor(18.0F * shaderDpi + 0.5F));
    const int toolbarH = P(54.0F);
    const int canvasPad = P(16.0F);
    const int minPanelW = P(700.0F);
    const int minPanelH = P(360.0F);
    const int maxPanelW = std::max(minPanelW,
        static_cast<int>(std::lround(static_cast<float>(monitorWorkArea.Width()) * 0.84F)));
    const int maxPanelH = std::max(minPanelH,
        static_cast<int>(std::lround(static_cast<float>(monitorWorkArea.Height()) * 0.84F)));

    const int maxImgW = std::max(64, maxPanelW - canvasPad * 2);
    const int maxImgH = std::max(64, maxPanelH - toolbarH - canvasPad * 2);

    float imgScale = std::min(1.0F,
        std::min(static_cast<float>(maxImgW) / static_cast<float>(imageSize.width),
            static_cast<float>(maxImgH) / static_cast<float>(imageSize.height)));
    // Gently upscale very small snips (up to 2x) so pencil/redact editing stays comfortable.
    if (imageSize.width < P(220.0F) && imageSize.height < P(160.0F)) {
        const float boost = std::min(2.0F,
            std::min(static_cast<float>(maxImgW) / static_cast<float>(imageSize.width),
                static_cast<float>(maxImgH) / static_cast<float>(imageSize.height)));
        imgScale = std::max(imgScale, boost);
    }

    const int drawW = std::max(1, static_cast<int>(std::lround(static_cast<float>(imageSize.width) * imgScale)));
    const int drawH = std::max(1, static_cast<int>(std::lround(static_cast<float>(imageSize.height) * imgScale)));

    const int panelW = std::clamp(drawW + canvasPad * 2, minPanelW, maxPanelW);
    const int panelH = std::clamp(toolbarH + drawH + canvasPad * 2, minPanelH, maxPanelH);
    const int outerW = panelW + shadow * 2;
    const int outerH = panelH + shadow * 2;

    const int panelScreenLeft = monitorWorkArea.left + (monitorWorkArea.Width() - panelW) / 2;
    const int panelScreenTop = monitorWorkArea.top + (monitorWorkArea.Height() - panelH) / 2;

    layout.shadowMargin = shadow;
    layout.windowRect = RectI{
        panelScreenLeft - shadow,
        panelScreenTop - shadow,
        panelScreenLeft - shadow + outerW,
        panelScreenTop - shadow + outerH,
    };
    layout.panelRect = RectI{shadow, shadow, shadow + panelW, shadow + panelH};
    layout.toolbarRect = RectI{shadow, shadow, shadow + panelW, shadow + toolbarH};
    layout.canvasRect = RectI{shadow, shadow + toolbarH, shadow + panelW, shadow + panelH};

    const int imgLeft = layout.panelRect.left + (panelW - drawW) / 2;
    const int imgTop = layout.toolbarRect.bottom + (panelH - toolbarH - drawH) / 2;
    layout.imageRect = RectI{imgLeft, imgTop, imgLeft + drawW, imgTop + drawH};
    layout.panelRadius = 20.0F * shaderDpi;  // matches DOCK_CORNER_RADIUS_PT
    layout.imageRadius = 10.0F * s;
    layout.imageScale = static_cast<float>(drawW) / static_cast<float>(imageSize.width);
    layout.valid = true;
    return layout;
}

[[nodiscard]] inline PointF CanvasToImagePoint(
    PointF canvasPt, const EditorCanvasLayout& layout, SizeI imageSize) noexcept {
    if (!layout.valid || layout.imageRect.Empty() || imageSize.width <= 0 || imageSize.height <= 0) {
        return PointF{0.0F, 0.0F};
    }
    const float u = (canvasPt.x - static_cast<float>(layout.imageRect.left)) /
        static_cast<float>(layout.imageRect.Width());
    const float v = (canvasPt.y - static_cast<float>(layout.imageRect.top)) /
        static_cast<float>(layout.imageRect.Height());
    return PointF{
        std::clamp(u * static_cast<float>(imageSize.width), 0.0F, static_cast<float>(imageSize.width)),
        std::clamp(v * static_cast<float>(imageSize.height), 0.0F, static_cast<float>(imageSize.height)),
    };
}

// Resolution-aware pencil stroke radius in image pixels.
[[nodiscard]] inline float PencilRadiusForImage(
    StrokeWidthPreset preset, SizeI imageSize, float canvasScale) noexcept {
    const float basePt = preset == StrokeWidthPreset::Thin ? 1.8F
        : (preset == StrokeWidthPreset::Thick ? 5.6F : 3.2F);
    const float invScale = canvasScale > 0.05F ? (1.0F / canvasScale) : 1.0F;
    const float maxSide = static_cast<float>(std::max(1, std::max(imageSize.width, imageSize.height)));
    const float maxRadius = std::max(12.0F, maxSide * 0.03F);
    return std::clamp(basePt * invScale, 1.25F, maxRadius);
}

[[nodiscard]] inline int MosaicBlockSizeForImage(SizeI imageSize) noexcept {
    const int maxSide = std::max(1, std::max(imageSize.width, imageSize.height));
    return std::clamp(maxSide / 80, 8, 18);
}

struct PencilStroke {
    std::vector<PointF> points;
    ColorRgba color{};
    float radius = 3.0F;
};

struct RedactBox {
    RectI rect{};
    RedactStyle style = RedactStyle::Solid;
    ColorRgba color{};
    int blockSize = 12;
};

struct AnnotationOp {
    AnnotationTool tool = AnnotationTool::Pencil;
    PencilStroke stroke;
    RedactBox redact;
};

// Non-destructive annotation history with linear undo/redo stack.
class AnnotationDocument {
public:
    void Reset() {
        m_ops.clear();
        m_cursor = 0;
        m_activeStroke.reset();
        m_activeRedact.reset();
        m_tool = AnnotationTool::Pencil;
        m_redactStyle = RedactStyle::Solid;
        m_strokePreset = StrokeWidthPreset::Medium;
        m_pencilColorIndex = kDefaultPencilColorIndex;
        m_redactColorIndex = kDefaultRedactColorIndex;
    }

    [[nodiscard]] AnnotationTool Tool() const noexcept { return m_tool; }
    void SetTool(AnnotationTool tool) noexcept { m_tool = tool; }

    [[nodiscard]] RedactStyle CurrentRedactStyle() const noexcept { return m_redactStyle; }
    void SetRedactStyle(RedactStyle style) noexcept { m_redactStyle = style; }

    [[nodiscard]] StrokeWidthPreset StrokePreset() const noexcept { return m_strokePreset; }
    void SetStrokePreset(StrokeWidthPreset preset) noexcept { m_strokePreset = preset; }

    [[nodiscard]] size_t ActiveColorIndex() const noexcept {
        return m_tool == AnnotationTool::Redact ? m_redactColorIndex : m_pencilColorIndex;
    }

    [[nodiscard]] ColorRgba ActiveColor() const noexcept {
        const size_t idx = std::min(ActiveColorIndex(), kUiPalette.size() - 1U);
        return kUiPalette[idx];
    }

    void SelectColorIndex(size_t index) noexcept {
        if (index >= kUiPalette.size()) {
            return;
        }
        if (m_tool == AnnotationTool::Redact) {
            m_redactColorIndex = index;
            // Picking a color while in Mosaic switches cleanly to Solid so the
            // color choice has immediate visual effect.
            if (m_redactStyle == RedactStyle::Mosaic) {
                m_redactStyle = RedactStyle::Solid;
            }
        } else {
            m_pencilColorIndex = index;
        }
    }

    void BeginPencilStroke(PointF start, float radius) {
        CancelActive();
        PencilStroke stroke;
        stroke.color = kUiPalette[m_pencilColorIndex];
        stroke.radius = std::max(0.75F, radius);
        stroke.points.push_back(start);
        m_activeStroke = std::move(stroke);
    }

    void ExtendPencilStroke(PointF point) {
        if (!m_activeStroke.has_value()) {
            return;
        }
        if (!m_activeStroke->points.empty()) {
            const PointF& prev = m_activeStroke->points.back();
            const float dx = point.x - prev.x;
            const float dy = point.y - prev.y;
            if (dx * dx + dy * dy < 0.5625F) {  // < 0.75px
                return;
            }
        }
        m_activeStroke->points.push_back(point);
    }

    bool EndPencilStroke() {
        if (!m_activeStroke.has_value() || m_activeStroke->points.empty()) {
            m_activeStroke.reset();
            return false;
        }
        AnnotationOp op;
        op.tool = AnnotationTool::Pencil;
        op.stroke = std::move(*m_activeStroke);
        m_activeStroke.reset();
        Commit(std::move(op));
        return true;
    }

    void BeginRedact(PointI start, SizeI imageSize) {
        CancelActive();
        m_redactAnchor = start;
        RedactBox box;
        box.rect = RectI{start.x, start.y, start.x, start.y};
        box.style = m_redactStyle;
        box.color = kUiPalette[m_redactColorIndex];
        box.blockSize = MosaicBlockSizeForImage(imageSize);
        m_activeRedact = box;
    }

    void UpdateRedact(PointI current, SizeI imageSize) {
        if (!m_activeRedact.has_value()) {
            return;
        }
        const RectI bounds{0, 0, imageSize.width, imageSize.height};
        m_activeRedact->rect = NormalizeSelectionRect(m_redactAnchor, current, bounds, false);
    }

    bool EndRedact() {
        if (!m_activeRedact.has_value()) {
            return false;
        }
        RedactBox box = *m_activeRedact;
        m_activeRedact.reset();
        if (box.rect.Width() < 2 || box.rect.Height() < 2) {
            return false;
        }
        AnnotationOp op;
        op.tool = AnnotationTool::Redact;
        op.redact = box;
        Commit(std::move(op));
        return true;
    }

    void CancelActive() noexcept {
        m_activeStroke.reset();
        m_activeRedact.reset();
    }

    [[nodiscard]] bool HasActiveOp() const noexcept {
        return m_activeStroke.has_value() || m_activeRedact.has_value();
    }

    [[nodiscard]] bool CanUndo() const noexcept { return m_cursor > 0; }
    [[nodiscard]] bool CanRedo() const noexcept { return m_cursor < m_ops.size(); }
    [[nodiscard]] bool IsDirty() const noexcept { return m_cursor > 0; }
    [[nodiscard]] size_t ActiveCount() const noexcept { return m_cursor; }

    bool Undo() noexcept {
        CancelActive();
        if (m_cursor == 0) {
            return false;
        }
        --m_cursor;
        return true;
    }

    bool Redo() noexcept {
        CancelActive();
        if (m_cursor >= m_ops.size()) {
            return false;
        }
        ++m_cursor;
        return true;
    }

    [[nodiscard]] const std::vector<AnnotationOp>& Ops() const noexcept { return m_ops; }
    [[nodiscard]] const PencilStroke* ActiveStroke() const noexcept {
        return m_activeStroke.has_value() ? &(*m_activeStroke) : nullptr;
    }
    [[nodiscard]] const RedactBox* ActiveRedact() const noexcept {
        return m_activeRedact.has_value() ? &(*m_activeRedact) : nullptr;
    }

private:
    void Commit(AnnotationOp&& op) {
        if (m_cursor < m_ops.size()) {
            m_ops.erase(m_ops.begin() + static_cast<std::ptrdiff_t>(m_cursor), m_ops.end());
        }
        m_ops.push_back(std::move(op));
        m_cursor = m_ops.size();
    }

    std::vector<AnnotationOp> m_ops;
    size_t m_cursor = 0;
    AnnotationTool m_tool = AnnotationTool::Pencil;
    RedactStyle m_redactStyle = RedactStyle::Solid;
    StrokeWidthPreset m_strokePreset = StrokeWidthPreset::Medium;
    size_t m_pencilColorIndex = kDefaultPencilColorIndex;
    size_t m_redactColorIndex = kDefaultRedactColorIndex;
    std::optional<PencilStroke> m_activeStroke;
    std::optional<RedactBox> m_activeRedact;
    PointI m_redactAnchor{};
};

// ---- BGRA pixel & rasterization primitives ----------------------------------

[[nodiscard]] inline uint8_t Div255Round(uint32_t v) noexcept {
    const uint32_t t = v + 128U;
    return static_cast<uint8_t>((t + (t >> 8U)) >> 8U);
}

inline void BlendBgraPixelByte(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b, uint32_t a) noexcept {
    if (a == 0U) {
        return;
    }
    if (a >= 255U) {
        dst[0] = b;
        dst[1] = g;
        dst[2] = r;
        dst[3] = 255;
        return;
    }
    const uint32_t inv = 255U - a;
    dst[0] = Div255Round(static_cast<uint32_t>(b) * a + static_cast<uint32_t>(dst[0]) * inv);
    dst[1] = Div255Round(static_cast<uint32_t>(g) * a + static_cast<uint32_t>(dst[1]) * inv);
    dst[2] = Div255Round(static_cast<uint32_t>(r) * a + static_cast<uint32_t>(dst[2]) * inv);
    dst[3] = 255;
}

inline void BlendBgraPixel(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b, float alpha) noexcept {
    if (alpha <= 0.001F) {
        return;
    }
    if (alpha >= 0.999F) {
        dst[0] = b;
        dst[1] = g;
        dst[2] = r;
        dst[3] = 255;
        return;
    }
    const uint32_t a = static_cast<uint32_t>(alpha * 255.0F + 0.5F);
    BlendBgraPixelByte(dst, r, g, b, a);
}

inline void BlendPremulPixel(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b, float alpha) noexcept {
    if (alpha <= 0.001F) {
        return;
    }
    const uint32_t a = static_cast<uint32_t>(std::clamp(alpha, 0.0F, 1.0F) * 255.0F + 0.5F);
    if (a == 0U) {
        return;
    }
    const uint32_t inv = 255U - a;
    dst[0] = Div255Round(static_cast<uint32_t>(b) * a + static_cast<uint32_t>(dst[0]) * inv);
    dst[1] = Div255Round(static_cast<uint32_t>(g) * a + static_cast<uint32_t>(dst[1]) * inv);
    dst[2] = Div255Round(static_cast<uint32_t>(r) * a + static_cast<uint32_t>(dst[2]) * inv);
    dst[3] = Div255Round(255U * a + static_cast<uint32_t>(dst[3]) * inv);
}

// SIMD-accelerated opaque-BGRA horizontal span blend with constant (r, g, b, a).
inline void BlendOpaqueSpanBgra(uint8_t* dst, int count, ColorRgba color) noexcept {
    if (count <= 0 || color.a == 0) {
        return;
    }
    if (color.a == 255) {
        const uint32_t packed = static_cast<uint32_t>(color.b) |
            (static_cast<uint32_t>(color.g) << 8U) |
            (static_cast<uint32_t>(color.r) << 16U) |
            0xFF000000U;
        for (int x = 0; x < count; ++x) {
            std::memcpy(dst + static_cast<size_t>(x) * 4U, &packed, sizeof(packed));
        }
        return;
    }

    const uint32_t a = color.a;
    const uint32_t inv = 255U - a;
    const uint32_t sb = static_cast<uint32_t>(color.b) * a + 128U;
    const uint32_t sg = static_cast<uint32_t>(color.g) * a + 128U;
    const uint32_t sr = static_cast<uint32_t>(color.r) * a + 128U;

    int x = 0;
#if defined(SCREENSHOT_SIMD_NEON)
    const uint16x8_t vInv = vdupq_n_u16(static_cast<uint16_t>(inv));
    const uint16_t addLane[8] = {
        static_cast<uint16_t>(sb), static_cast<uint16_t>(sg), static_cast<uint16_t>(sr), 0,
        static_cast<uint16_t>(sb), static_cast<uint16_t>(sg), static_cast<uint16_t>(sr), 0,
    };
    const uint16x8_t vAdd = vld1q_u16(addLane);
    const uint8x16_t vAlphaMask = vreinterpretq_u8_u32(vdupq_n_u32(0xFF000000U));
    for (; x + 4 <= count; x += 4) {
        uint8_t* p = dst + static_cast<size_t>(x) * 4U;
        const uint8x16_t src = vld1q_u8(p);
        uint16x8_t lo = vmlaq_u16(vAdd, vmovl_u8(vget_low_u8(src)), vInv);
        uint16x8_t hi = vmlaq_u16(vAdd, vmovl_u8(vget_high_u8(src)), vInv);
        lo = vshrq_n_u16(vaddq_u16(lo, vshrq_n_u16(lo, 8)), 8);
        hi = vshrq_n_u16(vaddq_u16(hi, vshrq_n_u16(hi, 8)), 8);
        const uint8x16_t out = vorrq_u8(vcombine_u8(vmovn_u16(lo), vmovn_u16(hi)), vAlphaMask);
        vst1q_u8(p, out);
    }
#elif defined(SCREENSHOT_SIMD_SSE2)
    const __m128i zero = _mm_setzero_si128();
    const __m128i vInv = _mm_set1_epi16(static_cast<short>(inv));
    const __m128i vAdd = _mm_setr_epi16(
        static_cast<short>(sb), static_cast<short>(sg), static_cast<short>(sr), 0,
        static_cast<short>(sb), static_cast<short>(sg), static_cast<short>(sr), 0);
    const __m128i vAlphaMask = _mm_set1_epi32(static_cast<int>(0xFF000000U));
    for (; x + 4 <= count; x += 4) {
        uint8_t* p = dst + static_cast<size_t>(x) * 4U;
        const __m128i src = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        __m128i lo = _mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(src, zero), vInv), vAdd);
        __m128i hi = _mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(src, zero), vInv), vAdd);
        lo = _mm_srli_epi16(_mm_add_epi16(lo, _mm_srli_epi16(lo, 8)), 8);
        hi = _mm_srli_epi16(_mm_add_epi16(hi, _mm_srli_epi16(hi, 8)), 8);
        const __m128i out = _mm_or_si128(_mm_packus_epi16(lo, hi), vAlphaMask);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p), out);
    }
#endif
    for (; x < count; ++x) {
        uint8_t* p = dst + static_cast<size_t>(x) * 4U;
        const uint32_t tb = static_cast<uint32_t>(p[0]) * inv + sb;
        const uint32_t tg = static_cast<uint32_t>(p[1]) * inv + sg;
        const uint32_t tr = static_cast<uint32_t>(p[2]) * inv + sr;
        p[0] = static_cast<uint8_t>((tb + (tb >> 8U)) >> 8U);
        p[1] = static_cast<uint8_t>((tg + (tg >> 8U)) >> 8U);
        p[2] = static_cast<uint8_t>((tr + (tr >> 8U)) >> 8U);
        p[3] = 255;
    }
}

// Crops a sub-rectangle from a BGRA image (normalizing alpha to 255).
[[nodiscard]] inline std::vector<uint8_t> CropBgra(
    const uint8_t* src, int srcW, int srcH, RectI crop) {
    const RectI clamped = ClampRectToBounds(crop, RectI{0, 0, srcW, srcH});
    const int outW = clamped.Width();
    const int outH = clamped.Height();
    if (src == nullptr || outW <= 0 || outH <= 0) {
        return {};
    }
    std::vector<uint8_t> out(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4U);
#if defined(SCREENSHOT_SIMD_NEON)
    const uint8x16_t vAlpha = vreinterpretq_u8_u32(vdupq_n_u32(0xFF000000U));
#elif defined(SCREENSHOT_SIMD_SSE2)
    const __m128i vAlpha = _mm_set1_epi32(static_cast<int>(0xFF000000U));
#endif
    for (int y = 0; y < outH; ++y) {
        const uint8_t* sRow = src + (static_cast<size_t>(clamped.top + y) * static_cast<size_t>(srcW) +
            static_cast<size_t>(clamped.left)) * 4U;
        uint8_t* dRow = out.data() + static_cast<size_t>(y) * static_cast<size_t>(outW) * 4U;
        int x = 0;
#if defined(SCREENSHOT_SIMD_NEON)
        for (; x + 4 <= outW; x += 4) {
            const size_t off = static_cast<size_t>(x) * 4U;
            vst1q_u8(dRow + off, vorrq_u8(vld1q_u8(sRow + off), vAlpha));
        }
#elif defined(SCREENSHOT_SIMD_SSE2)
        for (; x + 4 <= outW; x += 4) {
            const size_t off = static_cast<size_t>(x) * 4U;
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dRow + off),
                _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(sRow + off)), vAlpha));
        }
#endif
        for (; x < outW; ++x) {
            uint32_t px = 0;
            std::memcpy(&px, sRow + static_cast<size_t>(x) * 4U, sizeof(px));
            px |= 0xFF000000U;
            std::memcpy(dRow + static_cast<size_t>(x) * 4U, &px, sizeof(px));
        }
    }
    return out;
}

// Pre-dims a BGRA buffer by multiplying RGB by `keepFactor` (e.g. 0.55 = 45% scrim).
inline void DimBgra(const uint8_t* src, uint8_t* dst, size_t pixelCount, float keepFactor) noexcept {
    if (src == nullptr || dst == nullptr || pixelCount == 0) {
        return;
    }
    const unsigned scale = static_cast<unsigned>(std::lround(std::clamp(keepFactor, 0.0F, 1.0F) * 256.0F));
    size_t i = 0;
#if defined(SCREENSHOT_SIMD_NEON)
    const uint16x8_t vScale = vdupq_n_u16(static_cast<uint16_t>(scale));
    const uint8x16_t vAlpha = vreinterpretq_u8_u32(vdupq_n_u32(0xFF000000U));
    for (; i + 4U <= pixelCount; i += 4U) {
        const size_t off = i * 4U;
        const uint8x16_t s = vld1q_u8(src + off);
        const uint8x8_t lo = vshrn_n_u16(vmulq_u16(vmovl_u8(vget_low_u8(s)), vScale), 8);
        const uint8x8_t hi = vshrn_n_u16(vmulq_u16(vmovl_u8(vget_high_u8(s)), vScale), 8);
        vst1q_u8(dst + off, vorrq_u8(vcombine_u8(lo, hi), vAlpha));
    }
#elif defined(SCREENSHOT_SIMD_SSE2)
    const __m128i zero = _mm_setzero_si128();
    const __m128i vScale = _mm_set1_epi16(static_cast<short>(scale));
    const __m128i vAlpha = _mm_set1_epi32(static_cast<int>(0xFF000000U));
    for (; i + 4U <= pixelCount; i += 4U) {
        const size_t off = i * 4U;
        const __m128i s = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + off));
        const __m128i lo = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(s, zero), vScale), 8);
        const __m128i hi = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(s, zero), vScale), 8);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off),
            _mm_or_si128(_mm_packus_epi16(lo, hi), vAlpha));
    }
#endif
    for (; i < pixelCount; ++i) {
        const size_t o = i * 4U;
        dst[o + 0] = static_cast<uint8_t>((static_cast<unsigned>(src[o + 0]) * scale) >> 8U);
        dst[o + 1] = static_cast<uint8_t>((static_cast<unsigned>(src[o + 1]) * scale) >> 8U);
        dst[o + 2] = static_cast<uint8_t>((static_cast<unsigned>(src[o + 2]) * scale) >> 8U);
        dst[o + 3] = 255;
    }
}

// Dims only `rect` from `src` into `dst` (same `width x height` stride).
inline void DimBgraRect(const uint8_t* src, uint8_t* dst, int width, int height,
    RectI rect, float keepFactor) noexcept {
    if (src == nullptr || dst == nullptr || width <= 0 || height <= 0) {
        return;
    }
    const RectI c = ClampRectToBounds(rect, RectI{0, 0, width, height});
    if (c.Empty()) {
        return;
    }
    const size_t spanPx = static_cast<size_t>(c.Width());
    for (int y = c.top; y < c.bottom; ++y) {
        const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(width) +
            static_cast<size_t>(c.left)) * 4U;
        DimBgra(src + off, dst + off, spanPx, keepFactor);
    }
}

// Anti-aliased capsule (thick line segment with round end caps) on opaque BGRA.
inline void DrawCapsuleBgra(uint8_t* pixels, int width, int height,
    PointF a, PointF b, float radius, ColorRgba color, bool premultiplied = false) noexcept {
    if (pixels == nullptr || width <= 0 || height <= 0 || radius <= 0.0F || color.a == 0) {
        return;
    }
    const float pad = radius + 1.5F;
    const int minX = std::max(0, static_cast<int>(std::floor(std::min(a.x, b.x) - pad)));
    const int maxX = std::min(width - 1, static_cast<int>(std::ceil(std::max(a.x, b.x) + pad)));
    const int minY = std::max(0, static_cast<int>(std::floor(std::min(a.y, b.y) - pad)));
    const int maxY = std::min(height - 1, static_cast<int>(std::ceil(std::max(a.y, b.y) + pad)));

    const float abx = b.x - a.x;
    const float aby = b.y - a.y;
    const float abLenSq = abx * abx + aby * aby;
    const float invAbLenSq = abLenSq > 1e-5F ? (1.0F / abLenSq) : 0.0F;
    const float outerR = radius + 0.5F;
    const float outerRSq = outerR * outerR;
    const float innerR = std::max(0.0F, radius - 0.5F);
    const float innerRSq = innerR * innerR;
    const float baseAlpha = static_cast<float>(color.a) / 255.0F;

    for (int y = minY; y <= maxY; ++y) {
        const float pay = static_cast<float>(y) + 0.5F - a.y;
        uint8_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(width) * 4U;
        for (int x = minX; x <= maxX; ++x) {
            const float pax = static_cast<float>(x) + 0.5F - a.x;
            const float t = invAbLenSq > 0.0F
                ? std::clamp((pax * abx + pay * aby) * invAbLenSq, 0.0F, 1.0F)
                : 0.0F;
            const float dx = pax - abx * t;
            const float dy = pay - aby * t;
            const float distSq = dx * dx + dy * dy;
            if (distSq >= outerRSq) {
                continue;
            }
            const float cov = distSq <= innerRSq ? 1.0F : (outerR - std::sqrt(distSq));
            if (cov > 0.001F) {
                const float alpha = cov * baseAlpha;
                if (premultiplied) {
                    BlendPremulPixel(row + static_cast<size_t>(x) * 4U, color.r, color.g, color.b, alpha);
                } else {
                    BlendBgraPixel(row + static_cast<size_t>(x) * 4U, color.r, color.g, color.b, alpha);
                }
            }
        }
    }
}

// Renders a freehand pencil stroke into `pixels` using midpoint quadratic Bezier
// smoothing and a reused per-thread coverage buffer with per-row active spans
// (zero heap allocations and zero empty-bbox clearing/scanning).
inline void RasterizePencilStroke(uint8_t* pixels, int width, int height, const PencilStroke& stroke) {
    if (pixels == nullptr || width <= 0 || height <= 0 || stroke.points.empty() || stroke.color.a == 0) {
        return;
    }

    thread_local std::vector<PointF> smoothed;
    smoothed.clear();
    const auto& pts = stroke.points;
    if (pts.size() <= 2U) {
        smoothed.assign(pts.begin(), pts.end());
    } else {
        smoothed.reserve(pts.size() * 4U);
        smoothed.push_back(pts.front());
        PointF prevMid = pts.front();
        for (size_t i = 1; i + 1 < pts.size(); ++i) {
            const PointF ctrl = pts[i];
            const PointF nextMid{0.5F * (pts[i].x + pts[i + 1].x), 0.5F * (pts[i].y + pts[i + 1].y)};
            const float dx1 = nextMid.x - prevMid.x;
            const float dy1 = nextMid.y - prevMid.y;
            const float dx2 = ctrl.x - prevMid.x;
            const float dy2 = ctrl.y - prevMid.y;
            const float chord = std::sqrt(dx1 * dx1 + dy1 * dy1) + std::sqrt(dx2 * dx2 + dy2 * dy2);
            const int steps = std::clamp(static_cast<int>(std::ceil(chord * (1.0F / 3.0F))), 2, 16);
            const float invSteps = 1.0F / static_cast<float>(steps);
            for (int step = 1; step <= steps; ++step) {
                const float t = static_cast<float>(step) * invSteps;
                const float u = 1.0F - t;
                const float x = u * u * prevMid.x + 2.0F * u * t * ctrl.x + t * t * nextMid.x;
                const float y = u * u * prevMid.y + 2.0F * u * t * ctrl.y + t * t * nextMid.y;
                smoothed.push_back(PointF{x, y});
            }
            prevMid = nextMid;
        }
        smoothed.push_back(pts.back());
    }

    float minXf = smoothed[0].x;
    float maxXf = smoothed[0].x;
    float minYf = smoothed[0].y;
    float maxYf = smoothed[0].y;
    for (const PointF& p : smoothed) {
        minXf = std::min(minXf, p.x);
        maxXf = std::max(maxXf, p.x);
        minYf = std::min(minYf, p.y);
        maxYf = std::max(maxYf, p.y);
    }
    const float pad = stroke.radius + 1.5F;
    const int bx0 = std::max(0, static_cast<int>(std::floor(minXf - pad)));
    const int bx1 = std::min(width - 1, static_cast<int>(std::ceil(maxXf + pad)));
    const int by0 = std::max(0, static_cast<int>(std::floor(minYf - pad)));
    const int by1 = std::min(height - 1, static_cast<int>(std::ceil(maxYf + pad)));
    if (bx1 < bx0 || by1 < by0) {
        return;
    }

    const int bw = bx1 - bx0 + 1;
    const int bh = by1 - by0 + 1;
    const size_t covSize = static_cast<size_t>(bw) * static_cast<size_t>(bh);
    // Invariant: `coverage` is kept zeroed between calls by clearing only the
    // active per-row span [rowMinX[ry], rowMaxX[ry]] during compositing.
    thread_local std::vector<uint8_t> coverage;
    if (coverage.size() < covSize) {
        coverage.resize(covSize, 0);
    }
    thread_local std::vector<int> rowMinX;
    thread_local std::vector<int> rowMaxX;
    rowMinX.assign(static_cast<size_t>(bh), bw);
    rowMaxX.assign(static_cast<size_t>(bh), -1);

    const float outerR = stroke.radius + 0.5F;
    const float outerRSq = outerR * outerR;
    const float innerR = std::max(0.0F, stroke.radius - 0.5F);
    const float innerRSq = innerR * innerR;

    auto splatSegment = [&](PointF a, PointF b) noexcept {
        const int sx0 = std::max(bx0, static_cast<int>(std::floor(std::min(a.x, b.x) - pad)));
        const int sx1 = std::min(bx1, static_cast<int>(std::ceil(std::max(a.x, b.x) + pad)));
        const int sy0 = std::max(by0, static_cast<int>(std::floor(std::min(a.y, b.y) - pad)));
        const int sy1 = std::min(by1, static_cast<int>(std::ceil(std::max(a.y, b.y) + pad)));
        const float abx = b.x - a.x;
        const float aby = b.y - a.y;
        const float abLenSq = abx * abx + aby * aby;
        const float invAbLenSq = abLenSq > 1e-5F ? (1.0F / abLenSq) : 0.0F;
        const float tStep = abx * invAbLenSq;
        const float paxStart = static_cast<float>(sx0) + 0.5F - a.x;

#if defined(SCREENSHOT_SIMD_NEON)
        const float32x4_t vZero = vdupq_n_f32(0.0F);
        const float32x4_t vOne = vdupq_n_f32(1.0F);
        const float32x4_t vAbx = vdupq_n_f32(abx);
        const float32x4_t vAby = vdupq_n_f32(aby);
        const float32x4_t vOuterR = vdupq_n_f32(outerR);
        const float32x4_t vOuterRSq = vdupq_n_f32(outerRSq);
        const float32x4_t vInnerRSq = vdupq_n_f32(innerRSq);
        const float32x4_t v255 = vdupq_n_f32(255.0F);
        const float32x4_t vHalf = vdupq_n_f32(0.5F);
        const float kOffsets[4] = {0.0F, 1.0F, 2.0F, 3.0F};
        const float32x4_t vOffsets = vld1q_f32(kOffsets);
        const float32x4_t vTStepLane = vmulq_n_f32(vOffsets, tStep);
        const float32x4_t vFour = vdupq_n_f32(4.0F);
        const float32x4_t vFourTStep = vdupq_n_f32(4.0F * tStep);
#elif defined(SCREENSHOT_SIMD_SSE2)
        const __m128 vZero = _mm_setzero_ps();
        const __m128 vOne = _mm_set1_ps(1.0F);
        const __m128 vAbx = _mm_set1_ps(abx);
        const __m128 vAby = _mm_set1_ps(aby);
        const __m128 vOuterR = _mm_set1_ps(outerR);
        const __m128 vOuterRSq = _mm_set1_ps(outerRSq);
        const __m128 vInnerRSq = _mm_set1_ps(innerRSq);
        const __m128 v255 = _mm_set1_ps(255.0F);
        const __m128 vHalf = _mm_set1_ps(0.5F);
        const __m128 vOffsets = _mm_setr_ps(0.0F, 1.0F, 2.0F, 3.0F);
        const __m128 vTStepLane = _mm_mul_ps(vOffsets, _mm_set1_ps(tStep));
        const __m128 vFour = _mm_set1_ps(4.0F);
        const __m128 vFourTStep = _mm_set1_ps(4.0F * tStep);
#endif

        for (int y = sy0; y <= sy1; ++y) {
            const int ry = y - by0;
            const float pay = static_cast<float>(y) + 0.5F - a.y;
            uint8_t* covRow = coverage.data() + static_cast<size_t>(ry) * static_cast<size_t>(bw);
            int minTouched = bw;
            int maxTouched = -1;
            int x = sx0;
            float pax = paxStart;
            float tRaw = (paxStart * abx + pay * aby) * invAbLenSq;

#if defined(SCREENSHOT_SIMD_NEON)
            const float32x4_t vPay = vdupq_n_f32(pay);
            float32x4_t vPax = vaddq_f32(vdupq_n_f32(paxStart), vOffsets);
            float32x4_t vTRaw = vaddq_f32(vdupq_n_f32(tRaw), vTStepLane);
            for (; x + 3 <= sx1; x += 4, pax += 4.0F, tRaw += 4.0F * tStep,
                 vPax = vaddq_f32(vPax, vFour), vTRaw = vaddq_f32(vTRaw, vFourTStep)) {
                const int rx = x - bx0;
                uint32_t cur4 = 0;
                std::memcpy(&cur4, covRow + rx, sizeof(cur4));
                if (cur4 == 0xFFFFFFFFU) {
                    continue;
                }
                const float32x4_t vT = vminq_f32(vOne, vmaxq_f32(vZero, vTRaw));
                const float32x4_t vDx = vsubq_f32(vPax, vmulq_f32(vAbx, vT));
                const float32x4_t vDy = vsubq_f32(vPay, vmulq_f32(vAby, vT));
                const float32x4_t vDistSq = vmlaq_f32(vmulq_f32(vDx, vDx), vDy, vDy);
                const uint32x4_t inOuter = vcltq_f32(vDistSq, vOuterRSq);
                if (vmaxvq_u32(inOuter) == 0U) {
                    continue;
                }
                const uint32x4_t inInner = vcleq_f32(vDistSq, vInnerRSq);
                if (vminvq_u32(inInner) != 0U) {
                    constexpr uint32_t kAll255 = 0xFFFFFFFFU;
                    std::memcpy(covRow + rx, &kAll255, sizeof(kAll255));
                    if (rx < minTouched) minTouched = rx;
                    if (rx + 3 > maxTouched) maxTouched = rx + 3;
                    continue;
                }
                const float32x4_t vCovF = vmlaq_f32(vHalf, vsubq_f32(vOuterR, vsqrtq_f32(vDistSq)), v255);
                const uint32x4_t vQ = vbslq_u32(inInner, vdupq_n_u32(255U),
                    vbslq_u32(inOuter, vcvtq_u32_f32(vmaxq_f32(vZero, vCovF)), vdupq_n_u32(0U)));
                alignas(16) uint32_t lanes[4];
                vst1q_u32(lanes, vQ);
                for (int k = 0; k < 4; ++k) {
                    const uint8_t q = static_cast<uint8_t>(lanes[k]);
                    if (q > covRow[rx + k]) {
                        covRow[rx + k] = q;
                        if (rx + k < minTouched) minTouched = rx + k;
                        if (rx + k > maxTouched) maxTouched = rx + k;
                    }
                }
            }
#elif defined(SCREENSHOT_SIMD_SSE2)
            const __m128 vPay = _mm_set1_ps(pay);
            __m128 vPax = _mm_add_ps(_mm_set1_ps(paxStart), vOffsets);
            __m128 vTRaw = _mm_add_ps(_mm_set1_ps(tRaw), vTStepLane);
            for (; x + 3 <= sx1; x += 4, pax += 4.0F, tRaw += 4.0F * tStep,
                 vPax = _mm_add_ps(vPax, vFour), vTRaw = _mm_add_ps(vTRaw, vFourTStep)) {
                const int rx = x - bx0;
                uint32_t cur4 = 0;
                std::memcpy(&cur4, covRow + rx, sizeof(cur4));
                if (cur4 == 0xFFFFFFFFU) {
                    continue;
                }
                const __m128 vT = _mm_min_ps(vOne, _mm_max_ps(vZero, vTRaw));
                const __m128 vDx = _mm_sub_ps(vPax, _mm_mul_ps(vAbx, vT));
                const __m128 vDy = _mm_sub_ps(vPay, _mm_mul_ps(vAby, vT));
                const __m128 vDistSq = _mm_add_ps(_mm_mul_ps(vDx, vDx), _mm_mul_ps(vDy, vDy));
                const __m128 inOuter = _mm_cmplt_ps(vDistSq, vOuterRSq);
                const int outerMask = _mm_movemask_ps(inOuter);
                if (outerMask == 0) {
                    continue;
                }
                const __m128 inInner = _mm_cmple_ps(vDistSq, vInnerRSq);
                const int innerMask = _mm_movemask_ps(inInner);
                if (innerMask == 0xF) {
                    constexpr uint32_t kAll255 = 0xFFFFFFFFU;
                    std::memcpy(covRow + rx, &kAll255, sizeof(kAll255));
                    if (rx < minTouched) minTouched = rx;
                    if (rx + 3 > maxTouched) maxTouched = rx + 3;
                    continue;
                }
                const __m128 vCovF = _mm_add_ps(_mm_mul_ps(_mm_sub_ps(vOuterR, _mm_sqrt_ps(vDistSq)), v255), vHalf);
                alignas(16) int lanes[4];
                _mm_store_si128(reinterpret_cast<__m128i*>(lanes), _mm_cvttps_epi32(_mm_max_ps(vZero, vCovF)));
                for (int k = 0; k < 4; ++k) {
                    if ((outerMask & (1 << k)) == 0) {
                        continue;
                    }
                    const uint8_t q = (innerMask & (1 << k)) != 0
                        ? uint8_t{255}
                        : static_cast<uint8_t>(std::clamp(lanes[k], 0, 255));
                    if (q > covRow[rx + k]) {
                        covRow[rx + k] = q;
                        if (rx + k < minTouched) minTouched = rx + k;
                        if (rx + k > maxTouched) maxTouched = rx + k;
                    }
                }
            }
#endif
            for (; x <= sx1; ++x, pax += 1.0F, tRaw += tStep) {
                const int rx = x - bx0;
                uint8_t& slot = covRow[rx];
                if (slot == 255) {
                    continue;
                }
                const float t = invAbLenSq > 0.0F ? std::clamp(tRaw, 0.0F, 1.0F) : 0.0F;
                const float dx = pax - abx * t;
                const float dy = pay - aby * t;
                const float distSq = dx * dx + dy * dy;
                if (distSq >= outerRSq) {
                    continue;
                }
                if (distSq <= innerRSq) {
                    slot = 255;
                    if (rx < minTouched) minTouched = rx;
                    if (rx > maxTouched) maxTouched = rx;
                    continue;
                }
                const uint8_t q = static_cast<uint8_t>((outerR - std::sqrt(distSq)) * 255.0F + 0.5F);
                if (q > slot) {
                    slot = q;
                    if (rx < minTouched) minTouched = rx;
                    if (rx > maxTouched) maxTouched = rx;
                }
            }
            if (maxTouched >= minTouched) {
                if (minTouched < rowMinX[static_cast<size_t>(ry)]) {
                    rowMinX[static_cast<size_t>(ry)] = minTouched;
                }
                if (maxTouched > rowMaxX[static_cast<size_t>(ry)]) {
                    rowMaxX[static_cast<size_t>(ry)] = maxTouched;
                }
            }
        }
    };

    if (smoothed.size() == 1U) {
        splatSegment(smoothed[0], smoothed[0]);
    } else {
        for (size_t i = 0; i + 1 < smoothed.size(); ++i) {
            splatSegment(smoothed[i], smoothed[i + 1]);
        }
    }

    const uint32_t strokeAlpha = stroke.color.a;
    const uint32_t opaqueColor = static_cast<uint32_t>(stroke.color.b) |
        (static_cast<uint32_t>(stroke.color.g) << 8U) |
        (static_cast<uint32_t>(stroke.color.r) << 16U) |
        0xFF000000U;
    for (int ry = 0; ry < bh; ++ry) {
        const int rx0 = rowMinX[static_cast<size_t>(ry)];
        const int rx1 = rowMaxX[static_cast<size_t>(ry)];
        if (rx0 > rx1) {
            continue;
        }
        uint8_t* covRow = coverage.data() + static_cast<size_t>(ry) * static_cast<size_t>(bw);
        uint8_t* dstRow = pixels + static_cast<size_t>(by0 + ry) * static_cast<size_t>(width) * 4U;
        for (int rx = rx0; rx <= rx1; ++rx) {
            const uint8_t q = covRow[rx];
            if (q == 0) {
                continue;
            }
            covRow[rx] = 0;
            uint8_t* p = dstRow + static_cast<size_t>(bx0 + rx) * 4U;
            if (q == 255 && strokeAlpha == 255U) {
                std::memcpy(p, &opaqueColor, sizeof(opaqueColor));
            } else {
                const uint32_t a = strokeAlpha == 255U
                    ? static_cast<uint32_t>(q)
                    : static_cast<uint32_t>(Div255Round(static_cast<uint32_t>(q) * strokeAlpha));
                BlendBgraPixelByte(p, stroke.color.r, stroke.color.g, stroke.color.b, a);
            }
        }
    }

    if (coverage.capacity() > 4U * 1024U * 1024U) {
        std::vector<uint8_t>().swap(coverage);
    }
}

// Renders a solid blackout/color block or true irreversible mosaic pixelation.
inline void RasterizeRedactBox(uint8_t* pixels, int width, int height, const RedactBox& box) noexcept {
    if (pixels == nullptr || width <= 0 || height <= 0) {
        return;
    }
    const RectI r = ClampRectToBounds(box.rect, RectI{0, 0, width, height});
    if (r.Empty()) {
        return;
    }

    if (box.style == RedactStyle::Solid) {
        const uint32_t packed = static_cast<uint32_t>(box.color.b) |
            (static_cast<uint32_t>(box.color.g) << 8U) |
            (static_cast<uint32_t>(box.color.r) << 16U) |
            0xFF000000U;
        const int span = r.Width();
        for (int y = r.top; y < r.bottom; ++y) {
            uint8_t* row = pixels + (static_cast<size_t>(y) * static_cast<size_t>(width) +
                static_cast<size_t>(r.left)) * 4U;
            for (int x = 0; x < span; ++x) {
                std::memcpy(row + static_cast<size_t>(x) * 4U, &packed, sizeof(packed));
            }
        }
        return;
    }

    // Irreversible block-averaged mosaic pixelation with fixed-point reciprocal.
    const int block = std::max(4, box.blockSize);
    for (int by = r.top; by < r.bottom; by += block) {
        const int yEnd = std::min(r.bottom, by + block);
        const uint32_t bhCount = static_cast<uint32_t>(yEnd - by);
        for (int bx = r.left; bx < r.right; bx += block) {
            const int xEnd = std::min(r.right, bx + block);
            const int bwSpan = xEnd - bx;
            const uint32_t count = bhCount * static_cast<uint32_t>(bwSpan);
            if (count == 0U) {
                continue;
            }
            uint32_t sumB = 0;
            uint32_t sumG = 0;
            uint32_t sumR = 0;
            for (int y = by; y < yEnd; ++y) {
                const uint8_t* row = pixels + (static_cast<size_t>(y) * static_cast<size_t>(width) +
                    static_cast<size_t>(bx)) * 4U;
                for (int x = 0; x < bwSpan; ++x) {
                    const uint8_t* p = row + static_cast<size_t>(x) * 4U;
                    sumB += p[0];
                    sumG += p[1];
                    sumR += p[2];
                }
            }
            const uint64_t recip = ((1ULL << 32U) + static_cast<uint64_t>(count) - 1ULL) /
                static_cast<uint64_t>(count);
            const uint32_t avgB = static_cast<uint32_t>((static_cast<uint64_t>(sumB) * recip) >> 32U);
            const uint32_t avgG = static_cast<uint32_t>((static_cast<uint64_t>(sumG) * recip) >> 32U);
            const uint32_t avgR = static_cast<uint32_t>((static_cast<uint64_t>(sumR) * recip) >> 32U);
            const uint32_t packed = avgB | (avgG << 8U) | (avgR << 16U) | 0xFF000000U;
            for (int y = by; y < yEnd; ++y) {
                uint8_t* row = pixels + (static_cast<size_t>(y) * static_cast<size_t>(width) +
                    static_cast<size_t>(bx)) * 4U;
                for (int x = 0; x < bwSpan; ++x) {
                    std::memcpy(row + static_cast<size_t>(x) * 4U, &packed, sizeof(packed));
                }
            }
        }
    }
}

// Composites all active committed operations plus any in-progress stroke/redact
// onto a copy of `basePixels` at full native image resolution.
[[nodiscard]] inline std::vector<uint8_t> RenderAnnotatedImage(
    const std::vector<uint8_t>& basePixels, int width, int height,
    const AnnotationDocument& doc, bool includeInProgress = true) {
    const size_t expected = static_cast<size_t>(std::max(0, width)) *
        static_cast<size_t>(std::max(0, height)) * 4U;
    if (width <= 0 || height <= 0 || basePixels.size() < expected) {
        return {};
    }
    std::vector<uint8_t> out(basePixels.begin(), basePixels.begin() + static_cast<std::ptrdiff_t>(expected));
    const auto& ops = doc.Ops();
    const size_t count = std::min(doc.ActiveCount(), ops.size());
    for (size_t i = 0; i < count; ++i) {
        const AnnotationOp& op = ops[i];
        if (op.tool == AnnotationTool::Pencil) {
            RasterizePencilStroke(out.data(), width, height, op.stroke);
        } else {
            RasterizeRedactBox(out.data(), width, height, op.redact);
        }
    }
    if (includeInProgress) {
        if (const PencilStroke* activeStroke = doc.ActiveStroke()) {
            RasterizePencilStroke(out.data(), width, height, *activeStroke);
        }
        if (const RedactBox* activeRedact = doc.ActiveRedact()) {
            RasterizeRedactBox(out.data(), width, height, *activeRedact);
        }
    }
    return out;
}

// High-quality BGRA scaler: separable horizontal-then-vertical area box filter
// with boundary-row reuse and exact fixed-point reciprocal division when
// downscaling (keeps UI text razor-sharp at L1 streaming speed), and bilinear
// interpolation when upscaling.
inline void ScaleBgra(const uint8_t* src, int srcW, int srcH,
    uint8_t* dst, int dstW, int dstH) noexcept {
    if (src == nullptr || dst == nullptr || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
        return;
    }
    if (srcW == dstW && srcH == dstH) {
        std::memcpy(dst, src, static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4U);
        return;
    }
    if (dstW <= srcW && dstH <= srcH) {
        const float scaleX = static_cast<float>(srcW) / static_cast<float>(dstW);
        const float scaleY = static_cast<float>(srcH) / static_cast<float>(dstH);

        thread_local std::vector<int> x0Lut;
        thread_local std::vector<int> x1Lut;
        thread_local std::vector<uint16_t> vStrip16;
        thread_local std::vector<uint32_t> vStrip32;
        const size_t dstWu = static_cast<size_t>(dstW);
        const size_t srcWu = static_cast<size_t>(srcW);
        if (x0Lut.size() < dstWu) {
            x0Lut.resize(dstWu);
            x1Lut.resize(dstWu);
        }
        for (int x = 0; x < dstW; ++x) {
            const int a = std::clamp(static_cast<int>(std::floor(static_cast<float>(x) * scaleX)), 0, srcW - 1);
            const int b = std::clamp(static_cast<int>(std::ceil(static_cast<float>(x + 1) * scaleX)), a + 1, srcW);
            x0Lut[static_cast<size_t>(x)] = a;
            x1Lut[static_cast<size_t>(x)] = b;
        }
        const int* x0p = x0Lut.data();
        const int* x1p = x1Lut.data();
        const size_t srcBytesPerRow = srcWu * 4U;

        // Vertical-first SIMD strip sum: sums [y0, y1) rows across srcW linearly
        // into an L1-resident uint16_t[srcW*4] strip (exact for ySpan <= 255),
        // then reduces horizontally with SIMD + exact fixed-point reciprocal.
        if (vStrip16.size() < srcBytesPerRow) {
            vStrip16.resize(srcBytesPerRow);
        }
        uint16_t* strip16 = vStrip16.data();

        for (int y = 0; y < dstH; ++y) {
            const int y0 = std::clamp(static_cast<int>(std::floor(static_cast<float>(y) * scaleY)), 0, srcH - 1);
            const int y1 = std::clamp(static_cast<int>(std::ceil(static_cast<float>(y + 1) * scaleY)), y0 + 1, srcH);
            const int ySpan = y1 - y0;

            const int baseXSpan = std::max(1, x1p[0] - x0p[0] - 1);
            uint64_t recipLut[4]{};
            for (int k = 0; k < 4; ++k) {
                const uint64_t cnt = static_cast<uint64_t>(ySpan) * static_cast<uint64_t>(baseXSpan + k);
                recipLut[k] = cnt <= 1ULL ? (1ULL << 32U) : (((1ULL << 32U) + cnt - 1ULL) / cnt);
            }

            if (ySpan <= 255) {
                // Step A: Vertical SIMD sum in up-to-4-row register batches.
                const uint8_t* r0 = src + static_cast<size_t>(y0) * srcBytesPerRow;
                int sy = y0;
                const int firstBatch = std::min(4, ySpan);
                {
                    const uint8_t* r1 = firstBatch > 1 ? r0 + srcBytesPerRow : nullptr;
                    const uint8_t* r2 = firstBatch > 2 ? r0 + srcBytesPerRow * 2U : nullptr;
                    const uint8_t* r3 = firstBatch > 3 ? r0 + srcBytesPerRow * 3U : nullptr;
                    size_t i = 0;
#if defined(SCREENSHOT_SIMD_NEON)
                    for (; i + 16U <= srcBytesPerRow; i += 16U) {
                        const uint8x16_t a0 = vld1q_u8(r0 + i);
                        uint16x8_t lo = vmovl_u8(vget_low_u8(a0));
                        uint16x8_t hi = vmovl_u8(vget_high_u8(a0));
                        if (r1 != nullptr) {
                            const uint8x16_t a1 = vld1q_u8(r1 + i);
                            lo = vaddw_u8(lo, vget_low_u8(a1));
                            hi = vaddw_u8(hi, vget_high_u8(a1));
                        }
                        if (r2 != nullptr) {
                            const uint8x16_t a2 = vld1q_u8(r2 + i);
                            lo = vaddw_u8(lo, vget_low_u8(a2));
                            hi = vaddw_u8(hi, vget_high_u8(a2));
                        }
                        if (r3 != nullptr) {
                            const uint8x16_t a3 = vld1q_u8(r3 + i);
                            lo = vaddw_u8(lo, vget_low_u8(a3));
                            hi = vaddw_u8(hi, vget_high_u8(a3));
                        }
                        vst1q_u16(strip16 + i, lo);
                        vst1q_u16(strip16 + i + 8U, hi);
                    }
#elif defined(SCREENSHOT_SIMD_SSE2)
                    const __m128i zero = _mm_setzero_si128();
                    for (; i + 16U <= srcBytesPerRow; i += 16U) {
                        const __m128i a0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r0 + i));
                        __m128i lo = _mm_unpacklo_epi8(a0, zero);
                        __m128i hi = _mm_unpackhi_epi8(a0, zero);
                        if (r1 != nullptr) {
                            const __m128i a1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r1 + i));
                            lo = _mm_add_epi16(lo, _mm_unpacklo_epi8(a1, zero));
                            hi = _mm_add_epi16(hi, _mm_unpackhi_epi8(a1, zero));
                        }
                        if (r2 != nullptr) {
                            const __m128i a2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r2 + i));
                            lo = _mm_add_epi16(lo, _mm_unpacklo_epi8(a2, zero));
                            hi = _mm_add_epi16(hi, _mm_unpackhi_epi8(a2, zero));
                        }
                        if (r3 != nullptr) {
                            const __m128i a3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r3 + i));
                            lo = _mm_add_epi16(lo, _mm_unpacklo_epi8(a3, zero));
                            hi = _mm_add_epi16(hi, _mm_unpackhi_epi8(a3, zero));
                        }
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(strip16 + i), lo);
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(strip16 + i + 8U), hi);
                    }
#endif
                    for (; i < srcBytesPerRow; ++i) {
                        uint16_t s = r0[i];
                        if (r1 != nullptr) s = static_cast<uint16_t>(s + r1[i]);
                        if (r2 != nullptr) s = static_cast<uint16_t>(s + r2[i]);
                        if (r3 != nullptr) s = static_cast<uint16_t>(s + r3[i]);
                        strip16[i] = s;
                    }
                    sy += firstBatch;
                }

                while (sy < y1) {
                    const int batch = std::min(4, y1 - sy);
                    const uint8_t* b0 = src + static_cast<size_t>(sy) * srcBytesPerRow;
                    const uint8_t* b1 = batch > 1 ? b0 + srcBytesPerRow : nullptr;
                    const uint8_t* b2 = batch > 2 ? b0 + srcBytesPerRow * 2U : nullptr;
                    const uint8_t* b3 = batch > 3 ? b0 + srcBytesPerRow * 3U : nullptr;
                    size_t i = 0;
#if defined(SCREENSHOT_SIMD_NEON)
                    for (; i + 16U <= srcBytesPerRow; i += 16U) {
                        uint16x8_t lo = vld1q_u16(strip16 + i);
                        uint16x8_t hi = vld1q_u16(strip16 + i + 8U);
                        const uint8x16_t a0 = vld1q_u8(b0 + i);
                        lo = vaddw_u8(lo, vget_low_u8(a0));
                        hi = vaddw_u8(hi, vget_high_u8(a0));
                        if (b1 != nullptr) {
                            const uint8x16_t a1 = vld1q_u8(b1 + i);
                            lo = vaddw_u8(lo, vget_low_u8(a1));
                            hi = vaddw_u8(hi, vget_high_u8(a1));
                        }
                        if (b2 != nullptr) {
                            const uint8x16_t a2 = vld1q_u8(b2 + i);
                            lo = vaddw_u8(lo, vget_low_u8(a2));
                            hi = vaddw_u8(hi, vget_high_u8(a2));
                        }
                        if (b3 != nullptr) {
                            const uint8x16_t a3 = vld1q_u8(b3 + i);
                            lo = vaddw_u8(lo, vget_low_u8(a3));
                            hi = vaddw_u8(hi, vget_high_u8(a3));
                        }
                        vst1q_u16(strip16 + i, lo);
                        vst1q_u16(strip16 + i + 8U, hi);
                    }
#elif defined(SCREENSHOT_SIMD_SSE2)
                    const __m128i zero = _mm_setzero_si128();
                    for (; i + 16U <= srcBytesPerRow; i += 16U) {
                        __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(strip16 + i));
                        __m128i hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(strip16 + i + 8U));
                        const __m128i a0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b0 + i));
                        lo = _mm_add_epi16(lo, _mm_unpacklo_epi8(a0, zero));
                        hi = _mm_add_epi16(hi, _mm_unpackhi_epi8(a0, zero));
                        if (b1 != nullptr) {
                            const __m128i a1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b1 + i));
                            lo = _mm_add_epi16(lo, _mm_unpacklo_epi8(a1, zero));
                            hi = _mm_add_epi16(hi, _mm_unpackhi_epi8(a1, zero));
                        }
                        if (b2 != nullptr) {
                            const __m128i a2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b2 + i));
                            lo = _mm_add_epi16(lo, _mm_unpacklo_epi8(a2, zero));
                            hi = _mm_add_epi16(hi, _mm_unpackhi_epi8(a2, zero));
                        }
                        if (b3 != nullptr) {
                            const __m128i a3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b3 + i));
                            lo = _mm_add_epi16(lo, _mm_unpacklo_epi8(a3, zero));
                            hi = _mm_add_epi16(hi, _mm_unpackhi_epi8(a3, zero));
                        }
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(strip16 + i), lo);
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(strip16 + i + 8U), hi);
                    }
#endif
                    for (; i < srcBytesPerRow; ++i) {
                        uint16_t s = static_cast<uint16_t>(strip16[i] + b0[i]);
                        if (b1 != nullptr) s = static_cast<uint16_t>(s + b1[i]);
                        if (b2 != nullptr) s = static_cast<uint16_t>(s + b2[i]);
                        if (b3 != nullptr) s = static_cast<uint16_t>(s + b3[i]);
                        strip16[i] = s;
                    }
                    sy += batch;
                }

                // Step B: Horizontal SIMD reduction from L1 strip16 -> dst row.
                uint8_t* dRow = dst + static_cast<size_t>(y) * dstWu * 4U;
                for (int x = 0; x < dstW; ++x) {
                    const int sx0 = x0p[x];
                    const int sx1 = x1p[x];
                    const int xSpan = sx1 - sx0;
                    const uint16_t* sp = strip16 + static_cast<size_t>(sx0) * 4U;
                    uint32_t sb = 0;
                    uint32_t sg = 0;
                    uint32_t sr = 0;
#if defined(SCREENSHOT_SIMD_NEON)
                    uint32x4_t vSum = vdupq_n_u32(0);
                    int k = 0;
                    for (; k + 2 <= xSpan; k += 2) {
                        const uint16x8_t pair = vld1q_u16(sp + static_cast<size_t>(k) * 4U);
                        vSum = vaddw_u16(vSum, vget_low_u16(pair));
                        vSum = vaddw_u16(vSum, vget_high_u16(pair));
                    }
                    for (; k < xSpan; ++k) {
                        vSum = vaddw_u16(vSum, vld1_u16(sp + static_cast<size_t>(k) * 4U));
                    }
                    sb = vgetq_lane_u32(vSum, 0);
                    sg = vgetq_lane_u32(vSum, 1);
                    sr = vgetq_lane_u32(vSum, 2);
#elif defined(SCREENSHOT_SIMD_SSE2)
                    const __m128i zero = _mm_setzero_si128();
                    __m128i vSum = zero;
                    int k = 0;
                    for (; k + 2 <= xSpan; k += 2) {
                        const __m128i pair = _mm_loadu_si128(
                            reinterpret_cast<const __m128i*>(sp + static_cast<size_t>(k) * 4U));
                        vSum = _mm_add_epi32(vSum, _mm_unpacklo_epi16(pair, zero));
                        vSum = _mm_add_epi32(vSum, _mm_unpackhi_epi16(pair, zero));
                    }
                    alignas(16) uint32_t lanes[4];
                    _mm_store_si128(reinterpret_cast<__m128i*>(lanes), vSum);
                    sb = lanes[0];
                    sg = lanes[1];
                    sr = lanes[2];
                    for (; k < xSpan; ++k) {
                        const uint16_t* p = sp + static_cast<size_t>(k) * 4U;
                        sb += p[0];
                        sg += p[1];
                        sr += p[2];
                    }
#else
                    for (int k = 0; k < xSpan; ++k) {
                        const uint16_t* p = sp + static_cast<size_t>(k) * 4U;
                        sb += p[0];
                        sg += p[1];
                        sr += p[2];
                    }
#endif
                    const int lutIdx = xSpan - baseXSpan;
                    const uint64_t recip = (lutIdx >= 0 && lutIdx < 4)
                        ? recipLut[lutIdx]
                        : (((1ULL << 32U) + static_cast<uint64_t>(ySpan) * static_cast<uint64_t>(xSpan) - 1ULL) /
                              (static_cast<uint64_t>(ySpan) * static_cast<uint64_t>(xSpan)));
                    const uint32_t b = static_cast<uint32_t>((static_cast<uint64_t>(sb) * recip) >> 32U);
                    const uint32_t g = static_cast<uint32_t>((static_cast<uint64_t>(sg) * recip) >> 32U);
                    const uint32_t r = static_cast<uint32_t>((static_cast<uint64_t>(sr) * recip) >> 32U);
                    const uint32_t packed = b | (g << 8U) | (r << 16U) | 0xFF000000U;
                    std::memcpy(dRow + static_cast<size_t>(x) * 4U, &packed, sizeof(packed));
                }
            } else {
                // Rare extreme downscale (ySpan > 255): 32-bit vertical strip fallback.
                if (vStrip32.size() < srcBytesPerRow) {
                    vStrip32.resize(srcBytesPerRow);
                }
                std::memset(vStrip32.data(), 0, srcBytesPerRow * sizeof(uint32_t));
                for (int sy = y0; sy < y1; ++sy) {
                    const uint8_t* sRow = src + static_cast<size_t>(sy) * srcBytesPerRow;
                    for (size_t i = 0; i < srcBytesPerRow; ++i) {
                        vStrip32[i] += sRow[i];
                    }
                }
                uint8_t* dRow = dst + static_cast<size_t>(y) * dstWu * 4U;
                for (int x = 0; x < dstW; ++x) {
                    const int sx0 = x0p[x];
                    const int sx1 = x1p[x];
                    uint32_t sb = 0;
                    uint32_t sg = 0;
                    uint32_t sr = 0;
                    for (int sx = sx0; sx < sx1; ++sx) {
                        const uint32_t* p = vStrip32.data() + static_cast<size_t>(sx) * 4U;
                        sb += p[0];
                        sg += p[1];
                        sr += p[2];
                    }
                    const uint32_t cnt = static_cast<uint32_t>(ySpan) * static_cast<uint32_t>(sx1 - sx0);
                    const uint32_t packed = (sb / cnt) | ((sg / cnt) << 8U) | ((sr / cnt) << 16U) | 0xFF000000U;
                    std::memcpy(dRow + static_cast<size_t>(x) * 4U, &packed, sizeof(packed));
                }
            }
        }
        return;
    }

    // Bilinear scaling when upscaling in either axis.
    const float scaleX = static_cast<float>(srcW) / static_cast<float>(dstW);
    const float scaleY = static_cast<float>(srcH) / static_cast<float>(dstH);
    for (int y = 0; y < dstH; ++y) {
        const float fy = std::clamp((static_cast<float>(y) + 0.5F) * scaleY - 0.5F, 0.0F,
            static_cast<float>(srcH - 1));
        const int y0 = static_cast<int>(std::floor(fy));
        const int y1 = std::min(srcH - 1, y0 + 1);
        const float ty = fy - static_cast<float>(y0);
        const uint8_t* row0 = src + static_cast<size_t>(y0) * static_cast<size_t>(srcW) * 4U;
        const uint8_t* row1 = src + static_cast<size_t>(y1) * static_cast<size_t>(srcW) * 4U;
        uint8_t* dRow = dst + static_cast<size_t>(y) * static_cast<size_t>(dstW) * 4U;
        for (int x = 0; x < dstW; ++x) {
            const float fx = std::clamp((static_cast<float>(x) + 0.5F) * scaleX - 0.5F, 0.0F,
                static_cast<float>(srcW - 1));
            const int x0 = static_cast<int>(std::floor(fx));
            const int x1 = std::min(srcW - 1, x0 + 1);
            const float tx = fx - static_cast<float>(x0);
            const uint8_t* p00 = row0 + static_cast<size_t>(x0) * 4U;
            const uint8_t* p10 = row0 + static_cast<size_t>(x1) * 4U;
            const uint8_t* p01 = row1 + static_cast<size_t>(x0) * 4U;
            const uint8_t* p11 = row1 + static_cast<size_t>(x1) * 4U;
            uint8_t* dp = dRow + static_cast<size_t>(x) * 4U;
            for (int c = 0; c < 3; ++c) {
                const float top = static_cast<float>(p00[c]) * (1.0F - tx) + static_cast<float>(p10[c]) * tx;
                const float bot = static_cast<float>(p01[c]) * (1.0F - tx) + static_cast<float>(p11[c]) * tx;
                dp[c] = static_cast<uint8_t>(std::lround(top * (1.0F - ty) + bot * ty));
            }
            dp[3] = 255;
        }
    }
}

// Signed distance from point (px, py) to rounded rectangle `rect` with corner `radius`.
[[nodiscard]] inline float RoundedRectSdf(
    float px, float py, RectI rect, float radius) noexcept {
    const float halfW = 0.5F * static_cast<float>(rect.Width());
    const float halfH = 0.5F * static_cast<float>(rect.Height());
    const float r = std::clamp(radius, 0.0F, std::min(halfW, halfH));
    const float cx = static_cast<float>(rect.left) + halfW;
    const float cy = static_cast<float>(rect.top) + halfH;
    const float qx = std::fabs(px - cx) - (halfW - r);
    const float qy = std::fabs(py - cy) - (halfH - r);
    const float outside = std::hypot(std::max(qx, 0.0F), std::max(qy, 0.0F));
    const float inside = std::min(std::max(qx, qy), 0.0F);
    return outside + inside - r;
}

inline void FillRoundedRectBgra(uint8_t* pixels, int width, int height,
    RectI rect, float radius, ColorRgba color, bool premultiplied = false) noexcept {
    if (pixels == nullptr || width <= 0 || height <= 0 || rect.Empty() || color.a == 0) {
        return;
    }
    const float baseAlpha = static_cast<float>(color.a) / 255.0F;
    auto blendSpan = [&](int y, int xBegin, int xEnd) noexcept {
        if (xBegin >= xEnd) {
            return;
        }
        uint8_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(width) * 4U;
        if (premultiplied) {
            for (int x = xBegin; x < xEnd; ++x) {
                BlendPremulPixel(row + static_cast<size_t>(x) * 4U, color.r, color.g, color.b, baseAlpha);
            }
        } else {
            BlendOpaqueSpanBgra(row + static_cast<size_t>(xBegin) * 4U, xEnd - xBegin, color);
        }
    };

    const float halfW = 0.5F * static_cast<float>(rect.Width());
    const float halfH = 0.5F * static_cast<float>(rect.Height());
    const float r = std::clamp(radius, 0.0F, std::min(halfW, halfH));
    const int rx0 = std::max(0, rect.left);
    const int ry0 = std::max(0, rect.top);
    const int rx1 = std::min(width, rect.right);
    const int ry1 = std::min(height, rect.bottom);
    if (rx0 >= rx1 || ry0 >= ry1) {
        return;
    }

    // Fast path for sharp rectangles (radius == 0): zero SDF / hypot calls.
    if (r <= 0.001F) {
        for (int y = ry0; y < ry1; ++y) {
            blendSpan(y, rx0, rx1);
        }
        return;
    }

    // Rounded rectangle: only evaluate SDF in the 4 corner squares; interior &
    // straight spans have exact coverage == 1.0.
    const int corner = static_cast<int>(std::ceil(r));
    const int midY0 = std::clamp(rect.top + corner, ry0, ry1);
    const int midY1 = std::clamp(rect.bottom - corner, midY0, ry1);
    const int midX0 = std::clamp(rect.left + corner, rx0, rx1);
    const int midX1 = std::clamp(rect.right - corner, midX0, rx1);

    auto paintSdfSpan = [&](int y, int xBegin, int xEnd) noexcept {
        if (xBegin >= xEnd) {
            return;
        }
        const float py = static_cast<float>(y) + 0.5F;
        uint8_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(width) * 4U;
        for (int x = xBegin; x < xEnd; ++x) {
            const float px = static_cast<float>(x) + 0.5F;
            const float sdf = RoundedRectSdf(px, py, rect, r);
            const float cov = std::clamp(0.5F - sdf, 0.0F, 1.0F);
            if (cov > 0.001F) {
                if (premultiplied) {
                    BlendPremulPixel(row + static_cast<size_t>(x) * 4U,
                        color.r, color.g, color.b, cov * baseAlpha);
                } else {
                    BlendBgraPixel(row + static_cast<size_t>(x) * 4U,
                        color.r, color.g, color.b, cov * baseAlpha);
                }
            }
        }
    };

    for (int y = ry0; y < midY0; ++y) {
        paintSdfSpan(y, rx0, midX0);
        blendSpan(y, midX0, midX1);
        paintSdfSpan(y, midX1, rx1);
    }
    for (int y = midY0; y < midY1; ++y) {
        blendSpan(y, rx0, rx1);
    }
    for (int y = midY1; y < ry1; ++y) {
        paintSdfSpan(y, rx0, midX0);
        blendSpan(y, midX0, midX1);
        paintSdfSpan(y, midX1, rx1);
    }
}

inline void StrokeRoundedRectBgra(uint8_t* pixels, int width, int height,
    RectI rect, float radius, float thickness, ColorRgba color, bool premultiplied = false) noexcept {
    if (pixels == nullptr || width <= 0 || height <= 0 || rect.Empty() ||
        thickness <= 0.0F || color.a == 0) {
        return;
    }
    const float baseAlpha = static_cast<float>(color.a) / 255.0F;
    const float halfW = 0.5F * static_cast<float>(rect.Width());
    const float halfH = 0.5F * static_cast<float>(rect.Height());
    const float r = std::clamp(radius, 0.0F, std::min(halfW, halfH));

    // Exact 1px sharp rectangle border fast path (bit-identical to SDF stroke).
    if (r <= 0.001F && std::fabs(thickness - 1.0F) < 0.001F) {
        auto plot = [&](int x, int y) noexcept {
            uint8_t* p = pixels + (static_cast<size_t>(y) * static_cast<size_t>(width) +
                static_cast<size_t>(x)) * 4U;
            if (premultiplied) {
                BlendPremulPixel(p, color.r, color.g, color.b, baseAlpha);
            } else {
                BlendBgraPixel(p, color.r, color.g, color.b, baseAlpha);
            }
        };
        const int x0 = std::max(0, rect.left);
        const int x1 = std::min(width, rect.right);
        const int y0 = std::max(0, rect.top);
        const int y1 = std::min(height, rect.bottom);
        if (x0 >= x1 || y0 >= y1) {
            return;
        }
        if (rect.top >= 0 && rect.top < height) {
            for (int x = x0; x < x1; ++x) {
                plot(x, rect.top);
            }
        }
        if (rect.bottom - 1 > rect.top && rect.bottom - 1 >= 0 && rect.bottom - 1 < height) {
            for (int x = x0; x < x1; ++x) {
                plot(x, rect.bottom - 1);
            }
        }
        const int sideY0 = std::max(y0, rect.top + 1);
        const int sideY1 = std::min(y1, rect.bottom - 1);
        if (rect.left >= 0 && rect.left < width) {
            for (int y = sideY0; y < sideY1; ++y) {
                plot(rect.left, y);
            }
        }
        if (rect.right - 1 > rect.left && rect.right - 1 >= 0 && rect.right - 1 < width) {
            for (int y = sideY0; y < sideY1; ++y) {
                plot(rect.right - 1, y);
            }
        }
        return;
    }

    // General rounded/thick stroke: skip interior pixels completely (evaluate
    // only the outer perimeter bands of width `band`).
    const int pad = static_cast<int>(std::ceil(thickness)) + 1;
    const int x0 = std::max(0, rect.left - pad);
    const int y0 = std::max(0, rect.top - pad);
    const int x1 = std::min(width, rect.right + pad);
    const int y1 = std::min(height, rect.bottom + pad);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    const int band = static_cast<int>(std::ceil(std::max(r, thickness))) + 2;
    const int topBandEnd = std::clamp(rect.top + band, y0, y1);
    const int botBandStart = std::clamp(rect.bottom - band, topBandEnd, y1);
    const int leftBandEnd = std::clamp(rect.left + band, x0, x1);
    const int rightBandStart = std::clamp(rect.right - band, leftBandEnd, x1);
    const float halfT = thickness * 0.5F;

    auto paintStrokeSpan = [&](int y, int sx0, int sx1) noexcept {
        if (sx0 >= sx1) {
            return;
        }
        const float py = static_cast<float>(y) + 0.5F;
        uint8_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(width) * 4U;
        for (int x = sx0; x < sx1; ++x) {
            const float px = static_cast<float>(x) + 0.5F;
            const float sdf = RoundedRectSdf(px, py, rect, r);
            const float dist = std::fabs(sdf + halfT) - halfT;
            const float cov = std::clamp(0.5F - dist, 0.0F, 1.0F);
            if (cov > 0.001F) {
                if (premultiplied) {
                    BlendPremulPixel(row + static_cast<size_t>(x) * 4U,
                        color.r, color.g, color.b, cov * baseAlpha);
                } else {
                    BlendBgraPixel(row + static_cast<size_t>(x) * 4U,
                        color.r, color.g, color.b, cov * baseAlpha);
                }
            }
        }
    };

    for (int y = y0; y < topBandEnd; ++y) {
        paintStrokeSpan(y, x0, x1);
    }
    for (int y = topBandEnd; y < botBandStart; ++y) {
        paintStrokeSpan(y, x0, leftBandEnd);
        paintStrokeSpan(y, rightBandStart, x1);
    }
    for (int y = botBandStart; y < y1; ++y) {
        paintStrokeSpan(y, x0, x1);
    }
}

inline void FillCircleBgra(uint8_t* pixels, int width, int height,
    float cx, float cy, float radius, ColorRgba color, bool premultiplied = false) noexcept {
    if (pixels == nullptr || width <= 0 || height <= 0 || radius <= 0.0F || color.a == 0) {
        return;
    }
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - radius - 1.5F)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - radius - 1.5F)));
    const int x1 = std::min(width - 1, static_cast<int>(std::ceil(cx + radius + 1.5F)));
    const int y1 = std::min(height - 1, static_cast<int>(std::ceil(cy + radius + 1.5F)));
    const float outerR = radius + 0.5F;
    const float outerRSq = outerR * outerR;
    const float innerR = std::max(0.0F, radius - 0.5F);
    const float innerRSq = innerR * innerR;
    const float baseAlpha = static_cast<float>(color.a) / 255.0F;
    for (int y = y0; y <= y1; ++y) {
        const float dy = static_cast<float>(y) + 0.5F - cy;
        const float dySq = dy * dy;
        if (dySq >= outerRSq) {
            continue;
        }
        uint8_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(width) * 4U;
        for (int x = x0; x <= x1; ++x) {
            const float dx = static_cast<float>(x) + 0.5F - cx;
            const float distSq = dx * dx + dySq;
            if (distSq >= outerRSq) {
                continue;
            }
            const float cov = distSq <= innerRSq ? 1.0F : (outerR - std::sqrt(distSq));
            if (cov > 0.001F) {
                if (premultiplied) {
                    BlendPremulPixel(row + static_cast<size_t>(x) * 4U,
                        color.r, color.g, color.b, cov * baseAlpha);
                } else {
                    BlendBgraPixel(row + static_cast<size_t>(x) * 4U,
                        color.r, color.g, color.b, cov * baseAlpha);
                }
            }
        }
    }
}

inline void StrokeCircleBgra(uint8_t* pixels, int width, int height,
    float cx, float cy, float radius, float thickness, ColorRgba color,
    bool premultiplied = false) noexcept {
    if (pixels == nullptr || width <= 0 || height <= 0 || radius <= 0.0F ||
        thickness <= 0.0F || color.a == 0) {
        return;
    }
    const float halfT = thickness * 0.5F;
    const float outerLim = radius + halfT + 0.5F;
    const float outerLimSq = outerLim * outerLim;
    const float innerLim = std::max(0.0F, radius - halfT - 0.5F);
    const float innerLimSq = innerLim * innerLim;
    const float outer = outerLim + 1.0F;
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - outer)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - outer)));
    const int x1 = std::min(width - 1, static_cast<int>(std::ceil(cx + outer)));
    const int y1 = std::min(height - 1, static_cast<int>(std::ceil(cy + outer)));
    const float baseAlpha = static_cast<float>(color.a) / 255.0F;
    for (int y = y0; y <= y1; ++y) {
        const float dy = static_cast<float>(y) + 0.5F - cy;
        const float dySq = dy * dy;
        if (dySq >= outerLimSq) {
            continue;
        }
        uint8_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(width) * 4U;
        for (int x = x0; x <= x1; ++x) {
            const float dx = static_cast<float>(x) + 0.5F - cx;
            const float distSq = dx * dx + dySq;
            if (distSq >= outerLimSq || distSq <= innerLimSq) {
                continue;
            }
            const float dist = std::fabs(std::sqrt(distSq) - radius) - halfT;
            const float cov = std::clamp(0.5F - dist, 0.0F, 1.0F);
            if (cov > 0.001F) {
                if (premultiplied) {
                    BlendPremulPixel(row + static_cast<size_t>(x) * 4U,
                        color.r, color.g, color.b, cov * baseAlpha);
                } else {
                    BlendBgraPixel(row + static_cast<size_t>(x) * 4U,
                        color.r, color.g, color.b, cov * baseAlpha);
                }
            }
        }
    }
}

// Blits an opaque BGRA image into `dstRect` of a premultiplied-BGRA layered
// window with crisp anti-aliased rounded corners (SDF evaluated only in the 4 corners).
inline void BlitRoundedBgraPremul(uint8_t* dst, int dstW, int dstH,
    RectI dstRect, float radius, const uint8_t* src, int srcW, int srcH) noexcept {
    if (dst == nullptr || src == nullptr || dstW <= 0 || dstH <= 0 ||
        srcW <= 0 || srcH <= 0 || dstRect.Width() != srcW || dstRect.Height() != srcH) {
        return;
    }
    const int corner = static_cast<int>(std::ceil(std::max(0.0F, radius)));
    const int midStart = std::min(srcW, corner);
    const int midEnd = std::max(midStart, srcW - corner);
    for (int ty = 0; ty < srcH; ++ty) {
        const int y = dstRect.top + ty;
        if (y < 0 || y >= dstH) {
            continue;
        }
        const uint8_t* srcRow = src + static_cast<size_t>(ty) * static_cast<size_t>(srcW) * 4U;
        uint8_t* dstRow = dst + static_cast<size_t>(y) * static_cast<size_t>(dstW) * 4U;
        const bool inVertCorner = corner > 0 && (ty < corner || ty >= srcH - corner);
        if (!inVertCorner) {
            const int x0 = std::max(0, dstRect.left);
            const int x1 = std::min(dstW, dstRect.right);
            if (x1 > x0) {
                std::memcpy(dstRow + static_cast<size_t>(x0) * 4U,
                    srcRow + static_cast<size_t>(x0 - dstRect.left) * 4U,
                    static_cast<size_t>(x1 - x0) * 4U);
            }
            continue;
        }
        const float py = static_cast<float>(y) + 0.5F;
        auto blendCornerRange = [&](int tx0, int tx1) noexcept {
            for (int tx = tx0; tx < tx1; ++tx) {
                const int x = dstRect.left + tx;
                if (x < 0 || x >= dstW) {
                    continue;
                }
                const float sdf = RoundedRectSdf(static_cast<float>(x) + 0.5F, py, dstRect, radius);
                const float cov = std::clamp(0.5F - sdf, 0.0F, 1.0F);
                if (cov > 0.001F) {
                    const uint8_t* sp = srcRow + static_cast<size_t>(tx) * 4U;
                    BlendPremulPixel(dstRow + static_cast<size_t>(x) * 4U, sp[2], sp[1], sp[0], cov);
                }
            }
        };
        blendCornerRange(0, midStart);
        if (midEnd > midStart) {
            const int x0 = std::max(0, dstRect.left + midStart);
            const int x1 = std::min(dstW, dstRect.left + midEnd);
            if (x1 > x0) {
                std::memcpy(dstRow + static_cast<size_t>(x0) * 4U,
                    srcRow + static_cast<size_t>(x0 - dstRect.left) * 4U,
                    static_cast<size_t>(x1 - x0) * 4U);
            }
        }
        blendCornerRange(midEnd, srcW);
    }
}

// Fast CPU Liquid Glass fallback plate (used only if D3D12 hasn't finished
// initializing yet) matching the dock's shadow margin, squircle, and specular rim.
inline void RenderLiquidGlassFallback(uint8_t* dst, int w, int h,
    RectI panelRect, float panelRadius, int shadowMargin, float scale) noexcept {
    if (dst == nullptr || w <= 0 || h <= 0) {
        return;
    }
    std::memset(dst, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4U);
    const float spread = static_cast<float>(std::max(1, shadowMargin));
    const float shadowOffsetY = 6.0F * scale;
    const int cornerBand = static_cast<int>(std::ceil(panelRadius)) + 1;
    const int innerX0 = panelRect.left + cornerBand;
    const int innerX1 = panelRect.right - cornerBand;
    const int innerY0 = panelRect.top + cornerBand;
    const int innerY1 = panelRect.bottom - cornerBand;
    for (int y = 0; y < h; ++y) {
        const float py = static_cast<float>(y) + 0.5F - shadowOffsetY;
        const bool midRow = y >= innerY0 && y < innerY1;
        uint8_t* row = dst + static_cast<size_t>(y) * static_cast<size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
            if (midRow && x >= innerX0 && x < innerX1) {
                x = innerX1 - 1;
                continue;
            }
            const float d = RoundedRectSdf(static_cast<float>(x) + 0.5F, py, panelRect, panelRadius);
            if (d > 0.0F && d < spread) {
                const float norm = 1.0F - d / spread;
                BlendPremulPixel(row + static_cast<size_t>(x) * 4U, 0, 0, 0,
                    0.26F * norm * norm * norm);
            }
        }
    }
    FillRoundedRectBgra(dst, w, h, panelRect, panelRadius, {34, 36, 42, 224}, true);
    StrokeRoundedRectBgra(dst, w, h, panelRect, panelRadius, std::max(1.0F, scale),
        {255, 255, 255, 92}, true);
}

// Paints a small frosted Liquid Glass pill over an already-populated opaque
// desktop buffer (e.g., the floating macOS capture mode bar on the overlay),
// sampling and blurring `frozenDesktop` behind `pillRect` with vibrancy & rim.
inline void PaintFrostedGlassPillOnDesktop(uint8_t* dst, const uint8_t* frozenDesktop,
    int w, int h, RectI pillRect, float radius, float scale) noexcept {
    if (dst == nullptr || frozenDesktop == nullptr || w <= 0 || h <= 0 || pillRect.Empty()) {
        return;
    }
    const RectI c = ClampRectToBounds(pillRect, RectI{0, 0, w, h});
    if (c.Empty()) {
        return;
    }
    const int blurR = std::clamp(static_cast<int>(std::lround(7.0F * scale)), 4, 14);
    const int padX0 = std::max(0, c.left - blurR);
    const int padY0 = std::max(0, c.top - blurR);
    const int padX1 = std::min(w, c.right + blurR);
    const int padY1 = std::min(h, c.bottom + blurR);
    const int pw = padX1 - padX0;
    const int ph = padY1 - padY0;
    if (pw <= 0 || ph <= 0) {
        return;
    }

    thread_local std::vector<uint8_t> tmpA;
    thread_local std::vector<uint8_t> tmpB;
    const size_t nBytes = static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4U;
    if (tmpA.size() < nBytes) {
        tmpA.resize(nBytes);
        tmpB.resize(nBytes);
    }
    for (int y = 0; y < ph; ++y) {
        std::memcpy(tmpA.data() + static_cast<size_t>(y) * static_cast<size_t>(pw) * 4U,
            frozenDesktop + (static_cast<size_t>(padY0 + y) * static_cast<size_t>(w) +
                static_cast<size_t>(padX0)) * 4U,
            static_cast<size_t>(pw) * 4U);
    }
    // Two-pass separable box blur (approximates Gaussian frost cleanly on a small pill).
    for (int pass = 0; pass < 2; ++pass) {
        // Horizontal: tmpA -> tmpB
        for (int y = 0; y < ph; ++y) {
            const uint8_t* sRow = tmpA.data() + static_cast<size_t>(y) * static_cast<size_t>(pw) * 4U;
            uint8_t* dRow = tmpB.data() + static_cast<size_t>(y) * static_cast<size_t>(pw) * 4U;
            uint32_t sb = 0, sg = 0, sr = 0;
            const int win = blurR * 2 + 1;
            for (int k = -blurR; k <= blurR; ++k) {
                const int sx = std::clamp(k, 0, pw - 1);
                const uint8_t* p = sRow + static_cast<size_t>(sx) * 4U;
                sb += p[0]; sg += p[1]; sr += p[2];
            }
            for (int x = 0; x < pw; ++x) {
                uint8_t* dp = dRow + static_cast<size_t>(x) * 4U;
                dp[0] = static_cast<uint8_t>(sb / static_cast<uint32_t>(win));
                dp[1] = static_cast<uint8_t>(sg / static_cast<uint32_t>(win));
                dp[2] = static_cast<uint8_t>(sr / static_cast<uint32_t>(win));
                dp[3] = 255;
                const int xOut = std::clamp(x - blurR, 0, pw - 1);
                const int xIn = std::clamp(x + blurR + 1, 0, pw - 1);
                const uint8_t* pOut = sRow + static_cast<size_t>(xOut) * 4U;
                const uint8_t* pIn = sRow + static_cast<size_t>(xIn) * 4U;
                sb = sb + pIn[0] - pOut[0];
                sg = sg + pIn[1] - pOut[1];
                sr = sr + pIn[2] - pOut[2];
            }
        }
        // Vertical: tmpB -> tmpA
        const int win = blurR * 2 + 1;
        for (int x = 0; x < pw; ++x) {
            uint32_t sb = 0, sg = 0, sr = 0;
            for (int k = -blurR; k <= blurR; ++k) {
                const int sy = std::clamp(k, 0, ph - 1);
                const uint8_t* p = tmpB.data() + (static_cast<size_t>(sy) * static_cast<size_t>(pw) +
                    static_cast<size_t>(x)) * 4U;
                sb += p[0]; sg += p[1]; sr += p[2];
            }
            for (int y = 0; y < ph; ++y) {
                uint8_t* dp = tmpA.data() + (static_cast<size_t>(y) * static_cast<size_t>(pw) +
                    static_cast<size_t>(x)) * 4U;
                dp[0] = static_cast<uint8_t>(sb / static_cast<uint32_t>(win));
                dp[1] = static_cast<uint8_t>(sg / static_cast<uint32_t>(win));
                dp[2] = static_cast<uint8_t>(sr / static_cast<uint32_t>(win));
                dp[3] = 255;
                const int yOut = std::clamp(y - blurR, 0, ph - 1);
                const int yIn = std::clamp(y + blurR + 1, 0, ph - 1);
                const uint8_t* pOut = tmpB.data() + (static_cast<size_t>(yOut) * static_cast<size_t>(pw) +
                    static_cast<size_t>(x)) * 4U;
                const uint8_t* pIn = tmpB.data() + (static_cast<size_t>(yIn) * static_cast<size_t>(pw) +
                    static_cast<size_t>(x)) * 4U;
                sb = sb + pIn[0] - pOut[0];
                sg = sg + pIn[1] - pOut[1];
                sr = sr + pIn[2] - pOut[2];
            }
        }
    }

    // Apply macOS 26 dark Liquid Glass vibrancy + tone map + diagonal specular rim.
    for (int y = c.top; y < c.bottom; ++y) {
        const float py = static_cast<float>(y) + 0.5F;
        const uint8_t* bRow = tmpA.data() + static_cast<size_t>(y - padY0) * static_cast<size_t>(pw) * 4U;
        uint8_t* dRow = dst + static_cast<size_t>(y) * static_cast<size_t>(w) * 4U;
        for (int x = c.left; x < c.right; ++x) {
            const float px = static_cast<float>(x) + 0.5F;
            const float sdf = RoundedRectSdf(px, py, pillRect, radius);
            const float cov = std::clamp(0.5F - sdf, 0.0F, 1.0F);
            if (cov <= 0.001F) {
                continue;
            }
            const uint8_t* bp = bRow + static_cast<size_t>(x - padX0) * 4U;
            const float bf = static_cast<float>(bp[0]) / 255.0F;
            const float gf = static_cast<float>(bp[1]) / 255.0F;
            const float rf = static_cast<float>(bp[2]) / 255.0F;
            const float luma = 0.2126F * rf + 0.7152F * gf + 0.0722F * bf;
            // Vibrancy (4/3) + macOS dark glass tone map (0.05..0.68) + subtle 6% white veil.
            const float vr = std::clamp(luma + (rf - luma) * 1.333F, 0.0F, 1.0F);
            const float vg = std::clamp(luma + (gf - luma) * 1.333F, 0.0F, 1.0F);
            const float vb = std::clamp(luma + (bf - luma) * 1.333F, 0.0F, 1.0F);
            const float mr = std::clamp((0.05F + 0.58F * vr) * 0.94F + 0.06F, 0.0F, 1.0F);
            const float mg = std::clamp((0.05F + 0.58F * vg) * 0.94F + 0.06F, 0.0F, 1.0F);
            const float mb = std::clamp((0.05F + 0.58F * vb) * 0.94F + 0.06F, 0.0F, 1.0F);
            BlendBgraPixel(dRow + static_cast<size_t>(x) * 4U,
                static_cast<uint8_t>(std::lround(mr * 255.0F)),
                static_cast<uint8_t>(std::lround(mg * 255.0F)),
                static_cast<uint8_t>(std::lround(mb * 255.0F)), cov);
        }
    }
    StrokeRoundedRectBgra(dst, w, h, pillRect, radius, std::max(1.0F, scale),
        {255, 255, 255, 115}, false);
}

}  // namespace screenshot
