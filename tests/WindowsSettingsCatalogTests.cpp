// WindowsSettingsCatalog unit tests (portable; also built on Windows with -DDOCK_BUILD_TESTS=ON).

#include "FileSearchIndex.h"
#include "WindowsSettingsCatalog.h"

#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                       \
    do {                                                                                        \
        if (!(condition)) {                                                                     \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (false)

void TestCatalogInvariants() {
    EXPECT(!winsettings::kEntries.empty());
    std::unordered_set<std::string> titles;
    for (const winsettings::Entry& entry : winsettings::kEntries) {
        EXPECT(!entry.title.empty());
        EXPECT(!entry.subtitle.empty());
        EXPECT(!entry.target.empty());
        EXPECT(titles.insert(winsettings::detail::NormalizePhrase(entry.title)).second);
        // Targets and arguments must never contain quotes or control characters.
        for (const char c : entry.target) {
            EXPECT(static_cast<unsigned char>(c) >= 0x20U && c != '"');
        }
        for (const char c : entry.arguments) {
            EXPECT(static_cast<unsigned char>(c) >= 0x20U && c != '"');
        }
    }
}

void TestReportedQueries() {
    {
        const auto hits = winsettings::Search("edit power plan", 4);
        EXPECT(!hits.empty());
        if (!hits.empty()) {
            const auto& top = winsettings::kEntries[hits.front().index];
            EXPECT(top.title == "Edit power plan");
            EXPECT(top.target == "control.exe");
            EXPECT(top.arguments == "/name Microsoft.PowerOptions /page pagePlanSettings");
        }
    }
    for (const std::string_view q : {"add remove programs", "add/remove programs", "add or remove programs"}) {
        const auto hits = winsettings::Search(q, 4);
        EXPECT(!hits.empty());
        if (!hits.empty()) {
            const auto& top = winsettings::kEntries[hits.front().index];
            EXPECT(top.title == "Add or remove programs");
            EXPECT(top.target == "ms-settings:appsfeatures");
        }
    }
    for (const std::string_view q : {"startup apps", "Startup Apps", "startup"}) {
        const auto hits = winsettings::Search(q, 4);
        EXPECT(!hits.empty());
        if (!hits.empty()) {
            const auto& top = winsettings::kEntries[hits.front().index];
            EXPECT(top.title == "Startup Apps");
            EXPECT(top.target == "ms-settings:startupapps");
        }
    }
}

void TestCommonSettingsAndTools() {
    struct Case {
        std::string_view query;
        std::string_view expectedTitle;
    };
    const Case cases[] = {
        {"power plan", "Edit power plan"},
        {"device manager", "Device Manager"},
        {"environment variables", "Edit the system environment variables"},
        {"refresh rate", "Advanced display settings"},
        {"dark mode", "Color & theme settings"},
        {"wifi", "Wi-Fi settings"},
        {"bluetooth", "Bluetooth & devices"},
        {"windows update", "Windows Update"},
        {"sound settings", "Sound settings"},
        {"disk management", "Disk Management"},
        {"firewall", "Windows Defender Firewall"},
    };
    for (const Case& c : cases) {
        const auto hits = winsettings::Search(c.query, 4);
        EXPECT(!hits.empty());
        if (!hits.empty()) {
            EXPECT(winsettings::kEntries[hits.front().index].title == c.expectedTitle);
        }
    }
}

void TestRankingAgainstInstalledApps() {
    filesearch::FileIndex apps;
    const uint8_t vol = apps.AddVolume("", 0);
    const std::vector<std::string_view> names = {
        "Chrome", "Notepad", "Settings", "Discord", "Calculator",
    };
    for (size_t i = 0; i < names.size(); ++i) {
        apps.Add(vol, 1000 + i, 0, 0, names[i]);
    }
    apps.FinishVolume(vol);
    apps.RecomputeZones();

    // Short prefix "ch" must still put Chrome above "Choose a power plan".
    {
        const auto appHits = apps.Search("ch", 6);
        const auto settingHits = winsettings::Search("ch", 4);
        EXPECT(!appHits.empty());
        EXPECT(!settingHits.empty());
        if (!appHits.empty() && !settingHits.empty()) {
            EXPECT(apps.Name(appHits.front().entry) == "Chrome");
            EXPECT(appHits.front().score > settingHits.front().score);
        }
    }
    // "settings" must put the Settings app above individual "* settings" pages.
    {
        const auto appHits = apps.Search("settings", 6);
        const auto settingHits = winsettings::Search("settings", 4);
        EXPECT(!appHits.empty());
        EXPECT(!settingHits.empty());
        if (!appHits.empty() && !settingHits.empty()) {
            EXPECT(apps.Name(appHits.front().entry) == "Settings");
            EXPECT(appHits.front().score > settingHits.front().score);
        }
    }
    // "notepad.exe" must not match any Windows Setting.
    EXPECT(winsettings::Search("notepad.exe", 4).empty());
}

void TestEdgeCasesAndNoiseGuards() {
    EXPECT(winsettings::Search("", 4).empty());
    EXPECT(winsettings::Search("   \t  ", 4).empty());
    EXPECT(winsettings::Search("startup apps", 0).empty());

    // Limit is strictly respected.
    EXPECT(winsettings::Search("settings", 2).size() <= 2);

    // Single-character queries only match title prefixes, never mid-word/keywords.
    const auto singleHits = winsettings::Search("a", 10);
    EXPECT(!singleHits.empty());
    for (const winsettings::Hit& h : singleHits) {
        const char first = winsettings::detail::AsciiLower(winsettings::kEntries[h.index].title.front());
        EXPECT(first == 'a');
    }

    // Word-start keyword match: "ram" matches "About your PC" (keyword "ram"),
    // NOT "Programs and Features" (mid-word "ram" in "programs").
    const auto ramHits = winsettings::Search("ram", 10);
    bool foundAbout = false;
    bool foundPrograms = false;
    for (const winsettings::Hit& h : ramHits) {
        const std::string_view title = winsettings::kEntries[h.index].title;
        if (title == "About your PC") {
            foundAbout = true;
        }
        if (title == "Programs and Features") {
            foundPrograms = true;
        }
    }
    EXPECT(foundAbout);
    EXPECT(!foundPrograms);
}

}  // namespace

int main() {
    TestCatalogInvariants();
    TestReportedQueries();
    TestCommonSettingsAndTools();
    TestRankingAgainstInstalledApps();
    TestEdgeCasesAndNoiseGuards();
    if (g_failures != 0) {
        std::fprintf(stderr, "WindowsSettingsCatalogTests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("WindowsSettingsCatalogTests: all passed\n");
    return 0;
}
