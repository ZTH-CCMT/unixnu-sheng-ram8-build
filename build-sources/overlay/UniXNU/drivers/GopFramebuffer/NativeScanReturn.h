// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from ios-on-switch-lmao SwitchScanReturn.h: tracks Core Animation pages as direct scanout gives them back,
// verifying that the display never scans (or holds pending/staged) a page Core Animation has reclaimed.
// IOMFBDisplay::can_update_ gives page A back once the swap after the one that showed A completes, so a retiring swap
// showing page B gives back the page the previous retiring swap showed (A); A belongs to Core Animation until a later
// swap takes it again. A swap that leaves direct scanout alone (kUnchanged) gives nothing back, and one whose page is
// unknown (kUnknown) forgets the last page so the check may miss a hand-back but never invents one.
#pragma once
#include <stdint.h>

namespace native_display {

class ScanReturn {
public:
    static constexpr unsigned kTaken = 8, kBack = 8;
    static inline const char unchanged = 0;
    static constexpr const void *kUnchanged = &unchanged;
    static constexpr const void *kUnknown = nullptr;

    void reset()
    {
        for (TakenPage &slot : takenPages)
            slot = {};
        for (const void *&p : backPages)
            p = nullptr;
        last = nullptr;
        nextTaken = 0;
        nextBack = 0;
    }

    // Swap seq was taken showing `page` on direct scanout (kUnchanged: leaves direct scanout alone).
    void taken(uint64_t seq, const void *page)
    {
        TakenPage &slot = takenPages[nextTaken++ % kTaken];
        slot = {seq, page};
        if (page != kUnchanged)
            forget(page);
    }

    // Swap seq retired: returns the page it hands back to Core Animation, or nullptr.
    const void *retired(uint64_t seq)
    {
        const void *page = kUnknown;
        for (TakenPage &slot : takenPages) {
            if (slot.seq == seq && seq) {
                page = slot.page;
                slot = {};
            }
        }
        if (page == kUnchanged)
            return nullptr;
        const void *back = last && page && last != page ? last : nullptr;
        last = page;
        if (back)
            backPages[nextBack++ % kBack] = back;
        return back;
    }

    // Non-mutating check of which page retiring `seq` would hand back to Core Animation, or nullptr.
    const void *peekRetired(uint64_t seq) const
    {
        const void *page = kUnknown;
        for (const TakenPage &slot : takenPages) {
            if (slot.seq == seq && seq)
                page = slot.page;
        }
        if (page == kUnchanged)
            return nullptr;
        return last && page && last != page ? last : nullptr;
    }

    // The page the last retiring swap showed (kUnknown when not known).
    const void *lastShown() const
    {
        return last;
    }

    bool back(const void *page) const
    {
        if (!page || page == kUnchanged)
            return false;
        for (const void *p : backPages)
            if (p == page)
                return true;
        return false;
    }

private:
    struct TakenPage {
        uint64_t seq = 0;
        const void *page = nullptr;
    };

    void forget(const void *page)
    {
        for (const void *&p : backPages)
            if (p == page)
                p = nullptr;
    }

    TakenPage takenPages[kTaken] = {};
    const void *backPages[kBack] = {};
    const void *last = nullptr;
    unsigned nextTaken = 0, nextBack = 0;
};

}  // namespace native_display
