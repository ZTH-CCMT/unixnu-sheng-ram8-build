#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run an active A -> black swap through the actual driver and board backend.

Extract the pinned iPadOS 27 family queue implementation and the driver's
swap, validation, retirement, cancellation and latch methods. The mock CPU
clock, register bank and standby state are controlled by the test. Fixed
mapped pages substitute for the allocator and GPU fences. Apple's external
completeCurrentSwap() is a counter, ScanReturn tracks the expected hand-back.
"""
import argparse
import ast
import json
import os
from pathlib import Path
import subprocess
import tempfile


def extract(text, start, end):
    at = text.index(start)
    return text[at:text.index(end, at)]


def family_harness(scripts):
    abi = json.loads((scripts / 'legacy-display-24A446.json').read_text())
    D, R = abi['display'], abi['request']
    builder = (scripts / 'build-gop-legacy-display-27.py').read_text(encoding='utf-8')
    queue = extract(builder, ' const OriginalLegacySwapRequest *pendingSwapRequest() const {{',
                    ' void free() override;')
    # Bind the same 24A446 offsets as the board's ABI generator.
    queue = queue.replace("{{", "{").replace("}}", "}")
    for c, fields in [('D', D), ('R', R)]:
        for key, offset in fields.items():
            queue = queue.replace("{" + c + "['" + key + "']}", str(offset))
    family = """
struct IOMobileFramebufferLegacy {
    unsigned char self[@SZ@]={};
    unsigned completions=0;
    void place(OriginalLegacySwapRequest *req) {
        const void *p=&self[@HEAD@], *tail=req->raw+@NEXT@;
        memcpy(self+@HEAD@,&req,8);
        memcpy(self+@TAIL@,&tail,8);
        memcpy(req->raw+@PREV@,&p,8);
    }
    void completeCurrentSwap() {
        const void *curr=nullptr;
        memcpy(&curr,self+@CURRENT@,8); assert(curr);
        memset(self+@CURRENT@,0,8);
        ++completions;
    }
    void append(OriginalLegacySwapRequest *prev,OriginalLegacySwapRequest *req) {
        assert(pendingSwapRequest()==prev);
        const void *back=prev->raw+@NEXT@, *tail=req->raw+@NEXT@;
        memcpy(prev->raw+@NEXT@,&req,8);
        memcpy(self+@TAIL@,&tail,8);
        memcpy(req->raw+@PREV@,&back,8);
    }
    void removeCancelled() {
        memset(self+@HEAD@,0,8);
        const void *emptyTail=self+@HEAD@;
        memcpy(self+@TAIL@,&emptyTail,8);
    }
    @QUEUE@
};
"""
    for key, value in {**D, **R, "sz": abi['instance_size'], "queue": queue}.items():
        family = family.replace('@' + key.upper() + '@', str(value))

    return family, R


def driver_harness(gop, source, fields):
    script = (gop / 'Test/check-multilayer.py').read_text(encoding='utf-8')
    test = next(ast.literal_eval(n.value) for n in ast.parse(script).body
                if isinstance(n, ast.Assign) and isinstance(n.targets[0], ast.Name)
                and n.targets[0].id == 'harness')
    helpers = test[:test.index("static struct BackendMock")]
    helpers += extract(test, 'static void sheng_dpu_vblank_arm', 'static bool mockPresentBg')
    # The upstream host fixture's default request is for a different ABI.
    old = extract(helpers, "static constexpr unsigned kRequestRect0", "static IOInterruptState")
    offsets = ''.join(f"static constexpr unsigned kRequest{key.title()}={value};\n"
                      for key, value in fields.items())
    helpers = helpers.replace(old, offsets)
    helpers = helpers.replace('static void sheng_display_standby_notify(bool) {}', """
static unsigned standby=0, wakeCount=0, waitCount=0;
static bool asleep=false;
void sheng_display_standby_notify(bool on) { if(on)++standby;else ++wakeCount; }
""")
    helpers = helpers.replace('static bool PE_parse_boot_argn(const char *, void *out, int len) {',
                              'static bool PE_parse_boot_argn(const char *arg, void *out, int len) {'
                              ' if(!strcmp(arg,"offline-legacy-retire"))return false;')
    helpers = helpers.replace('return gNowUs * 24ULL;', 'return gNowUs * 1000ULL;')
    helpers = helpers.replace('static void sheng_display_standby_wait_awake(void) {}', """
bool sheng_display_standby_wait_awake(void) { ++waitCount;return !asleep; }
extern "C" bool sheng_display_standby_can_scanout(void) { return !asleep; }
""")
    helpers += """
#include "NativeLatchSchedule.h"
#include <string>
#include "NativeScanReturn.h"
static void absolutetime_to_nanoseconds(uint64_t time,uint64_t *ns){*ns=time;}
static uint32_t native_legacy_scan_return[3]={}, native_legacy_latch_stats[3]={};
static uint32_t native_legacy_swap_timeouts=0;
static void native_legacy_retirement_observed(void *){}
template<class...Args> void IOLog(Args...){ assert(false && "overlap"); }
template<class...Args> void gpuTraceEvent(Args...){}
enum {GpuTraceDisplayLatch};
"""

    display=extract(test,'struct Timer {','    void finishTransfer(')
    display=display.replace('struct Timer {','struct Timer {unsigned us=0; void setTimeoutUS(unsigned n){us=n;}')
    display=display.replace('struct Display {','struct Display : IOMobileFramebufferLegacy {')
    display=display.replace('    native_display::SnapshotPin snapshotPin;', '').replace('    static inline const char scanBlank = 0;', '')
    for start in ['    void noteScanTaken(', '    const OriginalLegacySwapRequest *pendingSwapRequest(', '    const OriginalLegacySwapRequest *queuedAfter(']:
        display=display.replace(extract(display,start,'\n'),'')
    display+="""
    static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018;
    struct Bank {
        std::vector<uint32_t> words=std::vector<uint32_t>(0x18000/4);
        uint32_t &operator[](unsigned off){ ++mmio; return words.at(off); }
        uint32_t operator[](unsigned off) const { ++mmio; return words.at(off); }
        explicit operator bool() const { return true; }
    } mdp;
    bool gopVsyncPll=false,timedKickDeferred=false,stagedReady=false;
    unsigned latchCoarseOvershoots=0,kicks=0;
    unsigned traceId(const OriginalLegacySwapRequest*){return 0;}
    int directSlot(OSObject *surf,IOMemoryDescriptor *mem,uint32_t,uint32_t,bool) {
        ml->slots[8]={surf,mem,nullptr,0x18000000u,6048u,3u,mem->basePa,mem->basePa+4096u,
                      mem->basePa+8192u,mem->basePa,{}};
        return 8;
    }
    void kickSwapQueue(){++kicks;}
    void flipStagedNow(){assert(false);}
    bool gpuWroteLayers(const OriginalLegacySwapRequest*,const int*,unsigned,E1Snapshot*){return true;}
    void disarmFenceWatch(){}
    void clearStaged(){stagedRequest=nullptr; stagedSlot=-1;}
    Timer *fenceTimer=nullptr;
    struct Period { void reset(){} } periodEst;
    uint64_t measuredPeriod=0,lastConfirmedLatchAbs=0,fenceSince=0;
    uint32_t fenceTarget=0,fenceTarget1=0;
    bool fenceCaptured=false,fenceSlow=false,traceGpuComplete=false,gpuRetired=false;
    const OriginalLegacySwapRequest *validated[8]={};
    uint64_t validatedAt[8]={},validatedAtMach[8]={},traceRequestIds[8]={};
"""
    display+=extract(source,'    struct MultiLayerLayerPlan {','    IOMemoryMap *mdpMap')
    display+=extract(source,'    struct Taken {','    // Keep the first successful fence snapshot')
    display+=extract(source,'    void flip(uint32_t iova,','    // The slot that holds this surface')
    display+=extract(source,'    // Multi-layer direct scanout execution path.', '    void kickOnce() {')
    display+=extract(source,'    bool validateSwapMultiLayer(', '    bool validateSwap(')
    display+=extract(source,'    uint64_t pendingSwapTime;', '#if defined(NATIVE_LEGACY_CANCEL_SWAPS)')
    cancel=extract(source,'    bool cancelSwapsAfterTimeout() override {','\n    }\n#endif')+'\n    }\n'
    display+=cancel.replace(' override','').replace('if(latchRequest && phase1){Phase1Write update;obsInc(4);}', '')
    latch=extract(source,'    void latchTick()', '    bool vsyncWanted()')
    latch=latch[:latch.index('        if(phase1) {')]+latch[latch.index('        const uint32_t us=uint32_t(ns/1000);'):]
    display+=latch+'\n};\n'
    display=display.replace('__asm__ volatile("dsb sy" ::: "memory");','')
    req=extract(test,'static OriginalLegacySwapRequest makeMlReq(', 'int main() {')

    return helpers, display + req


CASE = r"""

    assert(errors==0);
    assert(mmio>0); // prove the fixture actually intercepts board accesses
    mock.mdp[0x3506c]=0;
    const uint32_t flushReg=ctl0+sm8550_dpu9::kCtlFlush;
    assert(ops->presentWithBackground(ops->context,layers,1,0xff000000,false,&hint));
    ++mock.mdp[0x350ac];
    mock.mdp[flushReg]=0;
    assert(ops->pollLatched(ops->context,&confirm));
    assert(argc==2);
    const std::string c=argv[1];
    NativeDpuBackendOps hooked=*ops;
    if(c=="reject")hooked.presentWithBackground=[](void*,const native_dpu::LayerDesc*,uint32_t,uint32_t,bool,uint64_t*){return false;};
    gDpuBackendOps=&hooked;

    Display d{};
    d.dispW=3048; d.dispH=2032;
    const uint32_t stride=3048*4;
    std::vector<unsigned char> bootBuf(stride*2032,0x77);
    IOMemoryMap bootMap{bootBuf.data(),0xb8000000ULL,bootBuf.size()};
    d.bootMapping=&bootMap;
    gVideo=PE_Video{0xb8000000ULL,stride,3048,2032,32,1,0};
    IOSimpleLock lock{};
    Display::MultiLayerState state{};
    state.maxLayers=4; state.planLock=&lock;
    state.slotMask=native_dpu::kDefaultSlotMaskMultiDpSafe;
    for(int i=0;i<4;++i)state.shownSlots[i]=state.pendingSlots[i]=state.stagedSlots[i]=-1;
    d.ml=&state;
    d.directBoot=false;
    constexpr int oldSlot=11;
    const auto pa=layers[0].surface.first;
    IOMemoryDescriptor A(pa,bootBuf.size());
    state.slots[oldSlot].memory=&A;
    state.slots[oldSlot].iova=layers[0].iova;
    d.shownSlot=state.shownSlots[0]=oldSlot;
    state.curLayerState[0].active=state.valLayerState[0].active=true;
    state.lastFrameCounter=mock.mdp[0x350ac];
    state.haveFrameCounter=true;
    OriginalLegacySwapRequest prev{};
    d.noteScanTaken(&prev,&A);
    d.scanReturnRetired(&prev);
    assert(d.scanReturn.lastShown()==&A);
    OSObject *empty[4]={};
    uint32_t rects[4][4]={};
    auto req=makeMlReq(empty,rects,rects,0x8000000fu,0,0xff000000u,3048,2032);
    assert(d.validateSwapMultiLayer(&req));
    d.place(&req);
    assert(d.pendingSwapRequest()==&req && d.validatedCount()==1);
    const auto eventBase=gReleaseEvents;
    IOMemoryDescriptor B(0x950000000ull,bootBuf.size());
    FakeSurface bright(&B,3048,2032,stride,bootBuf.size(),0x42475241U,0);
    OSObject *pages[4]={&bright};
    uint32_t full[4][4]={{0,0,3048,2032}};
    auto next=c=="solid" ? makeMlReq(empty,rects,rects,0x8000000fu,0,0xff778899u,3048,2032)
                          : makeMlReq(pages,full,full,0x8000000fu,0,0xff000000u,3048,2032);
    auto show=[&](const char *phase) {
        printf("%s FLUSH=%08x count=%u blanked=%d old_busy=%d pin=%d shown=%d latch=%d pending=%d standby=%u releaseEvents=%u completed=%u scanback=%d overlap=%u\n",
           phase,mock.mdp[flushReg],mock.mdp[0x350ac],gDpu9.blanked,ops->scanoutBusy(ops->context,pa),
           d.isSlotPinned(oldSlot),d.shownSlot,d.latchRequest==&req,d.pendingSwapRequest()==&req,
           standby,gReleaseEvents-eventBase,d.completions,d.scanReturn.back(&A),native_legacy_scan_return[2]);
        printf("MMIO=%u wake=%u wait=%u requestedOff=%u\n",mmio,wakeCount,waitCount,unsigned(gPanelBlanked));
        fflush(stdout);
    };
    show("start");
    assert(ops->scanoutBusy(ops->context,pa) && d.isSlotPinned(oldSlot) && !d.scanReturn.back(&A));
    if(c=="sleep")asleep=true;
    const auto preIO=mmio;
    assert(d.kickOnceMultiLayer(&req));
    show("submit");
    assert(waitCount==0 && gReleaseEvents==eventBase && !standby);
    if(c=="reject" || c=="sleep") {
        assert(!mock.mdp[flushReg] && mmio==preIO && !standby);
        assert(d.isSlotPinned(oldSlot) && ops->scanoutBusy(ops->context,pa));
        assert(!d.pendingSwapRequest() && !d.latchRequest && !d.transferred && d.completions==1);
        assert(!d.scanReturn.back(&A) && d.scanReturn.lastShown()==&A);
        asleep=false;
        gDpuBackendOps=ops;
        assert(d.validateSwapMultiLayer(&next));
        d.place(&next);
        assert(d.kickOnceMultiLayer(&next));
        assert(d.latchRequest==&next);
        ++mock.mdp[0x350ac];mock.mdp[flushReg]=0;
        d.latchTick();
        show("recovered");
        assert(d.completions==2 && d.scanReturn.back(&A) && d.shownSlot==8 && !standby);
        puts("PASS unsubmitted black dropped without touching hardware or releasing A; next bright succeeded");
        return 0;
    }
    if(c=="quick" || c=="solid") {
        assert(d.validateSwapMultiLayer(&next));
        d.append(&req,&next);
        show("wake-request");
        assert(!gPanelBlanked && wakeCount==1);
    }
    if(c=="snapshot")assert(d.snapshotPin.begin(oldSlot,&A));
    bool bad=!mock.mdp[flushReg] || !d.isSlotPinned(oldSlot) || d.completions || d.scanReturn.back(&A) ||
             !ops->scanoutBusy(ops->context,pa) || standby;
    gNowUs+=51000;
    d.latchTick(); show("late");
    assert(gReleaseEvents==eventBase && !standby);
    if(c=="cancel") {
        gNowUs+=5000000;
        assert(d.cancelSwapsAfterTimeout());
        // The family now removes the cancelled swap itself.
        d.removeCancelled();
        d.latchTick();show("cancelled");
        assert(!d.latchRequest && !d.completions && !standby && !d.transferred && !d.validatedCount());
        assert(d.isSlotPinned(oldSlot) && ops->scanoutBusy(ops->context,pa));
        assert(!d.scanReturn.back(&A) && !state.pendingHasCounter);
        assert(gReleaseEvents==eventBase);
        assert(d.validateSwapMultiLayer(&next));
        d.place(&next);
        assert(d.kickOnceMultiLayer(&next));
        assert(d.latchRequest==&next && d.isSlotPinned(oldSlot));
        ++mock.mdp[0x350ac];mock.mdp[flushReg]=0;
        d.latchTick();
        show("new-after-cancel");
        assert(d.completions==1 && d.shownSlot==8 && !standby && !ops->scanoutBusy(ops->context,pa));
        puts("PASS cancellation did not retire unconfirmed black; next bright recovered");
        return 0;
    }
    mock.mdp[flushReg]=0;
    gNowUs+=8000;
    d.latchTick(); show("flush-clear");
    assert(gReleaseEvents==eventBase && !standby);
    bad=bad || !d.isSlotPinned(oldSlot) || d.completions || d.scanReturn.back(&A);
    if(c=="midSleep") {
        asleep=true;
        const auto preSleep=mmio;
        gNowUs+=8000;
        d.latchTick();show("asleep");
        assert(preSleep==mmio && !d.completions && d.isSlotPinned(oldSlot) && d.latchRequest==&req);
        asleep=false;
    }
    if(c=="lost") {
        mock.mdp[0x3526c]=0;
        gNowUs+=8000;
        d.latchTick();show("lost");
        assert(!d.completions && d.isSlotPinned(oldSlot) && d.latchRequest==&req);
        mock.mdp[0x3526c]=1;
    }
    ++mock.mdp[0x350ac];
    gNowUs+=8000;
    assert(gReleaseEvents==eventBase && !standby);
    d.latchTick(); show("advanced");
    // The real backend publishes a single wake when the old scanout is
    // released. The frontend must not notify again for this same event.
    assert(gReleaseEvents==eventBase+1u);
    if(c=="snapshot") {
        assert(!d.completions && d.isSlotPinned(oldSlot) && d.snapshotPin.hasDeferredRetire());
        auto rel=d.snapshotPin.end();
        assert(rel.retireRequest==&req);
        assert(d.retireSwap(&req,true,rel.retireTime));
        d.transferred=false;
        show("snapshot-end");
    }
    d.latchTick(); show("retry");
    assert(gReleaseEvents==eventBase+1u);
    if(bad)return 1;
    const bool quick=c=="quick" || c=="solid";
    if(d.completions!=1 || !d.scanReturn.back(&A) || d.isSlotPinned(oldSlot) || d.pendingSwapRequest()!=(quick?&next:nullptr) ||
       ops->scanoutBusy(ops->context,pa) || standby!=unsigned(!quick) || native_legacy_scan_return[2])return 2;
    if(quick) {
        assert(d.kickOnceMultiLayer(&next));
        assert(d.latchRequest==&next);
        ++mock.mdp[0x350ac];mock.mdp[flushReg]=0;
        d.latchTick();show("recovered");
        assert(d.completions==2 && d.shownSlot==(c=="solid"?-1:8) && !standby && !d.pendingSwapRequest());
    }
    puts("PASS black swap retained A until frame+flush; one family completion and one scan-return");
}
"""



def get_source(top, overlay):
    def read(rel):
        path = overlay / rel if overlay and (overlay / rel).exists() else top / rel
        return path.read_text(encoding='utf-8')

    fixture = read('device/package/tests/sheng_dpu9_backend_host.cpp')
    code = read('UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp')
    head, setup = fixture[:fixture.index('    // 2. Same-layout fast flip')].split('int main() {')
    head = 'static unsigned mmio=0;\n' + head
    for signature in ('void *c, uint32_t o) {', 'void *c, uint32_t o, uint32_t v) {'):
        if signature not in head:
            raise ValueError('MMIO fixture changed')
        head = head.replace(signature, signature + '++mmio;')
    family, fields = family_harness(top / 'device/scripts')
    helpers, methods = driver_harness(top / 'UniXNU/drivers/GopFramebuffer', code, fields)
    # Use distinct host-only names for functions declared weak_import in
    # ShengDisplayStandby.h. Do not redefine those symbols on Darwin.
    aliases = ''.join(f'#define {name} host_{name}\n' for name in (
        'sheng_dpu_vblank_arm', 'sheng_display_standby_notify',
        'sheng_display_standby_wait_awake', 'sheng_display_standby_can_scanout'))
    return (head + aliases + helpers + family + methods + 'int main(int argc,char **argv) {'
            + setup + CASE)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', type=Path, required=True, help='materialized source root')
    parser.add_argument('--overlay', type=Path, help='optional local overlay on the materialized sources')
    parser.add_argument('--asan', action='store_true')
    args = parser.parse_args()
    cases = ('normal', 'lost', 'quick', 'reject', 'sleep', 'midSleep', 'snapshot', 'solid', 'cancel')
    with tempfile.TemporaryDirectory(prefix='sheng-black-') as folder:
        src = Path(folder) / 'black.cpp'
        exe = src.with_suffix('.exe' if os.name == 'nt' else '')
        src.write_text(get_source(args.top, args.overlay), encoding='utf-8')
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
        subprocess.run([os.environ.get('CXX', 'c++'), *flags, str(src), '-o', str(exe)], check=True)
        for case in cases:
            result = subprocess.run([str(exe), case], capture_output=True, timeout=15)
            if result.returncode != 0:
                raise RuntimeError(f'{case} failed ({result.returncode})\n'
                                   + (result.stdout + result.stderr).decode(errors='replace'))
            print(f'PASS active scanout to black: {case}')


if __name__ == '__main__':
    main()
