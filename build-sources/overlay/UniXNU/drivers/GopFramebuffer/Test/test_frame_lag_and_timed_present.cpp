// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan+UBSan host unit tests for M4.8 Component D (NativeTimedPresent.h: 7-bin lag histogram,
// continuousTime conversion, and TimedPresent decision logic).
#include "../NativeTimedPresent.h"
#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

using native_timed_present::Clock;
using native_timed_present::Decision;
using native_timed_present::continuousTime;
using native_timed_present::decide;
using native_timed_present::due;
using native_timed_present::lagBin;

void testLagHistogramBins()
{
    constexpr uint64_t P = 200000;  // 8.333 ms at 24 MHz mach timebase
    constexpr uint64_t req = 10000000;

    // Unknown cases (requested == 0 or period == 0) -> bin 7
    assert(lagBin(0, req, P) == 7);
    assert(lagBin(req, req, 0) == 7);
    assert(lagBin(0, 0, 0) == 7);

    // Exact period centers: -2, -1, 0, +1, +2, +3, +4 -> bins 0..6
    assert(lagBin(req, req - 5 * P, P) == 0);  // clamped to -2
    assert(lagBin(req, req - 2 * P, P) == 0);  // -2
    assert(lagBin(req, req - 1 * P, P) == 1);  // -1
    assert(lagBin(req, req, P) == 2);          // 0
    assert(lagBin(req, req + 1 * P, P) == 3);  // +1
    assert(lagBin(req, req + 2 * P, P) == 4);  // +2
    assert(lagBin(req, req + 3 * P, P) == 5);  // +3
    assert(lagBin(req, req + 4 * P, P) == 6);  // 4+
    assert(lagBin(req, req + 99 * P, P) == 6); // clamped to 4+

    // Half-period rounding boundaries (+/- 0.5*P)
    assert(lagBin(req, req + P / 2 - 1, P) == 2);  // +0.4999P -> bin 0 (index 2)
    assert(lagBin(req, req + P / 2, P) == 3);      // +0.5P    -> bin +1 (index 3)
    assert(lagBin(req, req - P / 2 + 1, P) == 2);  // -0.4999P -> bin 0 (index 2)
    assert(lagBin(req, req - P / 2, P) == 1);      // -0.5P    -> bin -1 (index 1)
    assert(lagBin(req, req - P - P / 2 + 1, P) == 1); // -1.4999P -> bin -1 (index 1)
    assert(lagBin(req, req - P - P / 2, P) == 0);     // -1.5P    -> bin -2 (index 0)
    assert(lagBin(req, req + 3 * P + P / 2 - 1, P) == 5); // +3.4999P -> bin +3 (index 5)
    assert(lagBin(req, req + 3 * P + P / 2, P) == 6);     // +3.5P    -> bin 4+ (index 6)

    // Extreme values must never trigger signed overflow under UBSan.
    assert(lagBin(1, UINT64_MAX, P) == 6);
    assert(lagBin(UINT64_MAX, 1, P) == 0);
}

void testContinuousTimeConversion()
{
    // Awake: nowCont == nowAbs -> identity.
    assert(continuousTime(5000, 5010, 5010) == 5000);
    // 1-tick skew (nowCont read right before nowAbs while awake): clamped safely to absolute.
    assert(continuousTime(5000, 5011, 5010) == 5000);
    // After 500 s sleep (asleep = 12_000_000_000 ticks): adds sleep delta cleanly.
    const uint64_t asleep = 12000000000ULL;
    assert(continuousTime(5000, 5010, 5010 + asleep) == 5000 + asleep);
}

void testTimedPresentDecisions()
{
    constexpr uint64_t P = 200000;      // 120 Hz period in mach ticks
    constexpr uint64_t H = 24000000;    // 1 s horizon
    const uint64_t base = 100000000;

    // 1. Degenerate / immediate Due cases
    {
        Clock c{base, base, base - P / 2, P, H, base - 1000, false};
        assert(decide(0, c) == Decision::Due && due(Decision::Due));
        assert(decide(base + P / 2, c) == Decision::Due);       // within 0.5P of now
        assert(decide(base + H + 1, c) == Decision::Due);       // past 1s horizon
        Clock zeroP = c; zeroP.period = 0;
        assert(decide(base + 3 * P, zeroP) == Decision::Due);
        Clock badClock = c; badClock.nowContinuous = base - 1;
        assert(decide(base + 3 * P, badClock) == Decision::Due);
    }

    // 2. Phased: lastFrameEnd = base - P/4 -> nextFrameEnd = base + 3*P/4
    {
        Clock c{base, base, base - P / 4, P, H, base - 1000, false};
        const uint64_t nextFE = (base - P / 4) + P;
        // Target at nextFE or nextFE + P/2 -> Due!
        assert(decide(nextFE, c) == Decision::Due);
        assert(decide(nextFE + P / 2, c) == Decision::Due);
        // Target > nextFE + P/2 (e.g. second frame end ahead) with phasedOrdinary=false -> Early!
        const uint64_t secondFE = nextFE + P;
        assert(decide(secondFE, c) == Decision::Early && !due(Decision::Early));
        // With phasedOrdinary=true and target within accepted + 1.5P -> Ordinary (due)!
        Clock po = c;
        po.phasedOrdinary = true;
        po.accepted = base;
        assert(decide(base + P + P / 2, po) == Decision::Ordinary && due(Decision::Ordinary));
        // Even with phasedOrdinary=true, a target > accepted + 1.5P (explicit presentAtTime:) -> Early!
        assert(decide(base + 2 * P, po) == Decision::Early);
    }

    // 3. Unphased (no recent anchor, or lastFrameEnd >= 2P old)
    {
        Clock c{base, base, 0, P, H, base, false};
        // Within P + P/16 of accepted -> OrdinaryUnphased (due)
        assert(decide(base + P + P / 16, c) == Decision::OrdinaryUnphased && due(Decision::OrdinaryUnphased));
        // Further out (e.g. 2P ahead) -> NeedsPhase (held)
        assert(decide(base + 2 * P, c) == Decision::NeedsPhase && !due(Decision::NeedsPhase));
        // Stale lastFrameEnd (>= kMaxPhaseAgePeriods old) triggers unphased path; recent extrapolated anchor stays phased
        Clock stale = c;
        stale.lastFrameEnd = base - native_timed_present::kMaxPhaseAgePeriods * P;
        assert(decide(base + 2 * P, stale) == Decision::NeedsPhase);
        assert(decide(base + P, stale) == Decision::OrdinaryUnphased);
        Clock uncalStale = c;
        uncalStale.periodCalibrated = false;
        uncalStale.lastFrameEnd = base - native_timed_present::kUncalibratedMaxPhaseAgePeriods * P;
        assert(decide(base + 2 * P, uncalStale) == Decision::NeedsPhase);
    }

    // 3b. Break 2-frame latch-up: nextFrameEnd + 0.875*P (finish_update free_pages==1 stamp) is Due,
    //     while explicit presentAtTime: (>= nextFrameEnd + P) stays Early!
    {
        Clock c{base, base, base - P / 4, P, H, base - 1000, false, true};
        const uint64_t nextFE = (base - P / 4) + P;
        assert(decide(nextFE + (P * 7) / 8, c) == Decision::Due);
        assert(decide(nextFE + P, c) == Decision::Early);
        assert(decide(nextFE + P + P / 8, c) == Decision::Early);
    }

    // 3c. 64-frame telescoping PeriodEstimator cancels intermediate IRQ jitter
    {
        native_timed_present::PeriodEstimator est{};
        constexpr uint64_t nominal = 200000;
        constexpr uint64_t actual = 200120;
        uint64_t prev = 1000000;
        bool updated = false;
        for (unsigned i = 1; i <= native_timed_present::kPeriodSpanFrames; ++i) {
            const int64_t jitter = (i == native_timed_present::kPeriodSpanFrames) ? 0 : ((i & 1) ? 4000 : -4000);
            const uint64_t cur = 1000000 + static_cast<uint64_t>(i) * actual + static_cast<uint64_t>(jitter);
            if (est.observe(cur, prev, nominal)) updated = true;
            prev = cur;
        }
        assert(updated && est.measured == actual);
    }

    // 4. Post-sleep timebase invariance (nowContinuous = nowAbsolute + asleep)
    {
        const uint64_t asleep = 5000000000ULL;
        Clock c{base, base + asleep, base - P / 4, P, H, base - 1000, false};
        const uint64_t nextFE = (base - P / 4) + P;
        // Continuous target for nextFE is Due; continuous target for nextFE + P is Early.
        assert(decide(nextFE + asleep, c) == Decision::Due);
        assert(decide(nextFE + P + asleep, c) == Decision::Early);
        // Continuous target <= asleep (ancient) -> Due (never underflows).
        assert(decide(asleep - 1, c) == Decision::Due);
    }
}

}  // namespace

int main()
{
    testLagHistogramBins();
    testContinuousTimeConversion();
    testTimedPresentDecisions();
    std::puts("PASS test_frame_lag_and_timed_present: 7-bin lag rounding (-2..4+/unk + extremes), continuousTime post-sleep, TimedPresent Due/Early/Ordinary/OrdinaryUnphased/NeedsPhase");
    return 0;
}
