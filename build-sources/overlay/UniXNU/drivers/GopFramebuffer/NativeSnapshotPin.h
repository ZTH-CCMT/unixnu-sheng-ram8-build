// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synchronizes direct-scanout CDC/diagnostic snapshots with directSlot() eviction and swap retirement.
// While a snapshot reads directSlots[slot], `slot` stays pinned against eviction AND any latch completion
// whose retirement would hand `pinnedPage` back to Core Animation (letting the GPU clear/overwrite it mid-copy)
// defers its retireSwap() until the snapshot completes. Zero overhead when idle (slot < 0).
#pragma once
#include <stdint.h>

namespace native_display {

struct SnapshotPin {
    int slot = -1;
    const void *pinnedPage = nullptr;
    const void *deferredRequest = nullptr;
    uint64_t deferredTime = 0;
    bool kickDeferred = false;

    bool active() const { return slot >= 0; }
    bool isPinnedSlot(int k) const { return k >= 0 && k == slot; }
    bool hasDeferredRetire() const { return deferredRequest != nullptr; }

    bool begin(int shownSlot, const void *page)
    {
        if (slot >= 0 || shownSlot < 0 || !page)
            return false;
        slot = shownSlot;
        pinnedPage = page;
        deferredRequest = nullptr;
        deferredTime = 0;
        kickDeferred = false;
        return true;
    }

    // Called on the display work loop right after latchTick() moves shownSlot = pendingSlot and before retireSwap().
    // Returns true if retiring `request` would hand `pinnedPage` back to Core Animation and must wait for end().
    bool deferRetireIfNeeded(const void *request, uint64_t confirmedTime,
                             int prevShown, int newShown, const void *wouldReturnPage)
    {
        if (slot < 0 || !request)
            return false;
        const bool touchesPinned = (prevShown == slot) || (newShown == slot) ||
                                   (wouldReturnPage != nullptr && wouldReturnPage == pinnedPage);
        if (!touchesPinned)
            return false;
        deferredRequest = request;
        deferredTime = confirmedTime;
        return true;
    }

    // Called on the display work loop before a blank or non-direct fallback writes bootMapping and retires.
    bool deferFallbackKickIfActive()
    {
        if (slot < 0)
            return false;
        kickDeferred = true;
        return true;
    }

    // Called on cancelSwapsAfterTimeout() / stop(): drops cancelled swap pointers while keeping `slot`
    // pinned against eviction until the in-flight snapshot thread calls end().
    void cancelPendingWork()
    {
        deferredRequest = nullptr;
        deferredTime = 0;
        kickDeferred = false;
    }

    struct ReleaseResult {
        const void *retireRequest = nullptr;
        uint64_t retireTime = 0;
        bool rekick = false;
    };

    ReleaseResult end()
    {
        ReleaseResult r{};
        r.retireRequest = deferredRequest;
        r.retireTime = deferredTime;
        r.rekick = kickDeferred;
        slot = -1;
        pinnedPage = nullptr;
        deferredRequest = nullptr;
        deferredTime = 0;
        kickDeferred = false;
        return r;
    }
};

}  // namespace native_display
