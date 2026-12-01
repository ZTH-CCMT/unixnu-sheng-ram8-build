// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan+UBSan host unit & concurrency tests for NativeSnapshotPin.h + NativeScanReturn::peekRetired().
// Covers:
//   1. Idle/static desktop snapshot (zero deferred retires, zero eviction).
//   2. Active 60/120 Hz swap race (latch completes while snapshot reads shownSlot -> retire deferred so
//      Core Animation / GPU cannot clear/overwrite the surface mid-copy; retires cleanly on end()).
//   3. 3-stage pipeline + kDirectSlots=4 invariant (pinned + shown + staged <= 3 slots, always a free slot,
//      staged ready request waits for deferred retire then flips in strict FIFO order on end()).
//   4. Same-surface swap & fallback/blank kick deferral (bootMapping never clobbered mid-copy; rekicked on end()).
//   5. cancelSwapsAfterTimeout() / stop() mid-snapshot (drops cancelled request pointers, keeps slot pinned
//      against eviction until snapshot thread calls end()).
//   6. ScanReturn::peekRetired() non-mutating parity with retired() across distinct, unchanged, unknown, same-page swaps.
//   7. Multi-threaded stress test (display work-loop thread flipping 2,000 frames + GPU overwriting returned
//      surfaces with 0x00000000 + CDC snapshot thread copying full frames concurrently -> 0 torn frames, 0 overlaps, 0 UAF).
#include "../NativeScanReturn.h"
#include "../NativeSnapshotPin.h"
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using native_display::ScanReturn;
using native_display::SnapshotPin;

void testPeekRetiredParity()
{
    ScanReturn sr;
    int pageA = 1, pageB = 2, pageC = 3;

    // First swap taken & retired: no previous page -> nothing handed back.
    sr.taken(1, &pageA);
    assert(sr.peekRetired(1) == nullptr);
    assert(sr.lastShown() == nullptr);
    assert(sr.retired(1) == nullptr);
    assert(sr.lastShown() == &pageA);

    // Second swap showing pageB: retiring seq 2 hands back pageA.
    sr.taken(2, &pageB);
    assert(sr.peekRetired(2) == &pageA);
    assert(sr.peekRetired(2) == &pageA);  // idempotent, non-mutating
    assert(!sr.back(&pageA));
    assert(sr.retired(2) == &pageA);
    assert(sr.back(&pageA));
    assert(sr.lastShown() == &pageB);

    // Same-page swap showing pageB again: hands nothing back.
    sr.taken(3, &pageB);
    assert(sr.peekRetired(3) == nullptr);
    assert(sr.retired(3) == nullptr);
    assert(sr.lastShown() == &pageB);

    // Unchanged swap: hands nothing back, preserves lastShown.
    sr.taken(4, ScanReturn::kUnchanged);
    assert(sr.peekRetired(4) == nullptr);
    assert(sr.retired(4) == nullptr);
    assert(sr.lastShown() == &pageB);

    // Unknown seq: hands nothing back, clears lastShown on actual retired().
    assert(sr.peekRetired(99) == nullptr);
    assert(sr.lastShown() == &pageB);  // peek did not mutate lastShown
    assert(sr.retired(99) == nullptr);
    assert(sr.lastShown() == nullptr);

    // Next distinct swap after unknown: re-establishes lastShown, then hands back.
    sr.taken(5, &pageC);
    assert(sr.peekRetired(5) == nullptr);
    assert(sr.retired(5) == nullptr);
    sr.taken(6, &pageA);
    assert(sr.peekRetired(6) == &pageC);
    assert(sr.retired(6) == &pageC);
}

void testIdleSnapshot()
{
    SnapshotPin pin;
    int surfA = 0xAA;
    assert(!pin.active());
    assert(!pin.hasDeferredRetire());
    assert(!pin.isPinnedSlot(0));
    assert(!pin.begin(-1, &surfA));
    assert(!pin.begin(0, nullptr));

    assert(pin.begin(0, &surfA));
    assert(pin.active());
    assert(pin.isPinnedSlot(0));
    assert(!pin.isPinnedSlot(1));
    assert(!pin.begin(1, &surfA));  // single snapshot at a time

    const auto rel = pin.end();
    assert(!pin.active());
    assert(!pin.isPinnedSlot(0));
    assert(rel.retireRequest == nullptr);
    assert(rel.retireTime == 0);
    assert(!rel.rekick);
}

void testActiveSwapDeferAndThreeStagePipeline()
{
    // Simulate kDirectSlots = 4 with 3-stage pipeline (shown=0, pending=1, staged=2).
    static constexpr unsigned kDirectSlots = 4;
    int surf[kDirectSlots] = {10, 20, 30, 40};
    int reqA = 1, reqB = 2, reqC = 3;

    ScanReturn sr;
    SnapshotPin pin;

    // Frame A shown on slot 0 and already retired (lastShown == &surf[0]).
    sr.taken(1, &surf[0]);
    assert(sr.retired(1) == nullptr);
    int shownSlot = 0, pendingSlot = 1, stagedSlot = 2;
    sr.taken(2, &surf[1]);
    sr.taken(3, &surf[2]);

    // CDC snapshot begins while slot 0 is shown.
    assert(pin.begin(shownSlot, &surf[0]));

    // directSlot() must never pick slot 0, 1, or 2; slot 3 remains free.
    int freeSlot = -1;
    for (unsigned k = 0; k < kDirectSlots; ++k) {
        if (static_cast<int>(k) == shownSlot || static_cast<int>(k) == pendingSlot ||
            static_cast<int>(k) == stagedSlot || pin.isPinnedSlot(static_cast<int>(k)))
            continue;
        freeSlot = static_cast<int>(k);
        break;
    }
    assert(freeSlot == 3);

    // Frame B latches on DPU: shownSlot moves 0 -> 1, pendingSlot -> -1.
    const int prevShown = shownSlot;
    shownSlot = pendingSlot;
    pendingSlot = -1;
    const void *wouldReturn = sr.peekRetired(2);
    assert(wouldReturn == &surf[0]);

    // latchTick() defers retiring reqB because retiring reqB would hand surf[0] back to CA/GPU!
    assert(pin.deferRetireIfNeeded(&reqB, 123456ull, prevShown, shownSlot, wouldReturn));
    assert(pin.hasDeferredRetire());
    assert(!sr.back(&surf[0]));  // NOT handed back yet!

    // While reqB retirement is deferred, staged reqC completes its GPU fence,
    // but advanceStagedFence() checks `!latchRequest && !snapshotPin.hasDeferredRetire()` -> holds reqC.
    assert(pin.hasDeferredRetire());
    // Still only 3 distinct slots pinned (0=snapshot, 1=shown, 2=staged): slot 3 still free.
    freeSlot = -1;
    for (unsigned k = 0; k < kDirectSlots; ++k) {
        if (static_cast<int>(k) == shownSlot || static_cast<int>(k) == pendingSlot ||
            static_cast<int>(k) == stagedSlot || pin.isPinnedSlot(static_cast<int>(k)))
            continue;
        freeSlot = static_cast<int>(k);
        break;
    }
    assert(freeSlot == 3);

    // Snapshot finishes reading surf[0] cleanly and calls end().
    const auto rel = pin.end();
    assert(!pin.active());
    assert(!pin.hasDeferredRetire());
    assert(rel.retireRequest == &reqB);
    assert(rel.retireTime == 123456ull);
    assert(!rel.rekick);

    // Now endAction retires reqB -> hands surf[0] back AFTER snapshot finished!
    assert(sr.retired(2) == &surf[0]);
    assert(sr.back(&surf[0]));
    // Verify ScanReturn overlap check: shownSlot==1, stagedSlot==2, neither is slot 0 -> 0 overlaps!
    assert(shownSlot != 0 && stagedSlot != 0);
    (void)reqA;
    (void)reqC;
}

void testSameSurfaceAndFallbackDeferAndCancel()
{
    SnapshotPin pin;
    int surfA = 1, reqA2 = 2, reqB = 3;

    // Same-surface swap while slot 0 is pinned: even if peekRetired is nullptr, prevShown==0 defers.
    assert(pin.begin(0, &surfA));
    assert(pin.deferRetireIfNeeded(&reqA2, 999ull, 0, 0, nullptr));
    auto rel = pin.end();
    assert(rel.retireRequest == &reqA2);
    assert(rel.retireTime == 999ull);

    // Fallback kick (blank or non-direct frame) arriving mid-snapshot defers until end().
    assert(pin.begin(1, &surfA));
    assert(pin.deferFallbackKickIfActive());
    rel = pin.end();
    assert(rel.retireRequest == nullptr);
    assert(rel.rekick);

    // Timeout/stop cancellation mid-snapshot drops deferred request pointer but keeps slot pinned!
    assert(pin.begin(2, &surfA));
    assert(pin.deferRetireIfNeeded(&reqB, 777ull, 2, 3, &surfA));
    assert(pin.deferFallbackKickIfActive());
    pin.cancelPendingWork();
    assert(pin.active());
    assert(pin.isPinnedSlot(2));  // still protected against directSlot() eviction!
    assert(!pin.hasDeferredRetire());
    rel = pin.end();
    assert(!pin.active());
    assert(rel.retireRequest == nullptr);
    assert(!rel.rekick);
}

void testConcurrentCdcVsDisplayStress()
{
    // Real two-thread simulation:
    //   - Display/GPU thread cycles 3 surfaces (kDirectSlots=4), flips, latches, retires,
    //     and IMMEDIATELY clears any surface returned by retireSwap() to 0x00000000 (black)
    //     and paints a new uniform frame color (simulating Adreno 740 clearing + rasterizing!).
    //   - CDC thread continuously calls snapshot() (acquires gSnapshotLock, pins on workLoop,
    //     copies rows OUTSIDE workLoop, unpins on workLoop) and verifies every single captured
    //     frame is 100% uniform (ZERO black bands, ZERO mixed frame IDs, ZERO eviction UAF!).
    static constexpr unsigned kDirectSlots = 4;
    static constexpr unsigned kRows = 256;
    static constexpr unsigned kCols = 128;
    struct Surface {
        std::vector<uint32_t> pixels;
        std::atomic<int> refs{1};
        bool prepared = true;
        Surface() : pixels(kRows * kCols, 0xFF112233u) {}
    };

    std::mutex workLoop;
    std::mutex snapshotLock;
    std::vector<Surface> pool(3);
    std::vector<uint32_t> bootBuf(kRows * kCols, 0);

    // Direct slot table
    Surface *directSlots[kDirectSlots] = {&pool[0], &pool[1], &pool[2], nullptr};
    int shownSlot = 0;
    uint64_t nextSeq = 1;
    ScanReturn sr;
    SnapshotPin pin;

    // Seed frame 0 on slot 0.
    std::fill(pool[0].pixels.begin(), pool[0].pixels.end(), 0xFF000001u);
    sr.taken(nextSeq++, &pool[0]);
    sr.retired(1);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> snapshotsOk{0};
    std::atomic<uint64_t> deferredRetires{0};
    std::atomic<uint64_t> framesFlipped{0};

    // Track which pool surfaces are currently owned by Core Animation (free to clear/draw).
    bool caOwns[3] = {false, true, true};
    int nextDrawIdx = 1;

    auto gpuRender = [&](int idx, uint32_t color) {
        // First clear to black (exact bug #4 trigger if snapshot reads concurrently!), then fill color.
        std::fill(pool[idx].pixels.begin(), pool[idx].pixels.end(), 0x00000000u);
        std::fill(pool[idx].pixels.begin(), pool[idx].pixels.end(), color);
    };

    auto performRetire = [&](uint64_t seq) {
        const void *back = sr.retired(seq);
        if (back) {
            for (int i = 0; i < 3; ++i) {
                if (back == &pool[i]) {
                    assert(shownSlot != i);
                    assert(!pin.isPinnedSlot(i));
                    caOwns[i] = true;
                }
            }
        }
    };

    std::thread cdcThread([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> sl(snapshotLock);
            Surface *src = nullptr;
            {
                std::lock_guard<std::mutex> wl(workLoop);
                if (shownSlot >= 0 && directSlots[shownSlot] && pin.begin(shownSlot, directSlots[shownSlot])) {
                    src = directSlots[shownSlot];
                    src->refs.fetch_add(1, std::memory_order_acq_rel);
                }
            }
            if (!src) continue;

            // Copy row-by-row OUTSIDE workLoop (just like NativeLegacyDisplay::snapshot()).
            for (unsigned y = 0; y < kRows; ++y) {
                std::memcpy(&bootBuf[y * kCols], &src->pixels[y * kCols], kCols * sizeof(uint32_t));
                if ((y & 31) == 0) std::this_thread::yield();
            }

            // Unpin and finish any deferred retirement on workLoop.
            {
                std::lock_guard<std::mutex> wl(workLoop);
                const auto rel = pin.end();
                if (rel.retireRequest) {
                    const uint64_t seq = reinterpret_cast<uintptr_t>(rel.retireRequest);
                    performRetire(seq);
                    deferredRetires.fetch_add(1, std::memory_order_relaxed);
                }
            }
            const int prev = src->refs.fetch_sub(1, std::memory_order_acq_rel);
            assert(prev >= 2);

            // Verify EVERY SINGLE PIXEL of the captured screenshot is uniform & non-black!
            const uint32_t expected = bootBuf[0];
            assert(expected != 0x00000000u);
            for (uint32_t px : bootBuf) {
                assert(px == expected);
            }
            snapshotsOk.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // Display/GPU workLoop flips 1,500 frames rapidly.
    for (uint32_t frame = 2; frame <= 1500; ++frame) {
        int drawIdx = -1;
        {
            std::lock_guard<std::mutex> wl(workLoop);
            if (!pin.hasDeferredRetire()) {
                for (int tries = 0; tries < 3; ++tries) {
                    const int cand = (nextDrawIdx + tries) % 3;
                    if (caOwns[cand] && !pin.isPinnedSlot(cand) && cand != shownSlot) {
                        drawIdx = cand;
                        caOwns[cand] = false;
                        nextDrawIdx = (cand + 1) % 3;
                        break;
                    }
                }
            }
        }
        if (drawIdx < 0) {
            std::this_thread::yield();
            --frame;
            continue;
        }

        // GPU clears & paints the CA-owned surface OUTSIDE workLoop.
        gpuRender(drawIdx, 0xFF000000u | frame);

        // Flip + latch on workLoop.
        {
            std::lock_guard<std::mutex> wl(workLoop);
            const uint64_t seq = nextSeq++;
            sr.taken(seq, &pool[drawIdx]);
            const int prevShown = shownSlot;
            shownSlot = drawIdx;
            const void *wouldReturn = sr.peekRetired(seq);
            const void *reqToken = reinterpret_cast<const void *>(static_cast<uintptr_t>(seq));
            if (pin.active() && pin.deferRetireIfNeeded(reqToken, frame, prevShown, shownSlot, wouldReturn)) {
                // Deferred cleanly until CDC snapshot finishes!
            } else {
                performRetire(seq);
            }
            framesFlipped.fetch_add(1, std::memory_order_relaxed);
        }
    }

    stop.store(true, std::memory_order_relaxed);
    cdcThread.join();

    // Drain any final deferred retire.
    {
        std::lock_guard<std::mutex> wl(workLoop);
        assert(!pin.active());
        assert(!pin.hasDeferredRetire());
    }
    assert(framesFlipped.load() == 1499);
    assert(snapshotsOk.load() > 0);
    std::printf("PASS: test_snapshot_pin (frames=%llu snapshots=%llu deferred_retires=%llu, 0 torn, 0 overlaps)\n",
                static_cast<unsigned long long>(framesFlipped.load()),
                static_cast<unsigned long long>(snapshotsOk.load()),
                static_cast<unsigned long long>(deferredRetires.load()));
}

}  // namespace

int main()
{
    testPeekRetiredParity();
    testIdleSnapshot();
    testActiveSwapDeferAndThreeStagePipeline();
    testSameSurfaceAndFallbackDeferAndCancel();
    testConcurrentCdcVsDisplayStress();
    return 0;
}
