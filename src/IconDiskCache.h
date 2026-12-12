#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// Compact binary cache for premultiplied BGRA8 dock pin icons so fresh-boot
// startup loads every pinned app icon in a single sequential read instead of
// invoking cold Shell COM / IShellItemImageFactory / Defender scans across
// 15-25 executables.
namespace icon_disk_cache {

inline constexpr uint32_t kMagic = 0x31434349U;  // "ICC1"
inline constexpr uint32_t kVersion = 1U;
inline constexpr uint32_t kMaxExtent = 512U;
inline constexpr uint32_t kMaxEntries = 512U;
inline constexpr uint32_t kMaxKeyCodeUnits = 4096U;
inline constexpr size_t kMaxCacheBytes = 32U * 1024U * 1024U;

struct Header {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint32_t pixelExtent = 0;
    uint32_t entryCount = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(Header) == 20);

struct EntryHeader {
    uint32_t keyCodeUnits = 0;
    uint32_t pixelBytes = 0;
};
static_assert(sizeof(EntryHeader) == 8);

struct Entry {
    std::wstring key;
    std::vector<uint8_t> pixels;
};

[[nodiscard]] inline size_t ExpectedPixelBytes(uint32_t extent) noexcept {
    if (extent == 0 || extent > kMaxExtent) {
        return 0;
    }
    return static_cast<size_t>(extent) * static_cast<size_t>(extent) * 4U;
}

[[nodiscard]] inline bool Serialize(uint32_t extent, const std::vector<Entry>& entries,
    std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    const size_t expectedPixels = ExpectedPixelBytes(extent);
    if (expectedPixels == 0) {
        return false;
    }

    const Entry* valid[kMaxEntries];
    size_t validCount = 0;
    size_t totalBytes = sizeof(Header);
    for (const Entry& entry : entries) {
        if (validCount >= kMaxEntries) {
            break;
        }
        if (entry.key.empty() || entry.key.size() > kMaxKeyCodeUnits ||
            entry.pixels.size() != expectedPixels) {
            continue;
        }
        const size_t entryBytes = sizeof(EntryHeader) +
            entry.key.size() * sizeof(uint16_t) + expectedPixels;
        if (totalBytes + entryBytes > kMaxCacheBytes) {
            break;
        }
        totalBytes += entryBytes;
        valid[validCount++] = &entry;
    }

    if (validCount == 0) {
        return false;
    }

    outBytes.resize(totalBytes);
    uint8_t* cursor = outBytes.data();
    const Header header{kMagic, kVersion, extent, static_cast<uint32_t>(validCount), 0U};
    std::memcpy(cursor, &header, sizeof(header));
    cursor += sizeof(header);

    for (size_t i = 0; i < validCount; ++i) {
        const Entry* entry = valid[i];
        const EntryHeader entryHeader{
            static_cast<uint32_t>(entry->key.size()),
            static_cast<uint32_t>(expectedPixels),
        };
        std::memcpy(cursor, &entryHeader, sizeof(entryHeader));
        cursor += sizeof(entryHeader);

        const size_t keyBytes = entry->key.size() * sizeof(uint16_t);
        if constexpr (sizeof(wchar_t) == sizeof(uint16_t)) {
            std::memcpy(cursor, entry->key.data(), keyBytes);
            cursor += keyBytes;
        } else {
            for (const wchar_t wc : entry->key) {
                const auto unit = static_cast<uint16_t>(wc);
                std::memcpy(cursor, &unit, sizeof(unit));
                cursor += sizeof(unit);
            }
        }
        std::memcpy(cursor, entry->pixels.data(), expectedPixels);
        cursor += expectedPixels;
    }
    return true;
}

[[nodiscard]] inline bool Deserialize(std::span<const uint8_t> bytes, uint32_t expectedExtent,
    std::unordered_map<std::wstring, std::vector<uint8_t>>& outIcons) {
    outIcons.clear();
    const size_t expectedPixels = ExpectedPixelBytes(expectedExtent);
    if (expectedPixels == 0 || bytes.size() < sizeof(Header) || bytes.size() > kMaxCacheBytes) {
        return false;
    }

    Header header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (header.magic != kMagic || header.version != kVersion ||
        header.pixelExtent != expectedExtent || header.entryCount == 0 ||
        header.entryCount > kMaxEntries) {
        return false;
    }

    size_t offset = sizeof(Header);
    outIcons.reserve(header.entryCount);
    for (uint32_t i = 0; i < header.entryCount; ++i) {
        if (bytes.size() - offset < sizeof(EntryHeader)) {
            outIcons.clear();
            return false;
        }
        EntryHeader entryHeader{};
        std::memcpy(&entryHeader, bytes.data() + offset, sizeof(entryHeader));
        offset += sizeof(EntryHeader);

        if (entryHeader.keyCodeUnits == 0 || entryHeader.keyCodeUnits > kMaxKeyCodeUnits ||
            entryHeader.pixelBytes != expectedPixels) {
            outIcons.clear();
            return false;
        }
        const size_t keyBytes = static_cast<size_t>(entryHeader.keyCodeUnits) * sizeof(uint16_t);
        if (bytes.size() - offset < keyBytes ||
            bytes.size() - offset - keyBytes < expectedPixels) {
            outIcons.clear();
            return false;
        }

        std::wstring key(entryHeader.keyCodeUnits, L'\0');
        if constexpr (sizeof(wchar_t) == sizeof(uint16_t)) {
            std::memcpy(key.data(), bytes.data() + offset, keyBytes);
        } else {
            const uint8_t* keySrc = bytes.data() + offset;
            for (uint32_t k = 0; k < entryHeader.keyCodeUnits; ++k) {
                uint16_t unit = 0;
                std::memcpy(&unit, keySrc + static_cast<size_t>(k) * sizeof(uint16_t), sizeof(unit));
                key[k] = static_cast<wchar_t>(unit);
            }
        }
        offset += keyBytes;

        // Range-construct directly from the serialized bytes to avoid zero-initializing
        // expectedPixels bytes right before memcpy overwrites them.
        const uint8_t* pixelSrc = bytes.data() + offset;
        std::vector<uint8_t> pixels(pixelSrc, pixelSrc + expectedPixels);
        offset += expectedPixels;

        outIcons.insert_or_assign(std::move(key), std::move(pixels));
    }

    return !outIcons.empty();
}

}  // namespace icon_disk_cache
