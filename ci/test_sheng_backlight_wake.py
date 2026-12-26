#!/usr/bin/env python3
"""Test display wake/cancel against the actual backlight callback and timer."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


HARNESS = r'''
#include <cstdint>
#include <cstdio>
#include <cassert>
#include <climits>
#include "LidClamshell.h"
#ifdef NDEBUG
#error Assertions must remain enabled
#endif
static uint64_t ticks;
static bool locked, inject, deferred;
using IOInterruptState = unsigned;
struct IOSimpleLock {};
[[maybe_unused]] static IOSimpleLock testLock;
extern "C" void sheng_backlight_display(bool);
[[maybe_unused]] static unsigned IOSimpleLockLockDisableInterrupt(IOSimpleLock *p){
    assert(p==&testLock && !locked); locked=true; return 1;
}
[[maybe_unused]] static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *p,unsigned saved){
    assert(p==&testLock && locked && saved==1);
    locked=false;
    if(deferred){deferred=false;sheng_backlight_display(false);}
}
static uint64_t mach_absolute_time(){return ticks;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *out){*out=t;}
#define NSEC_PER_MSEC 1000000ULL
struct IOTimerEventSource {
    unsigned delay=0;
    void setTimeoutMS(unsigned n){assert(!locked);delay=n*1000;}
    void setTimeoutUS(unsigned n){assert(!locked);delay=n;}
};
struct OSObject{};
using UInt32=uint32_t;
using IOReturn=int;
using vm_size_t=size_t;
struct IOService {};
enum {kIOReturnSuccess, kIOMessageSystemWillSleep, kIOMessageSystemWillNotSleep, kIOMessageSystemHasPoweredOn};
static int als=1;
static void sheng_als_notify_display(int value){assert(!locked);als=value;}
static void IOLog(const char *, ...){assert(!locked);}
static volatile uint32_t native_legacy_swapstat[16];
static volatile uint32_t native_legacy_visible_frames;
@STATE@
static void interruptAfterRead(){
    if(!inject)return;
    inject=false;
    if(locked)deferred=true;
    else sheng_backlight_display(false);
}
struct ShengBacklight : OSObject {
    bool published=true;
    uint32_t level=777, last=0;
    void setLevel(uint32_t next){assert(!locked);last=(gDisplayOff || gSystemAsleep || gLidClosed)?0:next;}
    static uint64_t now(){return mach_absolute_time();}
@WAKE@
@SLEEP@
};
@DISPLAY@
int main(){
    @SETUP@
    ShengBacklight service;
    IOTimerEventSource lid,wake;
    gLidTimer=&lid;gWakeTimer=&wake;
    unsigned failed=0;
    auto check=[&](bool ok,const char *what){
        if(!ok){
            if(failed<8)std::printf("FAIL %s: on=%u dark=%u pending=%u level=%u als=%d\n",
                what,gDisplayOn,gDisplayOff,gWaking,service.last,als);
            ++failed;
        }
    };
    auto off=[](){sheng_backlight_display(false);};
    auto on=[](){sheng_backlight_display(true);};
    auto wait=[&](unsigned n=20){ticks+=NSEC_PER_MSEC*n;ShengBacklight::wakeFired(&service,&wake);};
    auto reset=[&](){gWaking=0;gDisplayOn=1;gDisplayOff=0;gLidClosed=0;gSystemAsleep=0;
        service.last=service.level;als=1;off();service.last=0;on();assert(wake.delay==20000);};
    reset();
    native_legacy_swapstat[7]+=2;
    wait();check(gWaking && gDisplayOff && !service.last,"two attempted copies without a completed image");
    reset();
    native_legacy_swapstat[9]+=2;
    wait();check(gWaking && gDisplayOff && !service.last,"submitted flips without latch");
    reset();
    ++native_legacy_swapstat[9];++native_legacy_swapstat[10];
    wait();check(gWaking && gDisplayOff && !service.last,"only a black frame was latched");
    reset();
    ++native_legacy_swapstat[7];++native_legacy_visible_frames;
    wait();check(!gWaking && !gDisplayOff && service.last==777,"one finished frame with no successor");
    reset();wait(1499);check(gWaking && gDisplayOff,"not yet timed out");
    wait(1);check(!gWaking && !gDisplayOff && service.last==777,"no redraw, watchdog");
    reset();++native_legacy_visible_frames;native_legacy_swapstat[10]+=2;
    // Inject a new OFF immediately after the timer sampled ON. If the
    // transition is serialized, OFF runs as soon as the guard is released.
    inject=true;wait();assert(!inject && !deferred && !locked);
    check(gDisplayOff && !gDisplayOn && !gWaking && !service.last && !als,"newer off beats old timer");
    reset();off();wait(1600);
    check(gDisplayOff && !gDisplayOn && !gWaking && !service.last && !als,"cancel while already dark");
    native_legacy_visible_frames=UINT32_MAX;
    reset();++native_legacy_visible_frames;wait();
    check(!gWaking && !gDisplayOff && service.last==777,"frame counter wrap");
    auto send=[](UInt32 state){
        assert(ShengBacklight::sleepWake(nullptr,nullptr,state,nullptr,nullptr,0)==kIOReturnSuccess);
    };
    send(kIOMessageSystemWillSleep);
    send(kIOMessageSystemHasPoweredOn);
    ++native_legacy_visible_frames;wait();
    check(gSystemAsleep && gWaking,"platform wake keeps the two frame threshold");
    ++native_legacy_visible_frames;wait();
    check(!gSystemAsleep && !gWaking,"second confirmed platform image");
    send(kIOMessageSystemWillSleep);
    send(kIOMessageSystemWillNotSleep);
    check(!gSystemAsleep && !gWaking,"cancel platform sleep");
    off();gWakeTimer=nullptr;on();
    check(!gDisplayOff && !gWaking && lid.delay==1,"no timer fallback");
    gWakeTimer=&wake;
    for(unsigned i=0;i<12000;++i){
        reset();wait(8);off();on();
        wait(12);
        check(gDisplayOff && gDisplayOn && gWaking,"late timer cannot promote a newer wake");
        native_legacy_swapstat[7]+=3;
        ++native_legacy_visible_frames;
        inject=(i%3u)==0;
        wait(20);
        if(i%3u==0) check(gDisplayOff && !gDisplayOn && !gWaking && !service.last && !als,"overlapping lock");
        else check(!gDisplayOff && gDisplayOn && !gWaking && service.last==777 && als==1,"normal wake");
    }
    std::printf("Backlight: 12000 fast off/on rounds, %u mismatched observations\n",failed);
    return failed?1:0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', required=True, type=Path)
    args = parser.parse_args()
    package = args.top.resolve() / 'device/package'
    source = (package / 'AppleARMBacklight.cpp').read_text(encoding='utf-8')
    start = source.index('volatile uint32_t gLidClosed;')
    state = source[start:source.index('bool mapWindow(', start)]
    start = source.index('    static void wakeFired(')
    wake = source[start:source.index('\n    }', start) + len('\n    }')]
    start = source.index('    static IOReturn sleepWake(')
    sleep = source[start:source.index('\n    }', start) + len('\n    }')]
    start = source.index('extern "C" void sheng_backlight_display(bool on) {')
    display = source[start:source.index('\n}', start) + 2]
    point = 'displayOn = __atomic_load_n(&gDisplayOn, __ATOMIC_ACQUIRE) != 0;'
    if wake.count(point) != 1:
        raise RuntimeError('Missing wake transition injection point')
    wake = wake.replace(point, point + '\n        interruptAfterRead();')
    setup = 'gPanelStateLock=&testLock;' if 'gPanelStateLock' in state else ''
    contents = (HARNESS.replace('@STATE@', state).replace('@WAKE@', wake).replace('@SLEEP@', sleep)
                .replace('@DISPLAY@', display).replace('@SETUP@', setup))
    with tempfile.TemporaryDirectory(prefix='backlight-wake-') as folder:
        cpp = Path(folder) / 'wake.cpp'
        exe = cpp.with_suffix('.exe' if os.name == 'nt' else '')
        cpp.write_text(contents, encoding='utf-8')
        subprocess.run(['clang++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-Wno-pointer-bool-conversion', '-Wno-tautological-pointer-compare',
                        '-UNDEBUG', '-I', package, cpp, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=20)


if __name__ == '__main__':
    main()
