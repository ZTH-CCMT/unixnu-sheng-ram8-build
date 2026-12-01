// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan+UBSan host unit tests for M4.8 Components A, B, C, D + M4.7 P0-6 PLL:
// Exercises the 5-state direct-scanout pipeline FSM (IDLE -> FENCING -> LATCHING ->
// LATCHING_AND_FENCING_STAGED -> LATCHING_AND_STAGED_READY -> 0 us flip, plus FENCING_STAGED),
// ScanReturn zero-tearing invariant, Adreno740 IRQ display watch + 2000 us fallback,
// kDirectSlots=4 3-slot eviction protection, non-direct deferral behind latchRequest,
// cancelSwapsAfterTimeout()/stop() clean reset, and gop-vsync-pll phase-lock regression checks.
#include "../NativeScanReturn.h"
#include "../NativeTimedPresent.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

struct FakeMemory {
    uint64_t firstPa = 0, midPa = 0, lastPa = 0;
    uint32_t digestWord = 0;
};

struct FakeSurface {
    FakeMemory *memory = nullptr;
    uint32_t format = 0x42475241u;  // BGRA (0x52476841u = RGhA)
    uint32_t planes = 0;
    uint32_t stride = 3048 * 4;
};

struct FakeSwapRequest {
    FakeSurface *surface = nullptr;  // nullptr = blank swap
    uint64_t requestedContinuous = 0;
    FakeSwapRequest *next = nullptr;
    uint32_t id = 0;
};

struct FakeE1Info {
    uint32_t global_submitted = 0;
    uint32_t global_retired = 0;
    uint32_t ring_done[2] = {0, 0};
    uint32_t surf_target[2] = {0, 0};
    uint32_t recovery_epoch = 0;
    uint32_t flags = 0;
};

struct FakeGpu {
    FakeE1Info nextInfo = {};
    bool queryKnown = true;
    void (*wakeCb)(void *) = nullptr;
    void *wakeCtx = nullptr;
    bool watchArmed = false;
    uint32_t watchR0 = 0, watchR1 = 0, watchGlobal = 0;
    bool watchUseSurf = false;
    unsigned registerCalls = 0, unregisterCalls = 0, armCalls = 0, disarmCalls = 0;

    void registerWake(void (*cb)(void *), void *ctx)
    {
        if (cb) {
            ++registerCalls;
            wakeCb = cb;
            wakeCtx = ctx;
        } else {
            ++unregisterCalls;
            watchArmed = false;
            wakeCb = nullptr;
            wakeCtx = nullptr;
        }
    }
    void armWatch(uint32_t r0, uint32_t r1, uint32_t g, bool useSurf)
    {
        ++armCalls;
        watchR0 = r0; watchR1 = r1; watchGlobal = g; watchUseSurf = useSurf;
        watchArmed = true;
    }
    void disarmWatch()
    {
        ++disarmCalls;
        watchArmed = false;
    }
    void fireIrqIfReached()
    {
        if (!watchArmed || !wakeCb)
            return;
        bool reached = false;
        if (watchUseSurf) {
            const bool r0 = (watchR0 == 0) || (static_cast<int32_t>(nextInfo.ring_done[0] - watchR0) >= 0);
            const bool r1 = (watchR1 == 0) || (static_cast<int32_t>(nextInfo.ring_done[1] - watchR1) >= 0);
            reached = r0 && r1;
        } else {
            reached = static_cast<int32_t>(nextInfo.global_retired - watchGlobal) >= 0;
        }
        if (reached) {
            watchArmed = false;
            wakeCb(wakeCtx);
        }
    }
};

struct TimerState {
    bool active = false;
    uint64_t timeoutUs = 0;
    uint64_t wakeAt = 0;
    unsigned armCount = 0, cancelCount = 0;
    void setTimeoutUS(uint64_t us) { active = true; timeoutUs = us; ++armCount; }
    void wakeAtTime(uint64_t t) { active = true; wakeAt = t; ++armCount; }
    void cancelTimeout() { active = false; timeoutUs = 0; ++cancelCount; }
};

struct RetiredEvent {
    const FakeSwapRequest *request;
    uint64_t confirmedContinuousTime;
};

// Faithful model of NativeLegacyDisplay's M4.8 Components A-D + M4.7 PLL state machine.
struct PipelineDisplay {
    static constexpr unsigned kDirectSlots = 4;
    static constexpr uint32_t kBootIova = 0xb8000000u;

    struct DirectSlot {
        FakeSurface *surface = nullptr;
        FakeMemory *memory = nullptr;
        uint32_t iova = 0;
        uint64_t used = 0;
    };
    struct Taken { const FakeSwapRequest *request = nullptr; uint64_t seq = 0; };
    struct E1Snapshot {
        bool valid = false;
        uint32_t globalTarget = 0, surfTarget[2] = {0, 0};
        uint64_t startUs = 0, surfReadyUs = 0, globalReadyUs = 0;
        uint16_t flags = 0;
        uint32_t fenceWaitUs = 0;
    };

    FakeGpu *gpu = nullptr;
    uint64_t nowAbs = 10000000;      // mach ticks (1 tick = 1 ns for crisp test math)
    uint64_t sleepOffset = 0;        // nowCont - nowAbs
    uint64_t nowCont() const { return nowAbs + sleepOffset; }

    // Hardware DPU MMIO shadow
    uint32_t vig0Iova = kBootIova;
    uint32_t ctlFlush = 0;
    unsigned flipCount = 0, directToBootCount = 0, fallbackCopyCount = 0, blankCount = 0;

    // Queue & validation
    FakeSwapRequest *queueHead = nullptr;
    const FakeSwapRequest *validated[8] = {};
    uint64_t validatedAtMach[8] = {};
    std::vector<RetiredEvent> retired;

    // Direct slots & 3-stage pipeline
    DirectSlot directSlots[kDirectSlots] = {};
    uint64_t directClock = 0;
    int shownSlot = -1, pendingSlot = -1, stagedSlot = -1;
    bool directOn = true, directBoot = true, transferred = false;
    bool gopDirectPipeline = true, gopFenceIrq = true, gopSurfaceFence = true, gopVsyncPll = true, gopTimedPresent = false;
    bool timedKickDeferred = false;

    const FakeSwapRequest *latchRequest = nullptr;
    uint64_t latchStart = 0;
    const FakeSwapRequest *stagedRequest = nullptr;
    uint32_t stagedStride = 0;
    bool stagedReady = false;
    uint64_t pendingDigest = 0, stagedDigest = 0;
    E1Snapshot pendingE1 = {}, stagedE1 = {};

    // Fence tracking
    const FakeSwapRequest *fenceFor = nullptr;
    uint32_t fenceTarget = 0, e1SurfTarget[2] = {0, 0}, e1SurfEpoch = 0;
    uint64_t fenceSince = 0, e1StartUs = 0, e1SurfReadyUs = 0, e1GlobalReadyUs = 0;
    uint16_t e1Flags = 0;
    bool fenceCaptured = false, e1HaveSurf = false, fenceWatchArmed = false;
    bool fenceWakeSourceAlive = false;
    uint32_t lastFenceWaitUs = 0, stagedFenceWaitUs = 0;

    // Sequence & ScanReturn
    Taken takenSwaps[8] = {};
    uint64_t takeSeq = 0;
    native_display::ScanReturn scanReturn;
    static inline const char scanBlank = 0;

    // Telemetry
    uint32_t scanTotals[3] = {};   // [0]=chk, [1]=hand, [2]=ovl
    uint32_t frameLag[8] = {};     // 7 bins + unk
    uint64_t e1IrqWakes = 0, e1TimerFallbackWakes = 0;
    std::vector<E1Snapshot> recordedE1;

    // Timers & PLL
    TimerState latchTimer, fenceTimer, vsyncTimer;
    uint64_t vsyncInterval = 8333333; // 120 Hz in ns
    uint64_t vsyncPllMaxSlew = 500000;
    uint64_t vsyncNext = 0, vsyncPllAnchor = 0;
    bool vsyncArmed = false;

    // Queue helpers (matching OriginalLegacyFramebufferABI.h pendingSwapRequest/queuedAfter/activateOnlyPendingSwap)
    const FakeSwapRequest *pendingSwapRequest() const { return queueHead; }
    const FakeSwapRequest *queuedAfter(const FakeSwapRequest *r) const { return r ? r->next : nullptr; }

    void enqueueAndValidate(FakeSwapRequest *r)
    {
        r->next = nullptr;
        if (!queueHead) queueHead = r;
        else {
            FakeSwapRequest *tail = queueHead;
            while (tail->next) tail = tail->next;
            tail->next = r;
        }
        for (unsigned i = 0; i < 8; ++i) {
            if (!validated[i]) { validated[i] = r; validatedAtMach[i] = nowAbs; break; }
        }
    }

    bool isValidated(const FakeSwapRequest *r) const
    {
        for (auto *e : validated) if (e == r) return true;
        return false;
    }

    uint64_t validatedMachAt(const FakeSwapRequest *r) const
    {
        for (unsigned i = 0; i < 8; ++i) if (validated[i] == r) return validatedAtMach[i];
        return 0;
    }

    void removeValidated(const FakeSwapRequest *r)
    {
        for (unsigned i = 0; i < 8; ++i)
            if (validated[i] == r) { validated[i] = nullptr; validatedAtMach[i] = 0; }
    }

    bool activateOnlyPendingSwap(const FakeSwapRequest *r)
    {
        if (!r || queueHead != r) return false;
        queueHead = queueHead->next;
        return true;
    }

    uint64_t take(const FakeSwapRequest *r)
    {
        for (const auto &t : takenSwaps) if (t.request == r) return t.seq;
        for (auto &t : takenSwaps) if (!t.request) { t = {r, ++takeSeq}; return t.seq; }
        takenSwaps[0] = {r, ++takeSeq};
        return takenSwaps[0].seq;
    }
    void untake(const FakeSwapRequest *r) { for (auto &t : takenSwaps) if (t.request == r) t = {}; }
    uint64_t seqOf(const FakeSwapRequest *r) const
    {
        for (const auto &t : takenSwaps) if (r && t.request == r) return t.seq;
        return 0;
    }
    const FakeSwapRequest *firstUntaken() const
    {
        for (const FakeSwapRequest *r = pendingSwapRequest(); r; r = queuedAfter(r))
            if (!seqOf(r)) return r;
        return nullptr;
    }

    void noteScanTaken(const FakeSwapRequest *r, const void *page)
    {
        if (!r || seqOf(r)) return;
        const uint64_t seq = take(r);
        scanReturn.taken(seq, page);
    }

    int scanSlotOf(const void *page) const
    {
        if (!page || page == &scanBlank) return -1;
        for (unsigned k = 0; k < kDirectSlots; ++k)
            if (directSlots[k].memory == page) return static_cast<int>(k);
        return -1;
    }

    const char *scanReach(int entry) const
    {
        if (entry < 0 || entry >= static_cast<int>(kDirectSlots)) return nullptr;
        if (!directBoot && directSlots[entry].iova && vig0Iova == directSlots[entry].iova)
            return "VIG0 active IOVA";
        if (entry == shownSlot) return "shownSlot";
        if (entry == pendingSlot) return "pendingSlot";
        if (entry == stagedSlot) return "stagedSlot";
        return nullptr;
    }

    void scanReturnRetired(const FakeSwapRequest *r)
    {
        const uint64_t seq = seqOf(r);
        if (!seq) return;
        const void *back = scanReturn.retired(seq);
        untake(r);
        if (!back || back == &scanBlank) return;
        ++scanTotals[1];
        ++scanTotals[0];
        const int entry = scanSlotOf(back);
        if (scanReach(entry) != nullptr) ++scanTotals[2];
    }

    void startDirect()
    {
        if (gopFenceIrq && gpu) {
            fenceWakeSourceAlive = true;
            gpu->registerWake([](void *ctx) {
                auto *d = static_cast<PipelineDisplay *>(ctx);
                assert(d->fenceWakeSourceAlive);
                d->fenceTick(true);
            }, this);
        }
        scanReturn.reset();
        for (auto &t : takenSwaps) t = {};
        takeSeq = 0;
        clearStaged();
        pendingE1 = {};
    }

    void clearStaged()
    {
        stagedRequest = nullptr; stagedSlot = -1; stagedStride = 0; stagedReady = false;
        stagedDigest = 0; stagedFenceWaitUs = 0; stagedE1 = {};
    }

    void disarmFenceWatch()
    {
        if (fenceWatchArmed) {
            fenceWatchArmed = false;
            if (gpu) gpu->disarmWatch();
        }
    }

    void flip(uint32_t iova)
    {
        vig0Iova = iova;
        ctlFlush = 0x3u;
        ++flipCount;
    }

    void directToBoot()
    {
        if (!directOn || directBoot) return;
        vsyncPllAnchor = 0;
        flip(kBootIova);
        directBoot = true;
        shownSlot = -1;
        ++directToBootCount;
    }

    int directSlot(FakeSurface *surface, FakeMemory *memory)
    {
        ++directClock;
        for (unsigned k = 0; k < kDirectSlots; ++k)
            if (directSlots[k].surface == surface && directSlots[k].memory == memory) {
                directSlots[k].used = directClock;
                return static_cast<int>(k);
            }
        int pick = -1;
        for (unsigned k = 0; k < kDirectSlots; ++k) {
            if (static_cast<int>(k) == shownSlot || static_cast<int>(k) == pendingSlot || static_cast<int>(k) == stagedSlot)
                continue;
            if (pick < 0 || !directSlots[k].surface || (directSlots[pick].surface && directSlots[k].used < directSlots[pick].used))
                pick = static_cast<int>(k);
        }
        if (pick < 0) return -1;
        directSlots[pick] = {surface, memory, 0x40000000u + static_cast<uint32_t>(pick) * 0x02000000u, directClock};
        return pick;
    }

    bool gpuWrote(const FakeSwapRequest *request, const DirectSlot *slot, E1Snapshot *outE1)
    {
        if (fenceFor != request) {
            disarmFenceWatch();
            fenceFor = request; fenceTarget = 0; fenceSince = 0; fenceCaptured = false;
            e1HaveSurf = false; e1SurfTarget[0] = e1SurfTarget[1] = 0; e1SurfEpoch = 0;
            e1StartUs = e1SurfReadyUs = e1GlobalReadyUs = 0; e1Flags = 0;
        }
        if (!gpu) { *outE1 = {}; return true; }
        const bool known = gpu->queryKnown;
        const FakeE1Info sfi = gpu->nextInfo;
        if (known && !fenceCaptured) {
            fenceTarget = sfi.global_submitted;
            fenceCaptured = true;
            if (slot) {
                e1StartUs = nowAbs / 1000;
                e1SurfTarget[0] = sfi.surf_target[0];
                e1SurfTarget[1] = sfi.surf_target[1];
                e1SurfEpoch = sfi.recovery_epoch;
                e1Flags = static_cast<uint16_t>(sfi.flags & 0xFu);
                e1HaveSurf = true;
            }
        }
        const bool globalDone = known && fenceCaptured && static_cast<int32_t>(sfi.global_retired - fenceTarget) >= 0;
        bool surfDone = globalDone;
        if (slot && known && e1HaveSurf) {
            if (sfi.recovery_epoch != e1SurfEpoch) { e1Flags |= (1u << 4); surfDone = globalDone; }
            else if (e1Flags & 1u) surfDone = globalDone;
            else {
                const bool r0 = (e1SurfTarget[0] == 0) || (static_cast<int32_t>(sfi.ring_done[0] - e1SurfTarget[0]) >= 0);
                const bool r1 = (e1SurfTarget[1] == 0) || (static_cast<int32_t>(sfi.ring_done[1] - e1SurfTarget[1]) >= 0);
                surfDone = r0 && r1;
            }
            if (surfDone && !e1SurfReadyUs) e1SurfReadyUs = nowAbs / 1000;
            if (globalDone && !e1GlobalReadyUs) e1GlobalReadyUs = nowAbs / 1000;
        }
        const bool ready = (gopSurfaceFence && e1HaveSurf) ? surfDone : globalDone;
        if (ready) {
            disarmFenceWatch();
            fenceTimer.cancelTimeout();
            lastFenceWaitUs = fenceSince ? static_cast<uint32_t>((nowAbs - fenceSince) / 1000) : 0;
            outE1->valid = e1HaveSurf;
            outE1->globalTarget = fenceTarget;
            outE1->surfTarget[0] = e1SurfTarget[0];
            outE1->surfTarget[1] = e1SurfTarget[1];
            outE1->startUs = e1StartUs;
            outE1->surfReadyUs = e1SurfReadyUs;
            outE1->globalReadyUs = e1GlobalReadyUs;
            outE1->flags = e1Flags;
            outE1->fenceWaitUs = lastFenceWaitUs;
            fenceFor = nullptr;
            return true;
        }
        if (!fenceSince) fenceSince = nowAbs;
        const bool useIrq = gopFenceIrq && known && fenceCaptured && fenceWakeSourceAlive && gpu;
        if (useIrq) {
            const bool useSurf = gopSurfaceFence && e1HaveSurf && !(e1Flags & ((1u << 0) | (1u << 4)));
            fenceWatchArmed = true;
            gpu->armWatch(e1SurfTarget[0], e1SurfTarget[1], fenceTarget, useSurf);
            fenceTimer.setTimeoutUS(2000);
        } else {
            fenceTimer.setTimeoutUS(200);
        }
        return false;
    }

    bool presentNotDue(const FakeSwapRequest *r)
    {
        if (!gopTimedPresent || !r || !vsyncInterval || (!vsyncArmed && !latchRequest) || !r->requestedContinuous)
            return false;
        const native_timed_present::Clock c{nowAbs, nowCont(), vsyncPllAnchor, vsyncInterval, 1000000000ull, validatedMachAt(r), false};
        if (native_timed_present::due(native_timed_present::decide(r->requestedContinuous, c)))
            return false;
        timedKickDeferred = true;
        return true;
    }

    void flipStagedNow()
    {
        if (!stagedRequest || stagedSlot < 0) return;
        if (stagedRequest != pendingSwapRequest()) {
            untake(stagedRequest);
            clearStaged();
            transferred = false;
            kickOnce();
            return;
        }
        const FakeSwapRequest *req = stagedRequest;
        const int slot = stagedSlot;
        pendingDigest = stagedDigest;
        pendingE1 = stagedE1;
        clearStaged();
        flip(directSlots[slot].iova);
        directBoot = false;
        pendingSlot = slot;
        latchRequest = req;
        transferred = true;
        latchStart = nowAbs;
        latchTimer.setTimeoutUS(gopVsyncPll ? 150 : 500);
        if (gopDirectPipeline) tryStageNext();
    }

    void advanceStagedFence()
    {
        if (!stagedRequest || stagedSlot < 0 || stagedReady) return;
        if (!gpuWrote(stagedRequest, &directSlots[stagedSlot], &stagedE1)) return;
        stagedFenceWaitUs = lastFenceWaitUs;
        stagedDigest = directSlots[stagedSlot].memory->digestWord;
        stagedReady = true;
        if (!latchRequest) flipStagedNow();
    }

    void tryStageNext()
    {
        if (!gopDirectPipeline || !directOn || !latchRequest || stagedRequest) return;
        const FakeSwapRequest *next = firstUntaken();
        if (!next || !isValidated(next)) return;
        if (presentNotDue(next)) return;
        if (!next->surface) return;  // blank defers behind latchRequest
        if (next->surface->format != 0x42475241u || next->surface->planes != 0) return;  // RGhA defers
        const int slot = directSlot(next->surface, next->surface->memory);
        if (slot < 0 || slot == shownSlot || slot == pendingSlot) return;  // distinct page guard
        stagedRequest = next;
        stagedSlot = slot;
        stagedStride = next->surface->stride;
        stagedReady = false;
        stagedE1 = {};
        noteScanTaken(next, directSlots[slot].memory);
        advanceStagedFence();
    }

    void kickOnce()
    {
        if (transferred) {
            if (gopDirectPipeline && directOn && latchRequest && !stagedRequest)
                tryStageNext();
            return;
        }
        const FakeSwapRequest *req = pendingSwapRequest();
        if (!req || !isValidated(req)) return;
        if (presentNotDue(req)) return;
        if (!req->surface) {
            directToBoot();
            noteScanTaken(req, &scanBlank);
            ++blankCount;
            transferred = true;
            if (retireSwap(req, nowAbs)) { transferred = false; kickOnce(); }
            return;
        }
        const bool half = (req->surface->format == 0x52476841u);
        if (directOn && !half && !latchRequest) {
            const int slot = directSlot(req->surface, req->surface->memory);
            if (!gpuWrote(req, slot >= 0 ? &directSlots[slot] : nullptr, &pendingE1)) { transferred = true; return; }
            if (slot >= 0) {
                pendingDigest = directSlots[slot].memory->digestWord;
                noteScanTaken(req, directSlots[slot].memory);
                flip(directSlots[slot].iova);
                directBoot = false;
                pendingSlot = slot;
                latchRequest = req;
                transferred = true;
                latchStart = nowAbs;
                latchTimer.setTimeoutUS(gopVsyncPll ? 150 : 500);
                if (gopDirectPipeline) tryStageNext();
                return;
            }
        }
        directToBoot();
        noteScanTaken(req, &scanBlank);
        ++fallbackCopyCount;
        transferred = true;
        if (retireSwap(req, nowAbs)) { transferred = false; kickOnce(); }
    }

    void fenceTick(bool fromIrq)
    {
        if (!fenceFor && !stagedRequest && !transferred) return;
        if (fromIrq) {
            fenceTimer.cancelTimeout();
            fenceWatchArmed = false;
            if (fenceFor) ++e1IrqWakes;
        } else if (fenceWatchArmed) {
            fenceWatchArmed = false;
            if (gpu) gpu->disarmWatch();
            if (fenceFor) ++e1TimerFallbackWakes;
        }
        if (stagedRequest && !stagedReady) {
            advanceStagedFence();
            return;
        }
        if (!latchRequest && !stagedRequest) {
            transferred = false;
            kickOnce();
        }
    }

    bool retireSwap(const FakeSwapRequest *req, uint64_t confirmedAbsTime)
    {
        if (!activateOnlyPendingSwap(req)) return false;
        scanReturnRetired(req);
        removeValidated(req);
        const uint64_t contTime = confirmedAbsTime
            ? native_timed_present::continuousTime(confirmedAbsTime, nowAbs, nowCont()) : 0;
        retired.push_back({req, contTime});
        return true;
    }

    void latchTick()
    {
        if (!latchRequest) return;
        const uint64_t latchNow = nowAbs;
        const uint64_t ns = latchNow - latchStart;
        const bool pending = (ctlFlush & 0x3u) != 0, late = ns >= 50000000ull;
        if (pending && !late) { latchTimer.setTimeoutUS(gopVsyncPll ? 150 : 500); return; }
        if (gopVsyncPll && !pending && !late) vsyncPllAnchor = latchNow;
        if (!pending) {
            const uint64_t shownCont = native_timed_present::continuousTime(latchNow, nowAbs, nowCont());
            const unsigned bin = native_timed_present::lagBin(latchRequest->requestedContinuous, shownCont, vsyncInterval);
            ++frameLag[bin];
        }
        recordedE1.push_back(pendingE1);
        pendingE1 = {};
        shownSlot = pendingSlot;
        pendingSlot = -1;
        const FakeSwapRequest *req = latchRequest;
        latchRequest = nullptr;
        if (!retireSwap(req, pending ? 0 : latchNow)) return;
        if (stagedRequest) {
            if (stagedReady) flipStagedNow();
            return;
        }
        transferred = false;
        timedKickDeferred = false;
        kickOnce();
    }

    void vsyncTick()
    {
        vsyncNext += vsyncInterval;
        if (vsyncNext <= nowAbs) vsyncNext = nowAbs + vsyncInterval;
        if (gopVsyncPll && vsyncInterval && vsyncPllMaxSlew && vsyncPllAnchor &&
            nowAbs >= vsyncPllAnchor && (nowAbs - vsyncPllAnchor) <= vsyncInterval * 16ull && vsyncNext > vsyncPllAnchor) {
            const uint64_t rem = (vsyncNext - vsyncPllAnchor) % vsyncInterval;
            if (rem <= vsyncInterval / 2) {
                uint64_t step = rem / 2;
                if (step > vsyncPllMaxSlew) step = vsyncPllMaxSlew;
                const uint64_t minNext = nowAbs + vsyncInterval / 2;
                if (vsyncNext > minNext) {
                    const uint64_t avail = vsyncNext - minNext;
                    if (step > avail) step = avail;
                    vsyncNext -= step;
                }
            } else {
                uint64_t step = (vsyncInterval - rem) / 2;
                if (step > vsyncPllMaxSlew) step = vsyncPllMaxSlew;
                vsyncNext += step;
            }
        }
        vsyncArmed = true;
        vsyncTimer.wakeAtTime(vsyncNext);
        if (timedKickDeferred) { timedKickDeferred = false; kickOnce(); }
    }

    void cancelSwapsAfterTimeout()
    {
        disarmFenceWatch();
        fenceTimer.cancelTimeout();
        latchTimer.cancelTimeout();
        latchRequest = nullptr; pendingSlot = -1; pendingE1 = {};
        clearStaged();
        for (auto &tk : takenSwaps) tk = {};
        scanReturn.reset();
        fenceFor = nullptr; fenceTarget = 0; fenceSince = 0; fenceCaptured = false;
        for (unsigned i = 0; i < 8; ++i) { validated[i] = nullptr; validatedAtMach[i] = 0; }
        transferred = false; timedKickDeferred = false;
    }

    void stop()
    {
        disarmFenceWatch();
        directToBoot();
        latchRequest = nullptr; pendingSlot = -1; pendingE1 = {};
        clearStaged();
        for (auto &tk : takenSwaps) tk = {};
        scanReturn.reset();
        fenceFor = nullptr; fenceTarget = 0; fenceSince = 0; fenceCaptured = false;
        for (unsigned i = 0; i < 8; ++i) { validated[i] = nullptr; validatedAtMach[i] = 0; }
        transferred = false; timedKickDeferred = false;
        if (gpu) gpu->registerWake(nullptr, nullptr);
        fenceWakeSourceAlive = false;
        fenceTimer.cancelTimeout();
        latchTimer.cancelTimeout();
    }
};

void testFiveStatePipelineAndZeroUsHandoff()
{
    FakeGpu gpu;
    PipelineDisplay d;
    d.gpu = &gpu;
    d.sleepOffset = 5000000000ULL;  // verify post-sleep continuous time invariance too!
    d.startDirect();

    FakeMemory memA{0x1000, 0x2000, 0x3000, 0xAAAA}, memB{0x4000, 0x5000, 0x6000, 0xBBBB}, memC{0x7000, 0x8000, 0x9000, 0xCCCC};
    FakeSurface surfA{&memA}, surfB{&memB}, surfC{&memC};

    // Frame 1 (A): GPU already idle -> flips immediately -> latches cleanly.
    gpu.nextInfo = {10, 10, {10, 0}, {10, 0}, 0, 2};
    FakeSwapRequest r1{&surfA, d.nowCont() + d.vsyncInterval, nullptr, 1};
    d.enqueueAndValidate(&r1);
    d.kickOnce();
    const int slotA = d.pendingSlot;
    assert(d.latchRequest == &r1 && slotA >= 0 && slotA < 4 && d.latchTimer.timeoutUs == 150);
    d.nowAbs += d.vsyncInterval;
    d.ctlFlush = 0;
    d.latchTick();
    assert(d.shownSlot == slotA && d.latchRequest == nullptr && d.retired.size() == 1);
    assert(d.retired[0].request == &r1 && d.retired[0].confirmedContinuousTime == d.nowCont());
    assert(d.frameLag[2] == 1);  // bin 0 (+0 period lag!)

    // Frame 2 (B): enters FENCING (fence 11 pending on ring 0) -> IRQ wake flips B -> LATCHING.
    gpu.nextInfo = {11, 10, {10, 0}, {11, 0}, 0, 2};
    FakeSwapRequest r2{&surfB, d.nowCont() + d.vsyncInterval, nullptr, 2};
    d.enqueueAndValidate(&r2);
    d.kickOnce();
    assert(d.transferred && d.latchRequest == nullptr && d.fenceFor == &r2 && d.fenceWatchArmed);
    assert(d.fenceTimer.timeoutUs == 2000);
    d.nowAbs += 1500000;  // 1.5 ms GPU render
    gpu.nextInfo.ring_done[0] = 11;
    gpu.nextInfo.global_retired = 11;
    gpu.fireIrqIfReached();
    const int slotB = d.pendingSlot;
    assert(d.e1IrqWakes == 1 && d.e1TimerFallbackWakes == 0);
    assert(d.latchRequest == &r2 && slotB >= 0 && slotB != slotA && d.shownSlot == slotA && d.pendingE1.surfTarget[0] == 11);

    // Frame 3 (C): arrives while B is LATCHING -> enters LATCHING_AND_FENCING_STAGED!
    gpu.nextInfo = {12, 11, {11, 0}, {12, 0}, 0, 2};
    FakeSwapRequest r3{&surfC, d.nowCont() + 2 * d.vsyncInterval, nullptr, 3};
    d.enqueueAndValidate(&r3);
    d.kickOnce();
    const int slotC = d.stagedSlot;
    assert(d.latchRequest == &r2 && d.pendingSlot == slotB);
    assert(d.stagedRequest == &r3 && slotC >= 0 && slotC != slotA && slotC != slotB && !d.stagedReady);
    assert(d.pendingE1.surfTarget[0] == 11);  // Stage 2 E1 untouched!

    // GPU finishes C BEFORE B latches -> LATCHING_AND_STAGED_READY (still no flip yet!).
    const unsigned flipsBefore = d.flipCount;
    d.nowAbs += 1000000;
    gpu.nextInfo.ring_done[0] = 12;
    gpu.nextInfo.global_retired = 12;
    gpu.fireIrqIfReached();
    assert(d.e1IrqWakes == 2);
    assert(d.stagedRequest == &r3 && d.stagedReady && d.flipCount == flipsBefore);
    assert(d.stagedDigest == 0xCCCC && d.stagedE1.surfTarget[0] == 12 && d.pendingE1.surfTarget[0] == 11);

    // B latches -> retires B with honest latchNow, checks ScanReturn on A (ovl==0), and flips C in 0 us!
    d.nowAbs += 2000000;
    const uint64_t bLatchTime = d.nowCont();
    d.ctlFlush = 0;
    d.latchTick();
    assert(d.retired.size() == 2 && d.retired[1].request == &r2 && d.retired[1].confirmedContinuousTime == bLatchTime);
    assert(d.scanTotals[0] == 1 && d.scanTotals[1] == 1 && d.scanTotals[2] == 0);
    assert(d.shownSlot == slotB && d.pendingSlot == slotC && d.latchRequest == &r3);
    assert(d.stagedRequest == nullptr && d.stagedSlot == -1 && !d.stagedReady);
    assert(d.flipCount == flipsBefore + 1 && d.vig0Iova == d.directSlots[slotC].iova);
    assert(d.recordedE1.back().surfTarget[0] == 11);  // B's E1 recorded cleanly
    assert(d.pendingE1.surfTarget[0] == 12);          // C's E1 promoted cleanly

    // Queue Frame 4 (A, recycled by CA!) while C is latching -> stages into slotA cleanly -> 0 overlaps on C latch!
    gpu.nextInfo = {13, 13, {13, 0}, {13, 0}, 0, 2};
    FakeSwapRequest r4{&surfA, d.nowCont() + d.vsyncInterval, nullptr, 4};
    d.enqueueAndValidate(&r4);
    d.kickOnce();
    assert(d.stagedRequest == &r4 && d.stagedSlot == slotA && d.stagedReady);
    d.nowAbs += d.vsyncInterval;
    d.ctlFlush = 0;
    d.latchTick();
    assert(d.retired.size() == 3 && d.retired[2].request == &r3);
    assert(d.scanTotals[0] == 2 && d.scanTotals[1] == 2 && d.scanTotals[2] == 0);
    assert(d.shownSlot == slotC && d.pendingSlot == slotA && d.latchRequest == &r4);
}

void testLatchBeforeStagedFencePreservesTarget()
{
    FakeGpu gpu;
    PipelineDisplay d;
    d.gpu = &gpu;
    d.startDirect();

    FakeMemory memA{1, 2, 3, 1}, memB{4, 5, 6, 2}, memC{7, 8, 9, 3};
    FakeSurface surfA{&memA}, surfB{&memB}, surfC{&memC};

    // Latch A, then flip B.
    gpu.nextInfo = {20, 20, {20, 0}, {0, 0}, 0, 0};
    FakeSwapRequest r1{&surfA, 0, nullptr, 1};
    d.enqueueAndValidate(&r1); d.kickOnce(); d.ctlFlush = 0; d.latchTick();
    const int slotA = d.shownSlot;
    FakeSwapRequest r2{&surfB, 0, nullptr, 2};
    d.enqueueAndValidate(&r2); d.kickOnce();
    const int slotB = d.pendingSlot;
    assert(d.latchRequest == &r2 && slotB >= 0 && slotB != slotA);

    // Stage C while GPU fence 21 is pending on ring 0 (and ring 1 has unrelated work).
    gpu.nextInfo = {21, 20, {20, 15}, {21, 0}, 0, 2};
    FakeSwapRequest r3{&surfC, 0, nullptr, 3};
    d.enqueueAndValidate(&r3); d.kickOnce();
    const int slotC = d.stagedSlot;
    assert(d.stagedRequest == &r3 && slotC >= 0 && slotC != slotA && slotC != slotB && !d.stagedReady && d.fenceFor == &r3);
    assert(d.fenceTarget == 21 && d.e1SurfTarget[0] == 21);
    const uint64_t origFenceSince = d.fenceSince;

    // Another client submits fence 30 BEFORE B latches!
    gpu.nextInfo.global_submitted = 30;
    gpu.nextInfo.surf_target[0] = 30;

    // B latches BEFORE C's fence 21 completes -> must preserve fenceFor/fenceTarget/e1SurfTarget/fenceSince!
    d.nowAbs += 3000000;
    d.ctlFlush = 0;
    d.latchTick();
    assert(d.latchRequest == nullptr && d.pendingSlot == -1 && d.shownSlot == slotB);
    assert(d.stagedRequest == &r3 && d.stagedSlot == slotC && !d.stagedReady);
    assert(d.fenceFor == &r3 && d.fenceTarget == 21 && d.e1SurfTarget[0] == 21 && d.fenceSince == origFenceSince);
    assert(d.fenceWatchArmed);

    // Now ring 0 finishes fence 21 (while global_submitted=30 and ring 1 still busy) -> IRQ wakes and flips C immediately!
    d.nowAbs += 500000;
    gpu.nextInfo.ring_done[0] = 21;
    gpu.fireIrqIfReached();
    assert(d.latchRequest == &r3 && d.pendingSlot == slotC && d.stagedRequest == nullptr);
    assert(d.scanTotals[2] == 0);
}

void testNonDirectDeferralAndEvictionProtection()
{
    FakeGpu gpu;
    PipelineDisplay d;
    d.gpu = &gpu;
    d.startDirect();
    gpu.nextInfo = {1, 1, {1, 0}, {0, 0}, 0, 0};

    FakeMemory m[5] = {{1,1,1,1}, {2,2,2,2}, {3,3,3,3}, {4,4,4,4}, {5,5,5,5}};
    FakeSurface s[5] = {{&m[0]}, {&m[1]}, {&m[2]}, {&m[3]}, {&m[4]}};

    // 1. Blank swap behind latchRequest defers without calling directToBoot().
    FakeSwapRequest r1{&s[0], 0, nullptr, 1}, r2{&s[1], 0, nullptr, 2}, rBlank{nullptr, 0, nullptr, 3};
    d.enqueueAndValidate(&r1); d.kickOnce(); d.ctlFlush = 0; d.latchTick();
    d.enqueueAndValidate(&r2); d.kickOnce();
    const int slotR2 = d.pendingSlot;
    assert(d.latchRequest == &r2 && slotR2 >= 0);
    d.enqueueAndValidate(&rBlank); d.kickOnce();
    assert(d.stagedRequest == nullptr && d.directToBootCount == 0 && d.pendingSlot == slotR2);
    // Once r2 latches, blank swap executes cleanly via directToBoot().
    d.ctlFlush = 0; d.latchTick();
    assert(d.directToBootCount == 1 && d.blankCount == 1 && d.retired.size() == 3);

    // 2. Half-float RGhA swap behind latchRequest defers without clobbering armed flip.
    FakeSurface sHalf{&m[2], 0x52476841u, 0, 3048 * 8};
    FakeSwapRequest r3{&s[0], 0, nullptr, 4}, rHalf{&sHalf, 0, nullptr, 5};
    d.enqueueAndValidate(&r3); d.kickOnce();
    const int slotR3 = d.pendingSlot;
    assert(d.latchRequest == &r3 && slotR3 >= 0);
    const unsigned bootBefore = d.directToBootCount;
    d.enqueueAndValidate(&rHalf); d.kickOnce();
    assert(d.stagedRequest == nullptr && d.directToBootCount == bootBefore && d.pendingSlot == slotR3);
    d.ctlFlush = 0; d.latchTick();
    assert(d.directToBootCount == bootBefore + 1 && d.fallbackCopyCount == 1);

    // 3. Same-page (slot == shownSlot or pendingSlot) behind latchRequest defers cleanly!
    FakeSwapRequest rSame1{&s[0], 0, nullptr, 6}, rSame2{&s[1], 0, nullptr, 7}, rSameDup{&s[0], 0, nullptr, 8};
    d.enqueueAndValidate(&rSame1); d.kickOnce(); d.ctlFlush = 0; d.latchTick();
    d.enqueueAndValidate(&rSame2); d.kickOnce();
    assert(d.latchRequest == &rSame2 && d.shownSlot >= 0);
    d.enqueueAndValidate(&rSameDup); d.kickOnce();
    assert(d.stagedRequest == nullptr);  // s[0] is still shownSlot -> deferred!
    d.ctlFlush = 0; d.latchTick();       // rSame2 latches -> s[0] is now free -> rSameDup flips cleanly!
    assert(d.latchRequest == &rSameDup && d.scanTotals[2] == 0);
    d.ctlFlush = 0; d.latchTick();

    // 4. kDirectSlots=4 eviction guard never evicts shownSlot, pendingSlot, or stagedSlot.
    // Fill all 4 slots, making the 4th slot the MOST recently used while the first 3 are active!
    d.shownSlot = -1; d.pendingSlot = -1; d.stagedSlot = -1;
    const int k0 = d.directSlot(&s[0], &m[0]);
    const int k1 = d.directSlot(&s[1], &m[1]);
    const int k2 = d.directSlot(&s[2], &m[2]);
    const int k3 = d.directSlot(&s[3], &m[3]);
    assert(k0 != k1 && k0 != k2 && k0 != k3 && k1 != k2 && k1 != k3 && k2 != k3);
    d.shownSlot = k0; d.pendingSlot = k1; d.stagedSlot = k2;
    const int evicted = d.directSlot(&s[4], &m[4]);
    assert(evicted == k3);
    assert(d.directSlots[k0].surface == &s[0] && d.directSlots[k1].surface == &s[1] && d.directSlots[k2].surface == &s[2]);
    assert(d.directSlots[k3].surface == &s[4]);

    // 5. Optional gop-timed-present=1 defers early future swaps and wakes on vsyncTick (and never stalls when !vsyncArmed).
    {
        PipelineDisplay td;
        td.gpu = &gpu;
        td.gopTimedPresent = true;
        td.startDirect();
        td.vsyncArmed = true;
        td.vsyncPllAnchor = td.nowAbs;
        td.vsyncNext = td.nowAbs + td.vsyncInterval;
        FakeSwapRequest futureReq{&s[0], td.nowCont() + 3 * td.vsyncInterval, nullptr, 20};
        td.enqueueAndValidate(&futureReq);
        td.kickOnce();
        assert(td.timedKickDeferred && td.latchRequest == nullptr);
        // Advance 2 vsyncs -> now within 1 period -> due!
        td.nowAbs += 2 * td.vsyncInterval;
        td.vsyncPllAnchor = td.nowAbs;
        td.vsyncNext = td.nowAbs;
        td.vsyncTick();
        assert(!td.timedKickDeferred && td.latchRequest == &futureReq);
    }
}

void testCancelTimeoutStopAndKillSwitches()
{
    // 1. cancelSwapsAfterTimeout() and stop() reset all 3 stages and disarm GPU watch cleanly.
    {
        FakeGpu gpu;
        PipelineDisplay d;
        d.gpu = &gpu;
        d.startDirect();
        FakeMemory m[3] = {{1,1,1,1}, {2,2,2,2}, {3,3,3,3}};
        FakeSurface s[3] = {{&m[0]}, {&m[1]}, {&m[2]}};
        gpu.nextInfo = {1, 1, {1, 0}, {0, 0}, 0, 0};
        FakeSwapRequest r1{&s[0], 0, nullptr, 1}, r2{&s[1], 0, nullptr, 2}, r3{&s[2], 0, nullptr, 3};
        d.enqueueAndValidate(&r1); d.kickOnce(); d.ctlFlush = 0; d.latchTick();
        d.enqueueAndValidate(&r2); d.kickOnce();
        gpu.nextInfo = {2, 1, {1, 0}, {2, 0}, 0, 2};
        d.enqueueAndValidate(&r3); d.kickOnce();
        assert(d.latchRequest == &r2 && d.stagedRequest == &r3 && d.fenceWatchArmed);

        d.cancelSwapsAfterTimeout();
        assert(d.latchRequest == nullptr && d.pendingSlot == -1);
        assert(d.stagedRequest == nullptr && d.stagedSlot == -1 && !d.stagedReady);
        assert(!d.fenceWatchArmed && !gpu.watchArmed && gpu.disarmCalls >= 1);
        assert(d.scanReturn.lastShown() == nullptr && d.seqOf(&r2) == 0 && d.seqOf(&r3) == 0);
        assert(!d.fenceTimer.active && !d.latchTimer.active && !d.transferred);

        d.stop();
        assert(gpu.unregisterCalls == 1 && !d.fenceWakeSourceAlive && d.directBoot && d.shownSlot == -1);
    }

    // 2. Timer fallback (2000 us safety net) when IRQ misses, plus gop-fence-irq=0 and gop-direct-pipeline=0 kill-switches.
    {
        FakeGpu gpu;
        PipelineDisplay d;
        d.gpu = &gpu;
        d.startDirect();
        FakeMemory m[2] = {{1,1,1,1}, {2,2,2,2}};
        FakeSurface s[2] = {{&m[0]}, {&m[1]}};
        gpu.nextInfo = {5, 4, {4, 0}, {5, 0}, 0, 2};
        FakeSwapRequest r1{&s[0], 0, nullptr, 1};
        d.enqueueAndValidate(&r1); d.kickOnce();
        assert(d.fenceWatchArmed && d.fenceTimer.timeoutUs == 2000);
        // Simulate missed IRQ: GPU finished, safety timer fires!
        gpu.nextInfo.ring_done[0] = 5; gpu.nextInfo.global_retired = 5;
        d.fenceTick(false);
        assert(d.e1TimerFallbackWakes == 1 && d.e1IrqWakes == 0 && d.latchRequest == &r1);

        // Kill-switch gop-direct-pipeline=0 and gop-fence-irq=0
        PipelineDisplay dOff;
        dOff.gpu = &gpu;
        dOff.gopDirectPipeline = false;
        dOff.gopFenceIrq = false;
        dOff.startDirect();
        gpu.nextInfo = {6, 5, {5, 0}, {6, 0}, 0, 2};
        FakeSwapRequest k1{&s[0], 0, nullptr, 10}, k2{&s[1], 0, nullptr, 11};
        dOff.enqueueAndValidate(&k1); dOff.kickOnce();
        assert(!dOff.fenceWatchArmed && dOff.fenceTimer.timeoutUs == 200);
        gpu.nextInfo.ring_done[0] = 6; gpu.nextInfo.global_retired = 6;
        dOff.fenceTick(false);
        assert(dOff.latchRequest == &k1 && dOff.e1IrqWakes == 0 && dOff.e1TimerFallbackWakes == 0);
        dOff.enqueueAndValidate(&k2); dOff.kickOnce();
        assert(dOff.stagedRequest == nullptr);  // pipeline OFF -> never pre-stages!
    }
}

void testVsyncPllRegression()
{
    PipelineDisplay d;
    d.gopVsyncPll = true;
    d.vsyncInterval = 8333333;
    d.vsyncPllMaxSlew = 500000;
    d.nowAbs = 100000000;
    d.vsyncNext = d.nowAbs;
    // Last hardware latch at anti-phase (-4.16 ms in the past): verify smooth +/-500 us convergence with zero backward ticks.
    d.vsyncPllAnchor = d.nowAbs - d.vsyncInterval / 2;
    uint64_t prevNext = d.vsyncNext;
    for (int f = 0; f < 30; ++f) {
        d.nowAbs = d.vsyncNext;
        while (d.vsyncPllAnchor + d.vsyncInterval <= d.nowAbs)
            d.vsyncPllAnchor += d.vsyncInterval;
        d.vsyncTick();
        assert(d.vsyncNext > d.nowAbs);
        assert(d.vsyncNext - prevNext >= d.vsyncInterval - d.vsyncPllMaxSlew);
        assert(d.vsyncNext - prevNext <= d.vsyncInterval + d.vsyncPllMaxSlew);
        prevNext = d.vsyncNext;
    }
    const uint64_t rem = (d.vsyncNext - d.vsyncPllAnchor) % d.vsyncInterval;
    const uint64_t phaseErr = rem <= d.vsyncInterval / 2 ? rem : (d.vsyncInterval - rem);
    assert(phaseErr < 50000);  // locked within 50 us!
}

}  // namespace

int main()
{
    testFiveStatePipelineAndZeroUsHandoff();
    testLatchBeforeStagedFencePreservesTarget();
    testNonDirectDeferralAndEvictionProtection();
    testCancelTimeoutStopAndKillSwitches();
    testVsyncPllRegression();
    std::puts("PASS test_direct_pipeline_fsm: 5-state pipeline + 0 us handoff + ScanReturn ovl=0 + latch-before-fence target preservation + non-direct deferral + 4-slot eviction guard + timeout/stop teardown + IRQ/timer fallback + kill-switches + PLL lock");
    return 0;
}
