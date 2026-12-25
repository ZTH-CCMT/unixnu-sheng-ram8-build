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
static void assert_wait_deadline(event_t, unsigned, uint64_t deadline) { until = deadline; }
static void thread_block(unsigned) { ++sleeps; now = until; }
static uint64_t mach_absolute_time() { return now; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs) { *abs = ns; }
static void IOLog(const char *, ...) {}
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
int main() {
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
}
"""


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--top', type=Path, required=True)
    dev = cli.parse_args().top.resolve() / 'device'
    package = dev / 'package'
    source = (package / 'ShengDisplayStandby.cpp').read_text(encoding='utf-8')
    code = '\n'.join([
        STUBS,
        section(source, 'struct Region {', 'bool mapRegion('),
        section(source, 'bool standbyWaitAwakeSlow()', '} // namespace'),
        section(source, 'extern "C" void sheng_display_standby_notify(',
                'extern "C" void sheng_display_standby_sleep_quiesce('),
        TESTS,
    ])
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
