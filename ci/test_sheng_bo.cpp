// SPDX-License-Identifier: MIT
// Verify visibility of every GPU subpage and count metadata and RMWs in the real allocator.
#include "XnuMemoryFixture.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoPool.h"
#include <cstdio>
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

static size_t spanBytes, allocations, failAt, updates;
static void *recordAllocation(size_t n) {
    spanBytes += n;
    return ++allocations == failAt ? nullptr : fixtureMetadata(n);
}
#undef IONewData
#define IONewData(T, n) static_cast<T *>(recordAllocation(sizeof(T) * (n)))
#define __atomic_fetch_or(p,b,m) (++updates, __atomic_fetch_or(p,b,m))
#define __atomic_fetch_and(p,b,m) (++updates, __atomic_fetch_and(p,b,m))
#include "NativeAdrenoMemory.cpp"
#undef __atomic_fetch_or
#undef __atomic_fetch_and

static bool seen(uint64_t pa) {
    NativeAdrenoPhysicalSpan part{0, pa, 4096};
    return NativeAdrenoMemory::ownsAnyPage(&part, 1);
}
static void reset(size_t cpu, SegmentMode mode, size_t fail = 0) {
    CHECK(fixture.live.empty() && fixture.metadata.empty());
    fixture = MemoryFixture{};
    fixture.cpu_page_bytes = cpu;
    fixture.mode = mode;
    spanBytes = allocations = updates = 0;
    failAt = fail;
}
static void verify(size_t cpu, size_t logical, bool scattered) {
    reset(cpu, scattered ? ScatterUnlessContiguous : Contiguous);
    const uint64_t base = fixture.next_physical;
    const size_t pages = (logical + cpu - 1) / cpu;
    const size_t backing = pages * cpu;
    NativeAdrenoMemory bo;
    CHECK(bo.allocateSystem(logical, 40, logical, true) == kIOReturnSuccess);
    CHECK(bo.backingBytes() == backing && bo.bytes() == logical);
    CHECK(fixture.segment_calls == backing / 4096);
    CHECK(allocations == (backing == logical ? 1u : 2u));
    CHECK(spanBytes == allocations * pages * sizeof(NativeAdrenoPhysicalSpan));
    CHECK(bo.backingSpanCount() == (scattered ? pages : 1));
    CHECK(bo.spanCount() == bo.backingSpanCount());
    const auto &last = bo.spans()[bo.spanCount()-1];
    CHECK(last.offset + last.bytes == logical);
    const auto &tail = bo.backingSpans()[bo.backingSpanCount()-1];
    CHECK(tail.offset + tail.bytes == backing);
    const size_t expected = scattered ? pages : (backing/4096 + 63)/64;
    CHECK(updates == expected);
    for (size_t i=0; i<backing; i+=4096) {
        uint64_t pa = base + i + (scattered ? i/cpu * cpu : 0);
        CHECK(seen(pa));
        if (scattered) CHECK(!seen(pa + cpu));
    }
    CHECK(bo.release() == kIOReturnSuccess && updates == 2 * expected);
    CHECK(fixture.metadata.empty() && fixture.live.empty() && fixture.completed == 1);
    for (size_t i=0; i<2*backing; i+=4096) CHECK(!seen(base+i));
}

int main() {
    for (size_t cpu : {4096u, 16384u})
        for (size_t pages : {1u, 2u, 3u, 4u, 63u, 64u, 65u, 255u, 256u, 257u})
            for (bool scattered : {false, true}) verify(cpu, pages * 4096, scattered);
    for (size_t fail : {1u, 2u}) {
        reset(16384, Scattered, fail);
        NativeAdrenoMemory bo;
        CHECK(bo.allocateSystem(20480, 40, 20480, true) == kIOReturnNoMemory);
        CHECK(fixture.metadata.empty() && fixture.live.empty() && updates == 0);
    }
    // Split a 16 KiB CPU page in half. Reject it before publishing any ownership.
    reset(16384, Paired);
    NativeAdrenoMemory bo;
    CHECK(bo.allocateSystem(32768, 40, 32768, true) == kIOReturnUnsupported);
    // First discontinuity is at 8 KiB. A later span-capacity rejection can mask a missing check.
    CHECK(fixture.segment_calls == 3);
    CHECK(fixture.metadata.empty() && fixture.live.empty() && updates == 0);
    std::puts("PASS BO spans, padding, shared bitmap words, page splits and OOM cleanup");
}
