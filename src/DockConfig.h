#pragma once

#include <string>
#include <vector>

struct PinnedApp {
    std::wstring name;
    std::wstring target;
    std::wstring arguments;
    std::wstring workingDirectory;
};

class DockConfig {
public:
    bool LoadOrCreate(bool deferTaskbarImport = false);
    bool Save() const;
    [[nodiscard]] static std::vector<PinnedApp> QueryTaskbarPins();
    bool ApplyImportedTaskbarPins(std::vector<PinnedApp> imported);
    [[nodiscard]] bool FollowsTaskbarPins() const noexcept;

    [[nodiscard]] const std::vector<PinnedApp>& Pins() const noexcept;
    [[nodiscard]] std::vector<PinnedApp>& Pins() noexcept;
    [[nodiscard]] bool ShowDevBounds() const noexcept;
    void SetShowDevBounds(bool enabled) noexcept;
    void StopFollowingTaskbarPins() noexcept;
    [[nodiscard]] float DockScale() const noexcept;
    void SetDockScale(float scale) noexcept;
    [[nodiscard]] const std::wstring& Path() const noexcept;
    [[nodiscard]] std::wstring TypeSafeApiKey() const;
    // Groq key for Search's AI answers (Ctrl+Enter). GROQ_API_KEY wins over
    // dock.ini, where the key is stored DPAPI-encrypted for this Windows user.
    [[nodiscard]] std::wstring GroqApiKey() const;
    [[nodiscard]] bool GroqApiKeyFromEnvironment() const;
    void SetGroqApiKey(std::wstring key);
    // Groq model id; empty in dock.ini means the default (qwen/qwen3.8-27b).
    [[nodiscard]] std::wstring AiModel() const;
    void SetAiModel(std::wstring model);
    // Ctrl+Space opens dock Search (dock.ini SearchHotkey=0 leaves Ctrl+Space
    // to apps and input methods).
    [[nodiscard]] bool SearchHotkey() const noexcept;
    // Print Screen opens Hoverdock screenshots, replacing Windows Snipping Tool.
    [[nodiscard]] bool ScreenshotHotkey() const noexcept;
    void SetScreenshotHotkey(bool enabled) noexcept;
    [[nodiscard]] bool LaunchAtStartup() const noexcept;
    void SetLaunchAtStartup(bool enabled) noexcept;
    [[nodiscard]] bool CheckForUpdates() const noexcept;
    void SetCheckForUpdates(bool enabled) noexcept;
    [[nodiscard]] bool RimLight() const noexcept;
    void SetRimLight(bool enabled) noexcept;
    [[nodiscard]] bool Lensing() const noexcept;
    void SetLensing(bool enabled) noexcept;
    [[nodiscard]] bool Dispersion() const noexcept;
    void SetDispersion(bool enabled) noexcept;
    [[nodiscard]] float FrostAmount() const noexcept;
    void SetFrostAmount(float amount) noexcept;
    // True when frost is above a whisper (blur passes worth running).
    [[nodiscard]] bool Frost() const noexcept;
    [[nodiscard]] bool Specular() const noexcept;
    void SetSpecular(bool enabled) noexcept;
    [[nodiscard]] bool DropShadow() const noexcept;
    void SetDropShadow(bool enabled) noexcept;
    [[nodiscard]] bool DepthShade() const noexcept;
    void SetDepthShade(bool enabled) noexcept;
    // Switch between the macOS 26 Liquid Glass dock replica (default) and the legacy Hoverdock dock glass.
    [[nodiscard]] bool MacosLiquidGlass() const noexcept;
    void SetMacosLiquidGlass(bool enabled) noexcept;
    // Switch between the macOS 26 Control Centre liquid glass replica (default) and the legacy Quick Settings look.
    [[nodiscard]] bool MacosControlCentreGlass() const noexcept;
    void SetMacosControlCentreGlass(bool enabled) noexcept;
    // Dock reveal and hide animation duration in milliseconds (0 = instant, up to 2000ms).
    [[nodiscard]] int RevealDurationMs() const noexcept;
    [[nodiscard]] double RevealDurationSeconds() const noexcept;
    void SetRevealDurationMs(int ms) noexcept;
    // Quick Settings and Dock Settings. Off is the dark plate.
    [[nodiscard]] bool LightPanels() const noexcept;
    void SetLightPanels(bool enabled) noexcept;
    // When true (default), PostConnect restores Hands-Free (HFP/mic) if
    // missing. When false, connect never enables 111E/1108; flipping the
    // setting queues ONE disable/enable of 111E on the Bluetooth worker.
    [[nodiscard]] bool HandsFree() const noexcept;
    void SetHandsFree(bool enabled) noexcept;
    // When true (default), hovering a running dock icon shows a live window
    // content preview instead of the text hover label.
    [[nodiscard]] bool WindowPreviews() const noexcept;
    void SetWindowPreviews(bool enabled) noexcept;
    // Quick Settings Home module order, comma-separated module names; empty
    // means the shipped order. dock.ini key QuickSettingsLayout.
    [[nodiscard]] const std::wstring& QsLayout() const noexcept;
    void SetQsLayout(std::wstring layout);
    // Persisted per-fan control rules (mode/manual %/tachometer pairing);
    // empty when every fan is on BIOS/driver Auto. dock.ini key FanSettings.
    [[nodiscard]] const std::wstring& FanSettings() const noexcept;
    void SetFanSettings(std::wstring settings);
    // Boost Mode preferences (dock.ini keys BoostAutoGame, BoostPowerPlan, BoostLinkFans).
    [[nodiscard]] bool BoostAutoGame() const noexcept;
    void SetBoostAutoGame(bool enabled) noexcept;
    [[nodiscard]] bool BoostPowerPlan() const noexcept;
    void SetBoostPowerPlan(bool enabled) noexcept;
    [[nodiscard]] bool BoostLinkFans() const noexcept;
    void SetBoostLinkFans(bool enabled) noexcept;
    // Remembers the last version whose installer/mover was actually launched,
    // with the wall-clock time of the attempt (unix seconds, 0 = none). Used
    // to break reinstall loops: if the install did not take effect (wrong
    // location, locked file, ...), the same version is not re-offered for a
    // cooldown period. Keyed by version so newer releases still surface.
    [[nodiscard]] std::wstring LastInstalledVersion() const;
    [[nodiscard]] long long LastInstalledTime() const noexcept;
    void SetLastInstalledVersion(const std::wstring& version, long long unixTime);
    // Bounded auto-retry budget for an install that did not take effect
    // (running version still older than LastInstalledVersion at startup).
    // Reset to 0 whenever a different version is recorded.
    [[nodiscard]] int LastInstalledAttempts() const noexcept;
    void SetLastInstalledAttempts(int attempts) noexcept;

private:
    struct SecretValue {
        std::wstring plain;
        std::wstring protectedRaw;
        bool modified = false;
    };

    static void ClearSecret(SecretValue& secret) noexcept;
    static void LoadSecret(SecretValue& secret, const std::wstring& stored);
    [[nodiscard]] static std::wstring ResolveSecret(const SecretValue& secret,
        const wchar_t* envName);
    [[nodiscard]] static std::wstring PersistSecret(const SecretValue& secret);

    bool Load();
    void SetDefaults();

    std::wstring m_path;
    std::vector<PinnedApp> m_pins;
    bool m_showDevBounds = false;
    bool m_followsTaskbarPins = true;
    bool m_hadFollowTaskbarPinsKey = false;
    float m_dockScale = 1.0F;
    SecretValue m_typeSafeApiKey;
    SecretValue m_groqApiKey;
    bool m_hadUnreadableExistingFile = false;
    std::wstring m_aiModel;
    bool m_searchHotkey = true;
    bool m_screenshotHotkey = true;
    bool m_launchAtStartup = false;
    bool m_checkForUpdates = true;
    bool m_rimLight = false;
    bool m_lensing = false;
    bool m_dispersion = false;
    float m_frostAmount = 1.0F;
    bool m_specular = false;
    bool m_dropShadow = false;
    bool m_depthShade = false;
    bool m_macosLiquidGlass = true;
    bool m_macosControlCentreGlass = true;
    int m_revealDurationMs = 50;
    bool m_lightPanels = false;
    bool m_handsFree = true;
    bool m_windowPreviews = true;
    std::wstring m_qsLayout;
    std::wstring m_fanSettings;
    bool m_boostAutoGame = false;
    bool m_boostPowerPlan = true;
    bool m_boostLinkFans = true;
    std::wstring m_lastInstalledVersion;
    long long m_lastInstalledTime = 0;
    int m_lastInstalledAttempts = 0;
};
