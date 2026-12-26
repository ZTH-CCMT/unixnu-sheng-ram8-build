#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise real VBlank IRQ register access, rollback and live callback teardown."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

from test_sheng_standby import harness as h, section as sec


def make(src):
    code=h(src).split('int main() {')[0]
    code=code.replace('static uint32_t rd32(uintptr_t base, uint32_t off) {',r'''static bool cut, late, rejectGate, rejectRestore;
static unsigned blocked, wronglyGated;
static bool tryClose();
static void lateCalls();
static uint64_t mach_continuous_time(){ return now; }
static uint32_t rd32(uintptr_t base, uint32_t off) {
    if(base!=CC && cut) {
        cut=false;
        if(tryClose()) ++wronglyGated; else ++blocked;
    }
    if(base==99) { if(board.gated) ++board.gatedReads; return SHENG_DISP_MDSS_INTR_MDP; }
    if(base==MDP && off==SHENG_DISP_MDP_INTR_STATUS && !board.gated)
        return SHENG_DISP_MDP_IRQ_INTF1_VSYNC | SHENG_DISP_MDP_IRQ_INTF0_VSYNC;''')
    code=code.replace('        assert(off == SHENG_DISP_CC_MDP_CBCR);','''        assert(off == SHENG_DISP_CC_MDP_CBCR);
        if(late) { late=false; board.gated=true; lateCalls(); }
        if(rejectGate && !(value & SHENG_DISP_CC_CBCR_ENABLE)) return;
        if(rejectRestore && (value & SHENG_DISP_CC_CBCR_ENABLE)) { board.gated=true; return; }''')
    code+=sec(src,'void mdssVblankIrq(', 'void vblankApplyHw(')
    code+=sec(src,'extern "C" void sheng_dpu_vblank_arm(', 'extern "C" uint32_t sheng_ext_vblank_count(')
    code+=r'''
static bool tryClose() { return gateDispCcClocks(gState); }
static void lateCalls() {
    mdssVblankIrq(gState);
    sheng_dpu_vblank_arm(true);
    sheng_ext_vblank_enable(true);
}
int main(){

    unsigned badReads=0,badWrites=0,reopened=0;
    for(unsigned i=0;i<4000;++i) {
        StandbyState s{}; gState=&s; board={};
        s.extIrqReady=s.vblankEnabled=true; s.vblankCb=+[](void*){}; s.dispCc.va=CC; s.mdp.va=MDP; s.mdss.va=99;
        for (unsigned j=0; j<SHENG_DISP_CC_GATE_COUNT; ++j) if(sheng_disp_cc_gate_reg(j)==SHENG_DISP_CC_MDP_CBCR) s.savedCbcrMask=1u<<j;
        assert(s.savedCbcrMask);
        if(i%4==3){
            late=true; assert(tryClose()); assert(!late);
        } else {
            cut=true;
            if(i%4==0) mdssVblankIrq(&s);
            if(i%4==1) sheng_dpu_vblank_arm(true);
            if(i%4==2) sheng_ext_vblank_enable(true);
            assert(!cut);
            {assert(!board.gated); assert(tryClose());}
        }
        assert(board.gated && s.clocksGated);
        lateCalls();
        badReads+=board.gatedReads; badWrites+=board.gatedWrites;
        assert(ungateDispCcClocks(&s));
        unsigned old=s.vblankIrqs; mdssVblankIrq(&s); assert(s.vblankIrqs==old+1);
        ++reopened;
        rejectGate=true;
        rejectRestore=(i&1)!=0;
        assert(!tryClose());
        old=s.vblankIrqs;
        mdssVblankIrq(&s);
        assert(board.gated==rejectRestore && s.clocksGated==rejectRestore);
        assert(s.vblankIrqs==old+(!rejectRestore));
        if(rejectRestore) {
            assert(!ungateDispCcClocks(&s));
            mdssVblankIrq(&s);
            assert(s.vblankIrqs==old);
            rejectRestore=false;
            assert(ungateDispCcClocks(&s));
            mdssVblankIrq(&s);
            assert(s.vblankIrqs==old+1);
        }
        rejectGate=false;
        assert(!board.gatedReads && !board.gatedWrites);
    }
    printf("rollback OK 2000, failed rollback + recovery 2000, interleavings 4000, deferred=%u unsafe-gate=%u gated-reads=%u gated-writes=%u irq-restored=%u\n",blocked,wronglyGated,badReads,badWrites,reopened);
    assert(blocked==3000 && !wronglyGated && !badReads && !badWrites);

}
'''
    return code


def callback(src,front):
    code=make(src).split('int main(){')[0]
    # The IRQ reads virtual time after drain() releases it. Keep that clock
    # read-only throughout this two-thread test.
    sleep_stub = sec(code, 'static void IOSleep(unsigned ms)', '\n')
    code=code.replace(sleep_stub, 'static void drain();\nstatic void IOSleep(unsigned) { drain(); }')
    code+=sec(src,'extern "C" int sheng_dpu_vblank_register(', 'extern "C" void sheng_dpu_vblank_arm(')
    code+=r'''
#include <thread>
#include <atomic>
static std::atomic<bool> entered{false}, releaseIrq{false};
static std::atomic<unsigned> drains{0}, delivered{0}, removed{0}, disabled{0}, freed{0};
static void drain() {
    assert(!gState->vblankCb && !freed && !removed);
    ++drains;
    releaseIrq.store(true);
    std::this_thread::yield();
}
struct IOInterruptEventSource {
    void interruptOccurred(void*,void*,int) {
        assert(!freed);
        entered.store(true);
        while(!releaseIrq.load())std::this_thread::yield();
        assert(!freed && !disabled && !removed);
        ++delivered;
    }
    void disable(){ assert(!freed && !disabled && !removed); ++disabled; }
    void release(){ assert(removed && disabled && delivered && !freed); ++freed; }
};
struct IOTimerEventSource { void cancelTimeout(){} void release(){} };
struct IOWorkLoop {
    void removeEventSource(IOInterruptEventSource*) { assert(disabled && !freed); ++removed; }
    void removeEventSource(IOTimerEventSource*) {}
};
#define OSSafeReleaseNULL(x) do {if(x) {(x)->release(); (x)=nullptr;}} while(0)
struct NativeLegacyDisplay {
    bool gopHwVblank=true, vsyncArmed=false,latchCoarseWake=false;
    unsigned vsyncPllAnchor=0,measuredPeriod=0,lastConfirmedLatchAbs=0;
    struct { void reset(){} } periodEst;
    IOWorkLoop loop;
    IOWorkLoop *getWorkLoop(){return &loop;}
    IOInterruptEventSource *vblankWakeSource=nullptr;
    IOTimerEventSource *latchTimer=nullptr,*vsyncTimer=nullptr;
'''
    code+=sec(front,'    static void hwVblankCallback(', '    static void hwVblankFired(')
    code+=sec(front,'    void stopVsync() {','\npublic:')
    code+=r'''
};
int main(){
    StandbyState s{}; gState=&s; board={};
    s.extIrqReady=s.vblankEnabled=true; s.dispCc.va=CC; s.mdp.va=MDP; s.mdss.va=99;
    for (unsigned j=0; j<SHENG_DISP_CC_GATE_COUNT; ++j) if(sheng_disp_cc_gate_reg(j)==SHENG_DISP_CC_MDP_CBCR) s.savedCbcrMask=1u<<j;
    IOInterruptEventSource wake;
    NativeLegacyDisplay display;
    display.vblankWakeSource=&wake;
    assert(!sheng_dpu_vblank_register(&NativeLegacyDisplay::hwVblankCallback,&display));
    sheng_dpu_vblank_arm(true);
    assert(s.vblankWanted);
    std::thread irq([&]{mdssVblankIrq(&s);});
    while(!entered.load()) std::this_thread::yield();
    display.stopVsync();
    assert(!display.gopHwVblank && !display.vblankWakeSource && !s.vblankCb && !s.vblankCtx);
    assert(!s.vblankWanted && drains && delivered==1 && removed==1 && freed==1 && disabled==1);
    irq.join();
    display.stopVsync();
    mdssVblankIrq(&s);
    sheng_dpu_vblank_arm(true);
    assert(!s.vblankWanted && delivered==1);
    for(unsigned i=0;i<1024;++i) {
        NativeLegacyDisplay other;
        assert(!sheng_dpu_vblank_register(&NativeLegacyDisplay::hwVblankCallback,&other));
        assert(sheng_dpu_vblank_register(&NativeLegacyDisplay::hwVblankCallback,&display));
        assert(sheng_dpu_vblank_register(nullptr,&display));
        sheng_dpu_vblank_arm(true);
        assert(s.vblankWanted);
        vblankSuspend(&s);
        assert(gateDispCcClocks(&s));
        other.stopVsync();
        assert(!s.vblankWanted && !s.vblankCtx && !s.vblankCb);
        assert(!board.gatedReads && !board.gatedWrites);
        assert(ungateDispCcClocks(&s));
        vblankResume(&s);
    }
    puts("PASS callback in flight blocked until driver unpublishes, double stop, stale rearm, 1024 suspended owner transitions");
}
'''
    return code


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--top', type=Path, required=True)
    top = cli.parse_args().top.resolve()
    package = top / 'device/package'
    standby = (package / 'ShengDisplayStandby.cpp').read_text(encoding='utf8')
    front = (top / 'UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp').read_text(encoding='utf8')
    flags = ['-std=c++17', '-O1', '-Werror', '-Wno-ignored-attributes',
             '-Wno-pointer-bool-conversion', '-UNDEBUG', '-I', str(package)]
    if sys.platform == 'darwin':
        flags += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    with tempfile.TemporaryDirectory(prefix='sheng-vblank-') as folder:
        for name, code in [('mmio', make(standby)), ('stop', callback(standby, front))]:
            cpp = Path(folder) / (name + '.cpp')
            exe = cpp.with_suffix('.exe')
            cpp.write_text(code, encoding='utf8')
            subprocess.run(['clang++', *flags, cpp, '-o', exe], check=True)
            subprocess.run([exe], timeout=20, check=True)


if __name__ == '__main__':
    main()
