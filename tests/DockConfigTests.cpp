// DockConfig persistence unit tests (portable INI tests + Windows DPAPI round-trip).

#include "DockConfig.h"
#include "DockConfigIni.h"

#ifdef _WIN32
#include <Windows.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                      \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (false)

std::string BuildIniBytes(std::wstring_view lastInstalledVersion,
    std::wstring_view typeSafeKey, std::wstring_view groqKey, std::wstring_view aiModel) {
    std::wostringstream out;
    out << L"[Dock]\nFollowTaskbarPins=0\n";
    if (!lastInstalledVersion.empty()) {
        out << L"LastInstalledVersion=" << dockconfig::SanitizeIniValue(lastInstalledVersion) << L"\n";
    }
    dockconfig::AppendSecretAndAiLines(out, typeSafeKey, groqKey, aiModel, true);
    return groq::WideToUtf8(out.str());
}

void TestTypeSafeAndGroqKeysPersistAcrossUpdateCycle() {
    const std::string savedPreUpdate = BuildIniBytes(
        L"1.2.0", L"dpapi:AQAAANCMnd8TypeSafeBlob==", L"dpapi:AQAAANCMnd8GroqKeyBlob==",
        L"llama-3.3-70b-versatile");
    EXPECT(!savedPreUpdate.empty());
    EXPECT(savedPreUpdate.find("\\nGroqApiKey=") == std::string::npos);

    std::wstring decoded;
    EXPECT(dockconfig::DecodeIniBytes(savedPreUpdate, decoded));
    const dockconfig::IniSections loadedAfterRestart = dockconfig::ParseIniSections(decoded);
    const auto dockIt = loadedAfterRestart.find(L"dock");
    EXPECT(dockIt != loadedAfterRestart.end());
    if (dockIt == loadedAfterRestart.end()) {
        return;
    }
    EXPECT(dockIt->second.at(L"typesafeapikey") == L"dpapi:AQAAANCMnd8TypeSafeBlob==");
    EXPECT(dockIt->second.at(L"groqapikey") == L"dpapi:AQAAANCMnd8GroqKeyBlob==");
    EXPECT(dockIt->second.at(L"aimodel") == L"llama-3.3-70b-versatile");
    EXPECT(dockIt->second.at(L"lastinstalledversion") == L"1.2.0");

    // Simulate ReconcileLastUpdate clearing LastInstalledVersion and saving again.
    const std::string savedPostReconcile = BuildIniBytes(
        L"", dockIt->second.at(L"typesafeapikey"), dockIt->second.at(L"groqapikey"),
        dockIt->second.at(L"aimodel"));
    std::wstring decodedPost;
    EXPECT(dockconfig::DecodeIniBytes(savedPostReconcile, decodedPost));
    const dockconfig::IniSections finalSections = dockconfig::ParseIniSections(decodedPost);
    const auto finalDock = finalSections.find(L"dock");
    EXPECT(finalDock != finalSections.end());
    if (finalDock != finalSections.end()) {
        EXPECT(finalDock->second.at(L"typesafeapikey") == L"dpapi:AQAAANCMnd8TypeSafeBlob==");
        EXPECT(finalDock->second.at(L"groqapikey") == L"dpapi:AQAAANCMnd8GroqKeyBlob==");
        EXPECT(!finalDock->second.contains(L"lastinstalledversion"));
    }
}

void TestRecoversLegacyEscapedNewlineCorruption() {
    // Older builds wrote L"\\n" after TypeSafeApiKey=, gluing GroqApiKey= onto the same line.
    const std::wstring legacyGluedGroq =
        L"[Dock]\n"
        L"FollowTaskbarPins=0\n"
        L"TypeSafeApiKey=dpapi:AAA111==\\nGroqApiKey=dpapi:BBB222==\n"
        L"AiModel=openai/gpt-oss-120b\n";
    const dockconfig::IniSections sections = dockconfig::ParseIniSections(legacyGluedGroq);
    const auto dockIt = sections.find(L"dock");
    EXPECT(dockIt != sections.end());
    if (dockIt != sections.end()) {
        EXPECT(dockIt->second.contains(L"typesafeapikey"));
        EXPECT(dockIt->second.contains(L"groqapikey"));
        if (dockIt->second.contains(L"typesafeapikey") && dockIt->second.contains(L"groqapikey")) {
            EXPECT(dockIt->second.at(L"typesafeapikey") == L"dpapi:AAA111==");
            EXPECT(dockIt->second.at(L"groqapikey") == L"dpapi:BBB222==");
        }
        EXPECT(dockIt->second.at(L"aimodel") == L"openai/gpt-oss-120b");
    }

    // Also cover when GroqApiKey was absent and AiModel or trailing "\n" followed TypeSafeApiKey.
    const std::wstring legacyGluedModel =
        L"[Dock]\n"
        L"TypeSafeApiKey=dpapi:AAA111==\\nAiModel=llama-3.3-70b-versatile\n";
    const dockconfig::IniSections modelSections = dockconfig::ParseIniSections(legacyGluedModel);
    EXPECT(modelSections.at(L"dock").at(L"typesafeapikey") == L"dpapi:AAA111==");
    EXPECT(modelSections.at(L"dock").at(L"aimodel") == L"llama-3.3-70b-versatile");

    const std::wstring legacyTrailingSlashN =
        L"[Dock]\n"
        L"TypeSafeApiKey=dpapi:AAA111==\\n\n";
    const dockconfig::IniSections trailingSections =
        dockconfig::ParseIniSections(legacyTrailingSlashN);
    EXPECT(trailingSections.at(L"dock").at(L"typesafeapikey") == L"dpapi:AAA111==");
}

void TestBomAndInvalidUtf8DoNotDropGroqApiKey() {
    // UTF-8 BOM right before [Dock] (e.g. hand-edited in Windows Notepad).
    const std::string utf8WithBom =
        "\xEF\xBB\xBF[Dock]\r\nGroqApiKey=dpapi:SurvivedBom==\r\n";
    std::wstring wideFromBom;
    EXPECT(dockconfig::DecodeIniBytes(utf8WithBom, wideFromBom));
    const dockconfig::IniSections bomSections = dockconfig::ParseIniSections(wideFromBom);
    EXPECT(bomSections.contains(L"dock") &&
        bomSections.at(L"dock").at(L"groqapikey") == L"dpapi:SurvivedBom==");

    // UTF-16 LE BOM.
    const std::u16string utf16Text = u"[Dock]\r\nGroqApiKey=dpapi:SurvivedUtf16==\r\n";
    std::string utf16LeBytes = "\xFF\xFE";
    for (const char16_t ch : utf16Text) {
        utf16LeBytes.push_back(static_cast<char>(ch & 0xFFU));
        utf16LeBytes.push_back(static_cast<char>((ch >> 8U) & 0xFFU));
    }
    std::wstring wideFromUtf16;
    EXPECT(dockconfig::DecodeIniBytes(utf16LeBytes, wideFromUtf16));
    const dockconfig::IniSections utf16Sections = dockconfig::ParseIniSections(wideFromUtf16);
    EXPECT(utf16Sections.contains(L"dock") &&
        utf16Sections.at(L"dock").at(L"groqapikey") == L"dpapi:SurvivedUtf16==");

    // Stray invalid UTF-8 byte in a comment or pin must not discard GroqApiKey.
    const std::string invalidUtf8 =
        "; comment with \xFF byte\n[Dock]\nGroqApiKey=dpapi:SurvivedBadByte==\n";
    std::wstring wideFromInvalid;
    EXPECT(dockconfig::DecodeIniBytes(invalidUtf8, wideFromInvalid));
    const dockconfig::IniSections invalidSections = dockconfig::ParseIniSections(wideFromInvalid);
    EXPECT(invalidSections.contains(L"dock") &&
        invalidSections.at(L"dock").at(L"groqapikey") == L"dpapi:SurvivedBadByte==");
}

void TestRevealDurationSliderAndOverrideParsing() {
    // 5 notch intervals from 0s (instant) to 1s in 0.2s (200ms) steps.
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(-0.2F) == 0);
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(0.0F) == 0);
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(0.09F) == 0);
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(0.11F) == 200);
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(0.2F) == 200);
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(0.4F) == 400);
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(0.6F) == 600);
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(0.8F) == 800);
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(1.0F) == 1000);
    EXPECT(dockconfig::SnapRevealSliderFractionToMs(1.4F) == 1000);

    // Manual override values > 1s clamp the slider thumb to 1.0 while keeping the ms value.
    EXPECT(dockconfig::RevealDurationMsToSliderFraction(0) == 0.0F);
    EXPECT(std::abs(dockconfig::RevealDurationMsToSliderFraction(50) - 0.05F) < 0.0001F);
    EXPECT(std::abs(dockconfig::RevealDurationMsToSliderFraction(600) - 0.6F) < 0.0001F);
    EXPECT(dockconfig::RevealDurationMsToSliderFraction(1000) == 1.0F);
    EXPECT(dockconfig::RevealDurationMsToSliderFraction(1500) == 1.0F);
    EXPECT(dockconfig::RevealDurationMsToSliderFraction(2000) == 1.0F);

    // Manual override parsing: 0ms to 2s in ms, s, decimal s, or "instant".
    EXPECT(dockconfig::ParseRevealDurationMs(L"0") == 0);
    EXPECT(dockconfig::ParseRevealDurationMs(L"0ms") == 0);
    EXPECT(dockconfig::ParseRevealDurationMs(L"0 ms") == 0);
    EXPECT(dockconfig::ParseRevealDurationMs(L"0s") == 0);
    EXPECT(dockconfig::ParseRevealDurationMs(L"instant") == 0);
    EXPECT(dockconfig::ParseRevealDurationMs(L"  INSTANT ") == 0);
    EXPECT(dockconfig::ParseRevealDurationMs(L"50") == 50);
    EXPECT(dockconfig::ParseRevealDurationMs(L"50ms") == 50);
    EXPECT(dockconfig::ParseRevealDurationMs(L"250 ms") == 250);
    EXPECT(dockconfig::ParseRevealDurationMs(L"0.2") == 200);
    EXPECT(dockconfig::ParseRevealDurationMs(L"0.2s") == 200);
    EXPECT(dockconfig::ParseRevealDurationMs(L"0.35 s") == 350);
    EXPECT(dockconfig::ParseRevealDurationMs(L"1s") == 1000);
    EXPECT(dockconfig::ParseRevealDurationMs(L"1.5") == 1500);
    EXPECT(dockconfig::ParseRevealDurationMs(L"1.5s") == 1500);
    EXPECT(dockconfig::ParseRevealDurationMs(L"2000") == 2000);
    EXPECT(dockconfig::ParseRevealDurationMs(L"2000ms") == 2000);
    EXPECT(dockconfig::ParseRevealDurationMs(L"2s") == 2000);
    EXPECT(dockconfig::ParseRevealDurationMs(L"2.0") == 2000);

    // Invalid / out-of-range manual override inputs are rejected.
    EXPECT(!dockconfig::ParseRevealDurationMs(L"").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"   ").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"-10").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"-0.5s").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"2001ms").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"2.1s").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"3s").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"abc").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"100x").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"1.2.3s").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L".").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"ms").has_value());
    EXPECT(!dockconfig::ParseRevealDurationMs(L"s").has_value());

    // Formatting helpers.
    EXPECT(dockconfig::FormatRevealDurationLabel(0) == L"Instant");
    EXPECT(dockconfig::FormatRevealDurationLabel(50) == L"50 ms");
    EXPECT(dockconfig::FormatRevealDurationLabel(200) == L"200 ms");
    EXPECT(dockconfig::FormatRevealDurationLabel(1000) == L"1.0 s");
    EXPECT(dockconfig::FormatRevealDurationLabel(1250) == L"1.25 s");
    EXPECT(dockconfig::FormatRevealDurationLabel(1255) == L"1255 ms");
    EXPECT(dockconfig::FormatRevealDurationLabel(2000) == L"2.0 s");
}

void TestMacosLiquidGlassToggleBehavior() {
    bool macosLiquidGlass = false;
    bool rimLight = true;
    bool lensing = true;
    bool dispersion = true;
    bool specular = true;
    bool dropShadow = true;
    bool depthShade = true;

    // Enabling macOS Liquid Glass defaults all 6 extra effect toggles to off.
    EXPECT(dockconfig::ApplyMacosLiquidGlassToggle(
        macosLiquidGlass, true, rimLight, lensing, dispersion, specular, dropShadow, depthShade));
    EXPECT(macosLiquidGlass);
    EXPECT(!rimLight && !lensing && !dispersion && !specular && !dropShadow && !depthShade);

    // Individual toggles can still be enabled while macOS Liquid Glass is on;
    // redundant enable calls do not overwrite those manual overrides.
    lensing = true;
    dispersion = true;
    EXPECT(!dockconfig::ApplyMacosLiquidGlassToggle(
        macosLiquidGlass, true, rimLight, lensing, dispersion, specular, dropShadow, depthShade));
    EXPECT(macosLiquidGlass && lensing && dispersion);
    EXPECT(!rimLight && !specular && !dropShadow && !depthShade);

    // Disabling macOS Liquid Glass turns all 6 effect toggles back on.
    EXPECT(dockconfig::ApplyMacosLiquidGlassToggle(
        macosLiquidGlass, false, rimLight, lensing, dispersion, specular, dropShadow, depthShade));
    EXPECT(!macosLiquidGlass);
    EXPECT(rimLight && lensing && dispersion && specular && dropShadow && depthShade);

    // Redundant disable call is a no-op and preserves custom toggle states.
    rimLight = false;
    EXPECT(!dockconfig::ApplyMacosLiquidGlassToggle(
        macosLiquidGlass, false, rimLight, lensing, dispersion, specular, dropShadow, depthShade));
    EXPECT(!rimLight);
}

void TestDefaultToggleSettingsAndLegacyLoad() {
    // New-install defaults: macOS Liquid Glass, macOS Control Centre, and
    // Window previews on; the 6 extra Hoverdock glass FX toggles off.
    const dockconfig::GlassToggleSettings fresh{};
    EXPECT(fresh.macosLiquidGlass);
    EXPECT(fresh.macosControlCentreGlass);
    EXPECT(fresh.windowPreviews);
    EXPECT(!fresh.rimLight && !fresh.lensing && !fresh.dispersion);
    EXPECT(!fresh.specular && !fresh.dropShadow && !fresh.depthShade);

    // Empty / minimal [Dock] section uses the new-install defaults.
    const dockconfig::IniSections minimalSections =
        dockconfig::ParseIniSections(L"[Dock]\nShowDevBounds=0\n");
    const dockconfig::GlassToggleSettings minimal =
        dockconfig::ParseGlassToggleSettings(minimalSections.at(L"dock"));
    EXPECT(minimal.macosLiquidGlass);
    EXPECT(minimal.macosControlCentreGlass);
    EXPECT(minimal.windowPreviews);
    EXPECT(!minimal.rimLight && !minimal.lensing && !minimal.dispersion);
    EXPECT(!minimal.specular && !minimal.dropShadow && !minimal.depthShade);

    // Explicit opt-out of MacosLiquidGlass without FX keys defaults the 6 FX to on.
    const dockconfig::IniSections optOutSections = dockconfig::ParseIniSections(
        L"[Dock]\nMacosLiquidGlass=0\nMacosControlCentreGlass=0\nWindowPreviews=0\n");
    const dockconfig::GlassToggleSettings optOut =
        dockconfig::ParseGlassToggleSettings(optOutSections.at(L"dock"));
    EXPECT(!optOut.macosLiquidGlass);
    EXPECT(!optOut.macosControlCentreGlass);
    EXPECT(!optOut.windowPreviews);
    EXPECT(optOut.rimLight && optOut.lensing && optOut.dispersion);
    EXPECT(optOut.specular && optOut.dropShadow && optOut.depthShade);

    // Individual FX opt-in while MacosLiquidGlass is on only enables that FX.
    const dockconfig::IniSections customFxSections = dockconfig::ParseIniSections(
        L"[Dock]\nMacosLiquidGlass=1\nDispersion=1\n");
    const dockconfig::GlassToggleSettings customFx =
        dockconfig::ParseGlassToggleSettings(customFxSections.at(L"dock"));
    EXPECT(customFx.macosLiquidGlass);
    EXPECT(!customFx.rimLight && !customFx.lensing && customFx.dispersion);
    EXPECT(!customFx.specular && !customFx.dropShadow && !customFx.depthShade);

    // Pre-MacosLiquidGlass config carrying all 6 legacy FX keys keeps
    // MacosLiquidGlass off so upgrading never stacks legacy FX on top of it.
    const dockconfig::IniSections legacySections = dockconfig::ParseIniSections(
        L"[Dock]\nRimLight=1\nLensing=1\nDispersion=0\nSpecular=1\nDropShadow=1\nDepthShade=1\n");
    const dockconfig::GlassToggleSettings legacy =
        dockconfig::ParseGlassToggleSettings(legacySections.at(L"dock"));
    EXPECT(!legacy.macosLiquidGlass);
    EXPECT(legacy.rimLight && legacy.lensing && !legacy.dispersion);
    EXPECT(legacy.specular && legacy.dropShadow && legacy.depthShade);
    EXPECT(legacy.macosControlCentreGlass);
    EXPECT(legacy.windowPreviews);
}

#ifdef _WIN32
std::wstring EnvSnapshot(const wchar_t* name, bool& defined) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    defined = needed > 0;
    if (needed <= 1) {
        return {};
    }
    std::wstring val(needed, L'\0');
    const DWORD copied = GetEnvironmentVariableW(name, val.data(), needed);
    val.resize(copied);
    return val;
}

void RestoreEnv(const wchar_t* name, bool defined, const std::wstring& value) {
    SetEnvironmentVariableW(name, defined ? value.c_str() : nullptr);
}

void TestWindowsDockConfigDpapiAndUpdatePersistence() {
    bool hadLocalAppData = false;
    const std::wstring origLocalAppData = EnvSnapshot(L"LOCALAPPDATA", hadLocalAppData);
    bool hadGroqEnv = false;
    const std::wstring origGroqEnv = EnvSnapshot(L"GROQ_API_KEY", hadGroqEnv);
    bool hadTypeSafeEnv = false;
    const std::wstring origTypeSafeEnv = EnvSnapshot(L"TYPESAFE_API_KEY", hadTypeSafeEnv);

    wchar_t tempBase[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempBase);
    const std::wstring testRoot = std::wstring(tempBase) + L"HoverdockConfigTest-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    CreateDirectoryW(testRoot.c_str(), nullptr);

    SetEnvironmentVariableW(L"LOCALAPPDATA", testRoot.c_str());
    // Set to empty in process env so any developer machine HKCU\Environment key is masked.
    SetEnvironmentVariableW(L"GROQ_API_KEY", L"");
    SetEnvironmentVariableW(L"TYPESAFE_API_KEY", L"");

    {
        DockConfig cfg;
        EXPECT(cfg.LoadOrCreate());
        EXPECT(cfg.MacosLiquidGlass());
        EXPECT(cfg.MacosControlCentreGlass());
        EXPECT(cfg.WindowPreviews());
        EXPECT(!cfg.RimLight() && !cfg.Lensing() && !cfg.Dispersion());
        EXPECT(!cfg.Specular() && !cfg.DropShadow() && !cfg.DepthShade());
        EXPECT(cfg.RevealDurationMs() == 50);
        cfg.StopFollowingTaskbarPins();
        cfg.SetWindowPreviews(false);
        EXPECT(!cfg.WindowPreviews());
        // User can opt back into individual toggles while macOS Liquid Glass stays enabled.
        cfg.SetDispersion(true);
        cfg.SetMacosControlCentreGlass(false);
        cfg.SetRevealDurationMs(1750);
        cfg.SetGroqApiKey(L"gsk_unit_test_secret_key_987654");
        EXPECT(cfg.Save());

        // Simulate auto-update pre-exit save (ApplyUpdateResult).
        cfg.SetLastInstalledVersion(L"9.9.9", 1763156500LL);
        EXPECT(cfg.Save());
    }

    {
        // Simulate updated Dock.exe startup + ReconcileLastUpdate.
        DockConfig restarted;
        EXPECT(restarted.LoadOrCreate());
        EXPECT(!restarted.WindowPreviews());
        EXPECT(restarted.MacosLiquidGlass());
        EXPECT(!restarted.RimLight() && !restarted.Lensing() && restarted.Dispersion());
        EXPECT(!restarted.Specular() && !restarted.DropShadow() && !restarted.DepthShade());
        EXPECT(!restarted.MacosControlCentreGlass());
        EXPECT(restarted.RevealDurationMs() == 1750);
        EXPECT(restarted.GroqApiKey() == L"gsk_unit_test_secret_key_987654");
        EXPECT(restarted.LastInstalledVersion() == L"9.9.9");
        restarted.SetWindowPreviews(true);
        EXPECT(restarted.WindowPreviews());
        restarted.SetMacosLiquidGlass(false);
        EXPECT(!restarted.MacosLiquidGlass());
        EXPECT(restarted.RimLight() && restarted.Lensing() && restarted.Dispersion());
        EXPECT(restarted.Specular() && restarted.DropShadow() && restarted.DepthShade());
        restarted.SetMacosControlCentreGlass(true);
        restarted.SetRevealDurationMs(0);
        restarted.SetLastInstalledVersion(L"", 0);
        restarted.SetLastInstalledAttempts(0);
        EXPECT(restarted.Save());
    }

    {
        // Verify key still persists on subsequent launches and can be intentionally cleared.
        DockConfig afterUpdate;
        EXPECT(afterUpdate.LoadOrCreate());
        EXPECT(afterUpdate.WindowPreviews());
        EXPECT(!afterUpdate.MacosLiquidGlass());
        EXPECT(afterUpdate.RimLight() && afterUpdate.Lensing() && afterUpdate.Dispersion());
        EXPECT(afterUpdate.Specular() && afterUpdate.DropShadow() && afterUpdate.DepthShade());
        EXPECT(afterUpdate.MacosControlCentreGlass());
        EXPECT(afterUpdate.RevealDurationMs() == 0);
        EXPECT(afterUpdate.GroqApiKey() == L"gsk_unit_test_secret_key_987654");

        // Write a legacy glued TypeSafeApiKey + GroqApiKey file and verify full recovery.
        const std::wstring iniPath = afterUpdate.Path();
        {
            std::ofstream raw(iniPath, std::ios::binary | std::ios::trunc);
            const std::string legacy =
                "[Dock]\nFollowTaskbarPins=0\nTypeSafeApiKey=ts_plain_123\\nGroqApiKey=gsk_legacy_recovered_456\n";
            raw.write(legacy.data(), static_cast<std::streamsize>(legacy.size()));
        }

        DockConfig recovered;
        EXPECT(recovered.LoadOrCreate());
        EXPECT(recovered.TypeSafeApiKey() == L"ts_plain_123");
        EXPECT(recovered.GroqApiKey() == L"gsk_legacy_recovered_456");
        EXPECT(recovered.Save());

        DockConfig reEncrypted;
        EXPECT(reEncrypted.LoadOrCreate());
        EXPECT(reEncrypted.TypeSafeApiKey() == L"ts_plain_123");
        EXPECT(reEncrypted.GroqApiKey() == L"gsk_legacy_recovered_456");

        // Intentional empty key removal still works.
        reEncrypted.SetGroqApiKey(L"");
        EXPECT(reEncrypted.Save());

        DockConfig cleared;
        EXPECT(cleared.LoadOrCreate());
        EXPECT(cleared.GroqApiKey().empty());

        // Deferred taskbar pin import preserves cached pins at startup without
        // blocking on CloudStore/IShellLink and reconciles cleanly afterwards.
        {
            std::ofstream raw(iniPath, std::ios::binary | std::ios::trunc);
            const std::string cachedPinsIni =
                "[Dock]\n"
                "FollowTaskbarPins=1\n"
                "[Pin0]\n"
                "Name=CachedApp\n"
                "Target=C:\\Windows\\notepad.exe\n";
            raw.write(cachedPinsIni.data(), static_cast<std::streamsize>(cachedPinsIni.size()));
        }
        DockConfig deferred;
        EXPECT(deferred.LoadOrCreate(true));
        EXPECT(deferred.FollowsTaskbarPins());
        EXPECT(deferred.Pins().size() == 1U && deferred.Pins()[0].name == L"CachedApp");
        EXPECT(!deferred.ApplyImportedTaskbarPins(deferred.Pins()));
        std::vector<PinnedApp> refreshedPins = {
            {L"UpdatedApp", L"C:\\Windows\\System32\\calc.exe", L"", L""}
        };
        EXPECT(deferred.ApplyImportedTaskbarPins(refreshedPins));
        EXPECT(deferred.Pins().size() == 1U && deferred.Pins()[0].name == L"UpdatedApp");
        deferred.StopFollowingTaskbarPins();
        EXPECT(!deferred.ApplyImportedTaskbarPins({
            {L"IgnoredApp", L"C:\\Windows\\notepad.exe", L"", L""}
        }));
        EXPECT(deferred.Pins().size() == 1U && deferred.Pins()[0].name == L"UpdatedApp");
    }

    const std::wstring cfgDir = testRoot + L"\\LiquidGlassDock";
    DeleteFileW((cfgDir + L"\\dock.ini").c_str());
    DeleteFileW((cfgDir + L"\\dock.ini.tmp").c_str());
    RemoveDirectoryW(cfgDir.c_str());
    RemoveDirectoryW(testRoot.c_str());

    RestoreEnv(L"LOCALAPPDATA", hadLocalAppData, origLocalAppData);
    RestoreEnv(L"GROQ_API_KEY", hadGroqEnv, origGroqEnv);
    RestoreEnv(L"TYPESAFE_API_KEY", hadTypeSafeEnv, origTypeSafeEnv);
}
#endif

}  // namespace

int main() {
    TestTypeSafeAndGroqKeysPersistAcrossUpdateCycle();
    TestRecoversLegacyEscapedNewlineCorruption();
    TestBomAndInvalidUtf8DoNotDropGroqApiKey();
    TestRevealDurationSliderAndOverrideParsing();
    TestMacosLiquidGlassToggleBehavior();
    TestDefaultToggleSettingsAndLegacyLoad();
#ifdef _WIN32
    TestWindowsDockConfigDpapiAndUpdatePersistence();
#endif
    if (g_failures != 0) {
        std::fprintf(stderr, "%d DockConfig test expectation(s) failed.\n", g_failures);
        return EXIT_FAILURE;
    }
    std::puts("DockConfigTests passed.");
    return EXIT_SUCCESS;
}
