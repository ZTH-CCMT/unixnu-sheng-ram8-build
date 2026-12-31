#pragma once
#include "PersistOverlay.h"

// Addresses here are relative to the GPT entry selected by RootLayout.h.
// The legacy 210 GiB overlay lives immediately below the last GiB.
// The new store has a fixed independent address, even with logging off.
namespace pair102 {
constexpr uint64_t GiBPages = 1ULL << 18;
constexpr uint64_t Pages = 80 * GiBPages;
constexpr uint64_t Start = 24 * GiBPages;
constexpr uint64_t LegacyPages = 210 * GiBPages;
inline bool window(uint64_t first, uint64_t last, uint64_t imageBytes,
                   uint64_t reserve, uint64_t blocks, uint64_t &out) {
    if (first < 2 || first > last || last > 0xffffffffULL ||
        last - first + 1 != 320 * GiBPages || reserve != GiBPages ||
        !imageBytes || (imageBytes & 4095) || imageBytes / 4096 > Start - 1024 ||
        blocks != persist::windowBlocks(Pages)) return false;
    const uint64_t legacyStart = last + 1 - reserve - persist::windowBlocks(LegacyPages);
    if (first + Start + blocks > legacyStart) return false;
    out = first + Start;
    return true;
}
} // namespace pair102
