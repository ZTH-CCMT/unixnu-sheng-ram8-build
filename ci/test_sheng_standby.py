#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check standby access and wake behavior with the staged board code."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile


def section(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


STUBS = r"""
#include "ShengDisplayStandby.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
struct IOLock { bool held; };
class IOMemoryMap;
class IOBufferMemoryDescriptor;
using event_t = void *;
static constexpr unsigned THREAD_UNINT = 0, THREAD_CONTINUE_NULL = 0, NSEC_PER_MSEC = 1000000;
static volatile uint32_t sheng_system_sleeping;
static uint64_t now = 1, until;
static unsigned signals, sleeps;
static bool interruptOnUnlock;
static void IOLockLock(IOLock *p) { assert(!p->held); p->held = true; }
static void IOLockUnlock(IOLock *p) {
    assert(p->held);
    p->held = false;
    if (interruptOnUnlock) sheng_system_sleeping = 1;
}
static void thread_wakeup(event_t) { ++signals; }
// Run the real worker to its next unbounded wait. Advance virtual time for timed waits.
struct Idle {};
static bool parking;
static void (*drainHook)();
static void assert_wait(event_t, unsigned) { parking = true; }
static void assert_wait_deadline(event_t, unsigned, uint64_t deadline) { until = deadline; }
static void thread_block(unsigned) {
    if (parking && drainHook) {
        parking = false;
        auto hook = drainHook;
        drainHook = nullptr;
        hook();
        return;
    }
    if (parking) { parking = false; throw Idle{}; }
    ++sleeps;
    now = until;
}
static uint64_t mach_absolute_time() { return now; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs) { *abs = ns; }
static void IOLog(const char *, ...) {}
"""


BOARD = r"""
using wait_result_t = int;
static int current_thread() { return 0; }
static void thread_set_thread_name(int, const char *) {}
static void IODelay(unsigned us) { now += us * 1000ull; }
static void IOSleep(unsigned ms) { now += uint64_t(ms) * NSEC_PER_MSEC; }
static uint64_t elapsedUs(uint64_t start) { return (now - start) / 1000; }
static void cleanDmaLine(const void *) {}

enum Fault { Normal, ClockStuck, FrameStuck, DisplayOnFailed, ColdInitFailed };
enum RegionId : uintptr_t { CC = 1, MDP, DSI0, DSI1 };
static struct Board {
    Fault fault;
    bool gated, needsInit, timing[2], done[2];
    unsigned gatedReads, gatedWrites, frame, touchWakes, coldAttempts, sleepOut, displayOn;
    uint32_t dma[256];
} board;
extern "C" void sheng_touch_post_display_wake() { ++board.touchWakes; }
static bool sheng_dp_dpu_is_active() { return false; }
static int sheng_panel_power_wanted(int) { return 0; }
static int sheng_panel_power_off() { return 0; }
static int sheng_panel_power_needs_init() { return board.needsInit; }
static int sheng_panel_power_on(int (*)(void *, const uint8_t *, uint32_t), void *) {
    ++board.coldAttempts;
    if (board.fault == ColdInitFailed) return -1;
    board.needsInit = false;
    return 0;
}
static uint32_t rd32(uintptr_t base, uint32_t off) {
    if (base == CC) {
        if (off == SHENG_DISP_CC_MDSS_GDSC) return SHENG_DISP_CC_GDSC_PWR_ON;
        if (off == SHENG_DISP_CC_MDP_CBCR)
            return board.gated ? SHENG_DISP_CC_CBCR_CLK_OFF : SHENG_DISP_CC_CBCR_ENABLE;
        return 0;
    }
    if (board.gated) { ++board.gatedReads; return 0; }
    if (base == DSI0 || base == DSI1) {
        if (off == sheng_dsi_reg_off(SHENG_DSI_XML_CTRL)) return 0x1f7u;
        if (off == sheng_dsi_reg_off(SHENG_DSI_XML_INTR_CTRL) && board.done[base - DSI0])
            return SHENG_DSI_IRQ_CMD_DMA_DONE;
        return 0;
    }
    assert(base == MDP);
    if (off == SHENG_DISP_INTF1_OFF + SHENG_DISP_INTF_STATUS) return board.timing[0];
    if (off == SHENG_DISP_INTF2_OFF + SHENG_DISP_INTF_STATUS) return board.timing[1];
    if (off == SHENG_DISP_INTF1_OFF + SHENG_DISP_INTF_FRAME_COUNT) {
        if (board.timing[0] && board.timing[1] && board.fault != FrameStuck) ++board.frame;
        return board.frame;
    }
    return 0;
}
static void wr32(uintptr_t base, uint32_t off, uint32_t value) {
    if (base == CC) {
        assert(off == SHENG_DISP_CC_MDP_CBCR);
        board.gated = !(value & SHENG_DISP_CC_CBCR_ENABLE) || board.fault == ClockStuck;
        return;
    }
    if (board.gated) { ++board.gatedWrites; return; }
    if (base == DSI0 || base == DSI1) {
        bool &done = board.done[base - DSI0];
        if (off == sheng_dsi_reg_off(SHENG_DSI_XML_INTR_CTRL) && (value & SHENG_DSI_IRQ_CMD_DMA_DONE))
            done = false;
        if (off == sheng_dsi_reg_off(SHENG_DSI_XML_TRIG_DMA)) {
            const unsigned cmd = board.dma[0] & 0xffu;
            if (cmd == SHENG_MIPI_DCS_EXIT_SLEEP_MODE && base == DSI0) ++board.sleepOut;
            const bool on = cmd == SHENG_MIPI_DCS_SET_DISPLAY_ON;
            if (on && base == DSI0) ++board.displayOn;
            // Drop only the slave's DISPLAY_ON completion, after a valid SLEEP_OUT.
            done = !(on && base == DSI1 && board.fault == DisplayOnFailed);
        }
        return;
    }
    assert(base == MDP);
    if (off == SHENG_DISP_INTF1_OFF + SHENG_DISP_INTF_TIMING_EN) board.timing[0] = value;
    if (off == SHENG_DISP_INTF2_OFF + SHENG_DISP_INTF_TIMING_EN) board.timing[1] = value;
}
"""


TESTS = r"""
static void probe(bool allowed) {
    const unsigned before = signals, blocks = sleeps, wait = gStandbyWaitNeeded;
    StandbyState copy;
    if (gState) memcpy(&copy, gState, sizeof(copy));
    assert(sheng_display_standby_can_scanout() == allowed);
    assert(!gState || !memcmp(gState, &copy, sizeof(copy)));
    assert(signals == before && sleeps == blocks && wait == gStandbyWaitNeeded);
}
static void checkAccess() {
    probe(true);
    sheng_system_sleeping = 1;
    probe(false);
    sheng_system_sleeping = 0;
    StandbyState s{};
    gState = &s;
    probe(true);  // standby worker unavailable
    IOLock lock{};
    s.lock = &lock;
    s.workerStarted = true;
    unsigned cases = 0;
    for (unsigned mode = 0; mode <= SHENG_DISP_MODE_MAX; ++mode)
    for (unsigned state = 0; state <= SHENG_DISP_STATE_FAULTED; ++state)
    for (unsigned flags = 0; flags < 32; ++flags) {
        s.mode = mode;
        s.state = state;
        s.clocksGated = flags & 1;
        s.inSystemSleep = flags & 2;
        sheng_system_sleeping = (flags >> 2) & 1;
        s.wantOff = flags & 8;
        gStandbyWaitNeeded = flags >> 4;
        const bool safe = state == SHENG_DISP_STATE_AWAKE ||
            (state == SHENG_DISP_STATE_FAULTED && !gStandbyWaitNeeded);
        probe(safe && !(flags & 7));
        assert(!lock.held);
        ++cases;
    }

    s.state = SHENG_DISP_STATE_AWAKE;
    s.clocksGated = s.wantOff = s.inSystemSleep = false;
    sheng_system_sleeping = gStandbyWaitNeeded = 0;
    interruptOnUnlock = true;
    probe(false);  // WillSleep arrived while taking the snapshot
    interruptOnUnlock = false;
    sheng_system_sleeping = 0;
    assert(sheng_display_standby_wait_awake());
    sheng_display_standby_notify(true);
    const auto start = now;
    now += (SHENG_DISP_STANDBY_DEBOUNCE_MS - 1) * NSEC_PER_MSEC;
    probe(true);
    sheng_display_standby_notify(true);
    assert(s.wantOff && s.offRequestedAt == start && signals == 1 && gStandbyWaitNeeded);
    assert(sheng_display_standby_wait_awake()); // content cancels debounce
    assert(!s.wantOff && !s.offRequestedAt && !gStandbyWaitNeeded);

    sheng_display_standby_notify(true);
    s.inSystemSleep = true;
    probe(false);
    assert(!sheng_display_standby_wait_awake() && s.wantOff && s.inSystemSleep && !sleeps);
    s.inSystemSleep = false;
    s.state = SHENG_DISP_STATE_ASLEEP;
    s.clocksGated = true;
    probe(false);
    assert(!sheng_display_standby_wait_awake() && sleeps == 1); // wake deadline
    s.clocksGated = false;
    s.state = SHENG_DISP_STATE_AWAKE;
    probe(true);
    assert(sheng_display_standby_wait_awake() && !lock.held);
    printf("PASS %u standby access cases, debounce, system sleep and wake timeout\n", cases);
    gState = nullptr;
}

static void worker(StandbyState &s) {
    try { standbyWorkerThread(&s, 0); } catch (Idle &) {}
    assert(!s.lock->held);
}

static bool checkWake(Fault fault, const char *name, bool cycle = false) {
    IOLock lock{};
    StandbyState s{};
    s.lock = &lock;
    s.active = s.workerStarted = s.vblankEnabled = true;
    s.vblankWanted = 1;
    s.mode = SHENG_DISP_MODE_CLKGATE;
    s.dispCc.va = CC;
    s.mdp.va = MDP;
    s.dsi[0].va = DSI0;
    s.dsi[1].va = DSI1;
    s.dmaPa = SHENG_DISP_DMA_IOVA_MIN;
    s.dmaBuf = board.dma;
    gState = &s;
    gStandbyWaitNeeded = 0;
    board = {};
    board.timing[0] = board.timing[1] = true;
    sheng_display_standby_notify(true);
    worker(s);
    assert(s.state == SHENG_DISP_STATE_ASLEEP && s.clocksGated && board.gated);
    probe(false);

    board.fault = fault;
    board.needsInit = fault == ColdInitFailed;
    sheng_display_standby_notify(false);
    worker(s);
    const bool awake = sheng_display_standby_wait_awake();
    const bool scan = sheng_display_standby_can_scanout();
    constexpr unsigned limit = 3;
    const unsigned attempts = s.audit.consec_timeouts;
    unsigned startOn = 0, startFrame = 0;
    bool safe = awake && scan && !attempts;
    if (fault != Normal) {
        safe = !awake && !scan && !board.touchWakes && !s.audit.wakes &&
               attempts == limit && s.state == SHENG_DISP_STATE_FAULTED &&
               s.vblankSuspended && !board.timing[0] && !board.timing[1];
        switch (fault) {
        case ClockStuck: safe &= board.gated && s.clocksGated && s.audit.clk_fail == limit; break;
        case FrameStuck: safe &= s.audit.intf_start_fail == limit; break;
        case DisplayOnFailed: safe &= s.audit.dcs_tx_fail == limit && board.displayOn == limit; break;
        case ColdInitFailed:
            // Each wake allows one in-place retry of the panel init sequence.
            safe &= !board.sleepOut && !board.displayOn && board.coldAttempts == 2 * limit;
            break;
        default: break;
        }
        // The next visible frame alone cannot restart an exhausted retry loop.
        startOn = board.displayOn;
        startFrame = board.frame;
        board.fault = Normal;
        sheng_display_standby_notify(false);
        worker(s);
        safe &= !sheng_display_standby_wait_awake() && !sheng_display_standby_can_scanout() &&
                s.state == SHENG_DISP_STATE_FAULTED && s.audit.consec_timeouts == limit &&
                !board.touchWakes && board.displayOn == startOn;
        if (cycle) {
            sheng_display_standby_notify(true);
            worker(s);
            safe &= !sheng_display_standby_wait_awake() && !sheng_display_standby_can_scanout();
        } else {
            assert(sheng_display_standby_control(1, SHENG_DISP_MODE_CLKGATE) == 0);
        }
        sheng_display_standby_notify(false);
        safe &= !sheng_display_standby_can_scanout(); // recovery requested, no hardware result yet
        worker(s);
    }
    const bool restored = sheng_display_standby_wait_awake() && sheng_display_standby_can_scanout() &&
        s.state == SHENG_DISP_STATE_AWAKE && !s.clocksGated && !board.gated && !board.needsInit &&
        board.timing[0] && board.timing[1] && board.frame > startFrame && board.displayOn == startOn + 1 &&
        s.audit.wakes == 1 && board.touchWakes == 1 && !s.vblankSuspended;
    const bool ok = safe && restored && !board.gatedReads && !board.gatedWrites;
    printf("%s %s wait=%d scan=%d failures=%u gated-reads=%u gated-writes=%u recovery=%s restored=%d\n",
           ok ? "PASS" : "FAIL", name, awake, scan, attempts, board.gatedReads, board.gatedWrites,
           fault == Normal ? "none" : (cycle ? "off-on" : "control"), restored);
    gState = nullptr;
    return ok;
}
static void *ticketA, *ticketB;
static bool cancelOff;
static void releaseWhileDraining() {
    assert(gState->drainingScanout && !gState->lock->held && !board.gated);
    void *blocked = gState;
    assert(!sheng_display_standby_scanout_begin(&blocked) && !blocked);
    if (cancelOff) sheng_display_standby_notify(false);
    const unsigned before = signals;
    sheng_display_standby_scanout_end(ticketB);
    assert(gState->scanoutUsers == 1 && signals == before);
    sheng_display_standby_scanout_end(ticketA);
    assert(!gState->scanoutUsers && signals == before + 1);
}

static void checkDrain() {
    for (unsigned i = 0; i < 2; ++i) {
        IOLock lock{};
        StandbyState s{};
        gState = &s;
        s.lock = &lock;
        s.workerStarted = s.active = s.vblankEnabled = true;
        s.mode = SHENG_DISP_MODE_CLKGATE;
        s.dispCc.va = CC; s.mdp.va = MDP; s.dsi[0].va = DSI0; s.dsi[1].va = DSI1;
        s.dmaPa = SHENG_DISP_DMA_IOVA_MIN; s.dmaBuf = board.dma;
        gStandbyWaitNeeded = 0;
        board = {};
        board.timing[0] = board.timing[1] = true;
        cancelOff = i != 0;
        assert(sheng_display_standby_scanout_begin(&ticketA) && ticketA);
        assert(sheng_display_standby_scanout_begin(&ticketB) && ticketB);
        sheng_display_standby_notify(true);
        drainHook = releaseWhileDraining;
        worker(s);
        assert(!drainHook && !s.drainingScanout && !s.scanoutUsers);
        assert(board.gated == !cancelOff && sheng_display_standby_can_scanout() == cancelOff);
        assert(!board.gatedReads && !board.gatedWrites);
        gState = nullptr;
    }
    puts("PASS drain two readers, deny late admission, wake only on last release, replan cancelled off");
}
int main() {
    checkAccess();
    checkDrain();
    bool ok = checkWake(Normal, "normal");
    for (unsigned cycle = 0; cycle < 2; ++cycle) {
        ok &= checkWake(ClockStuck, "clock-stuck", cycle);
        ok &= checkWake(FrameStuck, "frame-stuck", cycle);
        ok &= checkWake(DisplayOnFailed, "dcs-display-on-failed", cycle);
        ok &= checkWake(ColdInitFailed, "cold-init-failed", cycle);
    }
    return ok ? 0 : 1;
}
"""


def harness(source):
    return '\n'.join([
        STUBS,
        section(source, 'struct Region {', 'bool mapRegion('),
        BOARD,
        section(source, 'void sampleAuditLocked(', 'void mdssVblankIrq('),
        section(source, 'void vblankApplyHw(', '} // namespace'),
        section(source, 'extern "C" int sheng_display_standby_control(',
                'extern "C" void sheng_display_standby_sleep_quiesce('),
        TESTS,
    ])


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--top', type=Path, required=True)
    dev = cli.parse_args().top.resolve() / 'device'
    package = dev / 'package'
    source = (package / 'ShengDisplayStandby.cpp').read_text(encoding='utf-8')
    code = harness(source)
    with tempfile.TemporaryDirectory(prefix='sheng-standby-') as folder:
        exe = Path(folder) / 'standby.exe'
        flags = ['-O1', '-Wall', '-Wextra', '-Werror', '-UNDEBUG']
        if sys.platform == 'darwin':
            subprocess.run([sys.executable, '-B', dev / 'scripts/check-display-standby-host.py'],
                           check=True, timeout=60)
            flags += ['-fsanitize=address,undefined']
        else:
            flags += ['-Wno-ignored-attributes']
            for cc, lang, std in [('clang', 'c', 'c11'), ('clang++', 'c++', 'c++17')]:
                host = Path(folder) / (std + '.exe')
                subprocess.run([cc, '-x', lang, '-std=' + std, *flags,
                                package / 'tests/display_standby_host.c', '-o', host], check=True)
                subprocess.run([host], check=True, timeout=10)
        cpp = Path(folder) / 'standby.cpp'
        cpp.write_text(code, encoding='utf-8')
        subprocess.run(['clang++', '-std=c++17', *flags, '-I', package, cpp, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=10)


if __name__ == '__main__':
    main()
