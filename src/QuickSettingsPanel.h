#pragma once

#include "FanControl.h"
#include "PeripheralBattery.h"
#include "QsLayoutPolicy.h"

#include <Windows.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Quick Settings pages. Home matches the control-center mock; the other pages
// are the drill-ins opened from its tiles.
enum class QuickSettingsPage : uint8_t {
    Home = 0,
    Wifi,
    Vpn,
    Sound,
    Microphone,
    Power,
    SystemTray,
    Airplane,
    Bluetooth,
    Display,
    Boost,
    RefreshRate,
    Fans,
    Battery,
};

[[nodiscard]] QsModuleOrder DefaultQsModuleOrder();
// Grid footprint of a module in 4-column cells.
[[nodiscard]] int QsModuleCols(size_t module) noexcept;
[[nodiscard]] int QsModuleRows(size_t module) noexcept;
// First-fit flow of `order` into the 4-column grid. False if order is invalid;
// rows receives the grid height in cells.
bool PackQsModules(const QsModuleOrder& order, QsGridCell (&cells)[kQsModuleCount], int& rows) noexcept;
// Comma-separated module names ("wifi,bluetooth,...") for dock.ini.
[[nodiscard]] std::wstring FormatQsModuleOrder(const QsModuleOrder& order);
// Parse dock.ini text. Unknown names are ignored; false when empty or invalid.
[[nodiscard]] bool ParseQsModuleOrder(const std::wstring& text, QsModuleOrder& order);

struct QsNamedId {
    std::wstring id;
    std::wstring name;
};

struct QsWifiNetwork {
    std::wstring name;
    int bars = 0;
    bool connected = false;
    bool secure = false;
    bool hasProfile = false;
};

struct QsVpnEntry {
    std::wstring name;
    bool connected = false;
};

// Task Manager's "Power usage" bands. Its model is private; ours estimates the
// same inputs (CPU share, busiest GPU engine, disk I/O) per app.
enum class QsPowerLevel : uint8_t {
    VeryLow = 0,
    Low,
    Moderate,
    High,
    VeryHigh,
};

// One app row on the Power page: power usage above Moderate, held in the list
// with hysteresis so rows do not flicker between samples.
// One GPU on the Home GPU tile. Whole degrees C / watts; -1 = unavailable.
struct QsGpuTemp {
    int celsius = -1;
    int watts = -1;

    bool operator==(const QsGpuTemp&) const = default;
};

struct QsEnergyApp {
    std::wstring name;
    // Executable path for the row icon (empty if the process is protected).
    std::wstring path;
    QsPowerLevel level = QsPowerLevel::High;
};

// Snapshot filled on the UI thread while Quick Settings is open. Queries are
// cached for a short interval so slider drags do not redo WLAN/COM work.
struct QuickSettingsCache {
    ULONGLONG stamp = 0;
    // Independent TTLs so heavy queries are not all tied to the 800 ms stamp.
    ULONGLONG stampNetwork = 0;  // wifi / adapters / endpoints / power / HDR
    ULONGLONG stampNight = 0;    // Night Light CloudStore
    bool wifiRadioOn = true;
    bool haveWifiInterface = false;
    GUID wifiInterface{};
    std::vector<QsWifiNetwork> wifi;
    std::vector<QsVpnEntry> vpn;
    std::wstring outputName;
    std::wstring inputName;
    std::wstring renderDefaultId;
    std::wstring captureDefaultId;
    std::vector<QsNamedId> renderDevices;
    std::vector<QsNamedId> captureDevices;
    float inputPeak = 0.0F;
    float inputGain = 1.0F;
    bool inputMuted = false;
    std::wstring powerName;
    int powerMode = 1;
    std::vector<QsEnergyApp> energyApps;
    bool energyLive = false;
    // True while the first CPU sample has no baseline yet. The popup timer
    // paints again so the list can fill without blocking the UI thread.
    bool energyPending = false;
    std::wstring energyNote;
    bool hdrOn = false;
    bool hdrSupported = false;
    bool nightLight = false;
    bool nightKnown = false;
    // Windows app/system theme (Personalize AppsUseLightTheme == 0).
    bool darkMode = false;
    bool darkKnown = false;
    // Primary display refresh rate and the rates it supports at the current
    // resolution, ascending. 0 / empty when unknown.
    int refreshHz = 0;
    std::vector<int> refreshRates;
    // GDI device (\\.\DISPLAYn) of the monitor Quick Settings is on, its
    // friendly name and current resolution, for the Refresh Rate menu.
    std::wstring refreshDevice;
    std::wstring refreshMonitor;
    int refreshWidth = 0;
    int refreshHeight = 0;
    // Home CPU / GPU tiles. Whole degrees C / watts; -1 shows a dash. One
    // entry per GPU with a sensor, discrete first.
    int cpuTempC = -1;
    int cpuWatts = -1;
    std::vector<QsGpuTemp> gpus;
    // Fan Control snapshot (populated only when the Fans tile is added/opened).
    FanControlSnapshot fans;
    // Wireless peripheral & AirPods battery snapshot.
    peripheral_battery::PeripheralBatterySnapshot batteries;
    // Set when WASAPI capture cannot be opened (permission, missing device).
    std::wstring inputNote;
    // Now Playing, copied from the GSMTC media worker's snapshot (no IPC on
    // the UI thread). mediaGen is the snapshot generation last copied.
    uint64_t mediaGen = 0;
    std::wstring mediaTitle;
    std::wstring mediaArtist;
    std::wstring mediaAlbum;
    // Short source app label ("Spotify", "Chrome", ...).
    std::wstring mediaApp;
    bool mediaHave = false;
    bool mediaPlaying = false;
    bool mediaCanPrev = false;
    bool mediaCanNext = false;
    bool mediaCanPlayPause = false;
    // Premultiplied BGRA square artwork; mediaArtGen changes with the image.
    std::shared_ptr<const std::vector<uint8_t>> mediaArt;
    uint64_t mediaArtGen = 0;
    // Timeline anchor (100 ns ticks at GetTickCount64 mediaAnchorMs) that the
    // UI extrapolates while playing.
    int64_t mediaPositionTicks = 0;
    int64_t mediaDurationTicks = 0;
    ULONGLONG mediaAnchorMs = 0;
    double mediaRate = 1.0;
    // Derived on every refresh: elapsed / duration and 0..1 progress (0 when
    // the session reports no duration, e.g. live streams).
    int64_t mediaElapsedMs = 0;
    int64_t mediaDurationMs = 0;
    float mediaProgress = 0.0F;
    // 0..1 while the scrub is being dragged (seek is sent on release), else -1.
    float mediaScrubPreview = -1.0F;
};

// Release the Quick Settings capture client so the microphone-in-use indicator
// drops when the panel closes. Also stops the background peak pump.
void StopQuickSettingsCapture() noexcept;
// Update whether Quick Settings may open WASAPI capture on the active page.
// Stops capture immediately on non-meter pages and prevents Home from pulling
// Bluetooth headsets out of A2DP stereo into HFP SCO call mode.
void SyncQuickSettingsCapturePolicy(bool popupVisible, QuickSettingsPage page, bool handsFree) noexcept;
// Live-meter / media poll result. MetersOnly = peak or scrub moved (partial
// present). Labels = title/artist/note/playing changed (full rebuild).
enum class QsLiveChange : uint8_t {
    None = 0,
    MetersOnly = 1,
    Labels = 2,
};
// Read the background mic peak and rate-limited GSMTC state into cache.
QsLiveChange RefreshQuickSettingsLive(QuickSettingsCache& cache);
// Seek the current GSMTC session (on the media worker). level is 0..1 across
// its timeline; the snapshot moves to the target at once.
void SeekQuickSettingsMedia(float level) noexcept;
// Kick a power-usage sample on a worker (~2 s cadence). Posts notifyMsg to
// notifyHwnd when a fresh result is ready; never blocks the UI thread.
void RequestEnergyAppsAsync(HWND notifyHwnd, UINT notifyMsg);
// Copy the latest worker energy snapshot into cache. True when values changed.
bool ApplyEnergyAppsResult(QuickSettingsCache& cache);
// Keep the background CPU/GPU temperature worker polling (~500 ms). Posts
// notifyMsg to notifyHwnd when a displayed value changes; never blocks.
void RequestQuickSettingsTemps(HWND notifyHwnd, UINT notifyMsg) noexcept;
// Copy the latest worker temperatures into cache. True when a value changed.
bool ApplyQuickSettingsTemps(QuickSettingsCache& cache);
// Copy the latest fan-control snapshot into cache. True when a value changed.
bool ApplyQuickSettingsFans(QuickSettingsCache& cache);
// Copy the latest wireless peripheral battery snapshot into cache. True on change.
bool ApplyQuickSettingsBatteries(QuickSettingsCache& cache);
// Fill wifi/adapters/endpoints/power/HDR/night/capture on a worker. Posts
// notifyMsg when ready; never blocks the UI thread. First paint should use
// whatever is already in cache (possibly stale).
void RequestQuickSettingsCacheAsync(HWND notifyHwnd, UINT notifyMsg, QuickSettingsPage page);
// Merge the worker network/audio/power snapshot into cache. True on change.
bool ApplyQuickSettingsCacheResult(QuickSettingsCache& cache);
// Stop persistent Quick Settings background STA workers cleanly at shutdown.
void ShutdownQuickSettingsWorkers() noexcept;
// Open the mic capture client on a worker if the peak pump is not running.
void EnsureQuickSettingsCaptureAsync() noexcept;
// Older versions ran Automatic on a "Hoverdock Automatic" power plan: move off
// it to Windows' factory Balanced plan, delete it and its app history. Blocking.
void RemoveLegacyAutomaticPowerPlan();

// Shared macOS 26 Control Centre controls + accent, used by Quick Settings and
// Dock Settings (defined in QuickSettingsPanel.cpp).
namespace dock_detail {
inline constexpr int kQsLinkNight = 9;
inline constexpr int kQsLinkMixer = 10;
inline constexpr int kQsLinkBluetoothPage = 11;
[[nodiscard]] constexpr bool IsQsFooterSettingsLink(int link) noexcept {
    return link != kQsLinkNight && link != kQsLinkMixer && link != kQsLinkBluetoothPage;
}

struct CcAccents {
    uint8_t accentR;
    uint8_t accentG;
    uint8_t accentB;
    uint8_t fillR;
    uint8_t fillG;
    uint8_t fillB;
};
[[nodiscard]] CcAccents ResolveCcAccents(bool macosCc) noexcept;
// Dark or light glyph ink that stays legible on top of the given accent fill.
void CcOnAccentInk(uint8_t accentR, uint8_t accentG, uint8_t accentB, uint8_t& r, uint8_t& g,
    uint8_t& b) noexcept;
void CcDrawSwitch(uint8_t* pixels, int width, int height, float cxLeft, float cxRight, float cy,
    float radius, float scale, bool on, uint8_t accentR, uint8_t accentG, uint8_t accentB,
    uint8_t inkR, uint8_t inkG, uint8_t inkB);
void CcDrawSlider(uint8_t* pixels, int width, int height, RECT track, float level, float scale,
    uint8_t accentR, uint8_t accentG, uint8_t accentB, uint8_t inkR, uint8_t inkG, uint8_t inkB);
void CcDrawWhitePillSlider(uint8_t* pixels, int width, int height, LONG left, LONG right, float cy,
    float radius, float level);
void CcDrawNotchedSlider(uint8_t* pixels, int width, int height, RECT track, float level,
    int notchCount, float scale, uint8_t accentR, uint8_t accentG, uint8_t accentB,
    uint8_t inkR, uint8_t inkG, uint8_t inkB, LONG& outKnobMinX, LONG& outKnobMaxX);
}  // namespace dock_detail
