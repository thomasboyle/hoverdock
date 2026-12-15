// DeviceLostPolicy unit tests (portable; also built on Windows with -DDOCK_BUILD_TESTS=ON).

#include "DeviceLostPolicy.h"

#include <cstdio>
#include <limits>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                   \
    do {                                                                                    \
        if (!(condition)) {                                                                 \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (false)

void TestDeviceLostHresultClassification() {
    using namespace device_lost_policy;

    // Exact HRESULT reported in the crash ("Signal GPU flush fence failed HRESULT 2289696773").
    EXPECT(kDxgiErrorDeviceRemoved == 2289696773U);
    EXPECT(IsDeviceLostHresult(2289696773U));
    EXPECT(IsDeviceLostHresult(kDxgiErrorDeviceHung));
    EXPECT(IsDeviceLostHresult(kDxgiErrorDeviceReset));
    EXPECT(IsDeviceLostHresult(kDxgiErrorDriverInternalError));

    // Ordinary non-device-lost HRESULTs must not be classified as device loss on their own.
    EXPECT(!IsDeviceLostHresult(0x00000000U));  // S_OK
    EXPECT(!IsDeviceLostHresult(0x8007000EU));  // E_OUTOFMEMORY
    EXPECT(!IsDeviceLostHresult(0x887A0001U));  // DXGI_ERROR_INVALID_CALL
    EXPECT(!IsDeviceLostHresult(0x887A000AU));  // DXGI_ERROR_WAS_STILL_DRAWING

    // When GetDeviceRemovedReason() returns a failing HRESULT, even an otherwise generic
    // operation failure (E_OUTOFMEMORY / DXGI_ERROR_INVALID_CALL) is device loss, and
    // EffectiveDeviceLostReason prefers the driver's specific removal reason.
    EXPECT(IsDeviceLost(0x8007000EU, kDxgiErrorDeviceReset));
    EXPECT(EffectiveDeviceLostReason(0x8007000EU, kDxgiErrorDeviceReset) == kDxgiErrorDeviceReset);
    EXPECT(IsDeviceLost(kDxgiErrorDeviceRemoved, 0x00000000U));
    EXPECT(EffectiveDeviceLostReason(kDxgiErrorDeviceRemoved, 0x00000000U) ==
        kDxgiErrorDeviceRemoved);
    EXPECT(!IsDeviceLost(0x8007000EU, 0x00000000U));
}

void TestFenceRemovedDetection() {
    using namespace device_lost_policy;

    constexpr uint64_t kRemoved = (std::numeric_limits<uint64_t>::max)();
    EXPECT(IsFenceDeviceRemoved(kRemoved));
    EXPECT(!IsFenceDeviceRemoved(0ULL));
    EXPECT(!IsFenceDeviceRemoved(kRemoved - 1ULL));

    // UINT64_MAX must never be treated as a completed fence value.
    EXPECT(!IsFenceCompleted(kRemoved, 0ULL));
    EXPECT(!IsFenceCompleted(kRemoved, 1ULL));
    EXPECT(!IsFenceCompleted(kRemoved, kRemoved));

    // Normal fence comparisons behave normally.
    EXPECT(IsFenceCompleted(0ULL, 0ULL));
    EXPECT(!IsFenceCompleted(4ULL, 5ULL));
    EXPECT(IsFenceCompleted(5ULL, 5ULL));
    EXPECT(IsFenceCompleted(6ULL, 5ULL));
}

void TestInitFailureRecoveryPolicy() {
    using namespace device_lost_policy;

    // Cold boot on an unsupported GPU (never initialized, not device-lost) stays fatal.
    EXPECT(!ShouldRecoverFromInitFailure(false, false));
    // Cold boot hitting transient device loss retries.
    EXPECT(ShouldRecoverFromInitFailure(false, true));
    // Once initialized at least once, any recovery error (including Basic Display Adapter
    // during a GPU driver update) retries rather than terminating the dock.
    EXPECT(ShouldRecoverFromInitFailure(true, false));
    EXPECT(ShouldRecoverFromInitFailure(true, true));
}

void TestRecoveryBackoffStateMachine() {
    using namespace device_lost_policy;

    DeviceRecoveryState state{};
    EXPECT(!state.IsPending());

    // Initial loss schedules a short retry so TDR/driver teardown can settle.
    EXPECT(state.OnDeviceLost(kDxgiErrorDeviceRemoved) == 250U);
    EXPECT(state.IsPending());
    EXPECT(state.lastReason == kDxgiErrorDeviceRemoved);

    // Consecutive failures back off exponentially and cap at kMaxRetryDelayMs.
    EXPECT(state.OnRecoveryFailed(kDxgiErrorDeviceReset) == 500U);
    EXPECT(state.lastReason == kDxgiErrorDeviceReset);
    EXPECT(state.OnRecoveryFailed(0U) == 1000U);
    EXPECT(state.lastReason == kDxgiErrorDeviceReset);  // preserves last failed reason
    EXPECT(state.OnRecoveryFailed(0U) == 2000U);
    EXPECT(state.OnRecoveryFailed(0U) == 4000U);
    EXPECT(state.OnRecoveryFailed(0U) == kMaxRetryDelayMs);
    EXPECT(state.OnRecoveryFailed(0U) == kMaxRetryDelayMs);

    // Recovery clears pending state and resets backoff for any future GPU reset.
    state.OnRecovered();
    EXPECT(!state.IsPending());
    EXPECT(state.failureCount == 0U);
    EXPECT(state.lastReason == 0U);
    EXPECT(state.OnDeviceLost(kDxgiErrorDeviceHung) == 250U);
}

}  // namespace

int main() {
    TestDeviceLostHresultClassification();
    TestFenceRemovedDetection();
    TestInitFailureRecoveryPolicy();
    TestRecoveryBackoffStateMachine();
    if (g_failures != 0) {
        std::fprintf(stderr, "DeviceLostPolicyTests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("DeviceLostPolicyTests: all passed\n");
    return 0;
}
