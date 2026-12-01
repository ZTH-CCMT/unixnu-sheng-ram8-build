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
    uint64_t period;        // frame period in mach absolute units (vsyncInterval)
    uint64_t horizon;       // target further out than this is shown immediately (1 s)
    uint64_t accepted;      // mach absolute time the swap was validated/accepted (0: unknown)
    bool phasedOrdinary;    // false on macOS 26C5035r / iOS 27: render server stamps the frame end it wants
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
    if (!lastFrameEnd || c.nowAbsolute - lastFrameEnd >= 2 * c.period)
        return ordinary ? Decision::OrdinaryUnphased : Decision::NeedsPhase;
    const uint64_t nextFrameEnd = lastFrameEnd + ((c.nowAbsolute - lastFrameEnd) / c.period + 1) * c.period;
    if (requested <= nextFrameEnd || requested - nextFrameEnd <= c.period / 2)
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
