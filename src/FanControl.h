#pragma once

#include "FanControlPolicy.h"

#include <Windows.h>

#include <cstdint>
#include <string>
#include <vector>

// Ultra-low-resource native desktop & laptop fan discovery, identification, and
// control engine.
//
// Resource discipline:
// - Does NOT start any thread or probe hardware until the user enables the
//   Fan Control tile (or opens the Fan Control page).
// - When all fans are in Auto (BIOS/driver control) and the UI is closed, the
//   worker parks indefinitely on a condition variable (0% CPU, 0 wakeups/sec).
// - When manual speeds or temperature curves are active, a single
//   BELOW_NORMAL worker wakes every ~2 s, reuses SystemTemps readings, and
//   emits hardware writes only when hysteresis/slew demands a change.
// - Restores every modified fan to BIOS/driver Auto control on clean shutdown.

struct FanChannelSnapshot {
    std::wstring id;          // Stable persistence ID (e.g. "nvapi:0:0", "sio:1", "asus:0")
    std::wstring name;        // Human-readable name (e.g. "RTX 4080 · Fan 1", "CPU Fan")
    fan_policy::FanBackendKind backend = fan_policy::FanBackendKind::Unknown;
    fan_policy::FanTempSource tempSource = fan_policy::FanTempSource::MaxCpuGpu;
    fan_policy::FanControlMode mode = fan_policy::FanControlMode::Auto;
    int rpm = -1;             // Current tachometer RPM, or -1 if unavailable
    int currentPercent = -1;  // Current reported/applied duty %, or -1
    int targetPercent = 50;   // Manual target % (0..100)
    int minPercent = 0;       // Hardware minimum supported %
    int maxPercent = 100;     // Hardware maximum supported %
    int pairedTach = -1;      // Paired tachometer index (for Super I/O identification)
    int identifyDeltaRpm = 0; // Measured RPM delta from last Identify pulse
    int currentTempC = -1;    // Live control temperature (C) driving curve evaluation
    bool hasCustomCurve = false;
    fan_policy::FanCurveArray customCurve = fan_policy::kCurveBalanced;
    bool controllable = false;
    bool identifying = false;

    bool operator==(const FanChannelSnapshot&) const = default;
};

struct FanControlSnapshot {
    std::vector<FanChannelSnapshot> fans;
    std::wstring summarySource;   // e.g. "NVAPI + Nuvoton NCT6798D" or "ASUS WMI"
    std::wstring statusNote;      // Helpful note when no fans or elevation needed
    bool scanning = false;
    bool initialized = false;
    bool anyActiveControl = false;
    bool anyIdentifyActive = false;
    bool needsElevatedHelper = false;
    bool pawnIoMissing = false;
    ULONGLONG stamp = 0;

    bool operator==(const FanControlSnapshot&) const = default;
};

// Configure initial saved rules from dock.ini ("FanSettings"). Does NOT start
// hardware probing until the Fan Control tile is actually visible or active.
void LoadFanControlConfig(const std::wstring& serializedRules);

// Serialize current non-default fan rules for dock.ini persistence.
[[nodiscard]] std::wstring ExportFanControlConfig();

// Notify the fan engine about UI visibility so it can match polling cadence
// (0 ms = sleep when closed & all Auto; 1 s when Fans page is open; 2.5 s when
// Home tile is visible). Posts notifyMsg to notifyHwnd when the snapshot changes.
void UpdateFanControlActivity(HWND notifyHwnd, UINT notifyMsg, bool homeTileVisible,
    bool fansPageOpen) noexcept;

// Copy the latest published snapshot. Returns false if never initialized.
bool LatestFanControlSnapshot(FanControlSnapshot& out);

// Re-scan hardware backends for fans (desktop Super I/O, GPUs, laptop WMI/EC/SMM).
void TriggerFanRescan() noexcept;

// Set a single fan's control mode (Auto / Quiet / Balanced / Performance / Manual).
// For Manual mode, manualPercent (0..100) is applied immediately.
void SetFanChannelMode(int fanIndex, fan_policy::FanControlMode mode, int manualPercent = -1) noexcept;

// Set every controllable fan to a preset mode (Auto / Quiet / Balanced / Performance).
void SetAllFansMode(fan_policy::FanControlMode mode) noexcept;

// Set a custom 5-point fan curve for a single fan (used when in Balanced mode).
void SetFanChannelCurve(int fanIndex, const fan_policy::FanCurveArray& curve,
    bool isCustom = true) noexcept;

// Reset a single fan's Balanced curve back to the built-in default Balanced curve.
void ResetFanChannelCurve(int fanIndex) noexcept;

// Pulse a single fan to 85% for ~3.5 s so the user can physically identify it
// and automatically pair its tachometer channel. Calling again cancels it.
void ToggleFanIdentify(int fanIndex) noexcept;

// Trigger one-time elevation for the existing HoverDockCpuSensor task (which
// also serves PawnIO Super I/O / EC / Dell SMM fan control over a local pipe).
void RequestFanElevatedHelperInstall() noexcept;

// Immediately restore every controlled fan back to BIOS/driver Auto control
// and stop the background worker. Call on dock shutdown / session end.
void ShutdownFanControl() noexcept;

// ---- Elevated helper side (runs inside Dock.exe --cpu-sensor) --------------
// Starts the event-driven named-pipe server thread (0% CPU while idle) that
// provides safe, whitelisted PawnIO Super I/O / ACPI EC / Dell SMM fan access
// to the unelevated HoverDock process for the same user SID.
void StartElevatedFanPipeServer() noexcept;

// Restores any elevated-side modified fans back to BIOS Auto control on exit.
void StopElevatedFanPipeServer() noexcept;

// Ask a running elevated Dock.exe --cpu-sensor pipe server to restore BIOS Auto
// and shut down cleanly (used before in-place updates replace Dock.exe).
bool RequestElevatedFanPipeShutdown() noexcept;

// ---- Reversible Boost integration ------------------------------------------
struct SavedFanChannelMode {
    int index = -1;
    fan_policy::FanControlMode mode = fan_policy::FanControlMode::Auto;
    int targetPercent = 50;
};

struct FanBoostSavedState {
    bool active = false;
    std::vector<SavedFanChannelMode> channels;
};

// If Fan Control is already initialized with controllable fans, saves each
// eligible fan's current mode and switches Auto/Quiet/default-Balanced
// channels to Performance for thermal headroom during Boost. Channels with a
// user-defined custom curve, Manual speed, or Performance mode are untouched.
// Does NOT probe hardware when Fan Control is inactive.
bool TryActivateFanBoost(FanBoostSavedState& saved) noexcept;

// Restores every fan channel recorded by TryActivateFanBoost.
void RestoreFanBoost(const FanBoostSavedState& saved) noexcept;

// Sends a whitelisted Standby List purge request to the elevated
// Dock.exe --cpu-sensor helper pipe (same-user SID DACL). Returns false
// quickly when the elevated helper is not running.
bool RequestElevatedStandbyListPurge() noexcept;
