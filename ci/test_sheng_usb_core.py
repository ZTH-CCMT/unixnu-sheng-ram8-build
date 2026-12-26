"""Exercise the real role switch against injected clock, repeater and xHCI failures."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from test_sheng_usb_restore import extract

STUB = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#define CHECK(x) do {if(!(x)){printf("FAIL %d: %s\n",__LINE__,#x);exit(51);}}while(0)
static unsigned live, fails, faultStep, calls, writes, writeFail, phyResets, slept, readyAt;
static uint32_t spmiCore[0x3000/4], spmiCfg[0x2000/4], regs[0x2000/4], xhci[0x8000/4], phy[1], scratch[16];
struct Map { void release(){CHECK(live);--live;} } mem;
struct Region { Map *map; volatile uint32_t *va; };
Region gGlobals={&mem,regs}, gXhciRegs={&mem,xhci},gGcc={&mem,phy},gPhy={&mem,phy},gScratch={&mem,scratch};
bool mapRegion(Region &r,uint64_t pa,uint64_t) {
    if (++calls==faultStep) return false;
    r={&mem,pa==0xc400000?spmiCore:pa==0xc42d000?spmiCfg:phy};++live;return true;
}
struct Spmi {volatile uint32_t *core,*cnfg,*obs,*chn; uint64_t obsBytes,chnBytes; int apid;};
struct Tune {uint8_t offset,value;};
static const Tune kQcomRepeaterTune[]={{0x10,1}};
static const uint8_t kQcomRepeaterEnable=1,kQcomRepeaterEnableBit=1,kQcomRepeaterForceEn5=2,
                     kQcomRepeaterForceVal5=3,kQcomRepeaterStatus=4,kQcomRepeaterOk=1;
uint32_t native_usb_stats[54];
bool spmiWrite(const Spmi& s,uint8_t,uint8_t) {CHECK(s.apid==1); return ++writes!=writeFail;}
bool spmiRead(const Spmi&,uint8_t,uint8_t *out){*out=1;return true;}
enum {kRoleNone,kRoleDevice,kRoleHost};
int gCoreRole=kRoleDevice;
bool gHostRoleActive,gSuperSpeed,gUsbSsDisabled,gDpModeActive,gDpFourLane;
unsigned gCoreTransitioning,gCnrSts,gCnrMs,quirks,clockCalls;
unsigned hostQuirksMask(){return quirks;}
int gPhyMuxLock=1,held;
void IOLockLock(int){CHECK(!held++);}
void IOLockUnlock(int){CHECK(!--held);}
void barrier(){}
void IODelay(unsigned){}
void IOSleep(unsigned ms) { slept+=ms; if(readyAt && slept>=readyAt) xhci[9]=0; }
void resetAndInitEusb2Phy(){++phyResets;}
bool clocksAndResets(){++clockCalls;return !fails;}
bool superSpeedInit(bool,bool=false){return true;}
void selectPipeClock(){}
void selectUtmiClock(){}
void applyDwc3HostQuirks(bool){}
void vbusOverride(bool){}
struct QcomDwc3Nub {static void route(void*){}};
static uint32_t smmu[3*1024];
Region gSmmu={&mem,smmu};
unsigned gSmmuBank=1,gSmmuPages=1, gDeviceResets, gRoleGeneration=1;
bool gDeviceStackAllowed,gDeviceBusOn,gRoleDirty,gDeviceStopIssued;
int gRoleLock=2;
unsigned samples,delayTotal,cutAt,logTimes[3];
bool roleCurrent(uint32_t gen,unsigned delay) {
    CHECK(!held);
    delayTotal+=delay;
    if (cutAt==delayTotal) ++gRoleGeneration;
    return gen==gRoleGeneration;
}
void IOLog(const char*,unsigned gen,unsigned elapsed,...) {
    CHECK(!held && samples<3 && gen==gRoleGeneration);
    logTimes[samples++]=elapsed;
}
"""

WINDOW = r"""
constexpr int kIOMapInhibitCache=1;
struct IOMemoryMap {
    uint64_t addr=0x80000000, length=0x1000;
    unsigned released=0;
    void release(){ ++released; }
    uint64_t getVirtualAddress() const { return addr; }
    uint64_t getLength() const { return length; }
};
struct IOService {
    IOMemoryMap *window;
    IOMemoryMap *mapDeviceMemoryWithIndex(int i,int flags){
        CHECK(i==0 && flags==kIOMapInhibitCache);return window;
    }
};
struct AppleUSBXDCI {
    uint8_t storage[0x448-sizeof(void*)]={};
    IOMemoryMap *mapping=nullptr;
    uint64_t addr=0;
    unsigned starts=0;
    virtual bool start(IOService*) { ++starts;return true; }
};
struct Controller : AppleUSBXDCI {
// REAL_XDCI_START
};
static void checkWindow(){
    for (unsigned i=0;i!=6;++i){
        IOMemoryMap m;
        IOService provider{i?&m:nullptr};
        if(i==1)m.addr=0;
        if(i==2)m.length=0xfff;
        if(i==3)m.addr+=2;
        if(i==5)m.length=0x4000;
        Controller c;
        CHECK(reinterpret_cast<uintptr_t>(&c.mapping)-reinterpret_cast<uintptr_t>(&c)==0x448);
        bool ready=c.start(&provider);
        CHECK(ready==(i>=4));
        if(ready)CHECK(c.starts==1 && c.mapping==&m && c.addr==m.addr && !m.released);
        else CHECK(!c.starts && !c.mapping && !c.addr && m.released==(i!=0));
    }
    puts("PASS XDCI window: missing, zero VA, short, misaligned, exact, larger");
}
"""

SETUP = r"""
static void init() {
    calls=writes=faultStep=writeFail=phyResets=slept=readyAt=clockCalls=fails=quirks=0;
    gCoreRole=kRoleDevice;gHostRoleActive=false;gCoreTransitioning=0;
    gDpModeActive=gDpFourLane=false;gXhciRegs.va=xhci;
    xhci[0]=0x20;xhci[9]=0;
    spmiCore[1]=2;spmiCore[0x2000/4+1]=0x7fd00u;spmiCfg[1]=0;
}
"""
TEST = r"""
int main(){
    checkWindow();
    for(unsigned i=1;i<=4;++i) {
        init();faultStep=i;
        CHECK(!setCoreRole(kRoleHost) && !live && !phyResets && !gHostRoleActive && !held);
        faultStep=0;CHECK(setCoreRole(kRoleHost) && !live && !held && gCoreRole==kRoleHost);
    }
    for(unsigned dir : {0u,1u})for(unsigned i : {1u,2u}){
        init();writeFail=i;
        int target=dir?kRoleDevice:kRoleHost;
        gCoreRole=dir?kRoleHost:kRoleDevice;
        CHECK(!setCoreRole(target) && !phyResets && !live && !held && gCoreRole==kRoleNone);
        CHECK(setCoreRole(target) && phyResets==1 && gCoreRole==target && !live && !held);
    }
    for(unsigned cap : {0u,1u,0x1cu,0x21u,0xffu}){
        init();xhci[0]=cap;
        CHECK(!setCoreRole(kRoleHost) && gCoreRole==kRoleNone && !gHostRoleActive && !held);
        xhci[0]=0x20;CHECK(setCoreRole(kRoleHost));
    }
    init();gXhciRegs.va=nullptr;CHECK(!setCoreRole(kRoleHost) && !held);
    init();xhci[9]=0xffffffffu;CHECK(!setCoreRole(kRoleHost) && !held);
    init();xhci[9]=1u<<11;
    CHECK(!setCoreRole(kRoleHost) && gCnrMs==1000 && !gHostRoleActive && !held);
    xhci[9]=0;CHECK(setCoreRole(kRoleHost) && !gHostRoleActive && !held);
    init();xhci[9]=1u<<11;readyAt=145;
    CHECK(setCoreRole(kRoleHost) && gCnrMs==25 && gCoreRole==kRoleHost && !held);
    init();fails=1;quirks=1u<<14;
    CHECK(!setCoreRole(kRoleHost) && !phyResets && gCoreRole==kRoleNone && !held);
    CHECK(!setCoreRole(kRoleDevice) && clockCalls==2 && !phyResets && !held);
    fails=0;
    CHECK(setCoreRole(kRoleDevice) && clockCalls==3 && phyResets==1 && !held);
    init();gDpModeActive=gDpFourLane=true;quirks=1u<<14;fails=1;
    CHECK(setCoreRole(kRoleHost) && !clockCalls && !held);
    CHECK(!live && !gCoreTransitioning);
    init();
    regs[0x70c/4]=0x0010e69c;regs[0x720/4]=0x42;regs[0x80c/4]=0x1234;
    smmu[2048+0x58/4]=0x5678;
    for(unsigned flags=0;flags<64;++flags){
        gDeviceBusOn=!(flags&1); gDeviceResets=flags&2;
        gDeviceStackAllowed=!(flags&4); gCoreTransitioning=flags&8;
        gGlobals.va=(flags&16)?nullptr:regs;
        gSmmu.va=(flags&32)?nullptr:smmu;
        native_usb_stats[26]=0x42;
        CHECK(sampleDeviceLocked(true)==!flags);
        CHECK(native_usb_stats[26]==(flags?0x42u:0x0010e69cu));
    }
    gGlobals.va=regs;gSmmu.va=smmu;gDeviceStackAllowed=gDeviceBusOn=true;
    gCoreTransitioning=gDeviceResets=0;
    for(unsigned stop : {0u,250u,1000u,3000u}){
        cutAt=stop;samples=delayTotal=0;
        sampleNewDevice(gRoleGeneration);
        CHECK(!held && samples==(stop==250?0u:stop==1000?1u:stop==3000?2u:3u));
        CHECK(delayTotal==(stop?stop:3000));
        for(unsigned i=0;i<samples;++i) CHECK(logTimes[i]==(i==0?250u:i==1?1000u:3000u));
        CHECK(native_usb_stats[27]==0x42 && native_usb_stats[29]==0x1234 && native_usb_stats[30]==0x5678);
    }
    gRoleDirty=true;samples=delayTotal=cutAt=0;
    sampleNewDevice(gRoleGeneration);
    CHECK(!held && !samples && delayTotal==250);
    puts("PASS device snapshots: 64 power/reset/map states, 3 bounded samples and cancellation at every deadline");
    puts("PASS DWC3 map failures, both repeater writes in both roles, CNR timeout/readiness, clock recovery and DP ownership");
}
"""


def build(src, test):
    body=STUB
    body+=''.join(line+'\n' for line in src.splitlines() if line.startswith('constexpr uint32_t kXdciWindowBytes ='))
    first=src.index('    bool start(IOService *provider) override {',src.index('class QcomDwc3Xdci :'))
    last=src.index('\n    }',first)+6
    body+=WINDOW.replace('// REAL_XDCI_START',src[first:last])
    for key in ['bool repeater(', 'bool reinitEusb2ForRole(', 'bool waitXhciCnrClear(',
                'bool programCoreRoleLocked(', 'bool setCoreRole(',
                'bool sampleDeviceLocked(', 'void sampleNewDevice(']:
        body+=extract(src,key)
    with tempfile.TemporaryDirectory(prefix='usb-core-') as tmp:
        cpp=Path(tmp)/'core.cpp'
        exe=cpp.with_suffix('.exe')
        cpp.write_text(body+SETUP+test,encoding='utf-8')
        subprocess.run(['clang++','-std=c++17','-Wall','-Wextra','-Werror','-O2','-UNDEBUG',
                        cpp,'-o',exe],check=True,cwd=tmp)
        subprocess.run([exe],check=True,cwd=tmp,timeout=10)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--top',type=Path,required=True)
    build((p.parse_args().top/'device/drivers/QcomDwc3/QcomDwc3.cpp').read_text(encoding='utf-8'), TEST)
