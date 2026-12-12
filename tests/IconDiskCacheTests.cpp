#include "IconDiskCache.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

int g_failures = 0;

void Expect(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define EXPECT(cond) Expect((cond), #cond, __LINE__)

std::vector<uint8_t> MakePixels(uint32_t extent, uint8_t seed) {
    std::vector<uint8_t> out(static_cast<size_t>(extent) * extent * 4U);
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<uint8_t>((i + seed) & 0xFFU);
    }
    return out;
}

void TestRoundTrip() {
    const uint32_t extent = 16;
    std::vector<icon_disk_cache::Entry> entries = {
        {L"c:\\program files\\app\\app.exe", MakePixels(extent, 7)},
        {L"shell:appsfolder\\vendor.app!app", MakePixels(extent, 42)},
        // Invalid pixel count should be skipped cleanly during Serialize.
        {L"bad:pixels", {1, 2, 3}},
        // Empty key should be skipped cleanly during Serialize.
        {L"", MakePixels(extent, 99)},
    };

    std::vector<uint8_t> bytes;
    EXPECT(icon_disk_cache::Serialize(extent, entries, bytes));
    EXPECT(!bytes.empty());

    std::unordered_map<std::wstring, std::vector<uint8_t>> loaded;
    EXPECT(icon_disk_cache::Deserialize(bytes, extent, loaded));
    EXPECT(loaded.size() == 2U);
    EXPECT(loaded[L"c:\\program files\\app\\app.exe"] == entries[0].pixels);
    EXPECT(loaded[L"shell:appsfolder\\vendor.app!app"] == entries[1].pixels);

    // Mismatched extent must reject so DPI/scale changes never render blurry icons.
    std::unordered_map<std::wstring, std::vector<uint8_t>> wrongExtent;
    EXPECT(!icon_disk_cache::Deserialize(bytes, extent * 2U, wrongExtent));
    EXPECT(wrongExtent.empty());
}

void TestCorruptAndTruncated() {
    const uint32_t extent = 8;
    std::vector<icon_disk_cache::Entry> entries = {
        {L"app:one", MakePixels(extent, 1)},
        {L"app:two", MakePixels(extent, 2)},
    };
    std::vector<uint8_t> bytes;
    EXPECT(icon_disk_cache::Serialize(extent, entries, bytes));

    // Truncated at every possible boundary before end must fail cleanly.
    std::unordered_map<std::wstring, std::vector<uint8_t>> loaded;
    for (size_t cut : {size_t{0}, size_t{4}, sizeof(icon_disk_cache::Header) - 1,
             sizeof(icon_disk_cache::Header), bytes.size() - 1}) {
        EXPECT(!icon_disk_cache::Deserialize(
            std::span<const uint8_t>(bytes.data(), cut), extent, loaded));
        EXPECT(loaded.empty());
    }

    // Corrupt magic.
    std::vector<uint8_t> badMagic = bytes;
    badMagic[0] ^= 0xFFU;
    EXPECT(!icon_disk_cache::Deserialize(badMagic, extent, loaded));
    EXPECT(loaded.empty());

    // Corrupt version.
    std::vector<uint8_t> badVersion = bytes;
    badVersion[4] = 99;
    EXPECT(!icon_disk_cache::Deserialize(badVersion, extent, loaded));
    EXPECT(loaded.empty());

    // Excess entry count.
    std::vector<uint8_t> hugeCount = bytes;
    const uint32_t bogusCount = icon_disk_cache::kMaxEntries + 1U;
    std::memcpy(hugeCount.data() + 12, &bogusCount, sizeof(bogusCount));
    EXPECT(!icon_disk_cache::Deserialize(hugeCount, extent, loaded));
    EXPECT(loaded.empty());
}

}  // namespace

int main() {
    TestRoundTrip();
    TestCorruptAndTruncated();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d test(s) failed.\n", g_failures);
        return 1;
    }
    std::printf("IconDiskCacheTests: all passed.\n");
    return 0;
}
