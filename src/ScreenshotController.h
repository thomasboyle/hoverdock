#pragma once

// Native Windows screenshot system for Hoverdock:
//  - macOS-style fullscreen selection overlay (area drag, Space-drag move,
//    Shift square lock, Space window capture, floating glass mode bar)
//  - Automatic clipboard copy (lossless PNG + universal 24bpp CF_DIB)
//  - macOS-style floating bottom-right preview thumbnail (non-activating,
//    hover-pausing auto-dismiss, click to annotate)
//  - Lean Liquid Glass markup editor with Pencil, Redact (Solid + Mosaic),
//    UI-suited colour palette, Undo/Redo, Copy, Save, and Done.

#include "ScreenshotModel.h"

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class ScreenshotController {
public:
    // Callback supplied by DockApp to bake the main dock's D3D12 Liquid Glass
    // shader directly into a premultiplied-BGRA buffer for `screenRect`.
    using GlassBakeFn = std::function<bool(const RECT& screenRect, float cornerRadiusPx,
        float dpiScale, HWND excludeWindow, std::vector<uint8_t>& outBgra, bool& outDarkInk)>;

    ScreenshotController() = default;
    ~ScreenshotController();
    ScreenshotController(const ScreenshotController&) = delete;
    ScreenshotController& operator=(const ScreenshotController&) = delete;

    void SetGlassBaker(GlassBakeFn baker) { m_glassBaker = std::move(baker); }

    // Toggles the selection overlay (starts a new capture if idle; cancels if
    // the selection overlay is already open).
    void Toggle(HWND ownerWindow);
    void Shutdown() noexcept;

    [[nodiscard]] bool IsSelectionActive() const noexcept { return m_overlayWindow != nullptr; }
    [[nodiscard]] bool IsPreviewOpen() const noexcept { return m_previewWindow != nullptr; }
    [[nodiscard]] bool IsEditorOpen() const noexcept { return m_editorWindow != nullptr; }
    [[nodiscard]] bool IsAnyUiOpen() const noexcept {
        return IsSelectionActive() || IsPreviewOpen() || IsEditorOpen();
    }

private:
    struct DibSurface {
        HDC dc = nullptr;
        HBITMAP bitmap = nullptr;
        HGDIOBJ previous = nullptr;
        uint8_t* bits = nullptr;
        int width = 0;
        int height = 0;
    };

    struct CachedFont {
        HFONT handle = nullptr;
        int pixelHeight = 0;
        int weight = 0;

        HFONT Get(int px, int w) noexcept;
        void Release() noexcept;
    };

    enum class OverlayScrimKind : uint8_t {
        None,
        Aim,
        Full,
    };

    struct CaptureWindowInfo {
        HWND hwnd = nullptr;
        screenshot::RectI rect{};  // virtual-screen local pixels
        std::wstring title;
    };

    enum class OverlayButton : uint8_t {
        None,
        Area,
        Window,
        FullScreen,
        Close,
    };

    enum class EditorHitKind : uint8_t {
        None,
        Pencil,
        Redact,
        StrokeThin,
        StrokeMedium,
        StrokeThick,
        RedactSolid,
        RedactMosaic,
        Swatch,
        Undo,
        Redo,
        Copy,
        Save,
        Done,
        Close,
    };

    struct EditorHit {
        EditorHitKind kind = EditorHitKind::None;
        screenshot::RectI rect{};
        size_t index = 0;
    };

    // ---- Surface & GDI helpers ----
    static bool EnsureDibSurface(DibSurface& surface, int width, int height) noexcept;
    static void ReleaseDibSurface(DibSurface& surface) noexcept;
    static float ScaleForMonitor(HMONITOR monitor) noexcept;
    static screenshot::RectI MonitorRectForPoint(POINT pt, bool workArea, float* outScale) noexcept;

    // ---- Screen capture & export ----
    bool CaptureVirtualDesktop();
    void EnumerateCaptureWindows();
    [[nodiscard]] const CaptureWindowInfo* FindWindowAtVirtualPoint(int vx, int vy) const noexcept;
    static bool CopyBgraToClipboard(HWND owner, const std::vector<uint8_t>& bgra, int width, int height);
    static bool SaveBgraWithDialog(HWND owner, const std::vector<uint8_t>& bgra, int width, int height);

    // ---- Selection overlay ----
    void OpenOverlay();
    void CloseOverlay() noexcept;
    void CommitCaptureRect(screenshot::RectI virtualLocalRect);
    void PaintOverlay();
    void UpdateOverlayToolbarGeometry(POINT cursorScreen) noexcept;
    [[nodiscard]] OverlayButton HitTestOverlayToolbar(int vx, int vy) const noexcept;
    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleOverlayMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // ---- Floating bottom preview ----
    void OpenPreview(HMONITOR targetMonitor);
    void ClosePreview() noexcept;
    void BeginPreviewDismiss() noexcept;
    void RenderPreviewSurface();
    void PresentPreviewLayered();
    static LRESULT CALLBACK PreviewWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandlePreviewMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // ---- Lean markup editor ----
    void OpenEditor();
    void CloseEditor() noexcept;
    void BakeEditorGlass();
    void RebuildEditorCommittedCache();
    void RebuildEditorToolbarHits();
    [[nodiscard]] EditorHit HitTestEditorToolbar(int x, int y) const noexcept;
    void PaintEditor(bool canvasOnly = false);
    void CopyEditorImageToClipboard(bool showToast);
    static LRESULT CALLBACK EditorWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleEditorMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    HWND m_ownerWindow = nullptr;
    HINSTANCE m_instance = nullptr;
    GlassBakeFn m_glassBaker;
    CachedFont m_uiFont;

    // Virtual desktop capture state (active only while overlay is open).
    HWND m_overlayWindow = nullptr;
    DibSurface m_overlaySurface;
    int m_virtualLeft = 0;
    int m_virtualTop = 0;
    int m_virtualW = 0;
    int m_virtualH = 0;
    std::vector<uint8_t> m_overlayFrozen;
    std::vector<uint8_t> m_overlayDimmed;
    std::vector<CaptureWindowInfo> m_captureWindows;
    screenshot::CaptureMode m_captureMode = screenshot::CaptureMode::Area;
    OverlayScrimKind m_overlayScrimKind = OverlayScrimKind::None;
    screenshot::RectI m_overlayPrevSelection{};
    screenshot::RectI m_overlayPrevWindowRect{};
    screenshot::RectI m_overlayPrevCrosshairRect{};
    screenshot::RectI m_overlayPrevBadgeRect{};
    screenshot::RectI m_overlayPrevToolbarRect{};
    bool m_dragging = false;
    screenshot::PointI m_dragAnchor{};
    screenshot::PointI m_dragLast{};
    screenshot::RectI m_selectionRect{};
    screenshot::PointI m_cursorLocal{};
    bool m_hasCursor = false;
    screenshot::RectI m_activeMonitorLocal{};
    float m_overlayScale = 1.0F;
    screenshot::RectI m_toolbarRect{};
    screenshot::RectI m_toolbarBtnRects[4]{};
    OverlayButton m_hoveredToolbarBtn = OverlayButton::None;
    int m_hoveredWindowIndex = -1;

    // Captured screenshot image (shared by preview and editor).
    std::vector<uint8_t> m_capturedPixels;
    int m_capturedW = 0;
    int m_capturedH = 0;
    HMONITOR m_capturedMonitor = nullptr;

    // Floating bottom preview state.
    HWND m_previewWindow = nullptr;
    DibSurface m_previewSurface;
    screenshot::PreviewLayout m_previewLayout{};
    float m_previewScale = 1.0F;
    std::vector<uint8_t> m_previewGlassBg;
    bool m_previewDarkInk = false;
    std::vector<uint8_t> m_previewThumbPixels;
    bool m_previewHovered = false;
    bool m_previewCloseHovered = false;
    bool m_previewTrackingMouse = false;
    bool m_previewDismissing = false;
    double m_previewAnimStart = 0.0;
    double m_previewIdleRemainingMs = 5500.0;
    double m_previewLastTick = 0.0;

    // Lean markup editor state.
    HWND m_editorWindow = nullptr;
    DibSurface m_editorSurface;
    screenshot::EditorCanvasLayout m_editorLayout{};
    float m_editorScale = 1.0F;
    std::vector<uint8_t> m_editorGlassBg;
    bool m_editorDarkInk = false;
    screenshot::AnnotationDocument m_doc;
    std::vector<uint8_t> m_editorCommittedScaled;
    std::vector<uint8_t> m_editorLiveScaled;
    std::vector<EditorHit> m_editorHits;
    EditorHitKind m_editorHoveredKind = EditorHitKind::None;
    size_t m_editorHoveredIndex = 0;
    bool m_editorDrawing = false;
    bool m_editorHoverInCanvas = false;
    screenshot::PointI m_editorCursorClient{};
    bool m_editorTrackingMouse = false;
    double m_editorCopiedToastUntil = 0.0;
};
