#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

namespace device_lost_policy {

inline constexpr uint32_t kDxgiErrorDeviceRemoved = 0x887A0005U;        // 2289696773
inline constexpr uint32_t kDxgiErrorDeviceHung = 0x887A0006U;           // 2289696774
inline constexpr uint32_t kDxgiErrorDeviceReset = 0x887A0007U;          // 2289696775
inline constexpr uint32_t kDxgiErrorDriverInternalError = 0x887A0020U;  // 2289696800

inline constexpr uint32_t kInitialRetryDelayMs = 250U;
inline constexpr uint32_t kMaxRetryDelayMs = 5000U;

[[nodiscard]] constexpr bool IsHresultFailed(uint32_t hr) noexcept {
    return (hr & 0x80000000U) != 0U;
}

[[nodiscard]] constexpr bool IsDeviceLostHresult(uint32_t hr) noexcept {
    return hr == kDxgiErrorDeviceRemoved ||
        hr == kDxgiErrorDeviceHung ||
        hr == kDxgiErrorDeviceReset ||
        hr == kDxgiErrorDriverInternalError;
}

// A D3D12/DXGI failure indicates device loss either when the API itself returns
// a DXGI device-removed/reset/hung/driver-internal code, or when the device's
// GetDeviceRemovedReason() is any failing HRESULT (many D3D12 calls surface
// E_OUTOFMEMORY or DXGI_ERROR_INVALID_CALL once the device has been removed).
[[nodiscard]] constexpr bool IsDeviceLost(uint32_t operationHr,
    uint32_t deviceRemovedReasonHr) noexcept {
    return IsDeviceLostHresult(operationHr) || IsHresultFailed(deviceRemovedReasonHr);
}

[[nodiscard]] constexpr uint32_t EffectiveDeviceLostReason(uint32_t operationHr,
    uint32_t deviceRemovedReasonHr) noexcept {
    return IsHresultFailed(deviceRemovedReasonHr) ? deviceRemovedReasonHr : operationHr;
}

// Per D3D12 spec, ID3D12Fence::GetCompletedValue() returns UINT64_MAX once the
// owning device has been removed. Callers must check this before comparing
// completed >= target, otherwise UINT64_MAX looks falsely completed.
[[nodiscard]] constexpr bool IsFenceDeviceRemoved(uint64_t completedValue) noexcept {
    return completedValue == (std::numeric_limits<uint64_t>::max)();
}

[[nodiscard]] constexpr bool IsFenceCompleted(uint64_t completedValue,
    uint64_t targetValue) noexcept {
    return !IsFenceDeviceRemoved(completedValue) && completedValue >= targetValue;
}

// Once the renderer has initialized successfully at least once (proving the
// hardware supports D3D12 FL12_0 + SM6.0), any subsequent initialization error
// during recovery (e.g. Basic Display Adapter active mid-driver-update) should
// retry with backoff instead of terminating the dock. On initial cold boot,
// transient device-lost errors also retry, while permanent unsupported-GPU
// failures remain fatal.
[[nodiscard]] constexpr bool ShouldRecoverFromInitFailure(bool everInitialized,
    bool deviceLost) noexcept {
    return everInitialized || deviceLost;
}

[[nodiscard]] constexpr uint32_t RetryDelayMsForAttempt(uint32_t failureCount) noexcept {
    uint32_t delay = kInitialRetryDelayMs;
    const uint32_t shifts = failureCount < 16U ? failureCount : 16U;
    for (uint32_t i = 0; i < shifts; ++i) {
        if (delay >= kMaxRetryDelayMs / 2U) {
            return kMaxRetryDelayMs;
        }
        delay *= 2U;
    }
    return delay > kMaxRetryDelayMs ? kMaxRetryDelayMs : delay;
}

struct DeviceRecoveryState {
    bool pending = false;
    uint32_t failureCount = 0;
    uint32_t lastReason = 0;

    [[nodiscard]] constexpr bool IsPending() const noexcept {
        return pending;
    }

    [[nodiscard]] constexpr uint32_t OnDeviceLost(uint32_t reason) noexcept {
        pending = true;
        failureCount = 0;
        lastReason = reason;
        return RetryDelayMsForAttempt(0U);
    }

    [[nodiscard]] constexpr uint32_t OnRecoveryFailed(uint32_t reason) noexcept {
        pending = true;
        if (failureCount < (std::numeric_limits<uint32_t>::max)()) {
            ++failureCount;
        }
        if (IsHresultFailed(reason)) {
            lastReason = reason;
        }
        return RetryDelayMsForAttempt(failureCount);
    }

    constexpr void OnRecovered() noexcept {
        pending = false;
        failureCount = 0;
        lastReason = 0;
    }
};

}  // namespace device_lost_policy
