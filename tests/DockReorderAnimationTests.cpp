// DockReorderAnimation unit tests (portable; also built on Windows with -DDOCK_BUILD_TESTS=ON).

#include "DockReorderAnimation.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                      \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (false)

// Builds a representative macOS-proportioned dock layout:
//   0: Start (fixed)
//   1: Search (fixed)
//   2..5: 4 reorderable pinned apps
//   6: running-apps divider
//   7: 1 unpinned running app
//   8: tray divider
//   9: trash
//  10: clock
dockreorder::LayoutMetrics MakeTestLayout() {
    dockreorder::LayoutMetrics layout;
    layout.firstReorderSlot = 2;
    layout.reorderEnd = 6;
    layout.iconSize = 56.0F;
    layout.pitch = 74.0F;  // 56 + 18 gap
    layout.dockWindowX = 400.0F;
    layout.dockWindowY = 980.0F;
    layout.originTopClient = 40.0F;

    // Place 11 items horizontally across the dock pill.
    const float startX = 40.0F;
    layout.slotLefts = {
        startX + 0.0F * 74.0F,   // 0: Start
        startX + 1.0F * 74.0F,   // 1: Search
        startX + 2.0F * 74.0F,   // 2: Pin A
        startX + 3.0F * 74.0F,   // 3: Pin B
        startX + 4.0F * 74.0F,   // 4: Pin C
        startX + 5.0F * 74.0F,   // 5: Pin D
        startX + 6.0F * 74.0F,   // 6: Divider
        startX + 6.5F * 74.0F,   // 7: Unpinned app
        startX + 7.5F * 74.0F,   // 8: Tray divider
        startX + 8.0F * 74.0F,   // 9: Trash
        startX + 9.0F * 74.0F,   // 10: Clock
    };
    layout.totalIcons = static_cast<int>(layout.slotLefts.size());
    layout.pillScreenBounds = {
        layout.dockWindowX + 20.0F,
        layout.dockWindowY + 20.0F,
        layout.dockWindowX + startX + 9.0F * 74.0F + 100.0F,
        layout.dockWindowY + 118.0F,
    };
    return layout;
}

float SlotCenterScreenX(const dockreorder::LayoutMetrics& layout, int slot) {
    return layout.dockWindowX + layout.slotLefts[static_cast<size_t>(slot)] + 0.5F * layout.iconSize;
}

float SlotCenterScreenY(const dockreorder::LayoutMetrics& layout) {
    return layout.dockWindowY + layout.originTopClient + 0.5F * layout.iconSize;
}

void TestCriticalSpringTimeStepInvariantAndZeroOvershoot() {
    dockreorder::CriticalSpring single{0.0F, 0.0F};
    single.Step(74.0F, dockreorder::Controller::kSiblingResponseSec, 0.12F);

    dockreorder::CriticalSpring multi{0.0F, 0.0F};
    for (int i = 0; i < 12; ++i) {
        multi.Step(74.0F, dockreorder::Controller::kSiblingResponseSec, 0.01F);
    }

    EXPECT(std::fabs(single.value - multi.value) < 1e-4F);
    EXPECT(std::fabs(single.velocity - multi.velocity) < 1e-3F);

    // Critically damped spring from rest must never overshoot target.
    dockreorder::CriticalSpring s{0.0F, 0.0F};
    float maxVal = 0.0F;
    for (int i = 0; i < 120; ++i) {
        s.Step(74.0F, dockreorder::Controller::kSiblingResponseSec, 1.0F / 120.0F);
        maxVal = std::max(maxVal, s.value);
    }
    EXPECT(maxVal <= 74.0001F);
    EXPECT(std::fabs(s.value - 74.0F) < 0.05F);
}

void TestPickupCatchUpAndSymmetricSlotHysteresis() {
    const auto layout = MakeTestLayout();
    const float grabX = 28.0F;
    const float grabY = 28.0F;
    const float y = SlotCenterScreenY(layout);

    // Drag Pin A (slot 2) right, starting 20px right of slot 2 (simulating threshold crossing).
    dockreorder::Controller rightDrag;
    const float slot2Center = SlotCenterScreenX(layout, 2);
    const float slot3Center = SlotCenterScreenX(layout, 3);
    EXPECT(rightDrag.Begin(layout, 2, grabX, grabY, slot2Center + 20.0F, y));
    // Visual position starts flush at slot 2 origin (no 20px teleport on frame 0).
    EXPECT(std::fabs(rightDrag.GhostScreenLeft() - (layout.dockWindowX + layout.slotLefts[2])) < 1e-3F);
    // 20px right is still well short of midpoint (37px) + hysteresis (7.4px) -> stays slot 2!
    EXPECT(rightDrag.TargetSlot() == 2);

    // Move just below midpoint + hysteresis -> still slot 2.
    const float mid23 = 0.5F * (slot2Center + slot3Center);
    const float hyst = dockreorder::Controller::kSlotHysteresisRatio * layout.pitch;
    rightDrag.UpdatePointer(mid23 + hyst - 1.0F, y);
    EXPECT(rightDrag.TargetSlot() == 2);

    // Cross midpoint + hysteresis -> switches cleanly to slot 3.
    rightDrag.UpdatePointer(mid23 + hyst + 1.0F, y);
    EXPECT(rightDrag.TargetSlot() == 3);
    EXPECT(rightDrag.InsertionIndex() == 4);
    EXPECT(std::fabs(rightDrag.TargetOffsetForIcon(3) - (-layout.pitch)) < 1e-3F);
    EXPECT(std::fabs(rightDrag.TargetOffsetForIcon(4)) < 1e-3F);

    // Pull back right onto midpoint -> hysteresis prevents chatter back to slot 2.
    rightDrag.UpdatePointer(mid23, y);
    EXPECT(rightDrag.TargetSlot() == 3);

    // Cross midpoint - hysteresis -> returns to slot 2.
    rightDrag.UpdatePointer(mid23 - hyst - 1.0F, y);
    EXPECT(rightDrag.TargetSlot() == 2);

    // Symmetry check: dragging Pin B (slot 3) left triggers at exact mirror point (mid23 - hyst).
    dockreorder::Controller leftDrag;
    EXPECT(leftDrag.Begin(layout, 3, grabX, grabY, slot3Center - 20.0F, y));
    EXPECT(leftDrag.TargetSlot() == 3);
    leftDrag.UpdatePointer(mid23 - hyst + 1.0F, y);
    EXPECT(leftDrag.TargetSlot() == 3);
    leftDrag.UpdatePointer(mid23 - hyst - 1.0F, y);
    EXPECT(leftDrag.TargetSlot() == 2);
    EXPECT(leftDrag.InsertionIndex() == 2);
    EXPECT(std::fabs(leftDrag.TargetOffsetForIcon(2) - layout.pitch) < 1e-3F);
}

void TestPeelOffCollapsesDockAndPreservesSidePaddingInvariant() {
    const auto layout = MakeTestLayout();
    const float grabX = 28.0F;
    const float grabY = 28.0F;
    const float yIn = SlotCenterScreenY(layout);
    const float x = SlotCenterScreenX(layout, 3);  // Drag Pin B (slot 3)

    dockreorder::Controller ctrl;
    EXPECT(ctrl.Begin(layout, 3, grabX, grabY, x, yIn));
    EXPECT(ctrl.IsInDock());

    // Pull up slightly above pill top (within 0.85 * S tolerance) -> stays inside dock.
    ctrl.UpdatePointer(x, layout.pillScreenBounds.top - 0.50F * layout.iconSize);
    EXPECT(ctrl.IsInDock());

    // Pull further up past peel-off threshold (> 0.85 * S above pill top) -> collapses!
    const float yOut = layout.pillScreenBounds.top - 1.2F * layout.iconSize;
    ctrl.UpdatePointer(x, yOut);
    EXPECT(!ctrl.IsInDock());
    EXPECT(std::fabs(ctrl.TargetPillInset() - 0.5F * layout.pitch) < 1e-3F);
    EXPECT(std::fabs(ctrl.TargetGhostOpacity() - dockreorder::Controller::kOutsideOpacity) < 1e-4F);

    // Step frame-by-frame at 120 Hz and verify the padding-lock invariant on EVERY frame:
    // outer left icon (0) moves +pillInset, outer right icon (10) moves -pillInset!
    for (int frame = 0; frame < 80; ++frame) {
        ctrl.Step(1.0F / 120.0F);
        const float inset = ctrl.PillHalfWidthInsetPx();
        EXPECT(std::fabs(ctrl.IconOffsetX(0) - inset) < 1e-3F);
        EXPECT(std::fabs(ctrl.IconOffsetX(1) - inset) < 1e-3F);
        EXPECT(std::fabs(ctrl.IconOffsetX(2) - inset) < 1e-3F);
        EXPECT(std::fabs(ctrl.IconOffsetX(4) + inset) < 1e-3F);
        EXPECT(std::fabs(ctrl.IconOffsetX(6) + inset) < 1e-3F);   // divider
        EXPECT(std::fabs(ctrl.IconOffsetX(9) + inset) < 1e-3F);   // trash
        EXPECT(std::fabs(ctrl.IconOffsetX(10) + inset) < 1e-3F);  // clock
    }
    EXPECT(std::fabs(ctrl.PillHalfWidthInsetPx() - 0.5F * layout.pitch) < 0.05F);
    EXPECT(std::fabs(ctrl.GhostOpacity() - dockreorder::Controller::kOutsideOpacity) < 0.01F);

    // Peel hysteresis: moving partway back (0.70 * S above pill) stays outside dock.
    ctrl.UpdatePointer(x, layout.pillScreenBounds.top - 0.70F * layout.iconSize);
    EXPECT(!ctrl.IsInDock());

    // Re-enter dock near Pin D (slot 5): dock smoothly expands and opens gap at slot 5.
    const float xSlot5 = SlotCenterScreenX(layout, 5);
    ctrl.UpdatePointer(xSlot5, yIn);
    EXPECT(ctrl.IsInDock());
    EXPECT(ctrl.TargetSlot() == 5);
    EXPECT(std::fabs(ctrl.TargetPillInset()) < 1e-3F);
    EXPECT(std::fabs(ctrl.TargetOffsetForIcon(4) - (-layout.pitch)) < 1e-3F);
    EXPECT(std::fabs(ctrl.TargetOffsetForIcon(5) - (-layout.pitch)) < 1e-3F);
    EXPECT(std::fabs(ctrl.TargetOffsetForIcon(10)) < 1e-3F);
}

void TestReleaseCommitFlightAndDotFadeIn() {
    const auto layout = MakeTestLayout();
    const float grabX = 28.0F;
    const float grabY = 28.0F;
    const float y = SlotCenterScreenY(layout);

    dockreorder::Controller ctrl;
    EXPECT(ctrl.Begin(layout, 2, grabX, grabY, SlotCenterScreenX(layout, 2), y));
    // Drag Pin A (slot 2) to slot 4, slightly raised within the dock zone.
    const float releaseX = SlotCenterScreenX(layout, 4) + 12.0F;
    const float releaseY = y - 18.0F;
    ctrl.UpdatePointer(releaseX, releaseY);
    for (int i = 0; i < 6; ++i) {
        ctrl.Step(1.0F / 120.0F);
    }
    EXPECT(ctrl.TargetSlot() == 4);

    ctrl.Release(releaseX, releaseY);
    EXPECT(ctrl.CurrentPhase() == dockreorder::Phase::SettlingCommit);
    EXPECT(ctrl.IsSettling());
    EXPECT(ctrl.SettleDestSlot() == 4);

    dockreorder::StepResult res{};
    int ticks = 0;
    while (ticks < 240) {
        res = ctrl.Step(1.0F / 120.0F);
        ++ticks;
        if (res.commitReady || res.cancelReady) {
            break;
        }
    }
    EXPECT(res.commitReady);
    EXPECT(!res.cancelReady);
    EXPECT(res.landedSlot == 4);
    EXPECT(ctrl.CurrentPhase() == dockreorder::Phase::Idle);
    EXPECT(std::fabs(ctrl.GhostScreenLeft() - (layout.dockWindowX + layout.slotLefts[4])) < 0.5F);
    EXPECT(std::fabs(ctrl.GhostScreenTop() - (layout.dockWindowY + layout.originTopClient)) < 0.5F);
    EXPECT(ticks > 15 && ticks < 120);

    // Post-landing running-dot fade-in runs while dock is no longer drag-active.
    ctrl.BeginDotFadeIn(4);
    EXPECT(ctrl.IsDotFadingIn());
    EXPECT(!ctrl.IsDragOrSettling());
    EXPECT(ctrl.RunningDotAlphaFor(4) == 0.0F);
    EXPECT(ctrl.RunningDotAlphaFor(3) == 1.0F);

    for (int i = 0; i < 11; ++i) {
        ctrl.Step(1.0F / 120.0F);
    }
    EXPECT(ctrl.RunningDotAlphaFor(4) > 0.4F && ctrl.RunningDotAlphaFor(4) < 0.6F);
    for (int i = 0; i < 12; ++i) {
        ctrl.Step(1.0F / 120.0F);
    }
    EXPECT(ctrl.CurrentPhase() == dockreorder::Phase::Idle);
    EXPECT(ctrl.RunningDotAlphaFor(4) == 1.0F);
}

void TestReleaseOutsideDockReExpandsAndFliesBackToOrigin() {
    const auto layout = MakeTestLayout();
    const float grabX = 28.0F;
    const float grabY = 28.0F;
    const float x = SlotCenterScreenX(layout, 4);
    const float yOut = layout.pillScreenBounds.top - 150.0F;

    dockreorder::Controller ctrl;
    EXPECT(ctrl.Begin(layout, 4, grabX, grabY, x, SlotCenterScreenY(layout)));
    ctrl.UpdatePointer(x + 90.0F, yOut);
    for (int i = 0; i < 40; ++i) {
        ctrl.Step(1.0F / 120.0F);
    }
    EXPECT(!ctrl.IsInDock());
    EXPECT(ctrl.PillHalfWidthInsetPx() > 0.3F * layout.pitch);

    // Release outside dock -> SettlingCancel re-expands pill & flies icon home to slot 4.
    ctrl.Release(x + 90.0F, yOut);
    EXPECT(ctrl.CurrentPhase() == dockreorder::Phase::SettlingCancel);
    EXPECT(ctrl.IsInDock());
    EXPECT(ctrl.SettleDestSlot() == 4);

    dockreorder::StepResult res{};
    int ticks = 0;
    while (ticks < 240) {
        res = ctrl.Step(1.0F / 120.0F);
        ++ticks;
        if (res.commitReady || res.cancelReady) {
            break;
        }
    }
    EXPECT(res.cancelReady);
    EXPECT(!res.commitReady);
    EXPECT(res.landedSlot == 4);
    EXPECT(std::fabs(ctrl.PillHalfWidthInsetPx()) < 0.01F);
    EXPECT(std::fabs(ctrl.GhostOpacity() - 1.0F) < 0.01F);
    EXPECT(std::fabs(ctrl.GhostScreenLeft() - (layout.dockWindowX + layout.slotLefts[4])) < 0.5F);
    EXPECT(std::fabs(ctrl.GhostScreenTop() - (layout.dockWindowY + layout.originTopClient)) < 0.5F);
}

void TestCancelDoesNotTeleportGhost() {
    const auto layout = MakeTestLayout();
    const float grabX = 28.0F;
    const float grabY = 28.0F;
    const float y = SlotCenterScreenY(layout);

    dockreorder::Controller ctrl;
    EXPECT(ctrl.Begin(layout, 2, grabX, grabY, SlotCenterScreenX(layout, 2), y));
    const float draggedX = SlotCenterScreenX(layout, 4);
    ctrl.UpdatePointer(draggedX, y - 10.0F);
    for (int i = 0; i < 30; ++i) {
        ctrl.Step(1.0F / 120.0F);
    }
    const float beforeCancelX = ctrl.GhostScreenLeft();
    const float beforeCancelY = ctrl.GhostScreenTop();

    ctrl.Cancel();
    EXPECT(ctrl.CurrentPhase() == dockreorder::Phase::SettlingCancel);
    // Position at t=0 of cancel must be continuous with pre-cancel position (no sky jump).
    EXPECT(std::fabs(ctrl.GhostScreenLeft() - beforeCancelX) < 1e-4F);
    EXPECT(std::fabs(ctrl.GhostScreenTop() - beforeCancelY) < 1e-4F);
}

void TestMidFlightReversalPreservesContinuity() {
    const auto layout = MakeTestLayout();
    const float grabX = 28.0F;
    const float grabY = 28.0F;
    const float y = SlotCenterScreenY(layout);

    dockreorder::Controller ctrl;
    EXPECT(ctrl.Begin(layout, 2, grabX, grabY, SlotCenterScreenX(layout, 2), y));
    ctrl.UpdatePointer(SlotCenterScreenX(layout, 5), y);
    for (int i = 0; i < 8; ++i) {
        ctrl.Step(1.0F / 120.0F);
    }
    const float midOffsetSlot3 = ctrl.IconOffsetX(3);
    EXPECT(midOffsetSlot3 < -5.0F && midOffsetSlot3 > -layout.pitch);

    // Reverse back to slot 2 mid-flight: slot 3's position must remain continuous.
    ctrl.UpdatePointer(SlotCenterScreenX(layout, 2), y);
    EXPECT(std::fabs(ctrl.IconOffsetX(3) - midOffsetSlot3) < 1e-5F);

    for (int i = 0; i < 120; ++i) {
        ctrl.Step(1.0F / 120.0F);
    }
    EXPECT(std::fabs(ctrl.IconOffsetX(3)) < 0.05F);
    EXPECT(std::fabs(ctrl.IconOffsetX(4)) < 0.05F);
    EXPECT(std::fabs(ctrl.IconOffsetX(5)) < 0.05F);
}

}  // namespace

int main() {
    TestCriticalSpringTimeStepInvariantAndZeroOvershoot();
    TestPickupCatchUpAndSymmetricSlotHysteresis();
    TestPeelOffCollapsesDockAndPreservesSidePaddingInvariant();
    TestReleaseCommitFlightAndDotFadeIn();
    TestReleaseOutsideDockReExpandsAndFliesBackToOrigin();
    TestCancelDoesNotTeleportGhost();
    TestMidFlightReversalPreservesContinuity();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d DockReorderAnimation test(s) failed.\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("All DockReorderAnimation tests passed.\n");
    return EXIT_SUCCESS;
}
