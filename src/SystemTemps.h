#pragma once

#include <Windows.h>

#include <string>
#include <vector>

// CPU / GPU temperatures and package/board watts for the Quick Settings home
// tile. All sensor I/O (WMI, PDH, NVML, nvidia-smi, PawnIO, shared memory) runs
// on one background worker; the UI thread only takes a mutex to read the latest
// published values.
//
// Task Manager (Windows 11 Performance) shows GPU temperature via the WDDM /
// graphics-driver path (same family as NVML) but does NOT expose a CPU package
// Celsius reading -- confirmed on 25H2 build 26200 (taskmgr has gpuTemperature*
// strings only). There is no public WinRT / CallNtPowerInformation / documented
// Kernel Performance API for Intel package die temp. ACPI Thermal Zone counters
// (the Performance Monitor "Thermal Zone Information" set) are often a fixed
// motherboard placeholder on desktop boards.
//
// CPU temperature (prefer real package/die sensors; skip the fixed ACPI
// 27.85 C / 301.0 K placeholder many Z390 boards report):
//   1. LibreHardwareMonitor / OpenHardwareMonitor WMI (needs LHM/OHM GUI running).
//   2. Native PawnIO path (LibreHardwareMonitor algorithm), vendor-selected via
//      CPUID: Intel loads IntelMSR (IA32_PACKAGE_THERM_STATUS /
//      IA32_TEMPERATURE_TARGET -> "CPU Package"); AMD Zen family 17h/19h/1Ah
//      loads AMDFamily17 and reads SMN THM_TCON_CUR_TMP (Tctl/Tdie).
//      CreateFile requires elevation on Windows; when Dock is not elevated a
//      one-time UAC installs scheduled task HoverDockCpuSensor (ONLOGON /
//      RL HIGHEST) that runs Dock.exe --cpu-sensor (same binary, no .NET) and
//      serves live CPU package temperature on demand over a same-user named
//      pipe (zero idle CPU, zero disk writes).
//   3. Core Temp shared memory ("CoreTempMappingObject") when Core Temp is
//      running -- max core reading, converted from F / delta-to-TjMax.
//   4. HWiNFO shared memory ("Global\HWiNFO_SENS_SM2") when Shared Memory
//      Support is enabled -- prefers "CPU Package" / Tctl/Tdie labels.
//   5. MSAcpi_ThermalZoneTemperature (often admin-only; rejected if stuck at
//      the ACPI placeholder).
//   6. PDH Thermal Zone Information (same ACPI data, no admin).
//
// Without PawnIO (or LHM/Core Temp/HWiNFO), native package/die C is unavailable
// -- Dock will show watts-only (RAPL / ADL) rather than a fake 27.85 C.
//
// CPU package watts (RAPL), undelevated when possible:
//   1. LHM/OHM SensorType=Power ("CPU Package") when running.
//   2. PDH Energy Meter RAPL_Package*_PKG\Power (milliwatts -> W). Available
//      without admin on this Z390 + 9900K class hardware.
//
// GPU temperature: NVML and/or ADL (atiadlxx); prefer discrete when both
// present; then LHM/OHM; then nvidia-smi.
// GPU board watts: NVML nvmlDeviceGetPowerUsage (mW) or ADL PM log / OD6.
// On pre-Turing NVIDIA cards (GTX 1070 Ti / Pascal) NVML is entire-board
// draw -- the same figure nvidia-smi reports as power.draw ("entire board").
// One physical GPU with a readable sensor (NVML device or ADL adapter).
struct GpuTempsReading {
    // Whole degrees Celsius / watts, or -1 when that sensor is unavailable.
    int celsius = -1;
    int watts = -1;
    bool discrete = true;

    bool operator==(const GpuTempsReading&) const = default;
};

struct SystemTempsReading {
    // Whole degrees Celsius, or -1 when no trustworthy sensor is available.
    int cpuC = -1;
    int gpuC = -1;
    // Whole watts (package / board), or -1 when unavailable.
    int cpuW = -1;
    int gpuW = -1;
    // Every GPU with a sensor, discrete first (gpuC / gpuW above are the
    // primary/hottest pick). A single fallback entry (LibreHardwareMonitor,
    // nvidia-smi) when no per-device API answered.
    std::vector<GpuTempsReading> gpus;
    // Human-readable source of each value ("LibreHardwareMonitor", "NVML", ...).
    std::wstring cpuSource;
    std::wstring gpuSource;
    std::wstring cpuPowerSource;
    std::wstring gpuPowerSource;
    ULONGLONG stamp = 0;  // GetTickCount64 of the poll that produced this reading
};

// Keep the worker polling (~500 ms cadence) for a few seconds after the last call.
// notifyMsg is posted to notifyHwnd whenever a poll changes a displayed value.
// Cheap: never blocks on sensor I/O.
void RequestSystemTemps(HWND notifyHwnd, UINT notifyMsg) noexcept;

// Copy the latest published reading. Returns false when nothing has been
// published yet.
bool LatestSystemTemps(SystemTempsReading& out);

// Headless elevated sibling: Dock.exe --cpu-sensor
// Opens PawnIO (IntelMSR / AMDFamily17) and serves on-demand CPU temp + fan
// control requests over same-user named pipes (0% idle CPU, 0 disk writes).
int RunCpuSensorWorker() noexcept;

// One-shot elevated installer: Dock.exe --install-cpu-sensor
// Creates scheduled task HoverDockCpuSensor (ONLOGON /RL HIGHEST /IT) and runs it.
// Removes the legacy HoverDockCpuTemp / DockCpuTemp.exe task if present.
int InstallCpuSensorTask() noexcept;

// True when an elevated Dock.exe --cpu-sensor instance currently holds its
// singleton mutex. Fast single-syscall check (no process spawning).
bool IsCpuSensorWorkerRunning() noexcept;

// Signal a running elevated Dock.exe --cpu-sensor instance to restore fans and
// exit cleanly, waiting up to `waitMs` for its singleton mutex to close.
// Returns true when no worker is running afterwards.
bool RequestCpuSensorShutdown(DWORD waitMs = 3000) noexcept;

// If the HoverDockCpuSensor scheduled task exists and no worker is running,
// start it via Task Scheduler (no UAC prompt). Returns true if running/started.
bool TryStartCpuSensorTask() noexcept;

// Deferred-boot helper: if HoverDockCpuSensor previously ran on this machine
// (cpu-temp.bin exists) but is currently stopped (e.g. after an in-place
// update), restart the scheduled task without prompting UAC.
void RestartCpuSensorIfStopped() noexcept;
