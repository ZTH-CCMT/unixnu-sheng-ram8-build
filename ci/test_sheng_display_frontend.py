#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run with the materialized source root (UniXNU, device, UniXNU-sm8550-common).
Uses the upstream GopFramebuffer doubles, the board MMIO fixture and the actual
frontend methods. Neither an iOS SDK nor a connected tablet is needed.
"""
import argparse
import ast
import os
from pathlib import Path
import subprocess
import tempfile


GOP = Path("UniXNU/drivers/GopFramebuffer")


def section(text, begin, end):
    start = text.index(begin)
    return text[start:text.index(end, start)]


# Force canScanout/present and mapping failures in both the low slots and the
# high slots in the DP-safe mask, with and without an existing direct page.
SLOT_CASES = r"""
    // Losing the decoder cannot change a registered anchor into a linear
    // image. Reuse both a linear and a compressed slot across the change.
    for(bool paired : {false,true}) for(unsigned cached : {0u,1u,2u}) {
        gB={};
        Display x{};
        Display::MultiLayerState st{};
        x.ml=&st; x.bootMapping=&bootMap; x.directBoot=true;
        st.slotMask=1u; st.planLock=&lock; st.maxLayers=4;
        for(unsigned j=0;j<4;++j) st.shownSlots[j]=st.pendingSlots[j]=st.stagedSlots[j]=-1;
        IOMemoryDescriptor m(0x91000000ULL,512*1024),comp(0x92000000ULL,512*1024);
        FakeSurface s(&m,256,256,1024,256*256*4,0x42475241U,0);
        if(cached==1) assert(x.directSlot(&s,&m,256,256,true)==0);
        gB.ubwcAnchor=m.basePa; gB.ubwcComp=paired?&comp:nullptr;
        gB.ubwcTotal=512*1024; gB.ubwcOff=4096; gB.ubwcPitch=1024; gB.ubwcFlag=64;
        if(cached==2) assert(x.directSlot(&s,&m,256,256)==0);
        bool failed=true;
        assert(x.directSlot(&s,&m,256,256,true,&failed)==-2 && !failed);
        x.backendActive=false;
        assert(x.directSlot(&s,&m,256,256)==-2);
        x.backendActive=true;
        gB.ubwcReady=false;
        OSObject *ss[4]={&s};
        uint32_t rects[4][4]={{0,0,256,256}};
        auto req=makeMlReq(ss,rects,rects,0x8000000fu,0,0);
        assert(x.validateSwapMultiLayer(&req));
        assert(x.kickOnceMultiLayer(&req) && !x.latchRequest && !gB.presentCalls);
        assert(!st.wakeRetryPending && !st.reservedSlotMask && !st.allocatingSlotMask);
        assert(!x.transferred && x.finishCalls==1 && !x.validatedCount());
        assert(m.prepared+comp.prepared==(cached==2?1:0));
        gB.ubwcReady=true;
        auto next=req;
        assert(x.validateSwapMultiLayer(&next));
        assert(x.kickOnceMultiLayer(&next) && x.latchRequest==&next && st.nextLayerState[0].ubwc.active);
        assert(m.prepared==!paired && comp.prepared==paired);
        gB.ubwcAnchor=0; gB.ubwcReady=false;
        st.slotMask|=2u; // original compressed page is pending, not reusable
        assert(x.directSlot(&s,&m,256,256,true)==1 && !st.slots[1].ubwc.active);
    }
    std::puts("PASS UBWC inactive decoder and video rejection, next-frame recovery and linear re-registration");
    // With every legacy slot pinned the normal slot lookup is skipped.
    // Copy eligibility must still follow registration, not decoder state.
    for(bool compressed : {false,true}) {
        gB={};
        Display x{};
        x.shownSlot=0; x.pendingSlot=1; x.stagedSlot=2;
        IOMemoryDescriptor m(0x91000000ULL,512*1024);
        FakeSurface s(&m,256,256,1024,256*256*4,0x42475241U,0);
        assert(x.snapshotPin.begin(3,&m));
        gB.ubwcReady=false;
        if(compressed) gB.ubwcAnchor=m.basePa;
        assert(x.directSlot(&s,&m)==-1);
        assert(x.linearCopyAllowed(&m)==!compressed && m.prepared==0);
        x.snapshotPin.end();
        assert(x.directSlot(&s,&m)==(compressed?-2:3));
        assert(m.prepared==!compressed);
    }
    std::puts("PASS UBWC copy guard with exhausted legacy slots and unregistered linear controls");
    // Re-register the same PA with a new valid offset. Simulate both
    // a direct UBW4 resource and the same companion descriptor.
    for(bool paired : {false,true}) for(bool pinned : {false,true}) {
        gB={};
        Display x{};
        Display::MultiLayerState st{};
        x.ml=&st;
        st.slotMask=1u;
        for(unsigned j=0;j<4;++j) st.shownSlots[j]=st.pendingSlots[j]=st.stagedSlots[j]=-1;
        IOMemoryDescriptor m(0x91000000ULL, 512*1024), comp(0x92000000ULL, 512*1024);
        FakeSurface s(&m,256,256,1024,256*256*4,0x42475241U,0);
        gB.ubwcAnchor=m.basePa;
        gB.ubwcComp=paired?&comp:nullptr;
        gB.ubwcTotal=512*1024; gB.ubwcOff=4096;
        gB.ubwcPitch=1024; gB.ubwcFlag=64;
        auto slot=[&](){return x.directSlot(&s,&m,256,256,false);};
        assert(slot()==0 && st.slots[0].ubwc.pixelOffset==4096);
        gB.failMap=1;
        assert(slot()==0 && gB.failMap==1); // unchanged layout reuses the slot
        gB.failMap=0;
        if(pinned) {
            st.shownSlots[0]=0;
            st.slotMask=3u;
        }
        gB.ubwcOff=8192;
        int fresh=slot();
        assert(fresh==(pinned?1:0) && st.slots[fresh].ubwc.pixelOffset==8192);
        if(pinned) assert(st.slots[0].ubwc.pixelOffset==4096);
        assert((paired?comp:m).prepared==(pinned?2:1));
        gB.ubwcOff=4096; gB.ubwcFlag=128; // flag plane no longer covers 256 rows
        assert(slot()==-2);
        if(pinned) assert(st.slots[0].ubwc.pixelOffset==4096);
        assert((paired?comp:m).prepared==(pinned?1:0));
    }
    std::puts("PASS UBWC re-registration with pinned and reusable slots for both backing types");
    // A padded allocation can fit both the 16-line pitch and all linear
    // rows. NativeAdrenoMetalV2 still writes row 1 at +256, not +4096.
    for(unsigned bytes : {1024u, 16384u, 32768u}) {
        gB={};
        Display x{};
        x.bootMapping=&bootMap;
        Display::MultiLayerState st{};
        x.ml=&st;
        st.planLock=&lock;
        st.maxLayers=4;
        st.slotMask=1u;
        for(unsigned j=0;j<4;++j) st.shownSlots[j]=st.pendingSlots[j]=st.stagedSlots[j]=-1;
        IOMemoryDescriptor m(0x91000000ULL,bytes);
        FakeSurface s(&m,64,4,4096,bytes,0x26424741u,0);
        assert(nativeSurfaceStride(&s,true)==256u);
        OSObject *ss[4]={&s};
        uint32_t rects[4][4]={{0,0,64,4}};
        auto req=makeMlReq(ss,rects,rects,0x8000000fu,0,0);
        assert(x.validateSwapMultiLayer(&req));
        assert(x.kickOnceMultiLayer(&req) && x.latchRequest==&req);
        assert(gB.presentCalls==1 && st.nextLayerState[0].stride==256u);
        s.stride=256;
        assert(nativeSurfaceStride(&s)==256u);
        s.stride=257*16;  // Metal can shadow an unaligned row, the DPU cannot scan it.
        if(bytes>=257*4) assert(nativeSurfaceStride(&s)==0u);
    }
    std::puts("PASS non-planar &BGA pitch through validation and presentation for 3 allocation sizes");
    for(unsigned slot : {11u,8u,3u,0u}) for(bool boot : {true,false})
    for(bool bypass : {false,true}) for(unsigned mode=0;mode<6;++mode) {
        gB={};
        Display x{};
        x.directBoot=boot;
        x.gpuBypass=bypass;
        x.bootMapping=&bootMap;
        x.shownStride=3140;
        Display::MultiLayerState st{};
        x.ml=&st;
        st.planLock=&lock;
        st.maxLayers=4;
        st.slotMask=1u<<slot;
        st.ubwcEnabled=true;
        for(unsigned j=0;j<4;++j) st.shownSlots[j]=st.pendingSlots[j]=st.stagedSlots[j]=-1;
        if(!boot) x.shownSlot=st.shownSlots[0]=(slot==0?1:0);
        const int previous=x.shownSlot;
        IOMemoryDescriptor m(0x91000000ULL, 256*256*4+4096);
        FakeSurface s(&m,256,256,1024,256*256*4,0x42475241U,0);
        OSObject *ss[4]={&s};
        uint32_t rects[4][4]={{0,0,256,256}};
        auto req=makeMlReq(ss,rects,rects,0x8000000fu,0,0);
        assert(x.validateSwapMultiLayer(&req));
        gB.failMap=mode==1 ? 1 : mode==2 ? 2 : 0;
        if(mode==3 || mode==4) {
            gB.ubwcAnchor=m.basePa;
            gB.ubwcTotal=256*256*4+4096; gB.ubwcOff=4096;
            gB.ubwcPitch=1024; gB.ubwcFlag=64;
            gB.ubwcForceRetainFail=(mode==4);
        }
        gB.failPresent=(mode!=1);
        if(mode==5) {
            x.gpuLayersReady=false;
            assert(x.kickOnceMultiLayer(&req) && !gB.presentCalls && !x.finishCalls);
            assert(st.reservedSlotMask==(1u<<slot));
            x.transferred=false;
            x.gpuLayersReady=true;
        }
        const bool handled=x.kickOnceMultiLayer(&req);
        assert(!st.reservedSlotMask && !st.allocatingSlotMask && !gB.lastReserveCount);
        if(mode==1) {
            assert(handled && x.latchRequest==&req && x.pendingSlot==int(slot));
            assert(st.slots[slot].memory==&m && m.prepared==1);
            continue;
        }
        assert(x.shownSlot==previous && st.shownSlots[0]==previous && x.directBoot==boot);
        assert(!x.latchRequest && !x.transferred);
        if(mode==2 || mode==4) assert(m.prepared==0 && gB.presentCalls==0);
        if(boot && (mode==0 || mode==5)) {
            assert(!handled && !x.finishCalls && st.slots[slot].memory==&m);
            assert(!x.wouldUseLegacyDirect(true,false));
        } else {
            assert(handled && x.finishCalls==1 && !x.validatedCount() && !x.finishTime);
        }
        assert(x.shownStride==3140);
        // Retry on a new queue entry. A dropped request cannot block later frames.
        if(handled) {
            gB.failPresent=gB.ubwcForceRetainFail=false;
            auto next=req;
            assert(x.validateSwapMultiLayer(&next));
            assert(x.kickOnceMultiLayer(&next) && x.latchRequest==&next && x.pendingSlot==int(slot));
        }
    }
    gB={};
    state.pendingHasCounter=state.haveFrameCounter=true;
    state.pendingStartCounter=99;
    d.resetMultiLayerOnCancel();
    assert(!state.pendingHasCounter && state.haveFrameCounter && !state.pendingStartCounter);
    assert(native_legacy_panel_off==0 && !gPanelBlanked);
    // A non-black solid fill uses flipLayers without a cursor or surface.
    gB.fc=63;
    native_dpu::LayerDesc empty[4]={};
    assert(d.flipLayers(empty,0,0xff112233u));
    assert(state.pendingHasCounter && state.pendingStartCounter==63);
    d.resetMultiLayerOnCancel();
    gB={};
    std::puts("PASS 96 slot/fence/present/UBWC/boot/bypass cases and subsequent recovery");
"""


def slots(src, sources):
    script = (sources / GOP / "Test/check-multilayer.py").read_text(encoding="utf-8")
    harness = next(ast.literal_eval(node.value) for node in ast.parse(script).body
                   if isinstance(node, ast.Assign) and isinstance(node.targets[0], ast.Name)
                   and node.targets[0].id == "harness")
    sections = [
        ("    struct MultiLayerLayerPlan {", "    IOMemoryMap *mdpMap=nullptr;"),
        ("    // Multi-layer DPU backend flip:", "    // Multi-layer GPU fence wait"),
        ("    void directToBoot() {", "    bool vsyncWanted() const {"),
        ("    // Multi-layer direct scanout execution path.", "    void kickOnce() {"),
        ("    bool validateSwapMultiLayer(", "    bool validateSwap("),
    ]
    methods = "\n".join(section(src, a, b) for a, b in sections)
    methods = methods.replace(" override", "").replace('__asm__ volatile("dsb sy" ::: "memory");', "")
    legacy_guard = section(src, "        const bool legacyDirect=", "\n")
    methods += "\n    bool wouldUseLegacyDirect(bool nativeFull, bool half) {\n"
    methods += legacy_guard + " return legacyDirect;\n    }\n"
    for before, after in [
        (section(harness, "static uint64_t nativeSurfaceStride(", "\n"),
         section(src, "static inline uint64_t nativeSurfaceStride(", "static inline uint8_t nativeReadSurfaceTransfer(")),
        ("struct Timer { void cancelTimeout()", "struct Timer { void setTimeoutUS(unsigned) {} void cancelTimeout()"),
        ("    void armLatchTimer(bool)", "    void kickSwapQueue() {}\n    void armLatchTimer(bool)"),
        ("static void native_legacy_frame_observed(", "[[maybe_unused]] static void native_legacy_frame_observed("),
        ("static void sheng_display_standby_wait_awake(void) {}",
         "static bool sheng_display_standby_wait_awake(void) {return true;}\n"
         "static bool sheng_display_standby_can_scanout(void) {return true;}\n"
         "static bool sheng_display_standby_scanout_begin(void **t){*t=nullptr;return true;}\n"
         "static void sheng_display_standby_scanout_end(void *){}"),
        ("    Display d;", "    Display d{};"),  # IOKit zero-initializes the driver.
        ("static void native_dpu_set_scanout_slot(", """
[[maybe_unused]] static bool native_dpu_ubwc_layout_matches(uint64_t pa, const void *comp,
                                                            const native_dpu::UbwcInfo *u) {
    if (!gB.ubwcAnchor || gB.ubwcAnchor != pa) return !u->active;
    return u->active && gB.ubwcComp == comp && u->pixelOffset == gB.ubwcOff &&
           u->pixelPitch == gB.ubwcPitch && u->flagPitch == gB.ubwcFlag && u->totalBytes == gB.ubwcTotal;
}
static void native_dpu_set_scanout_slot("""),
        ("unsigned presentCalls = 0;", "bool failPresent=false; unsigned failMap=0, presentCalls=0;"),
        ("++gB.presentCalls;", "++gB.presentCalls; if(gB.failPresent)return false;"),
        ("assert(count > 0u);", "assert(count > 0u); if(gB.failMap){--gB.failMap;return 0;}"),
        ("void finishTransfer(const OriginalLegacySwapRequest *r, bool, uint64_t) {",
         "uint64_t finishTime=0; void finishTransfer(const OriginalLegacySwapRequest *r, bool, uint64_t t) {finishTime=t;"),
        ("    d.ml = &state;", "    d.ml = &state;\n" + SLOT_CASES),
        ("    auto reqCursor =", "    state.pendingHasCounter=true;\n    auto reqCursor ="),
        ("    assert(d.finishCalls == finBefore + 1);",
         "    assert(d.finishCalls == finBefore + 1 && !state.pendingHasCounter);"),
        ('#include "methods.inc"', methods),
    ]:
        if harness.count(before) != 1:
            raise ValueError(f"changed upstream test fixture near {before[:50]}")
        harness = harness.replace(before, after)
    return harness


LATCH_MOCKS = r"""
// The board header already declares its C-linkage vblank hook on Darwin.
// Keep the host stubs separate from those imports.
#define sheng_dpu_vblank_arm test_sheng_dpu_vblank_arm
#define sheng_display_standby_can_scanout test_sheng_display_standby_can_scanout
static const NativeDpuBackendOps *gDpuBackendOps;
static uint64_t nowNs=0;
static uint64_t mach_absolute_time(){return nowNs;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=t;}
static void sheng_dpu_vblank_arm(bool){}
static bool sheng_display_standby_can_scanout(void){return true;}
static bool sheng_display_standby_scanout_begin(void **t){*t=nullptr;return true;}
static void sheng_display_standby_scanout_end(void *){}
enum {GpuTraceDisplayLatch,kCtlFlush=0};
template<class... Args> void gpuTraceEvent(Args...){}
struct Gate {
    struct Counter {
        uint32_t pendingStartCounter=0, lastFrameCounter=0;
        bool pendingHasCounter=false, haveFrameCounter=false, wakeRetryPending=false;
    } state,*ml=&state;
    struct Timer { unsigned us=0; void setTimeoutUS(unsigned n){us=n;} } timer,*latchTimer=&timer;
    bool latchRequest=true, backendActive=true, hasBackendLayout=false, gopHwVblank=false;
    int shownSlot=0,pendingSlot=1;
    unsigned completed=0;
    uint32_t mdp[1]={3u}, shownStride=0;
    native_dpu::FetchLayout lastBackendLayout={};
    uint64_t latchStart=0;
    void armLatchTimer(bool){timer.setTimeoutUS(150);}
    void retryVisibleSwap(){assert(false);}
    unsigned traceId(bool){return 0;}
"""

LATCH_CASES = r"""
    assert(errors==0);
    mock.mdp[0x3506c]=0;
    gDpuBackendOps=ops;
    auto swap=[&](Gate &g) {
        const auto pa=layers[0].surface.first;
        layers[0].iova^=0x4000000;
        layers[0].surface.first^=0x4000000;
        layers[0].surface.iova=layers[0].iova;
        assert(g.flipLayers(layers,2u,0xff112233u));
        assert(ops->scanoutBusy(ops->context,pa));
        assert(ops->scanoutBusy(ops->context,layers[0].surface.first));
        g.latchRequest=true;
        g.latchStart=nowNs;
        return pa;
    };
    Gate g;
    const auto first=swap(g);
    assert(g.state.pendingStartCounter==42);
    const auto flush=ctl0+sm8550_dpu9::kCtlFlush;
    mock.mdp[0x350ac]=43;
    nowNs+=50000000ull;
    g.latchTick();
    assert(!g.completed && g.timer.us==8000 && ops->scanoutBusy(ops->context,first));
    mock.mdp[flush]=0;
    mock.mdp[0x3526c]=0;
    g.latchTick();
    assert(!g.completed && ops->scanoutBusy(ops->context,first));
    mock.mdp[0x3526c]=1;
    mock.mdp[0x350ac]=42;
    g.latchTick();
    assert(!g.completed && ops->scanoutBusy(ops->context,first));
    mock.mdp[0x350ac]=43;
    g.latchTick();g.latchTick();
    assert(g.completed==1 && !ops->scanoutBusy(ops->context,first));
    assert(ops->scanoutBusy(ops->context,layers[0].surface.first));

    mock.mdp[0x350a8]=0; // A counted display temporarily loses its counter.
    swap(g);
    mock.mdp[flush]=0;
    g.latchTick();
    assert(g.completed==1);
    mock.mdp[0x350a8]=3;
    g.latchTick();
    assert(g.completed==1 && g.state.pendingStartCounter==43);
    mock.mdp[0x350ac]=44;
    g.latchTick();
    assert(g.completed==2);

    for(unsigned raw : {UINT32_MAX,0u,1u}) {
        mock.mdp[0x350ac]=raw;
        Gate w;
        swap(w);
        mock.mdp[flush]=0;
        w.latchTick();
        assert(!w.completed);
        mock.mdp[0x350ac]=raw+1u;
        w.latchTick();
        assert(w.completed==1);
    }

    mock.mdp[0x35000]=0;
    Gate n;
    swap(n);
    n.latchTick();
    assert(!n.completed);
    mock.mdp[flush]=0;
    n.latchTick();
    assert(n.completed==1); // No counter ever available on this display.
    Gate delayed;
    swap(delayed);
    mock.mdp[flush]=0;
    mock.mdp[0x35000]=1;
    delayed.latchTick();
    assert(!delayed.completed);
    ++mock.mdp[0x350ac];
    delayed.latchTick();
    assert(delayed.completed==1);

    // One boundary exactly during the FLUSH write. Count it conservatively:
    // the next poll with the SAME frame must not recycle the previous page.
    for(unsigned pollUs : {150u,500u}) {
        Gate crossing;
        advanceOnWrite=true;
        const unsigned before=mock.mdp[0x350ac];
        const auto oldPa=swap(crossing);
        advanceOnWrite=false;
        assert(crossing.state.pendingStartCounter==before+1u);
        mock.mdp[flush]=0;
        unsigned elapsed=0;
        do {
            elapsed+=pollUs;
            nowNs+=pollUs*1000u;
            if(elapsed*120u>=1000000u) ++mock.mdp[0x350ac];
            crossing.latchTick();
            if(!crossing.completed)assert(ops->scanoutBusy(ops->context,oldPa));
        } while(!crossing.completed && elapsed<20000);
        assert(crossing.completed==1 && elapsed*120u>=1000000u && (elapsed-pollUs)*120u<1000000u);
        std::printf("PASS simulated 120 Hz FLUSH crossing: %u us at %u us polls\n",elapsed,pollUs);
    }
    std::puts("PASS FLUSH, pending timeout, count loss/return, wrap, no-counter and delayed availability");
}
"""


def latch(src, sources):
    fixture = (sources / "device/package/tests/sheng_dpu9_backend_host.cpp").read_text(encoding="utf-8")
    head, setup = fixture[:fixture.index("    // 2. Same-layout fast flip")].split("int main() {")
    head = head.replace("void     mWrMdp", "static bool advanceOnWrite=false;\nvoid     mWrMdp")
    head = head.replace("static_cast<MockRegs *>(c)->mdp[o] = v;",
                        "if(advanceOnWrite && o==sm8550_dpu9::ctlBase(0u)+sm8550_dpu9::kCtlFlush)"
                        " ++static_cast<MockRegs *>(c)->mdp[0x350ac]; static_cast<MockRegs *>(c)->mdp[o] = v;")
    methods = section(src, "    struct ScanoutAccess {", "    static bool validUbwcCoverage(")
    # Stop at the end of the gate. Success is the only path allowed to retire.
    methods += section(src, "    void latchTick() {", "        if(native_latch::finishLatch(")
    return (head + LATCH_MOCKS + methods + "        ++completed; latchRequest=false;\n    }\n};\n"
            + "int main() {" + setup + LATCH_CASES)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sources", type=Path)
    parser.add_argument("--overlay", type=Path, help="overlay overrides for a local test against clean sources")
    parser.add_argument("--display", type=Path)
    parser.add_argument("--case", choices=("slots", "latch"))
    args = parser.parse_args()
    top = args.overlay or args.sources
    src = (args.display or top / GOP / "NativeLegacyDisplay.cpp").read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory(prefix="sheng-display-") as folder:
        for test in (slots, latch):
            if args.case and args.case != test.__name__:
                continue
            cpp = Path(folder) / (test.__name__ + ".cpp")
            exe = cpp.with_suffix(".exe" if os.name == "nt" else "")
            cpp.write_text(test(src, args.sources if test is slots else top), encoding="utf-8")
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O1", "-Wall", "-Wextra",
                            "-Werror", "-UNDEBUG", "-I", str(top / "device/package/tests"),
                            "-I", str(top / GOP), "-I", str(args.sources / GOP),
                            "-I", str(args.sources / "device/package"),
                            "-I", str(args.sources / "UniXNU-sm8550-common/kits/Sm8550Platform"),
                            str(cpp), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True, timeout=30)


if __name__ == "__main__":
    main()
