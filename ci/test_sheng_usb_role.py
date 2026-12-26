"""Check the real sheng role worker with a deterministic IOKit power-request double."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def section(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


PREAMBLE = r"""
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#define CHECK(cond) do { if(!(cond)) { std::printf("FAIL at %d: %s\n",__LINE__,#cond); std::exit(43); } } while(0)
using IOLock = int;
using wait_result_t = int;
using IOReturn = int;
enum { THREAD_UNINT=0, THREAD_TIMED_OUT=1, kMillisecondScale=1, kIOServiceSynchronous=1,
       kIOReturnSuccess=0, kIOReturnNotReady=7, kIOReturnBusy=8, kIOReturnTimeout=9 };
volatile uint32_t native_usb_stats[64];
struct QcomUcsi {};
struct QcomDwc3Xhci {};
struct QcomDwc3Nub {
    bool terminate(int);
    void PMstop(){}
    void release(){}
    static void route(QcomDwc3Nub*){}
};
static int locked,on,off,failOn,failOff,hosts,action,notifications;
static bool asyncAck,hostFails,stopFails,noConfig;
static uint64_t now;
static bool property, powered;
struct IOService {
    static IOService *getResourceService(){ static IOService s;return &s; }
    bool setProperty(const char*,const char*){property=true;return true;}
    void removeProperty(const char*){property=false;}
};
struct QcomDwc3Xdci { IOReturn cable(bool); };
struct Parked {};
bool gHostRoleActive,gRetimerReady,gDpModeActive,gRetimerPowered;
unsigned gRetimerMode,gHostPortsSeen,gHostHubsSeen,gHostDevsSeen;
IOLock *gPhyMuxLock;
void IOLockLock(IOLock*) {CHECK(!locked);locked=1;}
static void (*afterUnlock)();
void IOLockUnlock(IOLock*) {
    CHECK(locked);locked=0;
    if(afterUnlock){auto run=afterUnlock;afterUnlock=nullptr;run();}
}
void IOLockWakeup(IOLock*,void*,bool){CHECK(locked);}
void IOLockSleep(IOLock*,void*,int);
int IOLockSleepDeadline(IOLock*,void*,uint64_t,int);
void clock_interval_to_deadline(unsigned ms,int,uint64_t *deadline){*deadline=now+ms;}
void IOSleep(unsigned ms){CHECK(!locked);now+=ms;}
bool retimerApplyModeLocked(unsigned,bool,bool){gRetimerPowered=false;return true;}
void followOrientation(bool);
unsigned gCoreTransitioning;
bool setCoreRole(int);
void vbusOverride(bool value) {powered=value;}
bool enterHost();
void hostStats(){}
void sampleNewDevice(uint32_t){CHECK(!locked);}
"""


TEST = r"""
QcomDwc3Xdci ctrl;
QcomDwc3Nub device,host;
IOLock mutex;
bool QcomDwc3Nub::terminate(int) {CHECK(!locked);return !stopFails;}

void IOLockSleep(IOLock*,void*,int) {
    CHECK(locked);
    if(action==11 && gWakeOnDeviceIdle) {
        // Keep the same worker stack alive over the late PM callback.
        action=0;
        IOLockUnlock(gRoleLock);
        CHECK(gDeviceStopIssued && powered && on==3 && off==1);
        CHECK(deviceBusPower(false)==kIOReturnSuccess);
        IOLockLock(gRoleLock);
        return;
    }
    if(notifications>0) {
        --notifications;
        IOLockUnlock(gRoleLock);
        wantRole(gRoleWanted);  // Duplicate charger events must not restart a failed request forever.
        IOLockLock(gRoleLock);
        return;
    }
    throw Parked{};
}
int IOLockSleepDeadline(IOLock*,void*,uint64_t deadline,int) {
    CHECK(locked);
    if(gRoleApplied==kRoleHost && !gRoleDirty)throw Parked{};
    CHECK(deadline>now);
    if((action==7 || action==8) && gDeviceStopIssued && gDeviceBusOn) {
        const int original=action;
        action=0;
        IOLockUnlock(gRoleLock);
        CHECK(!hosts && gDeviceBusOn && !gDeviceStackAllowed);
        CHECK(deviceBusPower(true)==kIOReturnNotReady);
        CHECK(deviceBusPower(false)==kIOReturnSuccess);
        if(original==8)wantRole(kRoleDevice);
        IOLockLock(gRoleLock);
        now+=15;
        return 0;
    }
    if(action==5){
        action=0;
        IOLockUnlock(gRoleLock);
        wantRole(gRoleWanted); // A duplicate must not shorten the original absolute deadline.
        IOLockLock(gRoleLock);
        return 0;
    }
    if(action==3) {
        action=0;
        IOLockUnlock(gRoleLock);
        wantRole(kRoleNone);
        IOLockLock(gRoleLock);
    }
    now=deadline;
    return THREAD_TIMED_OUT;
}
void followOrientation(bool) {
    CHECK(!locked);
    if(action==4){action=0;wantRole(kRoleNone);}
}
bool setCoreRole(int role) {
    CHECK(!locked);
    if(action==6){action=0;wantRole(kRoleNone);}
    CHECK(!gDeviceBusOn && !gDeviceResets);
    gCoreRole=role;
    return true;
}
bool enterHost() {
    CHECK(!locked && !powered && !gDeviceResets && !gDeviceStackAllowed);
    ++hosts;
    if(hostFails)return false;
    gHostNub=&host;gHostRoleActive=true;return true;
}
IOReturn QcomDwc3Xdci::cable(bool enable) {
    CHECK(!locked && on+off<16);
    if(enable) {
        ++on;
        if(action==1){action=0;wantRole(kRoleNone);}
        if(action==9 || action==10){
            action=action==10?11:0;
            CHECK(deviceBusPower(true)==kIOReturnSuccess);
        }
        if(on<=failOn)return kIOReturnBusy;
        if(!noConfig)CHECK(deviceBusPower(true)==kIOReturnSuccess);
    } else {
        ++off;
        if(action==2){action=0;wantRole(kRoleDevice);}
        if(off<=failOff)return kIOReturnBusy;
        if(!asyncAck && !noConfig)CHECK(deviceBusPower(false)==kIOReturnSuccess);
    }
    return kIOReturnSuccess;
}
void drive(int target,void (*change)()=nullptr){
    wantRole(target);
    afterUnlock=change;
    try {roleThread(nullptr,0);} catch(Parked&){CHECK(locked);locked=0;}
    CHECK(!afterUnlock);
}
void reset(){
    on=off=failOn=failOff=hosts=action=notifications=0;
    property=powered=asyncAck=false;
    gController=&ctrl;gDeviceNub=&device;gHostNub=nullptr;gRoleLock=&mutex;
    gRoleDirty=gDeviceBusOn=gDeviceStopIssued=gWakeOnDeviceIdle=gHostRoleActive=false;
    hostFails=stopFails=noConfig=false;gDeviceResets=0;
    gDeviceStackAllowed=true;gRoleWanted=gRoleApplied=kRoleNone;gCoreRole=kRoleDevice;now=0;
    gRoleGeneration=0;
}
void show(const char *name){
   std::printf("%s on=%d off=%d host=%d power=%d property=%d wanted=%d applied=%d waited=%llu ms\n",
              name,on,off,hosts,powered,property,gRoleWanted,gRoleApplied,(unsigned long long)now);
}
int main() {
    reset();notifications=100;drive(kRoleDevice);show("healthy");
    CHECK(on==1 && !off && !hosts && powered && property && gRoleApplied==kRoleDevice && now==0);
    reset();failOn=1;notifications=10;drive(kRoleDevice);show("cold");
    const bool recovered=on==2 && off==0 && hosts==0 && powered && property && gRoleApplied==kRoleDevice && now==100;
    reset();drive(kRoleDevice);failOff=100;notifications=10;drive(kRoleHost);show("host-blocked");
    const bool protectedHost=off==3 && !hosts && powered && property && gRoleApplied==kRoleDevice &&
                             gDeviceStackAllowed && now==300 && native_usb_stats[20]==kIOReturnBusy;
    reset();drive(kRoleDevice);action=2;drive(kRoleHost);show("changed-while-stopping");
    const bool stopRace=!hosts && powered && property && gDeviceStackAllowed && gRoleApplied==kRoleDevice && on==2 && off==1;
    reset();action=4;drive(kRoleDevice);show("changed-while-starting");
    const bool startRace=!on && !off && !powered && !property && gRoleApplied==kRoleNone;
    reset();gController=nullptr;drive(kRoleDevice);show("missing-controller");
    CHECK(recovered && protectedHost && stopRace && startRace);
    CHECK(!on && !powered && !property && gRoleApplied==kRoleNone && native_usb_stats[20]==kIOReturnNotReady);
    reset();gDeviceNub=nullptr;drive(kRoleDevice);
    CHECK(!on && !powered && !property && gRoleApplied==kRoleNone && native_usb_stats[20]==kIOReturnNotReady);

    reset();failOn=100;notifications=100;drive(kRoleDevice);show("permanent-on-failure");
    CHECK(on==3 && !off && !hosts && !property && !powered && now==300 && gRoleApplied==kRoleNone);
    CHECK((native_usb_stats[44]&0xffffu)==(unsigned(kRoleDevice)<<8));
    drive(kRoleNone);failOn=0;drive(kRoleDevice);
    CHECK(on==4 && !off && powered && property && gRoleApplied==kRoleDevice);

    reset();drive(kRoleDevice);failOff=1;drive(kRoleHost);show("stop-recovered");
    CHECK(off==2 && hosts==1 && !powered && !property && !gDeviceStackAllowed && gRoleApplied==kRoleHost && now==100);
    reset();drive(kRoleDevice);failOff=100;notifications=100;drive(kRoleNone);
    CHECK(off==3 && !hosts && powered && property && gRoleApplied==kRoleDevice && now==300);
    drive(kRoleDevice);
    CHECK(on==1 && off==6 && !hosts && powered && property);
    reset();failOn=1;action=3;drive(kRoleDevice);
    CHECK(on==1 && !off && !powered && !property && gRoleApplied==kRoleNone);
    reset();failOn=2;action=5;drive(kRoleDevice);
    CHECK(on==3 && !off && powered && property && now==300 && gRoleApplied==kRoleDevice);
    reset();action=6;drive(kRoleDevice);
    CHECK(!on && !off && !powered && !property && gRoleApplied==kRoleNone);
    reset();action=1;drive(kRoleDevice); // Already accepted when the new request arrived.
    CHECK(on==1 && off==1 && !powered && !property && gRoleApplied==kRoleNone);
    reset();drive(kRoleDevice);action=2;failOff=1;drive(kRoleHost);
    CHECK(on==2 && off==2 && !hosts && powered && property && gDeviceStackAllowed && gRoleApplied==kRoleDevice);
    reset();drive(kRoleDevice);asyncAck=true;drive(kRoleNone); // Accepted PM callback may be delayed.
    CHECK(on==1 && off==1 && now==2000 && powered && !property && gRoleApplied==kRoleDevice);
    CHECK(gWakeOnDeviceIdle && gDeviceStopIssued && native_usb_stats[20]==kIOReturnTimeout);
    CHECK(deviceBusPower(false)==kIOReturnSuccess);
    drive(kRoleNone);
    CHECK(now==2000 && !powered && !property && gRoleApplied==kRoleNone && off==1);
    reset();gController=nullptr;gDeviceNub=nullptr;gDeviceStackAllowed=false;drive(kRoleHost);
    CHECK(hosts==1 && !on && !off && gRoleApplied==kRoleHost);  // host-only boot
    reset();drive(kRoleDevice);wantRole(kRoleNone);drive(kRoleDevice);
    CHECK(on==2 && off==1 && powered && property && gRoleApplied==kRoleDevice);
    reset();drive(kRoleDevice);asyncAck=true;drive(kRoleHost);show("OFF pending");
    CHECK(now==2000 && !hosts && powered && !property && gRoleApplied==kRoleDevice);
    CHECK(gWakeOnDeviceIdle && gDeviceStopIssued && native_usb_stats[20]==kIOReturnTimeout);
    drive(kRoleHost);CHECK(now==2000 && !hosts); // duplicate status cannot re-arm the timeout
    CHECK(deviceBusPower(false)==kIOReturnSuccess);drive(kRoleHost);
    CHECK(hosts==1 && !powered && !gDeviceStopIssued && gRoleApplied==kRoleHost && off==1);
    CHECK(!beginDeviceReset() && deviceBusPower(true)==kIOReturnNotReady);
    reset();drive(kRoleDevice);asyncAck=true;action=2;drive(kRoleHost);
    CHECK(!hosts && powered && now==2000 && off==1 && gRoleWanted==kRoleDevice);
    asyncAck=false;drive(kRoleNone);
    CHECK(!hosts && !powered && now==2000 && off==2 && gRoleApplied==kRoleNone);
    drive(kRoleDevice);CHECK(powered && on==2 && gRoleApplied==kRoleDevice);
    reset();drive(kRoleDevice);asyncAck=true;action=7;drive(kRoleHost);
    CHECK(now==15 && hosts==1 && !powered && gRoleApplied==kRoleHost);
    reset();drive(kRoleDevice);asyncAck=true;action=8;drive(kRoleHost);
    CHECK(now==15 && !hosts && powered && gRoleApplied==kRoleDevice && on==2 && off==1);
    reset();drive(kRoleDevice);CHECK(beginDeviceReset());drive(kRoleHost);
    CHECK(now==2000 && !hosts && !powered && gRoleApplied==kRoleDevice);
    endDeviceReset();drive(kRoleHost);
    CHECK(hosts==1 && off==1 && gRoleApplied==kRoleHost);
    reset();hostFails=true;drive(kRoleHost);show("host rejected");
    CHECK(!gHostNub && hosts==1 && gRoleApplied==kRoleNone && native_usb_stats[20]==kIOReturnNotReady);
    drive(kRoleDevice);CHECK(powered && property && gRoleApplied==kRoleDevice);
    reset();drive(kRoleHost);stopFails=true;drive(kRoleDevice);
    CHECK(!powered && !on && gHostNub && gHostRoleActive && gRoleApplied==kRoleHost);
    stopFails=false;wantRole(kRoleNone);drive(kRoleDevice);
    CHECK(powered && !gHostNub && gRoleApplied==kRoleDevice);
    reset();noConfig=true;drive(kRoleDevice);drive(kRoleHost);
    CHECK(!now && !powered && hosts==1 && gRoleApplied==kRoleHost);
    reset();CHECK(deviceBusPower(true)==kIOReturnSuccess);drive(kRoleHost);
    CHECK(!now && !powered && hosts==1 && off==1);
    reset();drive(kRoleDevice);asyncAck=true;native_usb_stats[13]=~0u;drive(kRoleHost);
    CHECK(deviceBusPower(false)==kIOReturnSuccess);drive(kRoleHost);
    CHECK(!native_usb_stats[13] && gRoleApplied==kRoleHost);
    // The family can raise VBUS or start a reset before the first cable report.
    // Deliver a new target just after the worker consumes the device request.
    for(int active=0;active<2;++active) {
        reset();
        if(active)CHECK(deviceBusPower(true)==kIOReturnSuccess);
        drive(kRoleDevice,[]{wantRole(kRoleHost);});
        CHECK(hosts==1 && !on && off==active && !powered && !gDeviceStackAllowed && gRoleApplied==kRoleHost);
        reset();
        if(active)CHECK(deviceBusPower(true)==kIOReturnSuccess);
        drive(kRoleDevice,[]{wantRole(kRoleNone);});
        CHECK(!hosts && !on && off==active && !powered && !gDeviceStackAllowed && gRoleApplied==kRoleNone);
        reset();
        if(active)CHECK(deviceBusPower(true)==kIOReturnSuccess);
        drive(kRoleNone);   // first report explicitly says no cable
        CHECK(off==active && !powered && !gDeviceStackAllowed && !property);
        CHECK(deviceBusPower(true)==kIOReturnNotReady);
        drive(kRoleDevice);
        CHECK(on==1 && powered && property && gRoleApplied==kRoleDevice);
    }
    reset();CHECK(beginDeviceReset());
    drive(kRoleDevice,[]{wantRole(kRoleHost);});
    CHECK(!hosts && gWakeOnDeviceIdle && gDeviceStopIssued && !gDeviceStackAllowed);
    endDeviceReset();drive(kRoleHost);
    CHECK(hosts==1 && off==1 && !powered && !gDeviceStackAllowed);
    reset();failOn=100;drive(kRoleDevice);
    CHECK(on==3 && !off && !gDeviceStackAllowed && !property && !powered);
    CHECK(deviceBusPower(true)==kIOReturnNotReady && !beginDeviceReset());
    reset();failOn=100;action=9;drive(kRoleDevice);
    CHECK(on==3 && off==1 && !gDeviceStackAllowed && !property && !powered && gRoleApplied==kRoleNone);
    CHECK(native_usb_stats[20]==kIOReturnBusy);
    reset();failOn=100;action=9;asyncAck=true;drive(kRoleDevice);
    CHECK(on==3 && off==1 && gDeviceStopIssued && powered && gWakeOnDeviceIdle && !gDeviceStackAllowed);
    CHECK(deviceBusPower(false)==kIOReturnSuccess);
    asyncAck=false;failOn=0;drive(kRoleHost);
    CHECK(hosts==1 && off==1 && !powered && !gDeviceStackAllowed);
    reset();failOn=100;action=10;asyncAck=true;notifications=100;drive(kRoleDevice);
    CHECK(!action && !gDeviceStopIssued && !gWakeOnDeviceIdle);
    CHECK(on==3 && off==1 && !powered && !property && !gDeviceStackAllowed && gRoleApplied==kRoleNone);
    failOn=0;drive(kRoleNone);drive(kRoleDevice);
    CHECK(on==4 && powered && gDeviceStackAllowed && gRoleApplied==kRoleDevice);
    std::puts("PASS first cable, unlock race, failed ON, in-flight startup reset and late OFF");
    std::puts("PASS sheng USB device power request, bounded retry and role changes");
    return 0;
}
"""


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top',type=Path,required=True)
    src=(parser.parse_args().top/'device/drivers/QcomDwc3/QcomDwc3.cpp').read_text(encoding='utf-8')
    body=PREAMBLE+section(src,'static IOLock *gRoleLock;', 'class QcomDwc3Xdci :')
    body+=section(src,'QcomDwc3Xdci *gController;', '// What is known now')
    for name, end in [('leaveRole','bool waitXhciCnrClear('), ('enterRole','void hostStats('),
                      ('roleThread','extern "C" void qcom_dwc3_vbus')]:
        start=src.rindex('\n',0,src.index(' '+name+'('))
        body+=src[start:src.index(end,start)]
    with tempfile.TemporaryDirectory(prefix='usb-role-') as tmp:
        cpp=Path(tmp)/'role.cpp'
        exe=cpp.with_suffix('.exe')
        cpp.write_text(body+TEST,encoding='utf-8')
        subprocess.run(['clang++','-std=c++17','-O2','-Wall','-Wextra','-Werror','-UNDEBUG',cpp,'-o',exe],check=True,cwd=tmp)
        subprocess.run([exe],check=True,timeout=10,cwd=tmp)


if __name__=='__main__':
    main()
