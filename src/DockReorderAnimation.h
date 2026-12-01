// macOS Dock icon re-arrangement animation math (portable; shared with
// DockApp.cpp and DockReorderAnimationTests.cpp).
//
// Replicates macOS Dock's icon drag-to-reorder choreography:
//   * Smooth lift catch-up from the rest slot into 1:1 cursor lock (eliminates
//     the jump when crossing the anti-hitch drag threshold).
//   * Symmetric slot-midpoint hit testing based on the dragged icon's center
//     with hysteresis, so left and right drags feel identical and never chatter.
//   * Velocity-preserving critically damped springs (QuartzCore
//     CASpringAnimation with bounce = 0) on every sibling icon, allowing rapid
//     back-and-forth sweeps with C-infinity continuity and zero overshoot.
//   * Peel-off & re-entry hysteresis when dragging away from the dock: pulling
//     the icon out smoothly closes the gap, shifts all left/right items
//     (including dividers, unpinned apps, trash, tray, weather, and clock)
//     inward by +/- pitch/2, shrinks the Liquid Glass pill symmetrically by
//     pitch/2 on each side using the exact same spring (constant side padding
//     on every frame), and gently dims the floating icon.
//   * On release: inside the dock on a new slot, the floating icon glides
//     smoothly into its destination slot before committing the reorder; outside
//     the dock (or same slot), the glass pill re-expands and siblings part open
//     while the icon flies back into its original slot.
//   * After landing, a running app's indicator dot fades back in smoothly while
//     the dock is already immediately interactive.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace dockreorder {

enum class Phase : uint8_t {
    Idle,
    Dragging,
    SettlingCommit,
    SettlingCancel,
    DotFadeIn,
};

struct RectF {
    float left = 0.0F;
    float top = 0.0F;
    float right = 0.0F;
    float bottom = 0.0F;
};

struct LayoutMetrics {
    int totalIcons = 0;
    int firstReorderSlot = 2;
    int reorderEnd = 2;
    float iconSize = 56.0F;
    float pitch = 74.0F;
    float dockWindowX = 0.0F;
    float dockWindowY = 0.0F;
    RectF pillScreenBounds{};
    std::vector<float> slotLefts;
    float originTopClient = 0.0F;
};

// Exact analytical critically damped spring:
//   x'' + 2*omega*x' + omega^2*(x - target) = 0,  omega = 2*pi / response.
// Matches QuartzCore CASpringAnimation(duration: response, bounce: 0.0):
// time-step invariant across 60..240 Hz, zero overshoot from rest, and
// velocity-preserving when targets reverse mid-flight.
struct CriticalSpring {
    float value = 0.0F;
    float velocity = 0.0F;

    void Reset(float v) noexcept {
        value = v;
        velocity = 0.0F;
    }

    // Shared exp(-omega * dt) kernel so all springs with the same responseSec
    // (e.g. 28 sibling icons + pill inset) compute std::exp once per frame.
    struct StepKernel {
        float omega = 0.0F;
        float dt = 0.0F;
        float env = 1.0F;

        [[nodiscard]] static StepKernel Make(float responseSec, float dtSec) noexcept {
            constexpr float kTwoPi = 6.283185307179586F;
            const float w = kTwoPi / std::max(responseSec, 0.01F);
            return {w, dtSec, std::exp(-w * dtSec)};
        }
    };

    void StepWith(float target, const StepKernel& k) noexcept {
        const float x0 = value - target;
        const float v0 = velocity;
        const float b = v0 + k.omega * x0;
        value = target + k.env * (x0 + b * k.dt);
        velocity = k.env * (v0 - k.omega * b * k.dt);
    }

    void Step(float target, float responseSec, float dt) noexcept {
        if (dt <= 0.0F) {
            return;
        }
        StepWith(target, StepKernel::Make(responseSec, dt));
    }

    [[nodiscard]] bool AtRest(float target) const noexcept {
        return value == target && velocity == 0.0F;
    }

    [[nodiscard]] bool Settled(float target, float posEps, float velEps) const noexcept {
        return std::fabs(value - target) <= posEps && std::fabs(velocity) <= velEps;
    }
};

struct StepResult {
    bool needsMoreFrames = false;
    bool commitReady = false;
    bool cancelReady = false;
    int landedSlot = -1;
};

class Controller {
public:
    static constexpr float kSiblingResponseSec = 0.24F;
    static constexpr float kCatchUpResponseSec = 0.09F;
    static constexpr float kDropSettleResponseSec = 0.22F;
    static constexpr float kCancelSnapResponseSec = 0.27F;
    static constexpr float kOpacityResponseSec = 0.17F;
    static constexpr float kOutsideOpacity = 0.72F;
    static constexpr float kDotFadeInDurationSec = 0.18F;
    static constexpr float kSlotHysteresisRatio = 0.10F;
    static constexpr float kPeelTopOutRatio = 0.85F;
    static constexpr float kPeelTopInRatio = 0.55F;
    static constexpr float kPeelSideOutRatio = 0.90F;
    static constexpr float kPeelSideInRatio = 0.60F;
    static constexpr float kMaxDownwardYieldRatio = 0.07F;

    void Reset() noexcept {
        m_phase = Phase::Idle;
        m_layout.totalIcons = 0;
        m_layout.firstReorderSlot = 2;
        m_layout.reorderEnd = 2;
        m_layout.iconSize = 56.0F;
        m_layout.pitch = 74.0F;
        m_layout.dockWindowX = 0.0F;
        m_layout.dockWindowY = 0.0F;
        m_layout.pillScreenBounds = {};
        m_layout.slotLefts.clear();
        m_layout.originTopClient = 0.0F;
        m_draggedSlot = -1;
        m_targetSlot = -1;
        m_settleDestSlot = -1;
        m_inDock = true;
        m_releasedOutsideDock = false;
        m_grabOffsetX = 0.0F;
        m_grabOffsetY = 0.0F;
        m_rawCursorX = 0.0F;
        m_rawCursorY = 0.0F;
        m_ghostPosX = 0.0F;
        m_ghostPosY = 0.0F;
        m_destScreenX = 0.0F;
        m_destScreenY = 0.0F;
        m_catchUpX.Reset(0.0F);
        m_catchUpY.Reset(0.0F);
        m_ghostFlightX.Reset(0.0F);
        m_ghostFlightY.Reset(0.0F);
        m_pillInset.Reset(0.0F);
        m_ghostOpacity.Reset(1.0F);
        m_siblings.clear();
        m_siblingsDirty = false;
        m_dirtyBegin = 0;
        m_dirtyEnd = 0;
        m_dotFadeSlot = -1;
        m_dotFadeElapsed = 0.0F;
        m_dotFadeAlpha = 1.0F;
    }

    bool Begin(const LayoutMetrics& layout, int draggedSlot, float grabOffsetX, float grabOffsetY,
        float cursorScreenX, float cursorScreenY) {
        Reset();
        if (layout.totalIcons <= 0 ||
            static_cast<int>(layout.slotLefts.size()) != layout.totalIcons ||
            draggedSlot < layout.firstReorderSlot || draggedSlot >= layout.reorderEnd ||
            draggedSlot >= layout.totalIcons) {
            return false;
        }

        m_layout.totalIcons = layout.totalIcons;
        m_layout.firstReorderSlot = layout.firstReorderSlot;
        m_layout.reorderEnd = layout.reorderEnd;
        m_layout.iconSize = std::max(1.0F, layout.iconSize);
        m_layout.pitch = std::max(1.0F, layout.pitch);
        m_layout.dockWindowX = layout.dockWindowX;
        m_layout.dockWindowY = layout.dockWindowY;
        m_layout.pillScreenBounds = layout.pillScreenBounds;
        m_layout.slotLefts.assign(layout.slotLefts.begin(), layout.slotLefts.end());
        m_layout.originTopClient = layout.originTopClient;
        m_draggedSlot = draggedSlot;
        m_targetSlot = draggedSlot;
        m_inDock = true;
        m_grabOffsetX = grabOffsetX;
        m_grabOffsetY = grabOffsetY;
        m_siblings.assign(static_cast<size_t>(layout.totalIcons), CriticalSpring{});

        const float originScreenX = layout.dockWindowX + layout.slotLefts[static_cast<size_t>(draggedSlot)];
        const float originScreenY = layout.dockWindowY + layout.originTopClient;
        m_rawCursorX = cursorScreenX - grabOffsetX;
        m_rawCursorY = ClampDragY(cursorScreenY - grabOffsetY);
        // Start visually flush with the rest slot and glide into 1:1 cursor lock.
        m_catchUpX.Reset(originScreenX - m_rawCursorX);
        m_catchUpY.Reset(originScreenY - m_rawCursorY);
        m_ghostPosX = originScreenX;
        m_ghostPosY = originScreenY;
        m_pillInset.Reset(0.0F);
        m_ghostOpacity.Reset(1.0F);
        m_siblingsDirty = false;
        m_dirtyBegin = 0;
        m_dirtyEnd = 0;
        m_phase = Phase::Dragging;

        UpdatePointer(cursorScreenX, cursorScreenY);
        return true;
    }

    // Updates cursor position during Dragging. Returns true when any spring
    // still needs animation ticks.
    bool UpdatePointer(float cursorScreenX, float cursorScreenY) noexcept {
        if (m_phase != Phase::Dragging) {
            return false;
        }

        m_rawCursorX = cursorScreenX - m_grabOffsetX;
        m_rawCursorY = ClampDragY(cursorScreenY - m_grabOffsetY);
        m_ghostPosX = m_rawCursorX + m_catchUpX.value;
        m_ghostPosY = m_rawCursorY + m_catchUpY.value;

        const float iconCenterScreenX = m_rawCursorX + 0.5F * m_layout.iconSize;
        const float iconCenterScreenY = m_rawCursorY + 0.5F * m_layout.iconSize;
        const bool wasInDock = m_inDock;
        const int prevTarget = m_targetSlot;
        m_inDock = EvaluateInDock(iconCenterScreenX, iconCenterScreenY, wasInDock);

        if (m_inDock) {
            const float centerClientX = iconCenterScreenX - m_layout.dockWindowX;
            if (!wasInDock) {
                m_targetSlot = NearestReorderSlot(centerClientX);
            } else {
                m_targetSlot = AdvanceReorderSlotWithHysteresis(centerClientX, m_targetSlot);
            }
        }
        if (m_inDock != wasInDock) {
            MarkDirtyRange(0, m_layout.totalIcons);
        } else if (m_targetSlot != prevTarget) {
            const int lo = std::min(std::min(m_draggedSlot, prevTarget), m_targetSlot);
            const int hi = std::max(std::max(m_draggedSlot, prevTarget), m_targetSlot) + 1;
            MarkDirtyRange(std::max(lo, m_layout.firstReorderSlot),
                std::min(hi, m_layout.reorderEnd));
        }

        return HasUnsettledSprings();
    }

    void Release(float cursorScreenX, float cursorScreenY) noexcept {
        if (m_phase != Phase::Dragging) {
            return;
        }

        UpdatePointer(cursorScreenX, cursorScreenY);
        m_releasedOutsideDock = !m_inDock;

        if (m_inDock && m_targetSlot != m_draggedSlot) {
            m_phase = Phase::SettlingCommit;
            m_settleDestSlot = m_targetSlot;
        } else {
            m_phase = Phase::SettlingCancel;
            // Re-open the dock pill and original slot while the icon flies home.
            m_inDock = true;
            m_targetSlot = m_draggedSlot;
            m_settleDestSlot = m_draggedSlot;
            MarkDirtyRange(0, m_layout.totalIcons);
        }

        m_destScreenX = m_layout.dockWindowX +
            m_layout.slotLefts[static_cast<size_t>(m_settleDestSlot)];
        m_destScreenY = m_layout.dockWindowY + m_layout.originTopClient;
        m_ghostFlightX.Reset(m_ghostPosX);
        m_ghostFlightY.Reset(m_ghostPosY);
        m_catchUpX.Reset(0.0F);
        m_catchUpY.Reset(0.0F);
    }

    // Cancels an active drag (e.g. capture loss), flying the icon smoothly
    // from its current floating position back to its original slot while
    // re-expanding the dock pill and parting siblings back open.
    void Cancel() noexcept {
        if (m_phase != Phase::Dragging) {
            return;
        }
        m_releasedOutsideDock = !m_inDock;
        m_phase = Phase::SettlingCancel;
        m_inDock = true;
        m_targetSlot = m_draggedSlot;
        m_settleDestSlot = m_draggedSlot;
        MarkDirtyRange(0, m_layout.totalIcons);
        m_destScreenX = m_layout.dockWindowX +
            m_layout.slotLefts[static_cast<size_t>(m_settleDestSlot)];
        m_destScreenY = m_layout.dockWindowY + m_layout.originTopClient;
        m_ghostFlightX.Reset(m_ghostPosX);
        m_ghostFlightY.Reset(m_ghostPosY);
        m_catchUpX.Reset(0.0F);
        m_catchUpY.Reset(0.0F);
    }

    void BeginDotFadeIn(int slotIndex) noexcept {
        if (slotIndex < 0) {
            m_dotFadeSlot = -1;
            m_dotFadeAlpha = 1.0F;
            if (m_phase == Phase::DotFadeIn) {
                m_phase = Phase::Idle;
            }
            return;
        }
        m_phase = Phase::DotFadeIn;
        m_dotFadeSlot = slotIndex;
        m_dotFadeElapsed = 0.0F;
        m_dotFadeAlpha = 0.0F;
    }

    void CancelDotFadeIn() noexcept {
        if (m_phase == Phase::DotFadeIn) {
            m_phase = Phase::Idle;
        }
        m_dotFadeSlot = -1;
        m_dotFadeElapsed = 0.0F;
        m_dotFadeAlpha = 1.0F;
    }

    bool SyncLayout(const LayoutMetrics& newLayout, int newDraggedSlot) {
        if (m_phase != Phase::Dragging) {
            Reset();
            return false;
        }
        if (newLayout.totalIcons <= 0 ||
            static_cast<int>(newLayout.slotLefts.size()) != newLayout.totalIcons ||
            newDraggedSlot < newLayout.firstReorderSlot || newDraggedSlot >= newLayout.reorderEnd ||
            newDraggedSlot >= newLayout.totalIcons) {
            Reset();
            return false;
        }
        m_layout = newLayout;
        m_layout.iconSize = std::max(1.0F, newLayout.iconSize);
        m_layout.pitch = std::max(1.0F, newLayout.pitch);
        m_draggedSlot = newDraggedSlot;
        m_targetSlot = std::clamp(m_targetSlot, newLayout.firstReorderSlot,
            std::max(newLayout.firstReorderSlot, newLayout.reorderEnd - 1));
        m_siblings.assign(static_cast<size_t>(newLayout.totalIcons), CriticalSpring{});
        for (int i = 0; i < m_layout.totalIcons; ++i) {
            if (i != m_draggedSlot) {
                m_siblings[static_cast<size_t>(i)].Reset(TargetOffsetForIcon(i));
            }
        }
        m_pillInset.Reset(TargetPillInset());
        m_siblingsDirty = false;
        m_dirtyBegin = 0;
        m_dirtyEnd = 0;
        return true;
    }

    StepResult Step(float dt) noexcept {
        StepResult result{};
        dt = std::clamp(dt, 0.0F, 0.05F);

        if (m_phase == Phase::Idle) {
            return result;
        }

        if (m_phase == Phase::DotFadeIn) {
            m_dotFadeElapsed += dt;
            const float t = std::clamp(m_dotFadeElapsed / kDotFadeInDurationSec, 0.0F, 1.0F);
            // Smooth ease-out curve for the running indicator reappearance.
            m_dotFadeAlpha = t * t * (3.0F - 2.0F * t);
            if (t >= 1.0F) {
                m_phase = Phase::Idle;
                m_dotFadeSlot = -1;
                m_dotFadeAlpha = 1.0F;
                result.needsMoreFrames = false;
            } else {
                result.needsMoreFrames = true;
            }
            return result;
        }

        const bool settling = (m_phase == Phase::SettlingCommit || m_phase == Phase::SettlingCancel);
        bool anyMoving = false;

        if (!settling) {
            const bool needX = !m_catchUpX.AtRest(0.0F) && !m_catchUpX.Settled(0.0F, 0.15F, 4.0F);
            const bool needY = !m_catchUpY.AtRest(0.0F) && !m_catchUpY.Settled(0.0F, 0.15F, 4.0F);
            if ((needX || needY) && dt > 0.0F) {
                const auto catchKernel = CachedKernel(kCatchUpResponseSec, dt, m_cachedCatchUp);
                if (needX) {
                    m_catchUpX.StepWith(0.0F, catchKernel);
                    if (m_catchUpX.Settled(0.0F, 0.15F, 4.0F)) {
                        m_catchUpX.Reset(0.0F);
                    } else {
                        anyMoving = true;
                    }
                }
                if (needY) {
                    m_catchUpY.StepWith(0.0F, catchKernel);
                    if (m_catchUpY.Settled(0.0F, 0.15F, 4.0F)) {
                        m_catchUpY.Reset(0.0F);
                    } else {
                        anyMoving = true;
                    }
                }
            } else if (needX || needY) {
                anyMoving = true;
            }
            m_ghostPosX = m_rawCursorX + m_catchUpX.value;
            m_ghostPosY = m_rawCursorY + m_catchUpY.value;
        } else {
            const bool needX = !m_ghostFlightX.AtRest(m_destScreenX);
            const bool needY = !m_ghostFlightY.AtRest(m_destScreenY);
            if ((needX || needY) && dt > 0.0F) {
                const bool cancelOutside = (m_phase == Phase::SettlingCancel && m_releasedOutsideDock);
                const auto flightKernel = cancelOutside
                    ? CachedKernel(kCancelSnapResponseSec, dt, m_cachedCancelSnap)
                    : CachedKernel(kDropSettleResponseSec, dt, m_cachedDropSettle);
                if (needX) {
                    m_ghostFlightX.StepWith(m_destScreenX, flightKernel);
                    if (m_ghostFlightX.Settled(m_destScreenX, 0.35F, 6.0F)) {
                        m_ghostFlightX.Reset(m_destScreenX);
                    } else {
                        anyMoving = true;
                    }
                }
                if (needY) {
                    m_ghostFlightY.StepWith(m_destScreenY, flightKernel);
                    if (m_ghostFlightY.Settled(m_destScreenY, 0.35F, 6.0F)) {
                        m_ghostFlightY.Reset(m_destScreenY);
                    } else {
                        anyMoving = true;
                    }
                }
            } else if (needX || needY) {
                anyMoving = true;
            }
            m_ghostPosX = m_ghostFlightX.value;
            m_ghostPosY = m_ghostFlightY.value;
        }

        const float opacityTarget = TargetGhostOpacity();
        if (!m_ghostOpacity.AtRest(opacityTarget)) {
            if (dt > 0.0F) {
                m_ghostOpacity.StepWith(opacityTarget,
                    CachedKernel(kOpacityResponseSec, dt, m_cachedOpacity));
            }
            if (m_ghostOpacity.Settled(opacityTarget, 0.004F, 0.02F)) {
                m_ghostOpacity.Reset(opacityTarget);
            } else {
                anyMoving = true;
            }
        }

        const float pillTarget = TargetPillInset();
        if (!m_pillInset.AtRest(pillTarget)) {
            if (dt > 0.0F) {
                m_pillInset.StepWith(pillTarget,
                    CachedKernel(kSiblingResponseSec, dt, m_cachedSibling));
            }
            if (m_pillInset.Settled(pillTarget, 0.30F, 6.0F)) {
                m_pillInset.Reset(pillTarget);
            } else {
                anyMoving = true;
            }
        }

        if (m_siblingsDirty) {
            const int totalIcons = m_layout.totalIcons;
            const int dragged = m_draggedSlot;
            const float pitch = m_layout.pitch;
            const bool inDock = m_inDock;
            int shiftStart = 0;
            int shiftEnd = 0;
            float shiftAmount = 0.0F;
            if (inDock) {
                if (dragged < m_targetSlot) {
                    shiftStart = std::max(dragged + 1, m_layout.firstReorderSlot);
                    shiftEnd = std::min(m_targetSlot + 1, m_layout.reorderEnd);
                    shiftAmount = -pitch;
                } else if (m_targetSlot < dragged) {
                    shiftStart = std::max(m_targetSlot, m_layout.firstReorderSlot);
                    shiftEnd = std::min(dragged, m_layout.reorderEnd);
                    shiftAmount = pitch;
                }
            }
            const float halfPitch = 0.5F * pitch;
            CriticalSpring* springs = m_siblings.data();
            int nextBegin = totalIcons;
            int nextEnd = 0;
            const auto siblingKernel = dt > 0.0F
                ? CachedKernel(kSiblingResponseSec, dt, m_cachedSibling)
                : CriticalSpring::StepKernel{};
            const int loopBegin = std::max(0, m_dirtyBegin);
            const int loopEnd = std::min(totalIcons, m_dirtyEnd);
            for (int i = loopBegin; i < loopEnd; ++i) {
                if (i == dragged) {
                    continue;
                }
                const float target = inDock
                    ? ((i >= shiftStart && i < shiftEnd) ? shiftAmount : 0.0F)
                    : (i < dragged ? halfPitch : -halfPitch);
                CriticalSpring& spring = springs[i];
                if (spring.AtRest(target)) {
                    continue;
                }
                if (dt > 0.0F) {
                    spring.StepWith(target, siblingKernel);
                }
                if (spring.Settled(target, 0.30F, 6.0F)) {
                    spring.Reset(target);
                } else {
                    if (i < nextBegin) nextBegin = i;
                    nextEnd = i + 1;
                }
            }
            m_dirtyBegin = nextBegin;
            m_dirtyEnd = nextEnd;
            m_siblingsDirty = nextBegin < nextEnd;
            anyMoving = anyMoving || m_siblingsDirty;
        }

        if (settling && !anyMoving) {
            const bool wasCommit = (m_phase == Phase::SettlingCommit);
            const int landed = m_settleDestSlot;
            m_phase = Phase::Idle;
            result.needsMoreFrames = false;
            result.commitReady = wasCommit;
            result.cancelReady = !wasCommit;
            result.landedSlot = landed;
            return result;
        }

        result.needsMoreFrames = anyMoving;
        return result;
    }

    [[nodiscard]] Phase CurrentPhase() const noexcept { return m_phase; }
    [[nodiscard]] bool IsDragging() const noexcept { return m_phase == Phase::Dragging; }
    [[nodiscard]] bool IsSettling() const noexcept {
        return m_phase == Phase::SettlingCommit || m_phase == Phase::SettlingCancel;
    }
    [[nodiscard]] bool IsDragOrSettling() const noexcept { return IsDragging() || IsSettling(); }
    [[nodiscard]] bool IsDotFadingIn() const noexcept { return m_phase == Phase::DotFadeIn; }
    [[nodiscard]] bool IsInDock() const noexcept { return m_inDock; }
    [[nodiscard]] int DraggedSlot() const noexcept { return m_draggedSlot; }
    [[nodiscard]] int TargetSlot() const noexcept { return m_targetSlot; }
    [[nodiscard]] int SettleDestSlot() const noexcept { return m_settleDestSlot; }

    // Maps (draggedSlot, targetSlot) into the pre-erase insertion index
    // expected by DockApp::CompleteDrag().
    [[nodiscard]] int InsertionIndex() const noexcept {
        if (m_draggedSlot < 0) {
            return -1;
        }
        const int slot = IsSettling() ? m_settleDestSlot : m_targetSlot;
        if (!m_inDock || slot < 0) {
            return -1;
        }
        if (slot > m_draggedSlot) {
            return slot + 1;
        }
        return slot;
    }

    [[nodiscard]] float GhostScreenLeft() const noexcept { return m_ghostPosX; }
    [[nodiscard]] float GhostScreenTop() const noexcept { return m_ghostPosY; }
    [[nodiscard]] float GhostOpacity() const noexcept {
        return std::clamp(m_ghostOpacity.value, 0.0F, 1.0F);
    }
    [[nodiscard]] float PillHalfWidthInsetPx() const noexcept {
        return IsDragOrSettling() ? std::max(0.0F, m_pillInset.value) : 0.0F;
    }

    [[nodiscard]] float IconOffsetX(int index) const noexcept {
        if (!IsDragOrSettling() || index < 0 || index >= static_cast<int>(m_siblings.size())) {
            return 0.0F;
        }
        return m_siblings[static_cast<size_t>(index)].value;
    }

    [[nodiscard]] float RunningDotAlphaFor(int index) const noexcept {
        if (m_phase == Phase::DotFadeIn && index == m_dotFadeSlot) {
            return m_dotFadeAlpha;
        }
        return 1.0F;
    }

    [[nodiscard]] float TargetOffsetForIcon(int index) const noexcept {
        if (m_draggedSlot < 0 || index == m_draggedSlot) {
            return 0.0F;
        }
        if (!m_inDock) {
            // Collapsed dock: icons to the left shift right by pitch/2 and
            // icons to the right shift left by pitch/2, matching the pill
            // half-width inset symmetrically.
            return index < m_draggedSlot ? (0.5F * m_layout.pitch) : (-0.5F * m_layout.pitch);
        }
        if (index < m_layout.firstReorderSlot || index >= m_layout.reorderEnd) {
            return 0.0F;
        }
        if (m_draggedSlot < m_targetSlot) {
            if (index > m_draggedSlot && index <= m_targetSlot) {
                return -m_layout.pitch;
            }
        } else if (m_targetSlot < m_draggedSlot) {
            if (index >= m_targetSlot && index < m_draggedSlot) {
                return m_layout.pitch;
            }
        }
        return 0.0F;
    }

    [[nodiscard]] float TargetPillInset() const noexcept {
        if (!IsDragOrSettling()) {
            return 0.0F;
        }
        return m_inDock ? 0.0F : (0.5F * m_layout.pitch);
    }

    [[nodiscard]] float TargetGhostOpacity() const noexcept {
        if (IsSettling()) {
            return 1.0F;
        }
        return m_inDock ? 1.0F : kOutsideOpacity;
    }

    [[nodiscard]] bool HasUnsettledSprings() const noexcept {
        if (m_phase == Phase::DotFadeIn) {
            return true;
        }
        if (IsSettling()) {
            return true;
        }
        if (m_phase != Phase::Dragging) {
            return false;
        }
        if (!m_catchUpX.Settled(0.0F, 0.15F, 4.0F) || !m_catchUpY.Settled(0.0F, 0.15F, 4.0F)) {
            return true;
        }
        if (!m_ghostOpacity.Settled(TargetGhostOpacity(), 0.004F, 0.02F)) {
            return true;
        }
        if (!m_pillInset.Settled(TargetPillInset(), 0.30F, 6.0F)) {
            return true;
        }
        return m_siblingsDirty;
    }

private:
    static CriticalSpring::StepKernel CachedKernel(float responseSec, float dt,
        CriticalSpring::StepKernel& slot) noexcept {
        if (slot.dt != dt || slot.omega == 0.0F) {
            slot = CriticalSpring::StepKernel::Make(responseSec, dt);
        }
        return slot;
    }

    void MarkDirtyRange(int begin, int end) noexcept {
        if (begin >= end) {
            return;
        }
        if (!m_siblingsDirty) {
            m_dirtyBegin = begin;
            m_dirtyEnd = end;
            m_siblingsDirty = true;
        } else {
            m_dirtyBegin = std::min(m_dirtyBegin, begin);
            m_dirtyEnd = std::max(m_dirtyEnd, end);
        }
    }
    [[nodiscard]] float ClampDragY(float rawTopScreen) const noexcept {
        const float originScreenY = m_layout.dockWindowY + m_layout.originTopClient;
        const float maxTop = originScreenY + kMaxDownwardYieldRatio * m_layout.iconSize;
        return std::min(rawTopScreen, maxTop);
    }

    [[nodiscard]] bool EvaluateInDock(float centerScreenX, float centerScreenY,
        bool currentlyInDock) const noexcept {
        const float topMargin = (currentlyInDock ? kPeelTopOutRatio : kPeelTopInRatio) * m_layout.iconSize;
        const float sideMargin = (currentlyInDock ? kPeelSideOutRatio : kPeelSideInRatio) * m_layout.iconSize;
        if (centerScreenY < m_layout.pillScreenBounds.top - topMargin) {
            return false;
        }
        if (centerScreenX < m_layout.pillScreenBounds.left - sideMargin ||
            centerScreenX > m_layout.pillScreenBounds.right + sideMargin) {
            return false;
        }
        return true;
    }

    [[nodiscard]] float SlotCenterClientX(int slot) const noexcept {
        return m_layout.slotLefts[static_cast<size_t>(slot)] + 0.5F * m_layout.iconSize;
    }

    [[nodiscard]] int NearestReorderSlot(float centerClientX) const noexcept {
        const int first = m_layout.firstReorderSlot;
        const int last = std::max(first, m_layout.reorderEnd - 1);
        int best = first;
        float bestDist = std::fabs(centerClientX - SlotCenterClientX(first));
        for (int s = first + 1; s <= last; ++s) {
            const float dist = std::fabs(centerClientX - SlotCenterClientX(s));
            if (dist < bestDist) {
                bestDist = dist;
                best = s;
            }
        }
        return best;
    }

    [[nodiscard]] int AdvanceReorderSlotWithHysteresis(float centerClientX,
        int currentSlot) const noexcept {
        const int first = m_layout.firstReorderSlot;
        const int last = std::max(first, m_layout.reorderEnd - 1);
        int slot = std::clamp(currentSlot, first, last);
        const float hyst = kSlotHysteresisRatio * m_layout.pitch;
        while (slot < last) {
            const float mid = 0.5F * (SlotCenterClientX(slot) + SlotCenterClientX(slot + 1));
            if (centerClientX > mid + hyst) {
                ++slot;
            } else {
                break;
            }
        }
        while (slot > first) {
            const float mid = 0.5F * (SlotCenterClientX(slot - 1) + SlotCenterClientX(slot));
            if (centerClientX < mid - hyst) {
                --slot;
            } else {
                break;
            }
        }
        return slot;
    }

    Phase m_phase = Phase::Idle;
    LayoutMetrics m_layout{};
    int m_draggedSlot = -1;
    int m_targetSlot = -1;
    int m_settleDestSlot = -1;
    bool m_inDock = true;
    bool m_releasedOutsideDock = false;
    float m_grabOffsetX = 0.0F;
    float m_grabOffsetY = 0.0F;
    float m_rawCursorX = 0.0F;
    float m_rawCursorY = 0.0F;
    float m_ghostPosX = 0.0F;
    float m_ghostPosY = 0.0F;
    float m_destScreenX = 0.0F;
    float m_destScreenY = 0.0F;
    CriticalSpring m_catchUpX{};
    CriticalSpring m_catchUpY{};
    CriticalSpring m_ghostFlightX{};
    CriticalSpring m_ghostFlightY{};
    CriticalSpring m_pillInset{};
    CriticalSpring m_ghostOpacity{1.0F, 0.0F};
    std::vector<CriticalSpring> m_siblings;
    bool m_siblingsDirty = false;
    int m_dirtyBegin = 0;
    int m_dirtyEnd = 0;
    CriticalSpring::StepKernel m_cachedSibling{};
    CriticalSpring::StepKernel m_cachedCatchUp{};
    CriticalSpring::StepKernel m_cachedOpacity{};
    CriticalSpring::StepKernel m_cachedDropSettle{};
    CriticalSpring::StepKernel m_cachedCancelSnap{};
    int m_dotFadeSlot = -1;
    float m_dotFadeElapsed = 0.0F;
    float m_dotFadeAlpha = 1.0F;
};

}  // namespace dockreorder
