#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the upstream copy and scaling scenarios on the sheng 24A446 ABI."""
import argparse
import ast
import json
import os
from pathlib import Path
import subprocess
import tempfile

from test_sheng_display_blank import extract


FAULTS = r"""
    // Inject after validation. A failed head must yield to an independent
    // valid frame without a false scanout, completion time or panel-off.
    unsigned errors = 0;
    const PE_Video savedVideo = gVideo;
    constexpr uint32_t w=64, h=48, pitch=w*4;
    const uint32_t rect[4]={0,0,w,h}, empty[4]={};
    const char *cases[]={"type","descriptor","rotate","prepare","map","va","length",
                         "prepare-copy","sleep-copy","sleep-direct","blank-rotate",
                         "blank-prepare","blank-fill","half-busy","half-scaled-busy",
                         "ubwc-disabled","ubwc-half","ubwc-partial","ubwc-bypass","ubwc-full","ubwc-hard"};
    for(unsigned k=0; k<sizeof(cases)/sizeof(cases[0]); ++k) {
        gC={}; gPanelBlanked=false; native_legacy_panel_off=0;
        fault={};
        gVideo=PE_Video{0xb8000000ULL,pitch,w,h,32,1,0};
        std::vector<unsigned char> src(pitch*h*2,0x22), dst(pitch*h,0xcc);
        IOMemoryMap boot{dst.data(),gVideo.v_baseAddr,dst.size(),0};
        Display x;
        x.dispW=w; x.dispH=h; x.bootMapping=&boot; x.directBoot=true;
        const bool busy=k==13 || k==14, blank=k>=10 && k<=12;
        const bool half=busy || k==16;
        x.directOn=k==9 || busy || k>=16;
        IOMemoryDescriptor mem(src.data(),src.size());
        FakeSurface surf(&mem,w,h,half?pitch*2:pitch,src.size(),half?0x52476841u:0x42475241u,0);
        uint32_t sr[4]={0,0,w,k==14 || k==17?h/2:h};
        auto req = blank ? makeReq(nullptr,w,h,empty,empty,1,1,0)
                         : makeReq(&surf,w,h,sr,rect,1,0,0);
        assert(x.validateSwap(&req));
        x.pendingReq=&req;
        switch(k) {
            case 0: surf.cls=nullptr; break;
            case 1: surf.mem=nullptr; break;
            case 2: case 10: gVideo.v_rotate=1; break;
            case 3: case 11: fault.failPrepare=1; break;
            case 4: fault.mapFail=true; break;
            case 5: mem.data=nullptr; break;
            case 6: fault.shortMap=true; break;
            case 7: fault.failPrepare=2; break;
            case 8: case 9: fault.asleep=true; break;
            case 12: boot.va=nullptr; break;
            case 15: case 16: case 17: case 18: case 19: case 20:
                gC.gpuReady=false;
                x.gpuBypass=k==18;
                fault.compressed=k!=20; // -2 must itself be terminal
                fault.slotError=k==19?-1:k==20?-2:0;
                break;
            default: gC.gpuReady=false; break;
        }
        const auto copied=native_legacy_direct[7];
        const auto visible=native_legacy_visible_frames;
        x.kickOnce();
        assert(native_legacy_visible_frames==visible);
        bool ok = !x.flipCalls && !fault.takes && !fault.blanks && !native_legacy_panel_off &&
                  !gPanelBlanked && !x.latchRequest && copied==native_legacy_direct[7] &&
                  dst[0]==0xcc && !gC.lastTransferBytes && !fault.presentTime;
        if(busy) {
            ok = ok && x.transferred && x.isValidated(&req) && !gC.transferCalls &&
                 !gC.finishCalls && !gC.kickCalls && !gC.gpuOfferCalls && !mem.mapCalls &&
                 !fault.reads && gC.gpuWroteCalls==1;
        } else {
            ok = ok && !x.transferred && !x.validatedCount() && gC.finishCalls==1 &&
                 gC.kickCalls==1 && gC.transferCalls==1 && gC.lastTransferStatus!=kIOReturnSuccess &&
                 mem.mapped.releases==(mem.mapCalls && !fault.mapFail ? 1u : 0u);
            if(k>=15) ok=ok && !gC.gpuWroteCalls && !gC.gpuOfferCalls && !mem.mapCalls && !fault.reads &&
                            gC.directSlotCalls==unsigned(k>=19);
        }
        if(!ok) {
            std::fprintf(stderr,"FAIL %s: complete=%u kick=%u transfer=%u take=%u copied=%u panelOff=%u read=%u\n",
                         cases[k],gC.finishCalls,gC.kickCalls,gC.transferCalls,fault.takes,
                         native_legacy_direct[7]-copied,native_legacy_panel_off,fault.reads);
            ++errors; continue;
        }
        fault={}; gC={}; gVideo.v_rotate=0; boot.va=dst.data(); x.gpuBypass=false;
        if(busy) {
            x.transferred=false; // the fence callback resubmits the same head
            x.kickOnce();
            assert(gC.finishCalls==1 && !x.transferred && !x.validatedCount() && fault.takes==1);
        } else {
            surf.cls="IOSurface"; surf.mem=&mem; mem.data=src.data(); x.directOn=false;
            surf.fmt=0x42475241u; surf.stride=pitch;
            auto next=makeReq(&surf,w,h,rect,rect,1,0,0);
            assert(x.validateSwap(&next));
            x.pendingReq=&next;
            x.kickOnce();
            assert(gC.finishCalls==1 && !x.transferred && !x.validatedCount() &&
                   fault.takes==1 && fault.presentTime && dst[0]==0x22);
        }
        assert(native_legacy_visible_frames==visible+1u);
    }
    if(errors)return 2;
    // Verify that cancellation/validation does not switch off input, and
    // that a lost wake request cannot prevent the next bright copy.
    {
        gC={}; fault={};
        Display x;
        x.directOn=false; x.directBoot=true; x.dispW=w; x.dispH=h;
        std::vector<unsigned char> src(pitch*h,0x55), dst(pitch*h,0xcc);
        IOMemoryMap boot{dst.data(),gVideo.v_baseAddr,dst.size(),0};
        x.bootMapping=&boot;
        IOMemoryDescriptor mem(src.data(),src.size());
        FakeSurface surf(&mem,w,h,pitch,src.size(),0x42475241u,0);
        auto black=makeReq(nullptr,w,h,empty,empty,1,1,0);
        auto bright=makeReq(&surf,w,h,rect,rect,1,0,0);
        assert(x.validateSwap(&black) && !fault.blanks && !native_legacy_panel_off);
        x.pendingReq=&black;
        x.kickOnce();
        assert(dst[0]==0 && gPanelBlanked && native_legacy_panel_off && fault.blanks==2);
        fault.asleep=true;
        assert(x.validateSwap(&bright));
        x.pendingReq=&bright;
        x.kickOnce();
        assert(gC.finishCalls==2 && gC.lastTransferStatus==kIOReturnNotReady &&
               gPanelBlanked && native_legacy_panel_off && dst[0]==0);
        fault.asleep=false;
        assert(x.validateSwap(&bright));
        x.kickOnce();
        assert(gC.finishCalls==3 && !gPanelBlanked && !native_legacy_panel_off && dst[0]==0x55);
        gC={}; fault={}; fault.offer=true;
        assert(x.validateSwap(&bright));
        x.kickOnce();
        assert(x.gpuRequest==&bright && x.gpuRetired && x.transferred && gC.finishCalls==1);
        // An earlier producer watch may still deliver its timer or IRQ.
        x.fenceTick(false);
        x.fenceTick(true);
        if(!x.transferred || gC.kickCalls || x.gpuRequest!=&bright) {
            std::fprintf(stderr,"FAIL stale fence released GPU copy: transferred=%d kicks=%u\n",
                         int(x.transferred),gC.kickCalls);
            return 3;
        }
        x.finishGpuSwap(0);
        assert(!x.transferred && !x.gpuRequest && !x.gpuRetired && gC.kickCalls==1 && gC.finishCalls==1);
        x.fenceFor=&bright;
        x.transferred=true;
        x.fenceTick(true);
        assert(!x.transferred && gC.kickCalls==2);
        std::puts("PASS: black fill, rejected wake, visible retry, stale timer/IRQ and real fence");
    }
    gVideo=savedVideo; gC={}; fault={};
    std::puts("PASS: 19 rejected transfers (6 UBWC before fence/copy), 2 busy RGhA frames defer all reads then complete");
"""


def build_sample(top, gop, overlay=None):
    program = ast.parse((gop / 'Test/check-scaled-swap.py').read_text(encoding='utf8'))
    harness, = [ast.literal_eval(n.value) for n in program.body if isinstance(n, ast.Assign)
                and getattr(n.targets[0], 'id', '') == 'harness']
    source = overlay / 'UniXNU/drivers/GopFramebuffer' if overlay else gop
    code = (source / 'NativeLegacyDisplay.cpp').read_text(encoding='utf8')
    abi = json.loads((top / 'device/scripts/legacy-display-24A446.json').read_bytes())['request']
    offsets = ''.join(f'static constexpr unsigned kRequest{k.title()}={abi[k]};\n'
                      for k in ('rect0', 'rect1', 'masks', 'options', 'dims', 'surfaces'))
    stride = extract(code, 'static inline uint64_t nativeSurfaceStride(', 'static inline uint8_t nativeReadSurfaceTransfer(')
    half = extract(code, 'static uint32_t nativeHalfOfferFormat()', '#if defined(NATIVE_LEGACY_MACOS)')
    methods = '\n'.join(extract(code, begin, end) for begin, end in [
        ('    void tryStageNext() {', '    void armLatchTimer('),
        ('    void fenceTick(bool fromIrq=', '    void flipStagedNow()'),
        ('    void kickOnce() {', '    // The GPU client reported'),
        ('    void finishGpuSwap(int status)', '    // Hands the pending head'),
        ('    bool retirementEnabled(', '    bool retireSwap('),
        ('    void finishTransfer(', '#if defined(NATIVE_LEGACY_CANCEL_SWAPS)'),
        ('    bool validateSwap(', '    // The original slot-188 caller')])
    methods = methods.replace(' override', '').replace('__asm__ volatile("dsb sy" ::: "memory");', '')
    for var, time in (('copyStart', 1), ('copyEnd', 2)):
        methods = methods.replace('__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(' + var + '));',
                                  f'{var}={time};')
    # Replace the macOS offsets, dummy LUT and never-failing conversion.
    for old, new in [
        ('#define NATIVE_LEGACY_MACOS 1', '#include "NativeHalfCodes.h"'),
        ('struct IOMemoryDescriptor : OSObject {', '''
static struct Fault {
    bool mapFail=false, shortMap=false, asleep=false, offer=false;
    bool compressed=false;
    int slotError=0;
    unsigned failPrepare=0, prepares=0, takes=0, reads=0, blanks=0;
    uint64_t presentTime=0;
} fault;
struct IOMemoryDescriptor : OSObject {'''),
        # The frontend fixture exercises the real registry and descriptor
        # lookup. Here inject their return values into the real kickOnce.
        ('++gC.directSlotCalls;', '++gC.directSlotCalls; if(fault.slotError)return fault.slotError;'),
        ('    int directSlot(OSObject *s, IOMemoryDescriptor *m) {',
         '    static bool linearCopyAllowed(IOMemoryDescriptor *) {return !fault.compressed;}\n'
         '    int directSlot(OSObject *s, IOMemoryDescriptor *m) {'),
        ('mapped = IOMemoryMap{data, 0, len, 0};',
         'if(fault.mapFail)return nullptr;\n        mapped=IOMemoryMap{data,0,len-fault.shortMap,0};'),
        ('if (off > len ||', '++fault.reads; if (off > len ||'),
        ('static void sheng_display_standby_wait_awake(void) {}',
         'static bool sheng_display_standby_wait_awake(void) { return !fault.asleep; }'),
        ('static void sheng_display_standby_notify(bool) {}',
         '''static void sheng_display_standby_notify(bool off) { if(off)++fault.blanks; }
[[maybe_unused]] static void native_legacy_panel_confirmed(bool on) { if(!on)++fault.blanks; }'''),
        ('int fakeFenceTimer = 1;\n    int *fenceTimer = &fakeFenceTimer;', '''
    struct Timer { void cancelTimeout() {} } fakeFenceTimer, *fenceTimer=&fakeFenceTimer;
    const OriginalLegacySwapRequest *fenceFor=nullptr;
    bool fenceWatchArmed=false;
    void disarmFenceWatch() {}'''),
        ('++gC.gpuOfferCalls; return false;', '++gC.gpuOfferCalls; return fault.offer;'),
        ('static uint64_t native_legacy_early_retires;', '''
static volatile uint32_t native_legacy_visible_frames;
static uint64_t native_legacy_early_retires, native_legacy_early_failures;
static uint32_t native_legacy_e1_stats[14];
static void native_adreno_disarm_display_watch() {}
static void native_legacy_gpu_fallback_observed(int) {}'''),
        ('native_legacy_prepare_scanout() { return true; }',
         'native_legacy_prepare_scanout() { return ++fault.prepares!=fault.failPrepare; }'),
        ('void noteScanTaken(const OriginalLegacySwapRequest *, const void *) {}',
         'void noteScanTaken(const OriginalLegacySwapRequest *, const void *) { ++fault.takes; }'),
        ('bool force, uint64_t) {', 'bool force, uint64_t time) { fault.presentTime=time;'),
        ('    /* === 1.', FAULTS + '\n    /* === 1.'),
        (extract(harness, 'static constexpr unsigned kRequestRect0', 'struct OriginalLegacySwapRequest'), offsets),
        ('void *ml = nullptr;', 'struct Layers { bool retiring, wakeRetryPending; } *ml = nullptr;'),
        ('unsigned v = 0;', 'unsigned v = !std::strcmp(arg,"fb-half") ? 2u : 0u;'),
        (extract(harness, 'static uint8_t gHalfLut[', 'static void *IOMallocAligned'),
         stride + '\n#define IOMalloc malloc\n#define IOFree(p,n) free(p)\n' + half +
         '\n#undef IOMalloc\n#undef IOFree\n'),
        (extract(harness, 'static bool convertHalfRows(', '\n'), ''),
        (extract(harness, '    /* Initialize half LUT', '    const uint32_t dispW'), ''),
        ('static uint32_t halfOfferFormat() { return NGP_RGBA16F_LINEAR; }',
         'static uint32_t halfOfferFormat() { return nativeHalfOfferFormat(); }'),
        ('#include "methods.inc"', methods)]:
        if harness.count(old) != 1:
            raise ValueError('Unexpected scaled swap fixture near ' + old[:48])
        harness = harness.replace(old, new)
    # Keep the padded linear case. Repeat its every-pixel and margin
    # checks with the renderer's 16-row pitch, including the busy fence.
    scaled = extract(harness, '    /* === 2.', '    /* === 3.')
    block = scaled.replace('uint64_t(sw) * 4 + 128', 'uint64_t(sw) * 4')
    block = block.replace('sw, sh, st, srcBuf.size()', 'sw, sh, st * 16, srcBuf.size()')
    if 'st * 16' not in block:
        raise ValueError('Missing block pitch case')
    return harness.replace(scaled, scaled + block)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', type=Path, required=True)
    parser.add_argument('--overlay', type=Path)
    args = parser.parse_args()
    top = args.top
    gop = top / 'UniXNU/drivers/GopFramebuffer'
    with tempfile.TemporaryDirectory(prefix='sheng-scaled-') as folder:
        cpp = Path(folder) / 'scale.cpp'
        exe = cpp.with_suffix('.exe' if os.name == 'nt' else '')
        cpp.write_text(build_sample(top, gop, args.overlay), encoding='utf8')
        extra = [] if os.name == 'nt' else ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
        subprocess.run(['clang++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-UNDEBUG', *extra, '-I', gop, cpp, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=40)
