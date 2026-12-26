#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the staged NativeLegacyDisplay::startDirect against a counted IOKit fixture."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


HARNESS = r"""
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "NativeDpuBackend.h"

#ifdef NDEBUG
#error This fixture requires active assertions
#endif

enum Failure {
    Ok, NoMemory, NoMapping, NoLoop, NoLatch, NoFence, AddFence, AddLatch,
    NoBackend, ClaimDenied, NoStart, AccessDenied, NoWorker, StartFailed,
    NoLayers, NoPoll, NoPages, NoState, NoLock
};
struct Trial {
    bool sheng;
    int layers;
    Failure fault;
    int devices, maps, timers, attached, pages, states, locks, rawAttempts;
    int timerAttempts, addAttempts, starts, stops, claimAttempts, releases;
    int accessAttempts, ticketEnds;
    bool claimed, ticket;
    size_t pageBytes;
};
static Trial t;
static unsigned trials;
static const NativeDpuBackendOps *gDpuBackendOps;

// The actual declaration is weak_import. Emulate the symbol's address for
// both boards without relying on the host linker's weak symbol behavior.
struct BoardHook {
    const BoardHook *operator&() const { return t.sheng ? this : nullptr; }
    bool operator()() const { return true; }
} sheng_display_standby_can_scanout;
// A board with no standby worker grants access without issuing a ticket.
static bool sheng_display_standby_scanout_begin(void **out) {
    assert(out && !*out && t.sheng && t.claimed && !t.accessAttempts);
    assert(!t.ticket && !t.starts && !t.pages && t.fault!=NoStart);
    ++t.accessAttempts;
    if(t.fault==AccessDenied)return false;
    if(t.fault!=NoWorker) {
        t.ticket=true;
        *out=&t.ticket;
    }
    return true;
}
static void sheng_display_standby_scanout_end(void *ticket) {
    assert(ticket==&t.ticket && t.ticket && t.claimed && t.starts==1);
    assert(!t.ticketEnds && !t.pages && !t.stops);
    t.ticket=false;
    ++t.ticketEnds;
}
static unsigned native_ufs_dpu_map, native_ufs_dpu_state=0x80000000u;
static unsigned native_legacy_refresh_hz(){return 120;}
static bool native_dpu_ubwc_ready(){return true;}
static bool nativeYuvPlaneBindingsPresent(){return true;}
static bool PE_parse_boot_argn(const char *key, unsigned *value, size_t n) {
    assert(n==sizeof(*value));
    if (!std::strcmp(key,"dpu-layers") && t.layers>=0) { *value=unsigned(t.layers); return true; }
    if (!std::strcmp(key,"gop-fence-irq")) { *value=0; return true; }
    return false;
}
enum { kIOReturnSuccess=0, kIOMapAnywhere=1, kIOMapInhibitCache=2 };
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p)=nullptr; } } while (0)
struct IOMemoryMap {
    uintptr_t getVirtualAddress() const {return 0x10000;}
    void release(){assert(t.maps==1); --t.maps; delete this;}
};
struct IODeviceMemory {
    static IODeviceMemory *withRange(uint64_t, uint64_t) {
        ++t.rawAttempts;
        if(t.fault==NoMemory)return nullptr;
        ++t.devices; return new IODeviceMemory;
    }
    IOMemoryMap *map(unsigned) {
        if(t.fault==NoMapping)return nullptr;
        ++t.maps; return new IOMemoryMap;
    }
    void release(){assert(t.devices==1); --t.devices; delete this;}
};
struct IOTimerEventSource {
    bool attached=false;
    template<class D,class C> static IOTimerEventSource *timerEventSource(D*, C) {
        ++t.timerAttempts;
        if(t.fault==(t.timerAttempts==1 ? NoLatch : NoFence))return nullptr;
        ++t.timers; return new IOTimerEventSource;
    }
    void release(){assert(!attached && t.timers>0); --t.timers; delete this;}
};
struct IOWorkLoop {
    int addEventSource(IOTimerEventSource *e) {
        assert(e && !e->attached);
        ++t.addAttempts;
        if(t.fault==(t.addAttempts==1 ? AddFence : AddLatch))return -1;
        e->attached=true; ++t.attached; return kIOReturnSuccess;
    }
    void removeEventSource(IOTimerEventSource *e) {
        assert(e && e->attached && t.attached>0); e->attached=false; --t.attached;
    }
};
struct IOSimpleLock {};
static IOSimpleLock *IOSimpleLockAlloc(){
    if(t.fault==NoLock)return nullptr;
    ++t.locks; return new IOSimpleLock;
}
static void IOSimpleLockFree(IOSimpleLock *p){assert(t.locks==1); --t.locks; delete p;}
static void *IOMallocData(size_t size) {
    assert(!t.ticket);
    if(t.fault==NoPages)return nullptr;
    ++t.pages; t.pageBytes=size; return std::malloc(size);
}
static void IOFreeData(void *p,size_t size) {
    assert(p && t.pages==1 && size==t.pageBytes); --t.pages; std::free(p);
}
static void *IOMallocZero(size_t size) {
    if(t.fault==NoState)return nullptr;
    ++t.states; return std::calloc(1,size);
}
static void IOFree(void *p,size_t) {assert(p && t.states==1); --t.states; std::free(p);}

// Interrupt wake is disabled in this fixture. A snapshot lock is already installed.
struct IOLock {};
static IOLock lock;
static IOLock *gSnapshotLock=&lock;
static IOLock *IOLockAlloc(){std::abort();}
static void IOLockFree(IOLock*){std::abort();}
struct IOInterruptEventSource : IOTimerEventSource {
    template<class D,class C> static IOInterruptEventSource *interruptEventSource(D*, C){std::abort();}
    void enable(){std::abort();}
};
static void native_adreno_register_display_wake(void (*)(), void *){std::abort();}
static uint64_t native_legacy_e1_stats[1];
struct NativeLegacyDisplay;
static NativeLegacyDisplay *gDirectDisplay;
static size_t shadowOutstanding;
static unsigned shadowFrees;
[[maybe_unused]] static void IOFreeAligned(void *p,size_t size) {
    assert(p && shadowOutstanding && size==shadowOutstanding);
    std::free(p);
    shadowOutstanding=0;
    ++shadowFrees;
}
struct IOMobileFramebufferLegacy {
    virtual void free() {}
};
struct NativeLegacyDisplay : IOMobileFramebufferLegacy {
    void *shadow=nullptr;
    uint64_t shadowBytes=0;
    bool shadowValid=false, logicalPM=false;
    IOMemoryMap *bootMapping=nullptr;
    void stopVsync(){}
    void PMstop(){std::abort();}
    struct MultiLayerState {
        unsigned maxLayers, slotMask;
        bool ubwcEnabled, yuvEnabled, fp16Enabled, tenBitEnabled;
        IOSimpleLock *planLock;
        int shownSlots[4], pendingSlots[4], stagedSlots[4];
    };
    MultiLayerState *ml=nullptr;
    bool primary=true, directBoot=true, directOn=false, backendActive=false;
    unsigned directPagesCap=0, vsyncHz=0, published=0;
    bool disableFlip=true;
    uint64_t *directPages=nullptr;
    volatile uint32_t *mdp=nullptr;
    IOMemoryMap *mdpMap=nullptr;
    IOTimerEventSource *latchTimer=nullptr, *fenceTimer=nullptr;
    IOWorkLoop work;
    IOWorkLoop *getWorkLoop(){return t.fault==NoLoop ? nullptr : &work;}
    static void getDisplayDimensions(uint32_t *w,uint32_t *h){*w=3048; *h=2032;}
    static void latchFired(){}
    static void fenceFired(){}
    void publishOneLayer(){published=1;}
    void publishMultiLayerProperties(){published=ml->maxLayers;}
    void removeProperty(const char *key){assert(!std::strcmp(key,"IOMFBDisableFlip")); disableFlip=false;}
    bool gopSurfaceFence=false, gopDirectPipeline=false, gopFenceIrq=false, latchCoarseWake=false;
    IOInterruptEventSource *fenceWakeSource=nullptr;
    static void fenceWakeFired(){}
    static void fenceWakeCallback(){}
    struct {void reset(){}} scanReturn;
    int snapshotPin=0, takenSwaps[1]={}, takeSeq=0, pendingE1=0;
    void clearStaged(){}
    static bool claimScanout(const NativeDpuBackendOps *ops) {
        assert(t.sheng && ops==gDpuBackendOps && !t.claimAttempts);
        assert(!t.rawAttempts && !t.maps && t.timers==2 && t.attached==2 && !t.starts && !t.pages);
        ++t.claimAttempts;
        // An idle owner can be claimed even if no backend was registered.
        // The boot fallback must return that claim without calling stop().
        if(t.fault==ClaimDenied)return false;
        t.claimed=true;
        return true;
    }
    static void releaseScanoutClaim() {
        assert(t.claimed && !t.ticket && !t.releases && t.starts==t.stops+(t.fault==StartFailed));
        t.claimed=false;
        ++t.releases;
    }

    @METHOD@

    @ACCESS@

    @FREE@

    void dispose() {
        work.removeEventSource(latchTimer);
        work.removeEventSource(fenceTimer);
        OSSafeReleaseNULL(latchTimer); OSSafeReleaseNULL(fenceTimer);
        if(backendActive)gDpuBackendOps->stop(gDpuBackendOps->context);
        if(t.claimed)releaseScanoutClaim();
        free();
    }
};
static bool start(void *, uint32_t w, uint32_t h, uint32_t hz) {
    assert(w==3048 && h==2032 && hz==120);
    assert(!t.starts && t.claimed==t.sheng);
    assert(t.accessAttempts==int(t.sheng) && (!t.sheng || t.fault!=AccessDenied));
    assert(t.ticket==(t.sheng && t.fault!=NoWorker));
    ++t.starts; return t.fault!=StartFailed;
}
static void stop(void *) {
    assert(!t.ticket);
    assert(t.starts==1 && !t.stops && t.fault!=StartFailed && t.claimed==t.sheng);
    ++t.stops;
}
static bool poll(void *, uint64_t *) {std::abort();}
enum Path { Boot, Legacy, Managed };
static void check(bool sheng,int layers,Failure fault,Path path,unsigned n=1) {
    ++trials;
    t={}; t.sheng=sheng; t.layers=layers; t.fault=fault;
    NativeDpuBackendOps ops{};
    ops.abiVersion=native_dpu::kBackendAbiVersionV2;
    ops.structSize=sizeof ops;
    ops.capabilities=native_dpu::kCapDefaultMultiLayer | native_dpu::kCapMultiLayer;
    if(fault==NoLayers)ops.capabilities=0;
    ops.defaultMaxLayers=4;
    ops.internalSlotMask=native_dpu::kDefaultSlotMaskMultiDpSafe;
    ops.start=fault==NoStart ? nullptr : start;
    ops.stop=stop; ops.pollLatched=fault==NoPoll ? nullptr : poll;
    gDpuBackendOps=fault==NoBackend ? nullptr : &ops;
    NativeLegacyDisplay previous{};
    auto *owner=sheng && fault==ClaimDenied ? &previous : nullptr;
    gDirectDisplay=owner;
    NativeLegacyDisplay d{};
    d.shadowValid=true;
    d.startDirect();
    assert(!d.shadowValid);
    assert(!t.ticket && t.ticketEnds==int(sheng && t.starts && fault!=NoWorker));
    assert(t.accessAttempts==int(sheng && (t.starts || fault==AccessDenied)));
    if(sheng && (fault==NoStart || fault==AccessDenied))
        assert(t.claimAttempts==1 && t.releases==1 && !t.starts && !t.stops && !t.pageBytes);
    assert(t.devices==0 && d.directBoot && d.published==n);
    assert(t.claimed==(sheng && path==Managed));
    if(owner)assert(t.claimAttempts==1 && !t.starts && !t.stops && !t.releases);
    if(sheng && fault==NoBackend)assert(t.claimAttempts==1 && !t.starts && !t.stops);
    if(path==Boot) {
        assert(!d.directOn && gDirectDisplay==owner && !d.backendActive && !d.ml);
        assert(!d.disableFlip && !d.directPages && !d.directPagesCap && !d.mdpMap && !d.mdp);
        assert(!d.latchTimer && !d.fenceTimer);
        if(fault==NoState || fault==NoLock || fault==NoPages || fault==StartFailed)assert(t.starts==1);
    } else {
        assert(d.directOn && gDirectDisplay==&d && d.directPages);
        assert(bool(d.mdpMap)==!sheng && bool(d.mdp)==!sheng && t.rawAttempts==!sheng);
        assert(t.maps==!sheng && t.pages==1 && t.attached==2 && t.timers==2);
        assert(d.backendActive==(fault!=StartFailed && fault!=NoBackend && fault!=NoStart));
        if(path==Managed) {
            assert(d.ml && d.ml->planLock && d.ml->maxLayers==n && d.backendActive);
            assert(d.directPagesCap==native_dpu::kMaxSlotPages);
            assert(d.ml->slotMask==native_dpu::kDefaultSlotMaskMultiDpSafe);
            for(unsigned i=0; i<4; ++i)
                assert(d.ml->shownSlots[i]==-1 && d.ml->pendingSlots[i]==-1 && d.ml->stagedSlots[i]==-1);
        } else {
            assert(!d.ml && !d.disableFlip);
        }
        d.dispose();
    }
    assert(t.starts==t.stops+(fault==StartFailed));
    assert(!t.claimed && t.releases==(sheng && t.claimAttempts && fault!=ClaimDenied));
    assert(!t.devices && !t.maps && !t.attached && !t.timers && !t.pages && !t.states && !t.locks);
    gDirectDisplay=nullptr;
}

static bool checkBank(bool sheng, uint32_t state, bool ready) {
    t={}; t.sheng=sheng; t.layers=-1;
    native_ufs_dpu_state=state;
    NativeDpuBackendOps ops{};
    ops.abiVersion=native_dpu::kBackendAbiVersionV2;
    ops.structSize=sizeof ops;
    ops.capabilities=native_dpu::kCapDefaultMultiLayer | native_dpu::kCapMultiLayer;
    ops.defaultMaxLayers=4;
    ops.internalSlotMask=native_dpu::kDefaultSlotMaskMultiDpSafe;
    ops.start=start; ops.stop=stop; ops.pollLatched=poll;
    gDpuBackendOps=&ops;
    NativeLegacyDisplay d{};
    const NativeDpuBackendOps *chosen=&ops;
    const unsigned layers=d.desiredDirectLayers(&chosen);
    d.startDirect();
    const bool advertised=layers==(ready ? 4u : 1u) && chosen==(ready ? &ops : nullptr);
    const bool started=ready
        ? d.directOn && d.backendActive && d.ml && d.published==4 && t.starts==1
        : !d.directOn && !d.backendActive && !d.ml && d.published==1 && !d.disableFlip &&
          !t.timerAttempts && !t.claimAttempts && !t.starts && !t.pageBytes && !d.mdpMap;
    if(!advertised || !started)
        std::fprintf(stderr,"FAIL sheng=%d state=%08x expected=%d layers=%u starts=%d timers=%d\n",
                     int(sheng),state,int(ready),layers,t.starts,t.timerAttempts);
    if(d.directOn)d.dispose();
    assert(!t.claimed && !t.devices && !t.maps && !t.attached && !t.timers && !t.pages && !t.states && !t.locks);
    gDirectDisplay=nullptr; gDpuBackendOps=nullptr;
    return advertised && started;
}

int main() {
    NativeLegacyDisplay copied{};
    copied.shadowBytes=shadowOutstanding=3048u*2032u*4u;
    copied.shadow=std::malloc(copied.shadowBytes);
    assert(copied.shadow);
    copied.shadowValid=true;
    copied.free();
    assert(!shadowOutstanding && shadowFrees==1 && !copied.shadow && !copied.shadowBytes && !copied.shadowValid);
    std::puts("PASS differential copy: released aligned 3048x2032 shadow exactly once");
    // Sheng never uses the raw VIG mapping. Refusing that unrelated
    // allocation must not cost a whole boot of managed scanout.
    check(true,-1,NoMemory,Managed,4);
    check(true,-1,NoMapping,Managed,4);
    check(false,-1,NoMemory,Boot);
    check(false,-1,NoMapping,Boot);
    unsigned bad=0;
    for(unsigned i=1;i<=5;++i)bad+=!checkBank(true,0xdead0000u | i,false);
    for(uint32_t state : {0u,3u,0x80000100u,0xffffffffu})bad+=!checkBank(true,state,false);
    for(uint32_t state : {0x80000000u,0x80000003u,0x800000feu})bad+=!checkBank(true,state,true);
    bad+=!checkBank(false,0u,false);
    bad+=!checkBank(false,0x80000103u,true); // other boards retain the high-bit contract
    native_ufs_dpu_state=0x80000000u;
    if(bad)return 1;
    std::puts("PASS bank state: desiredDirectLayers and startDirect, 12 sheng and 2 legacy cases");
    check(true,-1,Ok,Managed,4);
    check(true,1,Ok,Managed);
    check(true,0,Ok,Managed);
    check(true,99,Ok,Managed,4);
    check(true,-1,NoWorker,Managed,4);
    const Failure failures[]={NoLoop,NoLatch,NoFence,AddFence,AddLatch,
                              NoBackend,ClaimDenied,NoStart,AccessDenied,StartFailed,
                              NoLayers,NoPoll,NoPages,NoState,NoLock};
    for (int layers : {-1,1}) for(Failure f:failures) check(true,layers,f,Boot);
    check(false,-1,Ok,Managed,4);
    check(false,-1,ClaimDenied,Managed,4); // the board has no claim protocol
    check(false,-1,AccessDenied,Managed,4); // no standby access required
    check(false,1,Ok,Legacy);
    check(false,-1,NoBackend,Legacy);
    check(false,-1,NoStart,Legacy);
    check(false,-1,StartFailed,Legacy);
    check(false,-1,NoLock,Legacy);
    check(false,-1,NoPages,Boot);
    std::printf("PASS %u direct start cases: scanout claim, standby tickets, boot fallback and legacy boards\n",trials);
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', required=True, type=Path, help='Materialized source root')
    args = parser.parse_args()
    gop = args.top.resolve() / 'UniXNU/drivers/GopFramebuffer'
    source = (gop / 'NativeLegacyDisplay.cpp').read_text(encoding='utf8')
    first = source.index('    uint32_t desiredDirectLayers(')
    policy = source[first:source.index('    void publishInitialLayerProperties()', first)]
    begin = source.index('    void startDirect() {')
    end = source.index('\n    }', begin) + len('\n    }')
    method = policy + source[begin:end]
    if 'directOn=true;' not in method:
        raise RuntimeError('incomplete startDirect fixture')
    begin = source.index('    struct ScanoutAccess {')
    end = source.index('\n    };', begin) + len('\n    };')
    access = source[begin:end]
    begin = source.index('    void free() override {')
    free = source[begin:source.index('\n    }', begin) + len('\n    }')]
    with tempfile.TemporaryDirectory(prefix='sheng-start-') as folder:
        cpp = Path(folder) / 'start.cpp'
        exe = cpp.with_suffix('.exe' if os.name == 'nt' else '')
        cpp.write_text(HARNESS.replace('@METHOD@', method).replace('@ACCESS@', access).replace('@FREE@', free),
                       encoding='utf8')
        subprocess.run(['clang++', '-std=c++17', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-Wno-pointer-bool-conversion', '-Wno-ignored-attributes', '-UNDEBUG',
                        '-I', gop, cpp, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=15)


if __name__ == '__main__':
    main()
