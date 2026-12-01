// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan+UBSan host unit tests for M4.8 Component B (NativeScanReturn.h + VIG0 active-IOVA hardware check).
#include "../NativeScanReturn.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

struct FakeSlot {
    const void *memory = nullptr;
    uint32_t iova = 0;
};

struct FakeScanChecker {
    static constexpr unsigned kDirectSlots = 4;
    FakeSlot directSlots[kDirectSlots] = {};
    int shownSlot = -1, pendingSlot = -1, stagedSlot = -1;
    bool directBoot = true;
    uint32_t vig0ActiveIova = 0;
    uint32_t scanTotals[3] = {};  // [0]=checks, [1]=handed, [2]=overlaps
    native_display::ScanReturn scanReturn;
    static inline const char scanBlank = 0;

    int scanSlotOf(const void *page) const
    {
        if (!page || page == &scanBlank)
            return -1;
        for (unsigned k = 0; k < kDirectSlots; ++k)
            if (directSlots[k].memory == page)
                return static_cast<int>(k);
        return -1;
    }

    const char *scanReach(int entry) const
    {
        if (entry < 0 || entry >= static_cast<int>(kDirectSlots))
            return nullptr;
        if (!directBoot && directSlots[entry].iova && vig0ActiveIova == directSlots[entry].iova)
            return "VIG0 active IOVA scans the page";
        if (entry == shownSlot)
            return "shownSlot scans the page";
        if (entry == pendingSlot)
            return "pendingSlot armed for latch";
        if (entry == stagedSlot)
            return "stagedSlot pre-staged for flip";
        return nullptr;
    }

    const char *retireAndCheck(uint64_t seq)
    {
        const void *back = scanReturn.retired(seq);
        if (!back || back == &scanBlank)
            return nullptr;
        ++scanTotals[1];
        ++scanTotals[0];
        const int entry = scanSlotOf(back);
        if (const char *why = scanReach(entry)) {
            ++scanTotals[2];
            return why;
        }
        return nullptr;
    }
};

void testCoreSemantics()
{
    native_display::ScanReturn sr;
    int pageA = 1, pageB = 2, pageC = 3;

    // First swap showing A gives nothing back.
    sr.taken(1, &pageA);
    assert(sr.retired(1) == nullptr);
    assert(sr.lastShown() == &pageA);
    assert(!sr.back(&pageA));

    // Same-page re-present A -> A gives nothing back.
    sr.taken(2, &pageA);
    assert(sr.retired(2) == nullptr);
    assert(sr.lastShown() == &pageA);
    assert(!sr.back(&pageA));

    // kUnchanged leaves lastShown intact and gives nothing back.
    sr.taken(3, native_display::ScanReturn::kUnchanged);
    assert(sr.retired(3) == nullptr);
    assert(sr.lastShown() == &pageA);

    // Swap showing B gives A back; A is now marked back() until taken again.
    sr.taken(4, &pageB);
    assert(sr.retired(4) == &pageA);
    assert(sr.lastShown() == &pageB);
    assert(sr.back(&pageA));
    assert(!sr.back(&pageB));

    // Re-taking A forgets it from backPages.
    sr.taken(5, &pageA);
    assert(!sr.back(&pageA));
    assert(sr.retired(5) == &pageB);
    assert(sr.back(&pageB));

    // kUnknown forgets lastShown without inventing a hand-back.
    sr.taken(6, native_display::ScanReturn::kUnknown);
    assert(sr.retired(6) == nullptr);
    assert(sr.lastShown() == nullptr);
    sr.taken(7, &pageC);
    assert(sr.retired(7) == nullptr);
    assert(sr.lastShown() == &pageC);

    // reset() clears all tracking state cleanly.
    sr.reset();
    assert(sr.lastShown() == nullptr);
    assert(!sr.back(&pageA) && !sr.back(&pageB) && !sr.back(&pageC));
}

void testThreePageRotationZeroOverlaps()
{
    FakeScanChecker ck;
    int pages[3] = {10, 20, 30};
    for (unsigned i = 0; i < 3; ++i)
        ck.directSlots[i] = {&pages[i], 0x10000000u + i * 0x02000000u};

    // Simulate 200 pipelined 3-page CA rotations A -> B -> C -> A:
    // At swap k retirement: shownSlot = k%3, pendingSlot = -1, stagedSlot = (k+1)%3, vig0ActiveIova = slot(k%3).
    ck.directBoot = false;
    for (uint64_t seq = 1; seq <= 200; ++seq) {
        const int cur = static_cast<int>((seq - 1) % 3);
        const int nxt = static_cast<int>(seq % 3);
        ck.scanReturn.taken(seq, ck.directSlots[cur].memory);
        ck.shownSlot = cur;
        ck.pendingSlot = -1;
        ck.stagedSlot = nxt;
        ck.vig0ActiveIova = ck.directSlots[cur].iova;
        assert(ck.retireAndCheck(seq) == nullptr);
    }
    assert(ck.scanTotals[0] == 199);
    assert(ck.scanTotals[1] == 199);
    assert(ck.scanTotals[2] == 0);
}

void testPrematureRetireFaultInjection()
{
    int pages[3] = {1, 2, 3};
    const auto initChecker = [&](FakeScanChecker &ck) {
        for (unsigned i = 0; i < 3; ++i)
            ck.directSlots[i] = {&pages[i], 0x20000000u + i * 0x01000000u};
        ck.directBoot = false;
        ck.scanReturn.taken(1, &pages[0]);
        ck.shownSlot = 0;
        ck.vig0ActiveIova = ck.directSlots[0].iova;
        assert(ck.retireAndCheck(1) == nullptr);
    };

    // Fault 1: premature retire while VIG0 hardware register still scans page A.
    {
        FakeScanChecker ck;
        initChecker(ck);
        ck.scanReturn.taken(2, &pages[1]);
        ck.shownSlot = 1;
        ck.pendingSlot = -1;
        ck.stagedSlot = 2;
        // Hardware VIG0 still points to page A!
        ck.vig0ActiveIova = ck.directSlots[0].iova;
        const char *why = ck.retireAndCheck(2);
        assert(why != nullptr && std::strstr(why, "VIG0") != nullptr);
        assert(ck.scanTotals[2] == 1);
    }

    // Fault 2: premature retire while shownSlot still equals A (even if VIG0 moved).
    {
        FakeScanChecker ck;
        initChecker(ck);
        ck.scanReturn.taken(2, &pages[1]);
        ck.shownSlot = 0;
        ck.vig0ActiveIova = ck.directSlots[1].iova;
        const char *why = ck.retireAndCheck(2);
        assert(why != nullptr && std::strstr(why, "shownSlot") != nullptr);
        assert(ck.scanTotals[2] == 1);
    }

    // Fault 3: premature retire while pendingSlot still holds A.
    {
        FakeScanChecker ck;
        initChecker(ck);
        ck.scanReturn.taken(2, &pages[1]);
        ck.shownSlot = 1;
        ck.pendingSlot = 0;
        ck.vig0ActiveIova = ck.directSlots[1].iova;
        const char *why = ck.retireAndCheck(2);
        assert(why != nullptr && std::strstr(why, "pendingSlot") != nullptr);
        assert(ck.scanTotals[2] == 1);
    }

    // Fault 4: premature retire while stagedSlot holds A.
    {
        FakeScanChecker ck;
        initChecker(ck);
        ck.scanReturn.taken(2, &pages[1]);
        ck.shownSlot = 1;
        ck.pendingSlot = -1;
        ck.stagedSlot = 0;
        ck.vig0ActiveIova = ck.directSlots[1].iova;
        const char *why = ck.retireAndCheck(2);
        assert(why != nullptr && std::strstr(why, "stagedSlot") != nullptr);
        assert(ck.scanTotals[2] == 1);
    }

    // Direct-to-boot blank swap hands page A back cleanly when directBoot == true and shownSlot == -1.
    {
        FakeScanChecker ck;
        initChecker(ck);
        ck.scanReturn.taken(2, &FakeScanChecker::scanBlank);
        ck.directBoot = true;
        ck.shownSlot = -1;
        ck.pendingSlot = -1;
        ck.stagedSlot = -1;
        assert(ck.retireAndCheck(2) == nullptr);
        assert(ck.scanTotals[0] == 1 && ck.scanTotals[1] == 1 && ck.scanTotals[2] == 0);
        // Subsequent direct swap after blank does not count &scanBlank as a surface hand-back.
        ck.scanReturn.taken(3, &pages[1]);
        ck.directBoot = false;
        ck.shownSlot = 1;
        ck.vig0ActiveIova = ck.directSlots[1].iova;
        assert(ck.retireAndCheck(3) == nullptr);
        assert(ck.scanTotals[0] == 1 && ck.scanTotals[1] == 1 && ck.scanTotals[2] == 0);
    }
}

}  // namespace

int main()
{
    testCoreSemantics();
    testThreePageRotationZeroOverlaps();
    testPrematureRetireFaultInjection();
    std::puts("PASS test_scan_return: ScanReturn semantics, 200-frame 3-page rotation (ovl=0), 4 fault injections (VIG0/shown/pending/staged), blank hand-back");
    return 0;
}
