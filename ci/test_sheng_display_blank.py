#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run an active A -> black swap through the actual driver and board backend.

Extract the pinned iPadOS 27 family queue implementation and the driver's
swap, validation, retirement, cancellation and latch methods. The mock CPU
clock, register bank and standby state are controlled by the test. The real
slot allocator uses mock physical mappings and GPU fences. Apple's external
completeCurrentSwap() is a counter, ScanReturn tracks the expected hand-back.
"""
import argparse
import ast
import json
import os
from pathlib import Path
import subprocess
import tempfile
import tomllib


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
struct IOService {};
constexpr IOReturn kIOReturnUnsupported=-1;
template<class... Args> void native_legacy_pm_observed(Args...) {}
struct IOMobileFramebufferLegacy {
    unsigned char self[@SZ@]={};
    unsigned completions=0;
    IOReturn setPowerState(unsigned long, IOService *) {return kIOReturnSuccess;}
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
        const auto *last=pendingSwapRequest();
        while(queuedAfter(last))last=queuedAfter(last);
        assert(last && last==prev);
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


def driver_harness(gop, source, fields, probe):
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
    # Run the board's real validation policy and confirmed-frame callback.
    # Only the physical backlight service is replaced with an event sink.
    confirm = extract(probe, 'void native_legacy_panel_confirmed(bool on) {', '\n}') + '\n}'
    policy = extract(probe, '    const enum lid_display_state display=lid_display_from_swap(', '\n}')
    helpers = helpers.replace(extract(helpers, 'static void native_legacy_swap_validation_observed(', '\n'), """
#include "LidClamshell.h"
static lid_display_state lastDisplay=LidDisplaySame;
static volatile uint32_t native_legacy_visible_frames;
static unsigned backlightOff=0,backlightOn=0;
static void (*sheng_backlight_display)(bool)=[](bool on) {
    if(on)++backlightOn;else ++backlightOff;
};
""" + confirm + """
static void native_legacy_swap_validation_observed(bool accepted,unsigned reason,const void *,const void *) {
""" + policy + """
    lastDisplay=display;
}
""")
    helpers = helpers.replace('static bool PE_parse_boot_argn(const char *, void *out, int len) {', '''
static unsigned halfMode, halfQueries;
static bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if(!strcmp(arg,"offline-legacy-retire"))return false;
    if(!strcmp(arg,"fb-half")) {
        ++halfQueries;
        if(!halfMode)return false;
        assert(len==sizeof(halfMode));memcpy(out,&halfMode,sizeof(halfMode));return true;
    }
''')
    # The upstream mock always returns SDR and hard-codes the GPU format.
    # Run the production iPad transfer, CPU lookup and GPU offer instead.
    helpers = helpers.replace(extract(helpers,'static uint64_t nativeSurfaceStride(', '\n'),
                              extract(source,'static inline uint64_t nativeSurfaceStride(',
                                      'static inline uint8_t nativeReadSurfaceTransfer('))
    helpers = helpers.replace(extract(helpers,'static uint8_t nativeReadSurfaceTransfer(', '\n'),
                              extract(source,'static inline uint8_t nativeReadSurfaceTransfer(',
                                      'static bool nativeReadSurfaceVideo('))
    helpers += '\n#include "NativeHalfCodes.h"\n#define IOMalloc malloc\n#define IOFree(p,n) free(p)\n'
    helpers += extract(source, 'static uint32_t nativeHalfOfferFormat()',
                       '#if defined(NATIVE_LEGACY_MACOS)')
    helpers += '\n#undef IOMalloc\n#undef IOFree\n'
    helpers = helpers.replace('static bool native_legacy_prepare_scanout() { return true; }',
                              'static bool prepareOk=true;'
                              'static bool native_legacy_prepare_scanout() { return prepareOk; }')
    helpers = helpers.replace('return gNowUs * 24ULL;', 'return gNowUs * 1000ULL;')
    helpers = helpers.replace('static void sheng_display_standby_wait_awake(void) {}', """
bool sheng_display_standby_wait_awake(void) { ++waitCount;return !asleep; }
extern "C" bool sheng_display_standby_can_scanout(void) { return !asleep; }
static bool sheng_display_standby_scanout_begin(void **t) {*t=nullptr;return !asleep;}
static void sheng_display_standby_scanout_end(void *) {}
""")
    helpers += """
#include "NativeLatchSchedule.h"
#include "TouchLid.h"
#include <string>
#include "NativeScanReturn.h"
static uint64_t mapped[native_dpu::kMaxDirectSlots]={};
static unsigned mapFailures=0, mapSkip=0, mappingCalls=0;
static uint32_t native_ufs_dpu_map(unsigned slot,const uint64_t *pages,unsigned count) {
    assert(slot<native_dpu::kMaxDirectSlots && pages && count);
    ++mappingCalls;
    if(mapSkip)--mapSkip;
    else if(mapFailures){--mapFailures;return 0;}
    mapped[slot]=pages[0];
    return 0x10000000u+slot*0x04000000u;
}
// SHENG_DPU9_HOST_TEST exposes a void** in place of the kernel descriptor.
static bool retainCompanion(uint64_t pa,IOMemoryDescriptor **out,uint32_t *size,
                            uint32_t *offset,uint32_t *pitch,uint32_t *flags) {
    void *p=nullptr;
    bool ok=native_dpu_retain_ubwc_companion(pa,&p,size,offset,pitch,flags);
    *out=static_cast<IOMemoryDescriptor *>(p);
    return ok;
}
#define native_dpu_retain_ubwc_companion retainCompanion
static void absolutetime_to_nanoseconds(uint64_t time,uint64_t *ns){*ns=time;}
static uint32_t native_legacy_scan_return[3]={}, native_legacy_latch_stats[3]={};
static uint32_t native_legacy_swap_timeouts=0;
static void native_legacy_retirement_observed(void *){}
template<class...Args> void IOLog(Args...){ assert(false && "overlap"); }
template<class...Args> void gpuTraceEvent(Args...){}
enum {GpuTraceDisplayLatch};
"""

    display=extract(test,'struct Timer {','    void finishTransfer(')
    display=display.replace(extract(display,'    static uint32_t halfOfferFormat()', '\n'),
                            extract(source,'    static uint32_t halfOfferFormat()', '    // The refresh tick'))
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
    bool autoKick=false;
    void kickSwapQueue(){
        ++kicks;
        if(autoKick && !transferred && pendingSwapRequest())
            assert(kickOnceMultiLayer(pendingSwapRequest()));
    }
    void flipStagedNow(){assert(false);}
    bool holdGPU=false;
    bool gpuWroteLayers(const OriginalLegacySwapRequest*,const int*,unsigned count,E1Snapshot*){return !count || !holdGPU;}
    void disarmFenceWatch(){}
    bool fenceWatchArmed=false;
    unsigned native_legacy_e1_stats[14]={};
    void advanceStagedFence(){assert(false);}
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
    display+=extract(source,'    void fenceTick(bool fromIrq=', '    void flipStagedNow()')
    display+=extract(source,'    int directSlot(OSObject *surface,','    // Multi-layer GPU fence wait')
    display+=extract(source,'    void flip(uint32_t iova,','    // The slot that holds this surface')
    display+=extract(source,'    // Multi-layer direct scanout execution path.', '    void kickOnce() {')
    display+=extract(source,'    bool validateSwapMultiLayer(', '    bool validateSwap(')
    display+=extract(source,'    IOReturn setPowerState(unsigned long ordinal,IOService *device)',
                     '    // The explicit offline system-client').replace(' override', '')
    display+=extract(source,'    uint64_t pendingSwapTime;', '#if defined(NATIVE_LEGACY_CANCEL_SWAPS)')
    cancel=extract(source,'    bool cancelSwapsAfterTimeout() override {','\n    }\n#endif')+'\n    }\n'
    display+=cancel.replace(' override','').replace('if(latchRequest && phase1){Phase1Write update;obsInc(4);}', '')
    latch=extract(source,'    void latchTick()', '    bool vsyncWanted()')
    latch=latch[:latch.index('        if(phase1) {')]+latch[latch.index('        const uint32_t us=uint32_t(ns/1000);'):]
    display+=latch+'\n};\n'
    display=display.replace('__asm__ volatile("dsb sy" ::: "memory");','')
    req=extract(test,'static OriginalLegacySwapRequest makeMlReq(', 'int main() {')

    helpers+='\nstatic void native_adreno_disarm_display_watch(){assert(false);}\n'
    helpers+='static void IOSleep(unsigned){ assert(false); }\n'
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
    halfMode=c=="halfLinear"?1u:c=="halfDefault"?0u:@BOARD_HALF@u;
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
    for(int i=0;i<4;++i)state.shownSlots[i]=state.pendingSlots[i]=state.stagedSlots[i]=-1;
    d.ml=&state;
    d.directBoot=false;
    constexpr int oldSlot=0;
    const auto pa=layers[0].surface.first;
    IOMemoryDescriptor A(pa,bootBuf.size());
    FakeSurface initial(&A,3048,2032,stride,bootBuf.size(),0x42475241U,0);
    state.slotMask=1u<<oldSlot;
    assert(d.directSlot(&initial,&A)==oldSlot && mapped[oldSlot]==pa);
    assert(state.slots[oldSlot].iova==layers[0].iova);
    const bool pressure=c=="slotPressure" || c=="cancelRestore";
    state.slotMask|=(1u<<8) | (pressure?0u:(1u<<3));
    d.shownSlot=state.shownSlots[0]=oldSlot;
    state.curLayerState[0]=state.valLayerState[0]={true,layers[0].format,layers[0].transfer,
        stride,layers[0].geom,layers[0].video,layers[0].ubwc};
    state.curBackground=state.valBackground=0xff000000u;
    state.lastFrameCounter=mock.mdp[0x350ac];
    state.haveFrameCounter=true;
    OriginalLegacySwapRequest prev{};
    d.noteScanTaken(&prev,&A);
    d.scanReturnRetired(&prev);
    assert(d.scanReturn.lastShown()==&A);
    OSObject *empty[4]={};
    uint32_t rects[4][4]={};
    auto req=makeMlReq(empty,rects,rects,0x8000000fu,0,0xff000000u,3048,2032);
    const bool continuous=c=="halfPresent" || c=="halfLinear" || c=="halfDefault";
    const bool fp16=continuous || c=="halfReject" || c=="halfRoute";
    const uint32_t pitch=fp16?24576u:stride;
    IOMemoryDescriptor B(0x950000000ull,pitch*2032u);
    FakeSurface bright(&B,3048,2032,pitch,pitch*2032u,fp16?0x52476841U:0x42475241U,0);
    OSObject *pages[4]={&bright};
    uint32_t full[4][4]={{0,0,3048,2032}};
    if(c=="blockRows" || c=="blockPlane" || c=="rowControls") {
        constexpr uint32_t row=3056*4, block=16*row, bytes=row*2032;
        B.len=bytes;
        bright.alloc=bytes; bright.fmt=0x26424741u;
        bright.stride=block; bright.planes=c=="blockPlane"?1u:0u;
        if(c=="rowControls") {
            for(unsigned ordinary:{row,12288u}) {
                bright.stride=ordinary;
                assert(nativeSurfaceStride(&bright)==ordinary);
            }
            bright.stride=block;
            for(unsigned unrelated:{0x42475241u,0x52476841u,0x6c313072u}) {
                bright.fmt=unrelated;
                assert(nativeSurfaceStride(&bright)==block);
            }
            bright.fmt=0x26424741u;
            bright.planes=2;assert(nativeSurfaceStride(&bright)==block);
            bright.planes=1;bright.alloc=bytes+4096;
            assert(nativeSurfaceStride(&bright)==block);
            bright.planes=0;bright.alloc=bytes-1;
            assert(nativeSurfaceStride(&bright)==block);
            bright.alloc=bytes;
            for(unsigned wrong:{block+1u,block-16u,block+1024u}) {
                bright.stride=wrong;assert(nativeSurfaceStride(&bright)==wrong);
            }
            bright.stride=block; B.len=bytes-1;
            auto small=makeMlReq(pages,full,full,0x8000000fu,0,0xff000000u,3048,2032);
            assert(!d.validateSwapMultiLayer(&small));
            return 0;
        }
        auto tiled=makeMlReq(pages,full,full,0x8000000fu,0,0xff000000u,3048,2032);
        if(!d.validateSwapMultiLayer(&tiled)) {
            fprintf(stderr,"rejected &BGA row=%llu expected=%u\n",
                    (unsigned long long)nativeSurfaceStride(&bright),row);
            return 4;
        }
        assert(nativeSurfaceStride(&bright)==row);
        d.place(&tiled);
        assert(d.kickOnceMultiLayer(&tiled) && d.latchRequest==&tiled);
        ++mock.mdp[0x350ac];mock.mdp[flushReg]=0;gNowUs+=8000;d.latchTick();
        assert(d.completions==1 && d.shownSlot>=0 && state.slots[d.shownSlot].surface==&bright);
        assert(state.curLayerState[0].stride==row && gDpu9.lastPlan.count==2);
        for(unsigned i=0;i<2;++i) {
            auto base=sm8550_dpu9::ssppBase(gDpu9.lastPlan.items[i].pipe);
            assert(mock.mdp[base+sm8550_dpu9::kSsppSrcYstride0]==row);
        }
        return 0;
    }
    auto next=(c=="solid" || c=="wakePrepare" || c=="solidRetry" || c=="solidPm")
                          ? makeMlReq(empty,rects,rects,0x8000000fu,0,0xff778899u,3048,2032)
                          : makeMlReq(pages,full,full,0x8000000fu,0,0xff000000u,3048,2032);
    if(fp16) {
        d.directPagesCap=native_dpu::kMaxSlotPages;
        state.fp16Enabled=(ops->capabilities & native_dpu::kCapFp16Rgha)!=0;
        const bool encoded=c=="halfPresent";
        if(continuous) {
            const uint64_t gray=0x3c00380038003800ull;
            uint32_t pixel=0;
            assert(convertHalfRows(&pixel,4,4,&gray,8,8,1,1));
            const auto expected=encoded?0xff808080u:0xffbcbcbcu;
            if(pixel!=expected) {
                fprintf(stderr,"fb-half=%u gray=%u expected=%u\n",halfMode,pixel&255u,expected&255u);
                return 2;
            }
            assert(d.halfOfferFormat()==(encoded?NGP_RGBA16F_ENCODED:NGP_RGBA16F_LINEAR));
            // All FP16 bit patterns in all three components, with odd source
            // alignment and independent padding. Never write the row margin.
            constexpr unsigned w=256, h=256, pitchIn=w*8+1;
            std::vector<uint8_t> src(pitchIn*h,0);
            std::vector<uint32_t> dst((w+1)*h,0xdeadbeef);
            for(unsigned i=0;i<65536u;++i) {
                const uint64_t p=i|(uint64_t(i^0x8000u)<<16)|(uint64_t(i^0xffffu)<<32);
                memcpy(&src[(i/w)*pitchIn+8*(i%w)],&p,8);
            }
            assert(convertHalfRows(dst.data(),dst.size()*4,(w+1)*4,src.data(),src.size(),pitchIn,w,h));
            for(unsigned i=0;i<65536u;++i) {
                const uint32_t r=native_half::code(i,encoded),g=native_half::code(i^0x8000u,encoded);
                const uint32_t b=native_half::code(i^0xffffu,encoded);
                assert(dst[(i/w)*(w+1)+(i%w)]==(0xff000000u|(r<<16)|(g<<8)|b));
            }
            for(unsigned y=0;y<h;++y)assert(dst[y*(w+1)+w]==0xdeadbeef);
            assert(!convertHalfRows(&pixel,4,4,&gray,7,8,1,1));
            assert(!convertHalfRows(&pixel,4,4,&gray,8,UINT64_MAX-7,1,2));
            assert(!convertHalfRows(&pixel,4,4,&gray,8,8,0,1));
        }
        const unsigned frames=continuous?120:8;
        const auto fast=gDpu9.fastFlips;
        const auto direct=native_legacy_direct[0];
        const auto visibleBefore=native_legacy_visible_frames;
        IOMemoryDescriptor C(0x960000000ull,pitch*2032u);
        FakeSurface alternate(&C,3048,2032,pitch,pitch*2032u,0x52476841U,0);
        static unsigned attempts=0;
        if(c=="halfReject")hooked.presentWithBackground=[](void*,const native_dpu::LayerDesc*,uint32_t,uint32_t,bool,uint64_t*){++attempts;return false;};
        if(c=="halfRoute")hooked.canScanout=[](void*,const native_dpu::LayerDesc*,uint32_t){return false;};
        for(unsigned frame=0;frame<frames;++frame) {
            pages[0]=frame%2?&alternate:&bright;
            auto visible=makeMlReq(pages,full,full,0x8000000fu,0,0xff000000u,3048,2032);
            bool valid=d.validateSwapMultiLayer(&visible);
            if(c=="halfRoute") {assert(!valid);continue;}
            assert(valid);
            d.place(&visible);
            assert(d.kickOnceMultiLayer(&visible));
            if(c=="halfReject") {
                assert(!d.latchRequest && !d.pendingSwapRequest() && d.completions==frame+1);
                assert(d.shownSlot==oldSlot && d.isSlotPinned(oldSlot));
            } else {
                assert(d.latchRequest==&visible);
                ++mock.mdp[0x350ac];mock.mdp[flushReg]=0;gNowUs+=8000;
                d.latchTick();
                assert(d.shownSlot>=0 && d.completions==frame+1);
                assert(state.slots[d.shownSlot].surface==pages[0]);
                assert(state.curLayerState[0].transfer==(encoded?0u:1u));
                assert(gDpu9.lastPlan.count==2u);
                for(unsigned i=0;i<2;++i) {
                    auto base=sm8550_dpu9::ssppBase(gDpu9.lastPlan.items[i].pipe);
                    assert(mock.mdp[base+sm8550_dpu9::kSsppFp16Rec0Offset]==(encoded?0u:0x10u));
                }
            }
        }
        assert(native_legacy_formats[2]==frames);
        assert(native_legacy_visible_frames==visibleBefore+(continuous?frames:0u));
        if(continuous) {
            assert(native_legacy_direct[0]==direct+frames && gDpu9.fastFlips==fast+frames-1);
            if(halfQueries!=1u) {
                fprintf(stderr,"fb-half boot queries=%u for %u direct frames\n",halfQueries,frames);
                return 3;
            }
        }
        if(c=="halfRoute")assert(native_legacy_swapstat[0]==0);
        if(c=="halfReject")assert(attempts==8);
        assert(native_legacy_direct[7]==0 && native_legacy_swapstat[7]==0);
        assert(native_legacy_formats[7]==0 && native_legacy_formats[9]==0);
        return 0;
    }
    const bool directABC=c=="visibleCancel" || pressure;
    if(directABC)req=next;
    if(c.rfind("bg",0)==0)req=makeMlReq(empty,rects,rects,0x8000000fu,0,0xff00ff11u,3048,2032);
    if(c=="colorOnly")req=makeMlReq(empty,rects,rects,0x80000000u,0,0xff113377u,3048,2032);
    OSObject *overlayOnly[4]={nullptr,&bright};
    uint32_t overlayRects[4][4]={{},{0,0,128,128}};
    if(c=="cursorPartial")req=makeMlReq(overlayOnly,overlayRects,overlayRects,2u,0,0u,3048,2032);
    assert(d.validateSwapMultiLayer(&req));
    d.place(&req);
    assert(d.pendingSwapRequest()==&req && d.validatedCount()==1);
    const auto eventBase=gReleaseEvents;
    auto show=[&](const char *phase) {
        printf("%s FLUSH=%08x count=%u blanked=%d old_busy=%d pin=%d shown=%d latch=%d pending=%d standby=%u releaseEvents=%u completed=%u scanback=%d overlap=%u\n",
           phase,mock.mdp[flushReg],mock.mdp[0x350ac],gDpu9.blanked,ops->scanoutBusy(ops->context,pa),
           d.isSlotPinned(oldSlot),d.shownSlot,d.latchRequest==&req,d.pendingSwapRequest()==&req,
           standby,gReleaseEvents-eventBase,d.completions,d.scanReturn.back(&A),native_legacy_scan_return[2]);
        printf("MMIO=%u wake=%u wait=%u requestedOff=%u panelOff=%u\n",mmio,wakeCount,waitCount,
               unsigned(gPanelBlanked),unsigned(native_legacy_panel_off));
        fflush(stdout);
    };
    auto checkTouch=[](bool allow) {
        // Exercise the same panel word that the IRQ and feed paths consume.
        touch_lid_gate gate=TOUCH_LID_GATE_INIT;
        touch_lid_feed feed=TOUCH_LID_FEED_INIT;
        const bool off=touch_panel_off_word(native_legacy_panel_off);
        assert(touch_lid_gate_step(&gate,off)==(allow?TouchLidPass:TouchLidRelease));
        assert(touch_lid_feed_step(&feed,off)==(allow?TouchLidFeed:TouchLidLift));
        assert(touch_lid_gate_step(&gate,off)==(allow?TouchLidPass:TouchLidDrop));
        assert(touch_lid_feed_step(&feed,off)==(allow?TouchLidFeed:TouchLidSkip));
    };
    auto cancel=[&]() {
        gNowUs+=5000001;
        assert(d.cancelSwapsAfterTimeout());
        d.removeCancelled(); // The original family discards its own queue.
        d.latchTick();
        assert(!d.latchRequest && !d.transferred && !d.validatedCount());
    };
    auto enqueue=[&](OriginalLegacySwapRequest &r) {
        assert(d.validateSwapMultiLayer(&r));
        d.place(&r);
        assert(d.kickOnceMultiLayer(&r));
        assert(d.latchRequest==&r);
    };
    auto tick=[&](bool advance, bool clear) {
        if(advance) ++mock.mdp[0x350ac];
        if(clear) mock.mdp[flushReg]=0;
        gNowUs+=8000;
        d.latchTick();
    };
    show("start");
    if(c.rfind("pmBlank",0)==0) {
        // Two black offers within the worker debounce. PM-off interrupts
        // the second FLUSH. Only a queued final wake warrants un-parking.
        assert(d.kickOnceMultiLayer(&req));tick(true,true);
        assert(gPanelBlanked && state.confirmedBlack && gDpu9.blanked);
        auto again=makeMlReq(empty,rects,rects,0x8000000fu,0,0xff000000u,3048,2032);
        auto end=again;
        enqueue(again);
        const bool wake=c!="pmBlankOnly" && c!="pmBlankRevoke";
        auto queueBright=[&]() {assert(d.validateSwapMultiLayer(&next));d.append(&again,&next);};
        if(c!="pmBlankOff" && c!="pmBlankOnly")queueBright();
        if(c=="pmBlankRevoke"){assert(d.validateSwapMultiLayer(&end));d.append(&next,&end);}
        assert(d.setPowerState(0,nullptr)==kIOReturnSuccess && state.pmOff);
        if(c=="pmBlankOff")queueBright();
        d.autoKick=true;
        for(unsigned i=0;i<70;++i)tick(false,false);
        asleep=c!="pmBlankReady";
        const auto before=wakeCount;
        assert(d.setPowerState(1,nullptr)==kIOReturnSuccess && !state.pmOff);
        checkTouch(false);
        if(!wake) {
            assert(wakeCount==before);
            tick(true,true);
            assert(d.completions==1 && d.latchRequest==&again && gPanelBlanked);
            cancel();
            assert(gPanelBlanked && !d.pendingSwapRequest());
            return 0;
        }
        if(wakeCount>before)asleep=false;
        tick(true,true);
        assert(d.completions==2 && d.latchRequest==&next && gPanelBlanked);
        checkTouch(false);
        tick(true,true);
        assert(!d.pendingSwapRequest() && !d.latchRequest && d.completions==3 && !gPanelBlanked);
        checkTouch(true);
        return 0;
    }
    if(c.rfind("cancelLight",0)==0) {
        const bool quick=c=="cancelLightQuick";
        assert(d.kickOnceMultiLayer(&req));
        if(quick){assert(d.validateSwapMultiLayer(&next));d.append(&req,&next);}
        tick(true,true);
        assert(state.confirmedBlack && gDpu9.blanked && gPanelBlanked!=quick);
        if(!quick){assert(d.validateSwapMultiLayer(&next));d.place(&next);}
        assert(backlightOn==1);
        const auto off=backlightOff, sleeps=standby;
        const bool armed=c=="cancelLightArmed";
        d.holdGPU=!armed;
        assert(d.kickOnceMultiLayer(&next) && d.transferred);
        assert(armed==!!d.latchRequest && armed==!!mock.mdp[flushReg]);
        auto end=makeMlReq(empty,rects,rects,0x8000000fu,0,0xff000000u,3048,2032);
        if(c=="cancelLightThenDark"){assert(d.validateSwapMultiLayer(&end));d.append(&next,&end);}
        cancel();
        assert(!d.pendingSwapRequest() && !state.reservedSlotMask && d.completions==1);
        if(armed) {
            assert(state.cancelledMask && d.isSlotPinned(8) && backlightOff==off && standby==sleeps);
        } else {
            assert(!state.cancelledMask && gPanelBlanked && backlightOff==off+1 && standby==sleeps+1);
            checkTouch(false);
        }
        d.holdGPU=false;
        auto retry=makeMlReq(pages,full,full,0x8000000fu,0,0xff000000u,3048,2032);
        enqueue(retry);tick(true,true);
        assert(d.completions==2 && !gPanelBlanked && !state.cancelledMask && !d.pendingSwapRequest());
        checkTouch(true);
        return 0;
    }
    if(c.rfind("firstWake",0)==0) {
        if(c=="firstWakeSolid")next=makeMlReq(empty,rects,rects,0x8000000fu,0,0xffdddd88u,3048,2032);
        assert(d.kickOnceMultiLayer(&req));
        assert(d.validateSwapMultiLayer(&next));d.append(&req,&next);
        tick(true,true);
        assert(gDpu9.blanked && state.confirmedBlack && !gPanelBlanked && d.pendingSwapRequest()==&next);
        if(c=="firstWakeMap")mapFailures=2;
        else if(c=="firstWakeAsleep")asleep=true;
        else hooked.presentWithBackground=[](void*,const native_dpu::LayerDesc*,uint32_t,uint32_t,bool,uint64_t*){return false;};
        d.autoKick=true;
        assert(d.kickOnceMultiLayer(&next));hooked=*ops;asleep=false;
        assert(state.wakeRetryPending && d.latchTimer->us==8000u && d.completions==1);
        assert(!d.latchRequest && !backlightOff);
        tick(true,true);
        assert(d.latchRequest==&next && !state.wakeRetryPending);
        tick(true,true);
        assert(d.completions==2 && !gPanelBlanked && !gDpu9.blanked && !backlightOff);
        checkTouch(true);
        return 0;
    }
    if(c=="replaceWake" || c=="partialWake" || c=="replaceWakeBefore") {
        assert(d.kickOnceMultiLayer(&req));tick(true,true);
        assert(state.confirmedBlack && gPanelBlanked);
        assert(d.validateSwapMultiLayer(&next));d.place(&next);
        OSObject *replacement[4]={&initial};
        const bool partial=c=="partialWake";
        auto newer=partial?makeMlReq(empty,rects,rects,0x80000000u,0,0xff112233u,3048,2032)
                          :makeMlReq(replacement,full,full,0x8000000fu,0,0xff000000u,3048,2032);
        auto append=[&]() {assert(d.validateSwapMultiLayer(&newer));d.append(&next,&newer);};
        if(c=="replaceWakeBefore")append();
        mapFailures=2;
        d.autoKick=true;
        assert(d.kickOnceMultiLayer(&next));
        if(c!="replaceWakeBefore") {
            assert(state.wakeRetryPending);
            append();tick(true,true);
        }
        if(partial) {
            // A background delta still needs the primary page of its predecessor.
            assert(d.latchRequest==&next && d.completions==1);
            tick(true,true);
        }
        assert(d.latchRequest==&newer && d.completions==2 && !state.wakeRetryPending);
        tick(true,true);
        assert(!d.pendingSwapRequest() && d.completions==3 && !gPanelBlanked);
        assert(d.shownSlot>=0 && state.slots[d.shownSlot].memory==(partial?&B:&A));
        assert(state.curBackground==(partial?0xff112233u:0xff000000u));
        checkTouch(true);
        return 0;
    }
    if(c=="queuedOrder" || c=="quickDrop") {
        // A is a real black latch whose sleep was revoked by a future
        // visible frame. B is never accepted by the hardware.
        auto rejected=makeMlReq(empty,rects,rects,0x8000000fu,0,0xff00ff11u,3048,2032);
        auto primary=makeMlReq(pages,full,full,1u,0,0u,3048,2032);
        auto color1=makeMlReq(empty,rects,rects,0x80000000u,0,0xff123456u,3048,2032);
        auto color2=makeMlReq(empty,rects,rects,0x80000000u,0,0xffabcdefu,3048,2032);
        auto append=[&](auto &before,auto &after) {
            assert(d.validateSwapMultiLayer(&after));d.append(&before,&after);
        };
        append(req,rejected);
        if(c=="queuedOrder"){append(rejected,primary);append(primary,color1);}
        assert(d.kickOnceMultiLayer(&req));tick(true,true);
        assert(gDpu9.blanked && !gPanelBlanked && !backlightOff);
        // Last in the queue, but reuses the first physical plan slot.
        if(c=="queuedOrder")append(color1,color2);
        hooked.presentWithBackground=[](void*,const native_dpu::LayerDesc*,uint32_t,uint32_t,bool,uint64_t*){return false;};
        assert(d.kickOnceMultiLayer(&rejected));
        if(c=="quickDrop") {
            d.autoKick=true;
            for(unsigned delay:{8000u,32000u,128000u}) {
                assert(state.wakeRetryPending && d.latchTimer->us==delay && !backlightOff);
                gNowUs+=delay;d.latchTick();
            }
            assert(d.completions==2 && !d.pendingSwapRequest());
            assert(gPanelBlanked && backlightOff==1 && standby==1);
            checkTouch(false);
            return 0;
        }
        hooked=*ops;
        assert(d.completions==2 && !state.wakeRetryPending);
        assert(!state.wantedBlack && !backlightOff && state.valLayerState[0].active);
        assert(state.valBackground==0xffabcdefu && state.curBackground==0xff000000u);
        for(auto *r:{&primary,&color1,&color2}) {
            assert(d.pendingSwapRequest()==r && d.kickOnceMultiLayer(r) && d.latchRequest==r);
            tick(true,true);
            assert(state.curBackground==(r==&primary?0xff000000u:r==&color1?0xff123456u:0xffabcdefu));
            assert(state.curLayerState[0].active && d.shownSlot>=0 && state.slots[d.shownSlot].memory==&B);
            assert(!d.scanReturn.back(&B) && !gPanelBlanked && !backlightOff);
        }
        assert(!d.pendingSwapRequest() && d.completions==5 && !d.validatedCount());
        return 0;
    }
    if(c.rfind("bg",0)==0) {
        // C explicitly disables plane 0 but does not supply a background.
        // Its predecessor B is either refused, cancelled, or actually latched.
        auto tail=makeMlReq(empty,rects,rects,1u,1u,0u,3048,2032);
        const bool pre=c=="bgQueued" || c=="bgAccepted";
        if(pre){assert(d.validateSwapMultiLayer(&tail));d.append(&req,&tail);}
        if(c=="bgQueued" || c=="bgRejected")
            hooked.presentWithBackground=[](void*,const native_dpu::LayerDesc*,uint32_t,uint32_t,bool,uint64_t*){return false;};
        assert(d.kickOnceMultiLayer(&req));hooked=*ops;
        if(c=="bgCancelled")cancel();
        if(c=="bgAccepted")tick(true,true);
        const uint32_t bg=c=="bgAccepted"?0xff00ff11u:0xff000000u;
        assert(state.valBackground==bg && state.curBackground==bg);
        if(!pre){assert(d.validateSwapMultiLayer(&tail));d.place(&tail);}
        assert(d.pendingSwapRequest()==&tail && state.wantedBlack==(c=="bgAccepted"?nullptr:&tail));
        assert(d.kickOnceMultiLayer(&tail) && d.latchRequest==&tail);
        tick(true,true);
        assert(state.curBackground==bg && gDpu9.lastLayout.background==bg && !d.pendingSwapRequest());
        assert(gPanelBlanked==(c!="bgAccepted"));
        checkTouch(!gPanelBlanked);
        return 0;
    }
    if(c=="colorOnly" || c=="cursorPartial") {
        assert(d.kickOnceMultiLayer(&req));
        assert(mock.mdp[flushReg] && !d.completions && d.latchRequest==&req);
        assert(state.curBackground==0xff000000u && !state.curLayerState[1].active);
        tick(false,true);
        assert(!d.completions && d.latchRequest==&req);
        tick(true,true);
        assert(d.completions==1 && d.shownSlot==oldSlot && !d.scanReturn.back(&A));
        if(c=="colorOnly") {
            assert(state.curBackground==0xff113377u && gDpu9.lastLayout.background==0xff113377u);
            return 0;
        }
        // Keep both pages, move just plane 1. The existing cursor shortcut
        // must still work. Changing the background too needs a real latch.
        assert(state.curLayerState[1].active && state.shownSlots[1]>=0);
        const auto oldMappings=mappingCalls;
        uint32_t dst[4][4]={{},{32,128,128,128}};
        auto moved=makeMlReq(overlayOnly,overlayRects,dst,2u,0,0u,3048,2032);
        assert(d.validateSwapMultiLayer(&moved));d.place(&moved);
        assert(d.kickOnceMultiLayer(&moved) && d.completions==2 && !d.latchRequest);
        assert(state.curLayerState[1].geom.dx==32 && state.curLayerState[1].geom.dy==128);
        tick(true,true);
        for(unsigned i=0;i<64;++i) {
            dst[1][0]=64u+i;
            auto color=makeMlReq(overlayOnly,overlayRects,dst,0x80000002u,0,0xff112200u+i,3048,2032);
            enqueue(color);
            assert(state.curBackground!=0xff112200u+i);
            tick(true,true);
            assert(d.completions==3+i && d.shownSlot==oldSlot && !d.scanReturn.back(&A));
            assert(state.curBackground==0xff112200u+i && state.curLayerState[1].geom.dx==64u+i);
            assert(!d.latchRequest && !d.pendingSwapRequest() && mappingCalls==oldMappings);
        }
        return 0;
    }
    if(c=="lostSource" || c=="lostSourceQueued" || c.rfind("map",0)==0) {
        assert(d.kickOnceMultiLayer(&req));tick(true,true);
        assert(gPanelBlanked && gDpu9.blanked && d.completions==1 && backlightOff==1);
        auto tail=makeMlReq(empty,rects,rects,2u,2u,0u,3048,2032);
        IOMemoryDescriptor C(0x970000000ull,128*128*4);
        FakeSurface overlay(&C,128,128,512,128*128*4,0x42475241U,0);
        const bool multi=c=="mapMulti" || c=="mapSecond";
        if(multi) {
            OSObject *mixed[4]={&bright,&overlay};
            uint32_t rect[4][4]={{0,0,3048,2032},{0,0,128,128}};
            next=makeMlReq(mixed,rect,rect,0x8000000fu,0,0xff000000u,3048,2032);
        }
        assert(d.validateSwapMultiLayer(&next));d.place(&next);
        if(c=="lostSourceQueued"){assert(d.validateSwapMultiLayer(&tail));d.append(&next,&tail);}
        const auto mappings=mappingCalls;
        if(c=="lostSource" || c=="lostSourceQueued" || c=="mapInvalid") {
            if(c=="mapInvalid")++B.basePa;
            else bright.mem=nullptr; // invalid after validation, never retry
            assert(d.kickOnceMultiLayer(&next));bright.mem=&B;
            assert(!state.wakeRetryPending && mappingCalls==mappings && d.completions==2);
        } else {
            d.autoKick=true;
            mapSkip=c=="mapSecond"?1u:0u;
            mapFailures=multi?1u:c=="mapExhaust"?8u:2u;
            assert(d.kickOnceMultiLayer(&next));
            for(unsigned i=0;i<(c=="mapExhaust"?3u:1u);++i) {
                assert(state.wakeRetryPending && !state.reservedSlotMask && !state.allocatingSlotMask);
                assert(d.completions==1 && d.pendingSwapRequest()==&next && !d.latchRequest && !C.prepared);
                assert(B.prepared==(c=="mapSecond"?1:0));
                assert(d.latchTimer->us==(8000u<<(2*i)));
                gNowUs+=d.latchTimer->us;d.latchTick();
            }
            assert(!mapFailures && !state.wakeRetryPending && !state.reservedSlotMask);
            if(c!="mapExhaust") {
                assert(d.latchRequest==&next && d.completions==1 && gPanelBlanked);
                tick(true,true);
                assert(!gPanelBlanked && !gDpu9.blanked && !d.pendingSwapRequest() && d.completions==2);
                assert(state.curLayerState[0].active && state.curLayerState[1].active==multi);
                assert(B.prepared==1 && C.prepared==int(multi));
                checkTouch(true);
                return 0;
            }
            assert(mappingCalls==mappings+8 && !B.prepared && d.completions==2 && !d.pendingSwapRequest());
        }
        assert(!state.valLayerState[0].active && !state.curLayerState[0].active && gPanelBlanked);
        if(c!="lostSourceQueued")assert(backlightOff==2 && !d.pendingSwapRequest());
        const auto earlyOns=backlightOn;
        if(c!="lostSourceQueued"){assert(d.validateSwapMultiLayer(&tail));d.place(&tail);}
        assert(backlightOn==earlyOns && state.wantedBlack==&tail && d.pendingSwapRequest()==&tail);
        assert(d.kickOnceMultiLayer(&tail) && d.latchRequest==&tail);tick(true,true);
        assert(d.completions==3 && !d.pendingSwapRequest() && !state.wakeRetryRequest);
        assert(gPanelBlanked && gDpu9.blanked && !native_legacy_scan_return[2]);
        checkTouch(false);
        return 0;
    }
    if(c=="normal")checkTouch(true); // Validation is intent only.
    assert(ops->scanoutBusy(ops->context,pa) && d.isSlotPinned(oldSlot) && !d.scanReturn.back(&A));
    if(c=="sleep")asleep=true;
    const auto preIO=mmio;
    assert(d.kickOnceMultiLayer(&req));
    show("submit");
    assert(!backlightOff); // neither validation nor submitting FLUSH means black is visible
    assert(waitCount==unsigned(directABC) && gReleaseEvents==eventBase && !standby);
    if(c=="queueFull") {
        // Keep the first FLUSH pending, then fill every remaining plan.
        constexpr unsigned capacity=Display::MultiLayerState::kPlanSlots;
        std::vector<OriginalLegacySwapRequest> queued(capacity-1u);
        auto *last=&req;
        for(unsigned i=0;i<queued.size();++i) {
            ++gNowUs;
            const uint32_t bg=i+1==queued.size()?0xff000000u:0xff448800u+i;
            queued[i]=makeMlReq(empty,rects,rects,0x8000000fu,0,bg,3048,2032);
            assert(d.validateSwapMultiLayer(&queued[i]));
            d.append(last,&queued[i]);last=&queued[i];
        }
        assert(d.validatedCount()==capacity && state.wantedBlack==last);
        const auto wakes=wakeCount;
        assert(!d.validateSwapMultiLayer(&next));
        assert(wakeCount==wakes && state.wantedBlack==last && !state.valLayerState[0].active);
        assert(d.validatedCount()==capacity && !d.mlIsValidated(&next));
        d.autoKick=true;
        for(unsigned i=0;i<capacity;++i) {
            assert(d.mlIsValidated(d.pendingSwapRequest()) && d.latchRequest==d.pendingSwapRequest());
            tick(true,true);
            assert(d.completions==i+1u);
        }
        assert(!d.pendingSwapRequest() && !d.validatedCount() && gPanelBlanked);
        enqueue(next);tick(true,true);
        assert(d.completions==capacity+1u && !gPanelBlanked && d.shownSlot==8);
        return 0;
    }
    if(c=="presentRetry" || c=="solidRetry" || c=="routeRetry" || c=="presentExhaust" ||
       c=="pmDuringWake" || c=="solidPm") {
        assert(lastDisplay==LidDisplayOff);
        tick(true,true);
        assert(gPanelBlanked && gDpu9.blanked && d.completions==1 && backlightOff==1);
        assert(d.validateSwapMultiLayer(&next) && lastDisplay==LidDisplayOn && backlightOn==1);
        d.place(&next);
        d.autoKick=true;
        if(c=="pmDuringWake" || c=="solidPm") {
            assert(d.kickOnceMultiLayer(&next) && d.latchRequest==&next);
            assert(d.setPowerState(0,nullptr)==kIOReturnSuccess && state.pmOff);
            // FLUSH stalls past the standby debounce and the worker sleeps.
            for(unsigned i=0;i<70;++i)tick(false,false);
            asleep=true;
            const auto before=mmio, wakes=wakeCount;
            tick(false,false);
            assert(d.setPowerState(1,nullptr)==kIOReturnSuccess && !state.pmOff);
            assert(wakeCount==wakes+1u && mmio==before && d.latchRequest==&next);
            checkTouch(false);
            asleep=false;
        } else {
            // Refuse at execution after validation succeeded. No second
            // bright swap, input event or manual kick may rescue this frame.
            static unsigned rejected=0;
            if(c=="routeRetry")
                hooked.canScanout=[](void*,const native_dpu::LayerDesc*,uint32_t){++rejected;return false;};
            else hooked.presentWithBackground=[](void*,const native_dpu::LayerDesc*,uint32_t,uint32_t,bool,uint64_t*){
                ++rejected;return false;
            };
            assert(d.kickOnceMultiLayer(&next));
            const bool exhaust=c=="presentExhaust";
            for(unsigned i=0;i<(exhaust?3u:1u);++i) {
                assert(rejected==i+1u && state.wakeRetryPending && state.wakeRetryRequest==&next);
                assert(d.latchTimer->us==(8000u<<(2u*i)) && d.pendingSwapRequest()==&next);
                assert(!d.latchRequest && d.completions==1 && gPanelBlanked && gDpu9.blanked);
                assert(!state.reservedSlotMask && !ops->scanoutBusy(ops->context,B.basePa));
                checkTouch(false);
                if(!exhaust)hooked=*ops;
                gNowUs+=d.latchTimer->us;
                d.latchTick();
            }
            if(exhaust) {
                for(unsigned i=0;i<10;++i)tick(true,true);
                assert(rejected==4 && d.completions==2 && !d.transferred && !d.pendingSwapRequest());
                assert(!state.wakeRetryRequest && !state.wakeRetryPending && !d.latchRequest && gPanelBlanked);
                checkTouch(false);
                hooked=*ops;
                auto fresh=makeMlReq(pages,full,full,0x8000000fu,0,0xff000000u,3048,2032);
                enqueue(fresh);tick(true,true);
                assert(d.completions==3 && !gPanelBlanked && d.shownSlot==8);
                return 0;
            }
        }
        assert(d.latchRequest==&next && gPanelBlanked && d.completions==1);
        assert(backlightOn==1 && backlightOff==1);
        checkTouch(false);
        tick(true,true);
        assert(backlightOn==2 && backlightOff==1);
        assert(!d.pendingSwapRequest() && !d.latchRequest && !state.wakeRetryRequest && d.completions==2);
        assert(!gDpu9.blanked && !gPanelBlanked && d.shownSlot==((c=="solidRetry" || c=="solidPm")?-1:8));
        checkTouch(true);
        return 0;
    }
    if(c=="reject" || c=="sleep") {
        checkTouch(true);
        assert(!backlightOff);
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
        checkTouch(true);
        puts("PASS unsubmitted black dropped without touching hardware or releasing A; next bright succeeded");
        return 0;
    }
    if(c=="lostCancel") {
        // A real counter was observed before cancellation. Losing it for
        // the next black swap must not demote this display to FLUSH-only.
        cancel();
        mock.mdp[0x3526c]=0;
        assert(counter()==0);
        auto black2=makeMlReq(empty,rects,rects,0x8000000fu,0,0xff000000u,3048,2032);
        enqueue(black2);
        tick(false,true);
        show("cancelled-no-counter");
        assert(d.isSlotPinned(oldSlot) && ops->scanoutBusy(ops->context,pa));
        assert(!d.completions && !standby && gReleaseEvents==eventBase);
        assert(d.scanReturn.lastShown()==&A && !d.scanReturn.back(&A));
        mock.mdp[0x3526c]=1;
        tick(false,true); // First valid value is only a baseline.
        assert(d.isSlotPinned(oldSlot) && !d.completions && !standby);
        tick(true,true);
        assert(!d.isSlotPinned(oldSlot) && !ops->scanoutBusy(ops->context,pa));
        assert(d.completions==1 && standby==1 && gReleaseEvents==eventBase+1u);
        assert(d.scanReturn.back(&A) && native_legacy_scan_return[1]==1 && !native_legacy_scan_return[2]);
        return 0;
    }
    if(c=="pmCancel") {
        assert(d.setPowerState(0,nullptr)==kIOReturnSuccess);
        checkTouch(false);
        cancel();
        show("explicit-pm-off");
        checkTouch(false); // A swap cancellation cannot undo an explicit PM request.
        assert(d.setPowerState(1,nullptr)==kIOReturnSuccess);
        checkTouch(true);
        return 0;
    }
    if(c.rfind("wake",0)==0 || c=="pmBlocked" || c=="pmAtLatch") {
        tick(true,true);
        assert(d.completions==1 && !d.pendingSwapRequest() && standby==1 && !wakeCount);
        assert(gDpu9.blanked && gPanelBlanked && d.shownSlot==-1);
        checkTouch(false);
        const bool blocked=c=="pmBlocked";
        if(blocked)assert(d.setPowerState(0,nullptr)==kIOReturnSuccess);
        if(blocked) {
            const auto before=mmio;
            asleep=true;
            assert(d.validateSwapMultiLayer(&next));
            assert(!wakeCount);
            d.place(&next);
            assert(d.kickOnceMultiLayer(&next));
            show("unsubmitted-wake");
            assert(mmio==before && !mock.mdp[flushReg] && !state.wakeRetryPending);
            assert(d.completions==2 && d.shownSlot==-1 && !d.latchRequest && !d.pendingSwapRequest());
            assert(!d.isSlotPinned(8) && !ops->scanoutBusy(ops->context,B.basePa));
            assert(gPanelBlanked);
            checkTouch(false);
            asleep=false;
            assert(d.setPowerState(1,nullptr)==kIOReturnSuccess);
            // Neither PM-on nor a later frame tick makes the rejected swap visible.
            for(unsigned i=0;i<600;++i)tick(true,true);
            assert(gDpu9.blanked && gPanelBlanked && d.completions==2);
            checkTouch(false);
        }
        const auto wakes=wakeCount;
        const auto finished=d.completions;
        auto fresh=makeMlReq(pages,full,full,0x8000000fu,0,0xff000000u,3048,2032);
        auto &retry=blocked?fresh:next;
        assert(d.validateSwapMultiLayer(&retry));
        assert(wakeCount==wakes+1 && gPanelBlanked);
        checkTouch(false); // Asking hardware to wake is not an acknowledgement.
        d.place(&retry);
        if(c.rfind("wake",0)==0) {
            // There is exactly one bright request. A timer must revive it,
            // without a second request, touch, or manual queue kick.
            const auto before=mmio;
            d.autoKick=true;
            prepareOk=c!="wakeRetry" && c!="wakePrepare";
            asleep=prepareOk;
            assert(d.kickOnceMultiLayer(&retry));
            auto pending=[&](unsigned delay) {
                assert(gPanelBlanked && gDpu9.blanked && d.completions==finished && mmio==before);
                assert(state.wakeRetryPending && state.wakeRetryRequest==&retry);
                // Neither a queued fence timer nor a late GPU IRQ owns this head.
                const unsigned kicks=d.kicks;
                d.fenceTick(false);
                d.fenceTick(true);
                assert(d.kicks==kicks && state.wakeRetryPending);
                assert(d.pendingSwapRequest()==&retry && d.transferred && !d.latchRequest);
                assert(d.latchTimer->us==delay && !mock.mdp[flushReg]);
                assert(!d.isSlotPinned(8) && !ops->scanoutBusy(ops->context,B.basePa));
                checkTouch(false);
                gNowUs+=delay;
            };
            assert(waitCount==unsigned(asleep));
            pending(8000);
            if(c=="wakeCancel") {
                cancel();
                asleep=false;
                tick(true,true);
                assert(!d.pendingSwapRequest() && !state.wakeRetryPending && !state.wakeRetryRequest);
                assert(gPanelBlanked && d.completions==finished && mmio==before && waitCount==1);
                checkTouch(false);
                return 0;
            }
            if(c=="wakePM" || c=="wakeBlack") {
                auto off=makeMlReq(empty,rects,rects,0x8000000fu,0,0xff000000u,3048,2032);
                if(c=="wakePM")assert(d.setPowerState(0,nullptr)==kIOReturnSuccess);
                else {
                    assert(d.validateSwapMultiLayer(&off));
                    d.append(&retry,&off);
                }
                asleep=false;
                d.latchTick();
                assert(!state.wakeRetryPending && !state.wakeRetryRequest && d.completions==finished+1u);
                assert(gPanelBlanked && waitCount==1);
                if(c=="wakeBlack") {
                    assert(d.pendingSwapRequest()==&off && d.latchRequest==&off);
                    tick(true,true);
                    assert(d.completions==finished+2u && !d.pendingSwapRequest());
                } else assert(!d.pendingSwapRequest() && mmio==before);
                checkTouch(false);
                return 0;
            }
            if(c=="wakeExhaust" || c=="wakeTimeout") {
                d.latchTick();
                pending(32000);
                d.latchTick();
                pending(128000);
            }
            if(c=="wakeExhaust") {
                d.latchTick();
                assert(d.completions==finished+1u && !state.wakeRetryPending && !state.wakeRetryRequest);
                assert(!d.pendingSwapRequest() && !d.transferred && !d.latchRequest);
                asleep=false;
                tick(true,true);
                assert(gPanelBlanked && waitCount==4 && mmio==before);
                checkTouch(false);
                return 0;
            }
            prepareOk=true;
            asleep=false;
            d.latchTick();
            assert(!state.wakeRetryPending && d.kicks && d.latchRequest==&retry);
        } else {
            assert(d.kickOnceMultiLayer(&retry) && d.latchRequest==&retry);
        }
        assert(gPanelBlanked && mock.mdp[flushReg]);
        checkTouch(false);
        tick(false,true);
        assert(d.completions==finished && gPanelBlanked);
        checkTouch(false);
        if(c=="pmAtLatch")assert(d.setPowerState(0,nullptr)==kIOReturnSuccess);
        tick(true,true);
        show("visible-again");
        assert(d.completions==finished+1 && d.shownSlot==(c=="wakePrepare"?-1:8));
        assert(!d.latchRequest && !d.pendingSwapRequest() && !state.wakeRetryRequest);
        assert(!gDpu9.blanked && !gPanelBlanked);
        if(c=="pmAtLatch") {
            checkTouch(false); // PM-off wins even when hardware confirms the bright frame.
            assert(d.setPowerState(1,nullptr)==kIOReturnSuccess);
        }
        checkTouch(true);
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
        cancel();show("cancelled");
        assert(!backlightOff);
        checkTouch(true);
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
        assert(d.scanReturn.back(&A) && native_legacy_scan_return[1]==1 && !native_legacy_scan_return[2]);
        puts("PASS cancellation did not retire unconfirmed black; next bright recovered");
        return 0;
    }
    const bool endBlack=c=="brightCancelBlack";
    const bool restoreBlack=c=="blankPressure";
    if(c=="brightCancel" || c=="lateBright" || c=="brightAck" || directABC || endBlack || restoreBlack) {
        if(!directABC) {
            tick(true,true);
            assert(d.completions==1 && standby==1 && !d.isSlotPinned(oldSlot));
            if(restoreBlack)state.slotMask=1u<<8;
            enqueue(next);
        }
        assert(d.isSlotPinned(8) && ops->scanoutBusy(ops->context,B.basePa));
        if(c=="brightCancel" || directABC || endBlack || restoreBlack) {
            // Hardware consumed B. The CPU did not see the frame because
            // the monitor became unavailable before it polled.
            mock.mdp[0x3526c]=0;
            tick(true,true);
            assert(d.latchRequest==(directABC?&req:&next));
            cancel();
            mock.mdp[0x3526c]=1;
        } else if(c=="lateBright") {
            // Hardware consumed B just after the family cancelled it.
            cancel();
            tick(true,true);
        } else {
            tick(true,true); // No cancellation, normal ACK as a control.
            assert(d.shownSlot==8);
        }
        const auto releases=gReleaseEvents;
        const auto finished=d.completions;
        assert(finished==(directABC?0u:c=="brightAck"?2u:1u));
        IOMemoryDescriptor C(0x960000000ull,bootBuf.size());
        FakeSurface brightC(&C,3048,2032,stride,bootBuf.size(),0x42475241U,0);
        OSObject *pagesC[4]={&brightC};
        auto third=endBlack ? makeMlReq(empty,rects,rects,0x8000000fu,0,0xff000000u,3048,2032)
                            : makeMlReq(pagesC,full,full,0x8000000fu,0,0xff000000u,3048,2032);
        const bool pinnedBefore=d.isSlotPinned(8) && ops->scanoutBusy(ops->context,B.basePa);
        enqueue(third);
        if(pressure || restoreBlack) {
            // Replay the last confirmed image (A or zero layers). B may
            // have been scanned ahead of cancellation. No free slot exists.
            auto previous=[&]() {
                assert(d.completions==finished && d.scanReturn.back(&A)==restoreBlack);
                assert(d.shownSlot==(restoreBlack?-1:oldSlot));
                assert(d.isSlotPinned(oldSlot)==!restoreBlack);
                assert(ops->scanoutBusy(ops->context,pa)==!restoreBlack);
                assert(d.scanReturn.lastShown()==(restoreBlack?static_cast<const void*>(&d.scanBlank):&A));
                checkTouch(!restoreBlack);
            };
            auto protectedAB=[&]() {
                previous();
                assert(d.isSlotPinned(8) && ops->scanoutBusy(ops->context,B.basePa));
                assert(A.prepared==1 && B.prepared==1 && !C.prepared);
                assert(mapped[oldSlot]==pa && mapped[8]==B.basePa);
                assert(state.cancelledMask & (1u<<8));
            };
            assert(pinnedBefore && state.restoringScanout && mock.mdp[flushReg]);
            protectedAB();
            if(c=="cancelRestore") {
                cancel();
                assert(!state.restoringScanout);
                protectedAB();
                // Hardware can still finish the cancelled restore. It must
                // not retire the cancelled request or release B on its own.
                tick(true,true);
                protectedAB();
                enqueue(third);
                assert(state.restoringScanout && mock.mdp[flushReg]);
            }
            const auto oldKicks=d.kicks;
            tick(false,true); // FLUSH clear alone is insufficient to reclaim B.
            protectedAB();
            assert(d.latchRequest==&third && state.restoringScanout);
            tick(true,true);
            assert(!state.restoringScanout && !state.cancelledMask && !d.latchRequest);
            assert(d.kicks>oldKicks && !d.transferred && d.pendingSwapRequest()==&third);
            previous();
            assert(!d.isSlotPinned(8) && !ops->scanoutBusy(ops->context,B.basePa));
            // Simulate the queue's second kick. Only now may the actual
            // allocator unprepare B and replace its IOVA mapping with C.
            assert(d.kickOnceMultiLayer(&third));
            assert(!state.restoringScanout && d.latchRequest==&third && mock.mdp[flushReg]);
            assert(!B.prepared && B.retains==1 && bright.retains==1);
            assert(C.prepared==1 && mapped[8]==C.basePa && d.isSlotPinned(8));
            assert(ops->scanoutBusy(ops->context,C.basePa));
            tick(false,true);
            previous();
            tick(true,true);
            tick(false,false);
            assert(d.completions==finished+1u && d.shownSlot==8 && !d.pendingSwapRequest());
            assert(d.scanReturn.back(&A) && d.scanReturn.lastShown()==&C && !native_legacy_scan_return[2]);
            assert(!d.isSlotPinned(oldSlot) && !ops->scanoutBusy(ops->context,pa));
            assert(d.isSlotPinned(8) && ops->scanoutBusy(ops->context,C.basePa));
            checkTouch(true);
            return 0;
        }
        show("third-pending");
        printf("B pinned=%d busy=%d protectedBeforeC=%d\n",d.isSlotPinned(8),
               ops->scanoutBusy(ops->context,B.basePa),pinnedBefore);
        fflush(stdout);
        assert(pinnedBefore && d.isSlotPinned(8) && ops->scanoutBusy(ops->context,B.basePa));
        if(!endBlack)assert(d.isSlotPinned(3) && ops->scanoutBusy(ops->context,C.basePa));
        tick(false,true);
        assert(d.isSlotPinned(8) && ops->scanoutBusy(ops->context,B.basePa));
        if(directABC) {
            assert(d.isSlotPinned(oldSlot) && ops->scanoutBusy(ops->context,pa));
            assert(d.scanReturn.lastShown()==&A && !d.scanReturn.back(&A));
        }
        assert(gReleaseEvents==releases && d.completions==finished);
        tick(true,true);
        tick(false,false);
        assert(d.completions==finished+1u && gReleaseEvents==releases+1u && d.shownSlot==(endBlack?-1:3));
        assert(!d.isSlotPinned(8) && !ops->scanoutBusy(ops->context,B.basePa));
        assert(!d.isSlotPinned(oldSlot) && !ops->scanoutBusy(ops->context,pa));
        if(directABC)assert(d.scanReturn.back(&A) && native_legacy_scan_return[1]==1 && !native_legacy_scan_return[2]);
        if(!endBlack)assert(d.isSlotPinned(3) && ops->scanoutBusy(ops->context,C.basePa));
        checkTouch(!endBlack);
        return 0;
    }
    checkTouch(true);
    mock.mdp[flushReg]=0;
    gNowUs+=8000;
    d.latchTick(); show("flush-clear");
    assert(!backlightOff);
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
    if(c=="backendMissing") {
        const auto *saved=gDpuBackendOps;
        auto noPoll=*saved;
        noPoll.pollLatched=nullptr;
        for(unsigned missing=0;missing<2;++missing) {
            gDpuBackendOps=missing ? nullptr : &noPoll;
            const auto before=mmio;
            ++mock.mdp[0x350ac];
            gNowUs+=8000;
            d.latchTick();
            assert(mmio==before && d.latchRequest==&req && !d.completions && d.isSlotPinned(oldSlot));
            assert(gReleaseEvents==eventBase && !standby && !backlightOff);
        }
        gDpuBackendOps=saved;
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
    const auto shown=native_legacy_visible_frames;
    d.latchTick(); show("advanced");
    assert(native_legacy_visible_frames==shown);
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
    assert(backlightOff==unsigned(!quick));
    checkTouch(quick);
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
    helpers, methods = driver_harness(top / 'UniXNU/drivers/GopFramebuffer', code, fields,
                                      read('device/package/LegacyDisplayProbe.cpp'))
    # Use distinct host-only names for functions declared weak_import in
    # ShengDisplayStandby.h. Do not redefine those symbols on Darwin.
    aliases = ''.join(f'#define {name} host_{name}\n' for name in (
        'sheng_dpu_vblank_arm', 'sheng_display_standby_notify',
        'sheng_display_standby_wait_awake', 'sheng_display_standby_can_scanout'))
    board=tomllib.loads(read('device/board.toml'))
    modes=[int(arg.split('=')[1]) for arg in board['payload']['kernel_args'] if arg.startswith('fb-half=')]
    if len(modes)>1:
        raise ValueError('Conflicting half-float arguments')
    return (head + aliases + helpers + family + methods + 'int main(int argc,char **argv) {'
            + setup + CASE.replace('@BOARD_HALF@',str(modes[0] if modes else 0)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', type=Path, required=True, help='materialized source root')
    parser.add_argument('--overlay', type=Path, help='optional local overlay on the materialized sources')
    parser.add_argument('--asan', action='store_true')
    args = parser.parse_args()
    cases = ('normal', 'lost', 'quick', 'reject', 'sleep', 'midSleep', 'snapshot', 'solid', 'cancel',
             'lostCancel', 'brightCancel', 'lateBright', 'brightAck', 'pmCancel',
             'visibleCancel', 'brightCancelBlack', 'wakeTimeout', 'wakePrepare', 'wakeRetry',
             'wakeCancel', 'wakePM', 'wakeBlack', 'wakeExhaust', 'pmBlocked', 'pmAtLatch',
             'slotPressure', 'cancelRestore', 'blankPressure', 'halfPresent', 'halfLinear', 'halfDefault',
             'halfReject', 'halfRoute', 'blockRows', 'blockPlane', 'rowControls',
             'queueFull', 'presentRetry', 'solidRetry', 'routeRetry', 'presentExhaust', 'pmDuringWake', 'solidPm',
             'bgRejected', 'bgQueued', 'bgCancelled', 'bgAccepted', 'colorOnly', 'cursorPartial',
             'lostSource', 'lostSourceQueued', 'mapRetry', 'mapMulti', 'mapExhaust',
             'mapSecond', 'mapInvalid', 'queuedOrder', 'quickDrop', 'backendMissing',
             'pmBlankBefore', 'pmBlankOff', 'pmBlankOnly', 'pmBlankRevoke', 'pmBlankReady',
             'cancelLight', 'cancelLightQuick', 'cancelLightThenDark', 'cancelLightArmed',
             'firstWakeMap', 'firstWakePresent', 'firstWakeAsleep', 'firstWakeSolid',
             'replaceWake', 'partialWake', 'replaceWakeBefore')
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
        failures = []
        for case in cases:
            result = subprocess.run([str(exe), case], capture_output=True, timeout=15)
            if result.returncode != 0:
                failures.append(f'{case} failed ({result.returncode})\n'
                                + (result.stdout + result.stderr).decode(errors='replace'))
            else:
                print(f'PASS active scanout to black: {case}')
        if failures:
            raise RuntimeError('\n'.join(failures))


if __name__ == '__main__':
    main()
