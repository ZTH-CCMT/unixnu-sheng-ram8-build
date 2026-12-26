#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check scanout ownership through stop, refused handoff and subsequent claim.

Run the real work-loop revoke action against the board backend. A synthetic
clock only advances when IOSleep is called. Every completion checks ownership
before the backend can clear its bookkeeping on stop.
"""
import argparse
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


HOOKS = r"""
static void *gDirectDisplay=nullptr;
static bool ticket=false, rejectBlank=false, confirmed=false;
static unsigned submits=0, polls=0, stops=0;
static const NativeDpuBackendOps *original=nullptr;
static std::function<void(unsigned)> onSleep;
static bool beginTicket(void **out) {
    assert(out && !ticket);
    if(asleep)return false;
    ticket=true;
    *out=&ticket;
    return true;
}
static void endTicket(void *p) { assert(ticket && p==&ticket); ticket=false; }
static bool submitBlank(void *ctx,bool black) {
    assert(black && ticket && !asleep);
    ++submits;
    return !rejectBlank && original->blank(ctx,black);
}
static bool pollBlank(void *ctx,uint64_t *time) {
    assert(ticket && !asleep);
    ++polls;
    confirmed=original->pollLatched(ctx,time);
    return confirmed;
}
static void stopBackend(void *ctx) {
    assert(confirmed && !ticket);
    ++stops;
    original->stop(ctx);
}
#undef sheng_display_standby_scanout_begin
#undef sheng_display_standby_scanout_end
#define sheng_display_standby_scanout_begin beginTicket
#define sheng_display_standby_scanout_end endTicket
#define IOSleep(ms) onSleep(ms)
"""


CASE = r"""
    original=ops;
    assert(A.prepared==1 && A.retains==2 && !d.directBoot && d.isSlotPinned(oldSlot));
    assert(ops->scanoutBusy(ops->context,pa) && !mock.mdp[flushReg]);
    assert(ops->frameCounter(ops->context));
    assert(!Display::scanoutOwner && d.claimScanout(&hooked));
    assert(Display::scanoutOwner==1 && !Display::claimScanout(&hooked));
    const bool extra=c=="armed" || c=="cancelled";
    IOMemoryDescriptor B(0x950000000ull,bootBuf.size());
    FakeSurface second(&B,3048,2032,stride,bootBuf.size(),0x42475241U,0);
    OSObject *pages[4]={&second};
    uint32_t full[4][4]={{0,0,3048,2032}};
    auto pending=makeMlReq(pages,full,full,0x8000000fu,0,0xff000000u,3048,2032);
    if(extra) {
        assert(d.validateSwapMultiLayer(&pending));
        d.place(&pending);
        assert(d.kickOnceMultiLayer(&pending) && d.latchRequest==&pending);
        if(c=="cancelled") {
            gNowUs+=5000001;
            assert(d.cancelSwapsAfterTimeout());
            d.removeCancelled();
        }
        assert(B.prepared==1 && ops->scanoutBusy(ops->context,B.basePa));
    }
    // A cached mapping never used by scanout should not be kept as debt.
    IOMemoryDescriptor cached(0x960000000ull,bootBuf.size());
    FakeSurface unused(&cached,3048,2032,stride,bootBuf.size(),0x42475241U,0);
    const int spare=d.directSlot(&unused,&cached);
    assert(spare>=0 && !d.isSlotPinned(spare) && cached.prepared==1);
    hooked.blank=submitBlank;
    hooked.pollLatched=pollBlank;
    hooked.stop=stopBackend;
    const unsigned before=mmio;
    unsigned sleepCount=0,returned=0;
    const bool immediate=c=="confirmed";
    bool recovering=false;
    auto protectedPages=[&]() {
        assert(A.prepared==1 && A.retains==2 && ops->scanoutBusy(ops->context,pa));
        if(extra)assert(B.prepared==1 && B.retains==2 && ops->scanoutBusy(ops->context,B.basePa));
        assert(!stops && !returned && !confirmed);
    };
    onComplete=[&](void *p) {
        if(p==&cached)return;
        assert(p==&A || (extra && p==&B));
        assert(confirmed && !ticket && !mock.mdp[flushReg]);
        assert(!ops->scanoutBusy(ops->context,p==&A?pa:B.basePa));
        ++returned;
    };
    onSleep=[&](unsigned ms) {
        assert(ms==1 && !ticket && sleepCount<50);
        ++sleepCount;
        gNowUs+=ms*1000;
        protectedPages();
        if(sleepCount==1)assert(!Display::claimScanout(&hooked));
        if(immediate || recovering) {
            // Deliberately separate FLUSH from the next frame boundary.
            mock.mdp[flushReg]=0;
            if(sleepCount==2)++mock.mdp[0x350ac];
        } else if(c=="frameOnly") {
            ++mock.mdp[0x350ac];
        } else if(c=="flushOnly") {
            mock.mdp[flushReg]=0;
        } else if(c=="lost" || c=="lostEarly") {
            mock.mdp[flushReg]=0;
            mock.mdp[0x3526c]=0;
        } else if(c=="gated") {
            asleep=true;
        }
    };
    rejectBlank=c=="denied";
    asleep=c=="asleep";
    if(c=="lostEarly")mock.mdp[0x3526c]=0;
    d.hostStop();
    assert(state.retiring && !d.directOn);
    const unsigned afterStop=mmio;
    // Stale work and a second stop must not alter a later owner's state.
    gPanelBlanked=true;
    native_legacy_panel_off=0;
    assert(d.setPowerState(0,nullptr)==kIOReturnSuccess);
    assert(!state.pmOff && native_legacy_panel_off==0);
    assert(!d.validateSwapMultiLayer(&pending));
    d.hostStop();
    assert(gPanelBlanked && native_legacy_panel_off==0 && mmio==afterStop);
    gPanelBlanked=false;
    native_legacy_panel_off=1;
    assert(d.setPowerState(1,nullptr)==kIOReturnSuccess);
    assert(!gPanelBlanked && native_legacy_panel_off==1);
    assert(!ticket && polls<=50);
    assert(!cached.prepared && cached.retains==1 && unused.retains==1);
    for(const auto &slot:state.slots)assert(!slot.surface && !slot.memory);
    d.ml=nullptr; // A later claim cannot rely on the old instance's slot table.
    if(immediate) {
        assert(sleepCount>=2 && submits==1 && confirmed && Display::scanoutOwner==0);
        assert(Display::claimScanout(&hooked));
    } else {
        assert(Display::scanoutOwner==2);
        protectedPages();
        if(asleep || rejectBlank) {
            if(c!="gated")assert(!sleepCount && !polls && mmio==before);
            assert(submits==unsigned(c!="asleep"));
        } else {
            assert(submits==1 && polls==50 && sleepCount>=49);
        }
        // A second instance cannot take over while the old mappings might
        // still be scanned. A failed claim must leave the debt intact.
        const unsigned blocked=mmio;
        NativeDpuBackendOps different=hooked;
        assert(!Display::claimScanout(&different) && Display::scanoutOwner==2);
        asleep=true;
        assert(!Display::claimScanout(&hooked) && Display::scanoutOwner==2);
        assert(!ticket && mmio==blocked);
        protectedPages();
        asleep=false;
        rejectBlank=false;
        mock.mdp[0x3526c]=1;
        recovering=true;
        sleepCount=0;
        const auto prior=submits;
        assert(Display::claimScanout(&hooked));
        assert(submits==prior+1 && sleepCount>=2 && gPanelBlanked);
    }
    assert(!ticket && confirmed && Display::scanoutOwner==1 && stops==1);
    assert(A.prepared==0 && A.retains==1 && initial.retains==1);
    assert(!B.prepared && B.retains==1 && second.retains==1);
    assert(returned==(extra?2u:1u));
    assert(!Display::claimScanout(&hooked));
    Display::releaseScanoutClaim();
    assert(!Display::scanoutOwner);
    return 0;
}
"""


def get_source(top, overlay):
    blank = runpy.run_path(str(Path(__file__).with_name('test_sheng_display_blank.py')))
    cpp = blank['get_source'](top, overlay).split('    OSObject *empty[4]')[0]
    rel = 'UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp'
    driver = overlay / rel if overlay and (overlay / rel).is_file() else top / rel
    source = driver.read_text(encoding='utf-8')
    stop = blank['extract'](source, '    void stop(IOService *provider) override {',
                            '        if(IOLock *lock=__atomic_load_n(&gSnapshotLock')
    revoke = stop.split('stopVsync();', 1)[1]
    # Reuse the real gate callback. Only the host class and unavailable
    # phase-one logging differ from the generated IOKit implementation.
    revoke = revoke.replace('[](OSObject *owner,', '[](Display *owner,')
    revoke = revoke.replace('static_cast<NativeLegacyDisplay *>', 'static_cast<Display *>')
    revoke = revoke.replace('if(d->latchRequest && d->phase1){Phase1Write update;obsInc(4);}', '')
    wrapper = '    void hostStop() {\n' + revoke + """
        assert(revoke(this,nullptr,nullptr,nullptr,nullptr)==kIOReturnSuccess);
    }
"""
    display = 'struct Display : IOMobileFramebufferLegacy {'
    complete = 'IOReturn complete() {'
    if cpp.count(display) != 1 or cpp.count(complete) != 1:
        raise ValueError('Display or descriptor fixture changed')
    cpp = cpp.replace(display, HOOKS + display + '\n' + wrapper)
    cpp = cpp.replace(complete, complete + ' if(onComplete)onComplete(this);')
    return '#include <functional>\nstatic std::function<void(void*)> onComplete;\n' + cpp + CASE


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', type=Path, required=True)
    parser.add_argument('--overlay', type=Path)
    parser.add_argument('--asan', action='store_true')
    args = parser.parse_args()
    flags = ['-std=c++17', '-O1', '-Wall', '-Wextra', '-Werror', '-UNDEBUG',
             '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-const-variable']
    if args.asan:
        flags.append('-fsanitize=address')
    for tree in (args.overlay, args.top):
        if tree is None:
            continue
        for sub in ('device/package/tests', 'device/package', 'UniXNU/drivers/GopFramebuffer',
                    'UniXNU-sm8550-common/kits/Sm8550Platform'):
            if (tree / sub).is_dir():
                flags.extend(['-I', str(tree / sub)])
    with tempfile.TemporaryDirectory(prefix='sheng-stop-') as folder:
        src = Path(folder) / 'stop.cpp'
        exe = src.with_suffix('.exe' if os.name == 'nt' else '')
        src.write_text(get_source(args.top, args.overlay), encoding='utf-8')
        subprocess.run([os.environ.get('CXX', 'c++'), *flags, str(src), '-o', str(exe)], check=True)
        failures = []
        for case in ('confirmed', 'timeout', 'denied', 'asleep', 'gated', 'flushOnly',
                     'frameOnly', 'lost', 'lostEarly', 'armed', 'cancelled'):
            result = subprocess.run([str(exe), case], capture_output=True, timeout=15)
            if result.returncode:
                failures.append(f'{case} failed ({result.returncode})\n'
                                + (result.stdout + result.stderr).decode(errors='replace'))
            else:
                print(f'PASS stop and reclaim: {case}')
        if failures:
            raise RuntimeError('\n'.join(failures))


if __name__ == '__main__':
    main()
