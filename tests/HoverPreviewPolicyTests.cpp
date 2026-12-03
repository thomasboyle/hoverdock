// Unit tests for hover window preview eligibility, geometry, clamping, SDF coverage, and titles.

#include "HoverPreviewPolicy.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                      \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (false)

void TestPreviewEligibility() {
    using hover_preview_policy::ShouldShowWindowPreview;

    EXPECT(ShouldShowWindowPreview(true, true, false, true));
    // Toggle off disables previews for all icons.
    EXPECT(!ShouldShowWindowPreview(false, true, false, true));
    // Non-app icons (Trash, Weather, Tray) keep their hover labels.
    EXPECT(!ShouldShowWindowPreview(true, false, false, true));
    // Special / layout targets (Start, Search, divider) keep their hover labels.
    EXPECT(!ShouldShowWindowPreview(true, true, true, true));
    // Unlaunched or tray-only apps without a live window keep their hover labels.
    EXPECT(!ShouldShowWindowPreview(true, true, false, false));
}

void TestAspectRatioAndBounds() {
    using hover_preview_policy::ComputeHoverPreviewLayout;
    using hover_preview_policy::HoverPreviewLayout;

    // Degenerate dimensions are rejected.
    EXPECT(!ComputeHoverPreviewLayout(0, 1080, 1.0F, 22, 960, 1000, 0, 0, 1920, 1080).valid);
    EXPECT(!ComputeHoverPreviewLayout(1920, 0, 1.0F, 22, 960, 1000, 0, 0, 1920, 1080).valid);
    EXPECT(!ComputeHoverPreviewLayout(-100, 500, 1.0F, 22, 960, 1000, 0, 0, 1920, 1080).valid);

    // Standard 16:9 window at 96 DPI fits within 220x132 preserving 16:9.
    const HoverPreviewLayout w16x9 =
        ComputeHoverPreviewLayout(1920, 1080, 1.0F, 22, 960, 1000, 0, 0, 1920, 1080);
    EXPECT(w16x9.valid);
    EXPECT(w16x9.thumbWidth == 220);
    EXPECT(w16x9.thumbHeight == 124);
    EXPECT(w16x9.cardWidth == 220 + w16x9.padX * 2);
    EXPECT(w16x9.thumbScreenRight - w16x9.thumbScreenLeft == w16x9.thumbWidth);
    EXPECT(w16x9.thumbScreenBottom - w16x9.thumbScreenTop == w16x9.thumbHeight);
    EXPECT(w16x9.outerTop + w16x9.shadow + w16x9.totalHeight < 1000);
    EXPECT(std::fabs(w16x9.tailCenterX - static_cast<float>(w16x9.cardWidth) * 0.5F) < 1.0F);

    // 21:9 ultrawide window is width-constrained.
    const HoverPreviewLayout ultrawide =
        ComputeHoverPreviewLayout(3440, 1440, 1.0F, 22, 960, 1000, 0, 0, 1920, 1080);
    EXPECT(ultrawide.valid);
    EXPECT(ultrawide.thumbWidth == 220);
    EXPECT(ultrawide.thumbHeight == 92);

    // 9:16 portrait window is height-constrained and centered inside minCardWidth.
    const HoverPreviewLayout portrait =
        ComputeHoverPreviewLayout(900, 1600, 1.0F, 22, 960, 1000, 0, 0, 1920, 1080);
    EXPECT(portrait.valid);
    EXPECT(portrait.thumbHeight == 132);
    EXPECT(portrait.thumbWidth == 74);
    EXPECT(portrait.cardWidth == 148);
    EXPECT(portrait.thumbLocalX == (portrait.cardWidth - portrait.thumbWidth) / 2);

    // Small native window is not upscaled beyond 1:1.
    const HoverPreviewLayout small =
        ComputeHoverPreviewLayout(140, 90, 1.0F, 22, 960, 1000, 0, 0, 1920, 1080);
    EXPECT(small.valid);
    EXPECT(small.thumbWidth == 140);
    EXPECT(small.thumbHeight == 90);

    // Extreme aspect ratio still enforces minimum visible thumbnail thickness.
    const HoverPreviewLayout strip =
        ComputeHoverPreviewLayout(10000, 40, 1.0F, 22, 960, 1000, 0, 0, 1920, 1080);
    EXPECT(strip.valid);
    EXPECT(strip.thumbWidth == 220);
    EXPECT(strip.thumbHeight == 32);

    // High DPI scaling respects minHeaderHeight.
    const HoverPreviewLayout hidpi =
        ComputeHoverPreviewLayout(1920, 1080, 1.5F, 40, 1440, 1500, 0, 0, 2880, 1620);
    EXPECT(hidpi.valid);
    EXPECT(hidpi.thumbWidth == 330);
    EXPECT(hidpi.thumbHeight == 186);
    EXPECT(hidpi.headerHeight == 40);
}

void TestMonitorEdgeClampingAndTailAlignment() {
    using hover_preview_policy::ComputeHoverPreviewLayout;
    using hover_preview_policy::HoverPreviewLayout;

    // Icon near the left edge of the monitor clamps the card right and shifts the tail left.
    const HoverPreviewLayout leftEdge =
        ComputeHoverPreviewLayout(1920, 1080, 1.0F, 22, 40, 1000, 0, 0, 1920, 1080);
    EXPECT(leftEdge.valid);
    const long leftCardX = leftEdge.outerLeft + leftEdge.shadow;
    EXPECT(leftCardX >= 8);
    EXPECT(leftEdge.tailCenterX < static_cast<float>(leftEdge.cardWidth) * 0.5F);
    EXPECT(leftEdge.tailCenterX >= static_cast<float>(leftEdge.cornerRadius) +
               static_cast<float>(leftEdge.tailBase) * 0.5F);

    // Icon near the right edge clamps the card left and shifts the tail right.
    const HoverPreviewLayout rightEdge =
        ComputeHoverPreviewLayout(1920, 1080, 1.0F, 22, 1880, 1000, 0, 0, 1920, 1080);
    EXPECT(rightEdge.valid);
    const long rightCardRight = rightEdge.outerLeft + rightEdge.shadow + rightEdge.cardWidth;
    EXPECT(rightCardRight <= 1920 - 8);
    EXPECT(rightEdge.tailCenterX > static_cast<float>(rightEdge.cardWidth) * 0.5F);
    EXPECT(rightEdge.tailCenterX <= static_cast<float>(rightEdge.cardWidth) -
               static_cast<float>(rightEdge.cornerRadius) -
               static_cast<float>(rightEdge.tailBase) * 0.5F);

    // Near top of monitor clamps cardTop inside monitor bounds.
    const HoverPreviewLayout topEdge =
        ComputeHoverPreviewLayout(1920, 1080, 1.0F, 22, 960, 100, 0, 0, 1920, 1080);
    EXPECT(topEdge.valid);
    EXPECT(topEdge.outerTop + topEdge.shadow >= 8);
}

void TestCardCoverageAndTitleSelection() {
    using hover_preview_policy::HoverPreviewCardCoverage;
    using hover_preview_policy::SelectPreviewTitle;

    // Card interior is fully covered, far outside rounded corner is transparent,
    // and an off-center tail covers its interior while staying transparent elsewhere.
    EXPECT(HoverPreviewCardCoverage(120.0F, 80.0F, 240.0F, 160.0F, 12.0F, 48.0F, 8.0F, 16.0F) > 0.99F);
    EXPECT(HoverPreviewCardCoverage(0.5F, 0.5F, 240.0F, 160.0F, 12.0F, 48.0F, 8.0F, 16.0F) < 0.01F);
    EXPECT(HoverPreviewCardCoverage(48.0F, 163.0F, 240.0F, 160.0F, 12.0F, 48.0F, 8.0F, 16.0F) > 0.99F);
    EXPECT(HoverPreviewCardCoverage(180.0F, 163.0F, 240.0F, 160.0F, 12.0F, 48.0F, 8.0F, 16.0F) < 0.01F);
    EXPECT(HoverPreviewCardCoverage(48.0F, 170.0F, 240.0F, 160.0F, 12.0F, 48.0F, 8.0F, 16.0F) < 0.01F);

    // Title selection cleans whitespace/control chars and falls back to app name.
    EXPECT(SelectPreviewTitle(L"  notes.txt - Notepad \r\n", L"Notepad") == L"notes.txt - Notepad");
    EXPECT(SelectPreviewTitle(L"Line1\tLine2\nEnd", L"App") == L"Line1 Line2 End");
    EXPECT(SelectPreviewTitle(L"   \t\n ", L"Visual Studio Code") == L"Visual Studio Code");
    EXPECT(SelectPreviewTitle(L"", L"Calculator") == L"Calculator");
}

}  // namespace

int main() {
    TestPreviewEligibility();
    TestAspectRatioAndBounds();
    TestMonitorEdgeClampingAndTailAlignment();
    TestCardCoverageAndTitleSelection();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d HoverPreviewPolicy test expectation(s) failed.\n", g_failures);
        return EXIT_FAILURE;
    }
    std::puts("HoverPreviewPolicyTests passed.");
    return EXIT_SUCCESS;
}
