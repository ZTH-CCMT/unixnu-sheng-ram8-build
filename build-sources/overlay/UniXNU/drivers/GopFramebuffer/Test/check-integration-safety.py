#!/usr/bin/env python3
"""Compile real integrated display methods against register/event doubles.

The large phase1 observation-only block is omitted from latchTick; its state
machine, timing, ownership, cancellation, and completion code is unmodified.
An intentional 50 ms early-retirement mutant must fail the same executable.
"""
from pathlib import Path
import json
import os
import shutil
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
text = (root / 'NativeLegacyDisplay.cpp').read_text(encoding='utf-8')
out = root / 'Test/.host-output'
out.mkdir(exist_ok=True)


def body(start, source=text):
    """Extract one C++ body, respecting comments, strings and nested braces."""
    at = source.index(start)
    brace = source.index('{', at)
    depth, i, mode = 0, brace, None
    while i < len(source):
        c, pair = source[i], source[i:i + 2]
        if mode == '//':
            if c == '\n':
                mode = None
        elif mode == '/*':
            if pair == '*/':
                mode = None
                i += 1
        elif mode in ('"', "'"):
            if c == '\\':
                i += 1
            elif c == mode:
                mode = None
        elif pair in ('//', '/*'):
            mode = pair
            i += 1
        elif c in ('"', "'"):
            mode = c
        elif c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return source[at:i + 1].replace(' override', '')
        i += 1
    raise ValueError(start)


latch = body('    void latchTick()')
observation = body('        if(phase1) {', latch)
latch = latch.replace(observation, '        // Observation-only ring serialization is not exercised here.')
names = [
    '    bool isValidated(', '    void removeValidated(',
    '    static uint32_t gpuResetEpoch()', '    static bool gpuEpochStable(',
    '    bool addValidated(', '    uint64_t take(', '    uint64_t seqOf(',
    '    void clearFenceWait()', '    bool discardResetSwap(',
    '    void clearBootScanoutSlot()', '    void releaseDirectSlot(',
    '    void releaseStoppedDirectSlots(', '    void directToBoot()', '    bool bootScanoutReady()',
    '    void clearRetirement()', '    void scheduleRetirement(', '    bool retireLatched(',
    '    void continueLatched()', '    static void retirementReady(', '    void finishTransfer(',
    '    bool gpuCopyBusy()', '    bool offerGpuCopy(', '    static void transferEventReady(',
    '    void gpuComplete(', '    void stopTransferEvents()',
]
methods = '\n'.join(body(name) for name in names) + '\n' + latch

harness = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include "NativeLatchSchedule.h"
#include "NativeTimedPresent.h"
#include "NativeSnapshotPin.h"
#include "NativeScanReturn.h"
#ifdef NDEBUG
#error Regression assertions must remain enabled
#endif
using IOReturn=int;
struct OSObject {int holds=1;void retain(){++holds;}void release(){assert(holds>0);--holds;}};
struct Memory:OSObject {int completes=0;void complete(){++completes;}};
using IOMemoryDescriptor=Memory;
struct OriginalLegacySwapRequest {int id;};
struct IOTimerEventSource:OSObject {unsigned us=0,ms=0,cancels=0;void setTimeoutUS(unsigned n){us=n;}void setTimeoutMS(unsigned n){ms=n;}void cancelTimeout(){++cancels;}};
struct IOInterruptEventSource:OSObject {unsigned events=0;void interruptOccurred(void*,void*,int){++events;}};
struct IOWorkLoop {unsigned removed=0;void removeEventSource(OSObject*){++removed;}};
using IOLock=std::mutex;
static void IOLockLock(IOLock *p){p->lock();}
static void IOLockUnlock(IOLock *p){p->unlock();}
#define OSSafeReleaseNULL(p) do{if(p){(p)->release();(p)=nullptr;}}while(0)
static uint64_t now=0;
static uint32_t epoch=3;
static uint32_t native_adreno_reset_epoch(){return epoch;}
static uint64_t mach_absolute_time(){return now;}
static void absolutetime_to_nanoseconds(uint64_t x,uint64_t *v){*v=x;}
static uint32_t native_legacy_direct[14]={};
static uint64_t native_legacy_latch_stats[3]={};
enum {GpuTraceDisplayFence,GpuTraceDisplayLatch};
template<class...T>static void gpuTraceEvent(T...){ }
static bool acceptOffer=true;
static bool native_legacy_gpu_offer(void*,Memory*,uint64_t,uint32_t,uint32_t,uint32_t){return acceptOffer;}
struct NativeLegacyDisplay:OSObject {
    static constexpr unsigned kDirectSlots=4,kCtlFlush=0,kBootIova=1,kBootStride=128;
    uint32_t regs[1]={0};volatile uint32_t *mdp=regs;
    struct DirectSlot {OSObject *surface=nullptr;Memory *memory=nullptr;};
    DirectSlot directSlots[kDirectSlots];
    native_display::SnapshotPin snapshotPin;
    native_display::ScanReturn scanReturn;
    int shownSlot=0,pendingSlot=1,stagedSlot=-1;
    bool directOn=true,directBoot=false,bootSwitchPending=false,transferred=true;
    bool latchTimedOut=false,gopVsyncPll=true,latchCoarseWake=false,phase1=false;
    uint64_t latchStart=0,vsyncPllAnchor=0,latchCoarseOvershoots=0,lastConfirmedLatchUs=0;
    native_timed_present::PeriodEstimator periodEst={};
    uint64_t measuredPeriod=0,lastConfirmedLatchAbs=0;
    bool timedKickDeferred=false,rekick=false;
    OriginalLegacySwapRequest a{1},b{2};
    const OriginalLegacySwapRequest *head=&a,*latchRequest=&a,*stagedRequest=nullptr,*gpuRequest=nullptr;
    const OriginalLegacySwapRequest *validated[8]={};uint64_t validatedAt[8]={},validatedAtMach[8]={},traceRequestIds[8]={};
    uint32_t validatedGpuEpoch[8]={};bool validatedAborted[8]={};
    struct Taken{const OriginalLegacySwapRequest *request=nullptr;uint64_t seq=0;};Taken takenSwaps[8];uint64_t takeSeq=0;
    bool stagedReady=false,retireEnabled=true,retireSucceeds=true,forceRetirement=false,retirementDirect=false;
    uint64_t retirementTime=0;const OriginalLegacySwapRequest *retireRequest=nullptr;
    IOTimerEventSource latchStorage,retireStorage,fenceStorage;
    IOTimerEventSource *latchTimer=&latchStorage,*retireTimer=&retireStorage,*fenceTimer=&fenceStorage;
    const OriginalLegacySwapRequest *fenceFor=nullptr;uint32_t fenceTarget=0;uint64_t fenceSince=0;
    bool fenceCaptured=false,fenceSlow=false,e1HaveSurf=false;uint32_t e1SurfTarget[2]={},e1SurfEpoch=0;
    IOLock lock;IOLock *gpuCompletionLock=&lock;IOInterruptEventSource completionStorage;IOInterruptEventSource *gpuCompletionSource=&completionStorage;
    bool gpuCopyOutstanding=false,gpuResultReady=false;int gpuResult=0;
    IOWorkLoop loop;unsigned kicked=0,flipped=0,retired=0,copyDone=0,armCalls=0,disarms=0;
    int lastStatus=0;uint64_t lastRetiredTime=0;
    static uint64_t nowUs(){return now/1000;}
    uint64_t traceId(const OriginalLegacySwapRequest *r){return r?r->id:0;}
    const OriginalLegacySwapRequest *pendingSwapRequest(){return head;}
    IOWorkLoop *getWorkLoop(){return &loop;}
    void stat(unsigned){}void note(unsigned,int,const OriginalLegacySwapRequest*){}
    void disarmFenceWatch(){++disarms;}void untake(const OriginalLegacySwapRequest *r){for(auto &v:takenSwaps)if(v.request==r)v={};}
    void clearStaged(){stagedRequest=nullptr;stagedSlot=-1;stagedReady=false;}
    void flip(uint32_t,uint32_t){regs[0]=3;++flipped;}
    void flipStagedNow(){++flipped;}
    void kickSwapQueue(){++kicked;}
    void armLatchTimer(bool){++armCalls;latchTimer->setTimeoutUS(150);}
    bool retireSwap(const OriginalLegacySwapRequest *r,bool,uint64_t t){
        if(!retireSucceeds)return false;
        assert(r==head);++retired;lastRetiredTime=t;removeValidated(r);head=nullptr;return true;
    }
    void finishGpuSwap(int status){++copyDone;lastStatus=status;}
METHODS
};
static void initialize(NativeLegacyDisplay &d){d.validated[0]=&d.a;d.validatedGpuEpoch[0]=epoch;}
int main(){
    {NativeLegacyDisplay d;initialize(d);d.regs[0]=3;
     for(uint64_t t:{49000000ull,50000000ull,60000000ull,500000000ull}){
       now=t;d.latchTick();assert(d.retired==0);assert(d.shownSlot==0&&d.pendingSlot==1&&d.latchRequest==&d.a);}
     assert(d.latchTimedOut);d.regs[0]=0;now=501000000;d.latchTick();
     assert(d.retired==1&&d.shownSlot==1&&d.pendingSlot==-1&&d.lastRetiredTime==now);}
    {NativeLegacyDisplay d;d.regs[0]=3;d.latchRequest=nullptr;now=70000000;d.latchTick();
     assert(d.shownSlot==0&&d.pendingSlot==1&&d.retired==0);
     d.regs[0]=0;d.latchTick();assert(d.shownSlot==1&&d.pendingSlot==-1&&d.retired==0&&d.kicked==1);}
    {NativeLegacyDisplay d;d.latchRequest=nullptr;d.pendingSlot=-1;
     assert(!d.bootScanoutReady());assert(d.bootSwitchPending&&d.shownSlot==0&&d.flipped==1);
     d.latchTick();assert(d.shownSlot==0);d.regs[0]=0;d.latchTick();assert(d.shownSlot==-1&&!d.bootSwitchPending&&d.kicked==1);}
    {NativeLegacyDisplay d;Memory m[4];OSObject surfaces[4];for(int i=0;i<4;++i)d.directSlots[i]={&surfaces[i],&m[i]};
     assert(d.snapshotPin.begin(2,&m[2]));d.releaseStoppedDirectSlots(false);
     assert(m[0].completes==0&&m[1].completes==0&&m[2].completes==0&&m[3].completes==1);
     d.snapshotPin.end();d.releaseStoppedDirectSlots(true);for(auto &v:m)assert(v.completes==1);}
    {NativeLegacyDisplay d;OriginalLegacySwapRequest r[9];for(int i=0;i<8;++i){r[i].id=i;assert(d.addValidated(&r[i],epoch));assert(d.take(&r[i]));}
     assert(!d.addValidated(&r[8],epoch));assert(d.take(&r[8])==0);assert(d.validated[0]==&r[0]&&d.takenSwaps[0].request==&r[0]);}
    {NativeLegacyDisplay d;initialize(d);d.latchRequest=nullptr;epoch+=2;
     assert(d.discardResetSwap(&d.a));assert(d.retired==1&&d.flipped==0);}
    {NativeLegacyDisplay d;initialize(d);d.validated[1]=&d.b;d.validatedGpuEpoch[1]=epoch;
     d.stagedRequest=&d.b;d.stagedSlot=2;epoch+=2;assert(d.discardResetSwap(&d.b));
     assert(d.retired==0&&d.validatedAborted[1]&&d.stagedRequest==nullptr);
     d.head=&d.b;d.latchRequest=nullptr;assert(d.discardResetSwap(&d.b));assert(d.retired==1&&d.flipped==0);}
    {NativeLegacyDisplay d;initialize(d);d.retireSucceeds=false;assert(!d.retireLatched(&d.a,123));
     assert(d.retireRequest==&d.a&&d.retirementDirect&&d.retireStorage.ms==1);
     d.retireSucceeds=true;NativeLegacyDisplay::retirementReady(&d,nullptr);assert(d.retired==1&&d.lastRetiredTime==123&&d.retireRequest==nullptr);}
    {NativeLegacyDisplay d;Memory m;d.gpuCopyOutstanding=false;assert(d.offerGpuCopy(&m,128,32,32,1));assert(d.holds==2);
     d.gpuComplete(7);assert(d.copyDone==0&&d.gpuResultReady&&d.completionStorage.events==1&&d.holds==2);
     NativeLegacyDisplay::transferEventReady(&d,nullptr,0);assert(d.copyDone==1&&d.lastStatus==7&&!d.gpuCopyOutstanding&&d.holds==1);}
    {NativeLegacyDisplay d;Memory m;assert(d.offerGpuCopy(&m,128,32,32,1));d.stopTransferEvents();
     assert(d.holds==2);d.gpuComplete(9);assert(d.holds==1&&!d.gpuCopyOutstanding&&d.copyDone==0);}
    {NativeLegacyDisplay d;Memory m;assert(d.offerGpuCopy(&m,128,32,32,1));d.gpuComplete(0);d.stopTransferEvents();assert(d.holds==1&&!d.gpuCopyOutstanding);}
    puts("PASS production display methods: late latch, cancelled latch, boot switch acknowledgement, stop pins, bounded tables, reset cancellation, retirement retry, asynchronous GPU completion and late callbacks");
}
'''
harness = harness.replace('METHODS', methods)
compiler = os.environ.get('CXX') or shutil.which('clang++') or shutil.which('g++')
env = os.environ.copy()
if sys.platform == 'win32':
    vs = Path(r'C:/Program Files/Microsoft Visual Studio/2022/Community/VC')
    if not compiler:
        compiler = str(vs / 'Tools/Llvm/x64/bin/clang++.exe')
    batch = out / 'vc-env.cmd'
    batch.write_text('@echo off\ncall "' + str(vs / 'Auxiliary/Build/vcvars64.bat') + '" >nul\nset\n')
    environment = subprocess.check_output(['cmd.exe', '/d', '/c', str(batch)], text=True, errors='replace')
    for line in environment.splitlines():
        if '=' in line:
            key, value = line.split('=', 1)
            env[key] = value
if not compiler:
    raise SystemExit('A C++20 compiler is required')
results = []
for name, source, expected in [('integrated', harness, 0), ('early-retirement-mutant', harness.replace('        if(pending) {', '        if(pending && !late) {', 1), 1)]:
    cpp, executable = out / (name + '.cpp'), out / (name + ('.exe' if sys.platform == 'win32' else ''))
    cpp.write_text(source, encoding='utf-8')
    command = [compiler, '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-address', '-I', str(root), str(cpp), '-o', str(executable)]
    if sys.platform != 'win32':
        command[1:1] = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    compile_run = subprocess.run(command, env=env, capture_output=True, text=True)
    row = {'case': name, 'compile_exit': compile_run.returncode, 'compile_output': compile_run.stdout + compile_run.stderr}
    if compile_run.returncode:
        print(row['compile_output'])
        raise SystemExit(compile_run.returncode)
    run = subprocess.run([str(executable)], env=env, capture_output=True, text=True)
    row.update(exit=run.returncode, output=run.stdout + run.stderr)
    results.append(row)
    if (run.returncode == 0) != (expected == 0):
        print(json.dumps(row, indent=2))
        raise SystemExit('Unexpected regression-test result')
    print(('PASS ' if expected == 0 else 'PASS negative control: ') + name)
    if expected == 0:
        print(run.stdout.strip())
(out / 'production-safety-results.json').write_text(json.dumps(results, ensure_ascii=False, indent=2), encoding='utf-8')
