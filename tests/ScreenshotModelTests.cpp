// Unit tests for screenshot selection geometry, bottom preview placement,
// lean markup editor layout, undo/redo history, UI palette, and BGRA rasterizer.

#include "ScreenshotModel.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                       \
    do {                                                                                        \
        if (!(condition)) {                                                                     \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (false)

void TestSelectionGeometry() {
    using namespace screenshot;

    const RectI bounds{0, 0, 1920, 1080};

    // Reverse drag normalizes properly.
    const RectI rev = NormalizeSelectionRect({300, 400}, {100, 150}, bounds, false);
    EXPECT(rev.left == 100 && rev.top == 150 && rev.right == 300 && rev.bottom == 400);
    EXPECT(IsMeaningfulSelection(rev));

    // Tiny accidental click is rejected.
    const RectI tiny = NormalizeSelectionRect({100, 100}, {102, 103}, bounds, false);
    EXPECT(!IsMeaningfulSelection(tiny));

    // Shift-locked square clamps cleanly to virtual screen edge.
    const RectI sq = NormalizeSelectionRect({1850, 500}, {1910, 800}, bounds, true);
    EXPECT(sq.Width() == sq.Height());
    EXPECT(sq.right <= bounds.right);
    EXPECT(sq.Width() == 70);

    // Space-drag preserves exact dimensions and clamps inside bounds.
    const RectI moved = MoveSelectionRect({100, 200, 350, 400}, 2000, -500, bounds);
    EXPECT(moved.Width() == 250);
    EXPECT(moved.Height() == 200);
    EXPECT(moved.right == 1920);
    EXPECT(moved.top == 0);

    // Badge flips inward near bottom-right monitor corner.
    const PointI flipped = ComputeBadgeOrigin({1900, 1065}, {84, 24}, bounds, 18, 10);
    EXPECT(flipped.x + 84 <= bounds.right - 10);
    EXPECT(flipped.y + 24 <= bounds.bottom - 10);
    EXPECT(flipped.x < 1900 && flipped.y < 1065);
}

void TestPreviewAndEditorLayout() {
    using namespace screenshot;

    // Multi-monitor negative-origin secondary display on left.
    const RectI leftMonitor{-1920, 0, 0, 1040};
    const PreviewLayout preview = ComputePreviewLayout({1600, 900}, leftMonitor, 1.0F);
    EXPECT(preview.valid);
    EXPECT(preview.outerLeft + preview.shadowMargin >= leftMonitor.left);
    EXPECT(preview.outerLeft + preview.cardRect.right <= leftMonitor.right);
    EXPECT(preview.outerTop + preview.cardRect.bottom <= leftMonitor.bottom);
    // Aspect ratio preserved (16:9).
    const float thumbAspect = static_cast<float>(preview.thumbRect.Width()) /
        static_cast<float>(preview.thumbRect.Height());
    EXPECT(std::fabs(thumbAspect - (16.0F / 9.0F)) < 0.08F);
    EXPECT(preview.closeRect.right <= preview.cardRect.right);

    // Editor fits oversized 4K screenshot comfortably inside 1080p work area
    // with the dock's 18pt Liquid Glass shadow margin and 20pt corner radius.
    const RectI primaryWork{0, 0, 1920, 1040};
    const EditorCanvasLayout bigEd = ComputeEditorLayout({3840, 2160}, primaryWork, 1.0F);
    EXPECT(bigEd.valid);
    EXPECT(bigEd.shadowMargin == 18);
    EXPECT(std::fabs(bigEd.panelRadius - 20.0F) < 0.01F);
    EXPECT(bigEd.panelRect.Width() <= static_cast<int>(1920 * 0.85));
    EXPECT(bigEd.panelRect.Height() <= static_cast<int>(1040 * 0.85));
    EXPECT(bigEd.windowRect.Width() == bigEd.panelRect.Width() + bigEd.shadowMargin * 2);
    EXPECT(bigEd.windowRect.Height() == bigEd.panelRect.Height() + bigEd.shadowMargin * 2);
    EXPECT(bigEd.imageScale < 1.0F);
    EXPECT(bigEd.imageRect.top >= bigEd.toolbarRect.bottom);
    EXPECT(bigEd.imageRect.left >= bigEd.panelRect.left);
    EXPECT(bigEd.imageRect.right <= bigEd.panelRect.right);

    // Narrow snip keeps enough toolbar width (>= 700pt) for Pencil/Redact/Palette/Actions.
    const EditorCanvasLayout smallEd = ComputeEditorLayout({120, 80}, primaryWork, 1.0F);
    EXPECT(smallEd.valid);
    EXPECT(smallEd.panelRect.Width() >= 700);
    EXPECT(smallEd.imageScale > 1.0F);  // gently boosted for comfortable editing
    EXPECT(preview.shadowMargin == 18);
    EXPECT(std::fabs(preview.cardRadius - 20.0F) < 0.01F);

    // Canvas <-> image coordinate mapping maps corners accurately.
    const PointF topLeft = CanvasToImagePoint(
        {static_cast<float>(bigEd.imageRect.left), static_cast<float>(bigEd.imageRect.top)},
        bigEd, {3840, 2160});
    const PointF botRight = CanvasToImagePoint(
        {static_cast<float>(bigEd.imageRect.right), static_cast<float>(bigEd.imageRect.bottom)},
        bigEd, {3840, 2160});
    EXPECT(std::fabs(topLeft.x) < 0.01F && std::fabs(topLeft.y) < 0.01F);
    EXPECT(std::fabs(botRight.x - 3840.0F) < 0.01F && std::fabs(botRight.y - 2160.0F) < 0.01F);
}

void TestAnnotationDocumentAndPalette() {
    using namespace screenshot;

    AnnotationDocument doc;
    doc.Reset();

    EXPECT(doc.Tool() == AnnotationTool::Pencil);
    EXPECT(doc.ActiveColor() == kUiPalette[kDefaultPencilColorIndex]);
    EXPECT(!doc.CanUndo() && !doc.CanRedo());

    // Switching to Redact selects ink black by default; switching back remembers Pencil color.
    doc.SelectColorIndex(4);  // System Blue for Pencil
    doc.SetTool(AnnotationTool::Redact);
    EXPECT(doc.ActiveColor() == kUiPalette[kDefaultRedactColorIndex]);
    doc.SetRedactStyle(RedactStyle::Mosaic);
    // Picking a color swatch while in Mosaic switches cleanly back to Solid redact.
    doc.SelectColorIndex(6);  // Pure White
    EXPECT(doc.CurrentRedactStyle() == RedactStyle::Solid);
    EXPECT(doc.ActiveColor() == kUiPalette[6]);
    doc.SetTool(AnnotationTool::Pencil);
    EXPECT(doc.ActiveColor() == kUiPalette[4]);

    // Commit pencil stroke + redact box, test Undo/Redo & redo truncation on new edit.
    doc.BeginPencilStroke({10.0F, 10.0F}, 3.0F);
    doc.ExtendPencilStroke({10.1F, 10.1F});  // thinned (< 0.75px)
    doc.ExtendPencilStroke({40.0F, 25.0F});
    EXPECT(doc.EndPencilStroke());
    EXPECT(doc.ActiveCount() == 1U);
    EXPECT(doc.Ops()[0].stroke.points.size() == 2U);

    doc.SetTool(AnnotationTool::Redact);
    doc.BeginRedact({5, 5}, {100, 100});
    doc.UpdateRedact({50, 30}, {100, 100});
    EXPECT(doc.EndRedact());
    EXPECT(doc.ActiveCount() == 2U);

    EXPECT(doc.Undo());
    EXPECT(doc.ActiveCount() == 1U);
    EXPECT(doc.CanRedo());

    EXPECT(doc.Redo());
    EXPECT(doc.ActiveCount() == 2U);
    EXPECT(!doc.CanRedo());

    EXPECT(doc.Undo());
    // New stroke truncates redo tail.
    doc.SetTool(AnnotationTool::Pencil);
    doc.BeginPencilStroke({20.0F, 20.0F}, 2.0F);
    EXPECT(doc.EndPencilStroke());
    EXPECT(doc.ActiveCount() == 2U);
    EXPECT(!doc.CanRedo());
}

void TestRasterizerAndRedactionIntegrity() {
    using namespace screenshot;

    constexpr int kW = 64;
    constexpr int kH = 64;
    std::vector<uint8_t> base(static_cast<size_t>(kW) * static_cast<size_t>(kH) * 4U, 0);
    // Build a high-contrast checkerboard pattern so mosaic averaging is unmistakable.
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const bool hi = ((x + y) % 2) == 0;
            const uint8_t v = hi ? 240 : 20;
            const size_t o = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4U;
            base[o + 0] = v;
            base[o + 1] = v;
            base[o + 2] = v;
            base[o + 3] = 255;
        }
    }

    AnnotationDocument doc;
    doc.Reset();

    // 1. Solid redact over [8, 8, 24, 24) with Ink Black (#141416).
    doc.SetTool(AnnotationTool::Redact);
    doc.SetRedactStyle(RedactStyle::Solid);
    doc.SelectColorIndex(5);
    doc.BeginRedact({8, 8}, {kW, kH});
    doc.UpdateRedact({24, 24}, {kW, kH});
    EXPECT(doc.EndRedact());

    // 2. Mosaic redact over [32, 8, 56, 32) with 8px blocks.
    doc.SetRedactStyle(RedactStyle::Mosaic);
    doc.BeginRedact({32, 8}, {kW, kH});
    doc.UpdateRedact({56, 32}, {kW, kH});
    EXPECT(doc.EndRedact());

    // 3. Signal Red pencil stroke across y = 48.
    doc.SetTool(AnnotationTool::Pencil);
    doc.SelectColorIndex(0);
    doc.BeginPencilStroke({8.0F, 48.0F}, 3.0F);
    doc.ExtendPencilStroke({32.0F, 48.0F});
    doc.ExtendPencilStroke({56.0F, 48.0F});
    EXPECT(doc.EndPencilStroke());

    const std::vector<uint8_t> rendered = RenderAnnotatedImage(base, kW, kH, doc, false);
    EXPECT(rendered.size() == base.size());

    // Verify solid redact completely replaced interior pixels and left exterior untouched.
    const ColorRgba ink = kUiPalette[5];
    for (int y = 8; y < 24; ++y) {
        for (int x = 8; x < 24; ++x) {
            const size_t o = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4U;
            EXPECT(rendered[o + 0] == ink.b && rendered[o + 1] == ink.g &&
                rendered[o + 2] == ink.r && rendered[o + 3] == 255);
        }
    }
    // Pixel right outside solid redact matches original checkerboard.
    const size_t outsideOff = (7U * kW + 7U) * 4U;
    EXPECT(rendered[outsideOff + 0] == base[outsideOff + 0]);

    // Verify mosaic redact averaged checkerboard (~130) uniformly within an 8x8 block.
    const size_t m0 = (10U * kW + 34U) * 4U;
    const size_t m1 = (10U * kW + 35U) * 4U;
    EXPECT(rendered[m0 + 0] == rendered[m1 + 0]);
    EXPECT(rendered[m0 + 0] >= 120 && rendered[m0 + 0] <= 140);

    // Verify red pencil stroke hit center pixel strongly in red channel.
    const size_t strokeMid = (48U * kW + 32U) * 4U;
    EXPECT(rendered[strokeMid + 2] > 240);  // R
    EXPECT(rendered[strokeMid + 1] < 80);   // G
    EXPECT(rendered[strokeMid + 0] < 70);   // B

    // Verify crop + downscale preserves opaque alpha and expected dimensions.
    const std::vector<uint8_t> cropped = CropBgra(rendered.data(), kW, kH, {8, 8, 24, 24});
    EXPECT(cropped.size() == 16U * 16U * 4U);
    EXPECT(cropped[0] == ink.b && cropped[2] == ink.r && cropped[3] == 255);

    std::vector<uint8_t> down(8U * 8U * 4U, 0);
    ScaleBgra(cropped.data(), 16, 16, down.data(), 8, 8);
    EXPECT(down[0] == ink.b && down[2] == ink.r && down[3] == 255);
}

void TestPrintScreenKeyFilter() {
    using namespace screenshot;

    PrintScreenKeyFilter f;

    // Normal press: keydown triggers & swallows; repeat swallows without firing;
    // matching keyup swallows without firing.
    auto d = f.OnKeyEvent(true, false, 1000);
    EXPECT(d.swallow && d.trigger);
    d = f.OnKeyEvent(true, false, 1050);
    EXPECT(d.swallow && !d.trigger);
    d = f.OnKeyEvent(false, false, 1120);
    EXPECT(d.swallow && !d.trigger);

    // Hotkey message right after hook trigger is deduplicated (< 200ms).
    EXPECT(!f.OnHotkeyMessage(1150));
    // Hotkey message after dedup window (e.g., elevated foreground window) triggers.
    EXPECT(f.OnHotkeyMessage(1500));

    // Modifier chords (Alt+PrtScn / Win+PrtScn) pass through untouched.
    d = f.OnKeyEvent(true, true, 2000);
    EXPECT(!d.swallow && !d.trigger);
    d = f.OnKeyEvent(false, true, 2050);
    EXPECT(!d.swallow && !d.trigger);

    // WM_KEYUP-only driver/RDP Print Screen still swallows and triggers.
    d = f.OnKeyEvent(false, false, 2500);
    EXPECT(d.swallow && d.trigger);

    // Stuck keydown recovers cleanly after timeout if keyup was lost.
    d = f.OnKeyEvent(true, false, 3000);
    EXPECT(d.swallow && d.trigger);
    d = f.OnKeyEvent(true, false, 5500);
    EXPECT(d.swallow && d.trigger);
}

}  // namespace

int main() {
    TestSelectionGeometry();
    TestPreviewAndEditorLayout();
    TestAnnotationDocumentAndPalette();
    TestRasterizerAndRedactionIntegrity();
    TestPrintScreenKeyFilter();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d ScreenshotModel test expectation(s) failed.\n", g_failures);
        return EXIT_FAILURE;
    }
    std::puts("ScreenshotModelTests passed.");
    return EXIT_SUCCESS;
}
