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
       kIOReturnSuccess=0, kIOReturnNotReady=7, kIOReturnBusy=8 };
volatile uint32_t native_usb_stats[64];
struct QcomUcsi {};
struct QcomDwc3Xhci {};
struct QcomDwc3Nub {
    void terminate(int){}
    void PMstop(){}
    void release(){}
    static void route(QcomDwc3Nub*){}
};
static int locked,on,off,failOn,failOff,hosts,action,notifications;
static bool asyncAck;
static uint64_t now;
static bool property, powered;
struct IOService {
    static IOService *getResourceService(){ static IOService s;return &s; }
    bool setProperty(const char*,const char*){property=true;return true;}
    void removeProperty(const char*){property=false;}
};
struct QcomDwc3Xdci { IOReturn cable(bool); };
struct Parked {};
bool gDeviceStackAllowed=true,gHostRoleActive,gRetimerReady,gDpModeActive,gRetimerPowered;
unsigned gRetimerMode,gHostPortsSeen,gHostHubsSeen,gHostDevsSeen;
IOLock *gPhyMuxLock;
void IOLockLock(IOLock*) {CHECK(!locked);locked=1;}
void IOLockUnlock(IOLock*) {CHECK(locked);locked=0;}
void IOLockWakeup(IOLock*,void*,bool){CHECK(locked);}
void IOLockSleep(IOLock*,void*,int);
int IOLockSleepDeadline(IOLock*,void*,uint64_t,int);
void clock_interval_to_deadline(unsigned ms,int,uint64_t *deadline){*deadline=now+ms;}
void IOSleep(unsigned ms){CHECK(!locked);now+=ms;}
bool retimerApplyModeLocked(unsigned,bool,bool){gRetimerPowered=false;return true;}
void followOrientation(bool);
void setCoreRole(int);
void vbusOverride(bool){}
void enterHost();
void hostStats(){}
"""


TEST = r"""
QcomDwc3Xdci ctrl;
QcomDwc3Nub device,host;
IOLock mutex;

void IOLockSleep(IOLock*,void*,int) {
    CHECK(locked);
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
    if(gRoleApplied==kRoleHost && gRoleWanted==kRoleHost)throw Parked{};
    CHECK(deadline>now);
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
void setCoreRole(int role) {
    CHECK(!locked);
    if(action==6){action=0;wantRole(kRoleNone);}
    if(gCoreRole!=role) {gCoreRole=role;gDeviceStackAllowed=role==kRoleDevice;}
}
void enterHost() {CHECK(!locked); ++hosts;gHostNub=&host;}
IOReturn QcomDwc3Xdci::cable(bool enable) {
    CHECK(!locked && on+off<16);
    if(enable) {
        ++on;
        if(action==1){action=0;wantRole(kRoleNone);}
        if(on<=failOn)return kIOReturnBusy;
    } else {
        ++off;
        if(action==2){action=0;wantRole(kRoleDevice);}
        if(off<=failOff)return kIOReturnBusy;
        if(!asyncAck) ++native_usb_stats[13];
    }
    powered=enable;
    return kIOReturnSuccess;
}
void drive(int target){
    wantRole(target);
    try {roleThread(nullptr,0);} catch(Parked&){CHECK(locked);locked=0;}
}
void reset(){
    on=off=failOn=failOff=hosts=action=notifications=0;
    property=powered=asyncAck=false;
    gController=&ctrl;gDeviceNub=&device;gHostNub=nullptr;gRoleLock=&mutex;
    gDeviceStackAllowed=true;gRoleWanted=gRoleApplied=kRoleNone;gCoreRole=kRoleDevice;now=0;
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
    CHECK(on==1 && off==3 && !hosts && powered && property);
    reset();failOn=1;action=3;drive(kRoleDevice);
    CHECK(on==1 && !off && !powered && !property && gRoleApplied==kRoleNone);
    reset();failOn=2;action=5;drive(kRoleDevice);
    CHECK(on==3 && !off && powered && property && now==300 && gRoleApplied==kRoleDevice);
    reset();action=6;drive(kRoleDevice);
    CHECK(!on && !off && !powered && !property && gRoleApplied==kRoleNone);
    reset();action=1;drive(kRoleDevice); // Already accepted when the new request arrived.
    CHECK(on==1 && off==1 && !powered && !property && gRoleApplied==kRoleNone);
    reset();drive(kRoleDevice);action=2;failOff=1;drive(kRoleHost);
    CHECK(on==1 && off==1 && !hosts && powered && property && gDeviceStackAllowed && gRoleApplied==kRoleDevice);
    reset();drive(kRoleDevice);asyncAck=true;drive(kRoleNone); // Accepted PM callback may be delayed.
    CHECK(on==1 && off==1 && now==2000 && !powered && !property && gRoleApplied==kRoleNone);
    reset();gController=nullptr;gDeviceNub=nullptr;drive(kRoleHost);
    CHECK(hosts==1 && !on && !off && gRoleApplied==kRoleHost);  // host-only boot
    std::puts("PASS sheng USB device power request, bounded retry and role changes");
    return 0;
}
"""


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top',type=Path,required=True)
    src=(parser.parse_args().top/'device/drivers/QcomDwc3/QcomDwc3.cpp').read_text(encoding='utf-8')
    body=PREAMBLE+section(src,'QcomDwc3Xdci *gController;', '// What is known now')
    for name, end in [('leaveRole','void waitXhciCnrClear('), ('enterRole','void hostStats('),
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
