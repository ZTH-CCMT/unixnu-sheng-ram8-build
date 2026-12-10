// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from ios-on-switch-lmao SwitchTimedPresent.h, SwitchFrameInfo.h, and SwitchFrameTickets.h:
//   - decide(): optional requested-presentation gate (presentAtTime: / presentAfterMinimumDuration:),
//     holding swaps whose target is more than half a period past the next hardware latch.
//   - continuousTime(): converts mach_absolute_time() to mach_continuous_time() using a contemporaneous pair.
//   - lagBin(): 7-bin Requested_presentation lag histogram in rounded refresh periods ([-2, -1, 0, +1, +2, +3, 4+] + unknown).
#pragma once
#include <stdint.h>

namespace native_timed_present {

struct Clock {
    uint64_t nowAbsolute, nowContinuous;
    uint64_t lastFrameEnd;  // mach absolute time of the last confirmed hardware latch (vsyncPllAnchor)
    uint64_t period;        // frame period in mach absolute units (measuredPeriod or vsyncInterval)
    uint64_t horizon;       // target further out than this is shown immediately (1 s)
    uint64_t accepted;      // mach absolute time the swap was validated/accepted (0: unknown)
    bool phasedOrdinary;    // false on macOS 26C5035r / iOS 27: render server stamps the frame end it wants
    bool periodCalibrated = true;
};

enum class Decision {
    Due,
    Early,             // the next frame end is too early for this swap
    NeedsPhase,        // no recent frame-end phase anchor: wait for next frame end to learn phase
    Ordinary,          // phasedOrdinary: too early for next frame end, goes at once as an ordinary frame
    OrdinaryUnphased,  // unphased, and within 1 period + wake jitter of acceptance: goes at once
};

inline bool due(Decision d)
{
    return d == Decision::Due || d == Decision::Ordinary || d == Decision::OrdinaryUnphased;
}

constexpr uint64_t kMaxPhaseAgePeriods = 120;
constexpr uint64_t kUncalibratedMaxPhaseAgePeriods = 16;
constexpr unsigned kPeriodSpanFrames = 64;

// Telescoping multi-frame span estimator (ported from ios-on-switch-lmao a7bb323b):
// intermediate IRQ latencies cancel out so a 64-frame span estimates the true panel period within ~2 us.
struct PeriodEstimator {
    uint64_t spanStart = 0;
    uint32_t spanCount = 0;
    uint64_t measured = 0;

    void reset()
    {
        spanStart = 0;
        spanCount = 0;
        measured = 0;
    }

    bool observe(uint64_t now, uint64_t last, uint64_t nominal)
    {
        if (!last || now <= last || !nominal) {
            spanStart = now;
            spanCount = 0;
            return false;
        }
        const uint64_t delta = now - last;
        if (delta < nominal - nominal / 8 || delta > nominal + nominal / 8) {
            spanStart = now;
            spanCount = 0;
            return false;
        }
        if (spanCount == 0) {
            spanStart = last;
            spanCount = 1;
            return false;
        }
        if (++spanCount < kPeriodSpanFrames)
            return false;
        const uint64_t spanAvg = (now - spanStart + spanCount / 2) / spanCount;
        measured = measured ? (measured * 3 + spanAvg + 2) / 4 : spanAvg;
        spanStart = now;
        spanCount = 0;
        return true;
    }
};

inline Decision decide(uint64_t requestedContinuous, const Clock &c)
{
    if (!requestedContinuous || !c.period || c.nowContinuous < c.nowAbsolute)
        return Decision::Due;
    const uint64_t asleep = c.nowContinuous - c.nowAbsolute;
    if (requestedContinuous <= asleep)
        return Decision::Due;
    const uint64_t requested = requestedContinuous - asleep;
    if (requested <= c.nowAbsolute || requested - c.nowAbsolute <= c.period / 2 || requested - c.nowAbsolute > c.horizon)
        return Decision::Due;
    // A frame end stamped after nowAbsolute was read is treated as now.
    const uint64_t lastFrameEnd = c.lastFrameEnd > c.nowAbsolute ? c.nowAbsolute : c.lastFrameEnd;
    // Unphased: only a stamp for the next vsync counts as ordinary (1 period + wake jitter <= P/16).
    const uint64_t span = c.period + (c.phasedOrdinary ? c.period / 2 : c.period / 16);
    const bool ordinary = c.accepted && (requested <= c.accepted || (requested - c.accepted) <= span);
    const uint64_t maxAge = c.periodCalibrated ? kMaxPhaseAgePeriods : kUncalibratedMaxPhaseAgePeriods;
    const uint64_t elapsed = lastFrameEnd ? (c.nowAbsolute - lastFrameEnd) : 0;
    const uint64_t agePeriods = elapsed / c.period;
    if (!lastFrameEnd || agePeriods >= maxAge)
        return ordinary ? Decision::OrdinaryUnphased : Decision::NeedsPhase;
    uint64_t nextFrameEnd = lastFrameEnd + c.period;
    if (agePeriods > 0) {
        const uint64_t nearest = lastFrameEnd + ((elapsed + c.period / 2) / c.period) * c.period;
        const uint64_t dist = nearest > c.nowAbsolute ? (nearest - c.nowAbsolute) : (c.nowAbsolute - nearest);
        const uint64_t uncertainty = agePeriods * (c.periodCalibrated ? (c.period / 4096) : (c.period / 512));
        if (dist <= uncertainty)
            return ordinary ? Decision::OrdinaryUnphased : Decision::NeedsPhase;
        nextFrameEnd = nearest > c.nowAbsolute ? nearest : (nearest + c.period);
    }
    if (requested <= nextFrameEnd || requested - nextFrameEnd <= c.period / 2)
        return Decision::Due;
    // Break macOS 27.3 / iOS 27 IOMFBDisplay 2-frame latch-up (ported from ios-on-switch-lmao e4b1b529):
    // when free_pages == 1, finish_update adds 1*P to (frame_time - 0.125*P), stamping nextFrameEnd + 0.875*P.
    // Holding that stamp traps 120 Hz animations at 60 Hz (16.67 ms) indefinitely, while explicit
    // presentAtTime: / CAMetalDisplayLink targets clamp to >= nextFrameEnd + P.
    if (!c.phasedOrdinary && agePeriods <= 2 &&
        requested > nextFrameEnd + (c.period * 3) / 4 &&
        requested < nextFrameEnd + c.period - c.period / 16)
        return Decision::Due;
    return ordinary && c.phasedOrdinary ? Decision::Ordinary : Decision::Early;
}

inline uint64_t continuousTime(uint64_t absolute, uint64_t nowAbsolute, uint64_t nowContinuous)
{
    return nowContinuous >= nowAbsolute ? absolute + (nowContinuous - nowAbsolute) : absolute;
}

static constexpr int kLagEarliest = -2;
static constexpr unsigned kLagBins = 7;
static constexpr unsigned kLagUnknownBin = kLagBins;

// Signed lag = (shownAt - requested) rounded to nearest refresh period:
// bins 0..6 correspond to periods [-2 (or earlier), -1, 0, +1, +2, +3, +4 (or later)], bin 7 = unknown.
inline unsigned lagBin(uint64_t requested, uint64_t shownAt, uint64_t period)
{
    if (!requested || !period)
        return kLagUnknownBin;
    const uint64_t half = period / 2;
    const uint64_t maxTracked = static_cast<uint64_t>(kLagBins) * period;
    int64_t periods = 0;
    if (shownAt >= requested) {
        const uint64_t late = shownAt - requested;
        if (late >= maxTracked)
            return kLagBins - 1;
        periods = static_cast<int64_t>((late + half) / period);
    } else {
        const uint64_t early = requested - shownAt;
        if (early >= maxTracked)
            return 0;
        periods = -static_cast<int64_t>((early + half) / period);
    }
    int64_t bin = periods - kLagEarliest;
    if (bin < 0)
        bin = 0;
    if (bin >= static_cast<int64_t>(kLagBins))
        bin = kLagBins - 1;
    return static_cast<unsigned>(bin);
}

}  // namespace native_timed_present
