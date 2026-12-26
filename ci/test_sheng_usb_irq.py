"""Exercise the sheng USB interrupt provider during real publish, disable and role swaps."""
import argparse
from pathlib import Path
import subprocess
import tempfile

STUB = r"""
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <cstdint>
#include <chrono>
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"FAIL %d %s\n",__LINE__,#x);std::abort();}}while(0)
#define OSDeclareDefaultStructors(x)
#define OSDefineMetaClassAndStructors(x,y)
#define OSTypeAlloc(x) new x
#define OSSafeReleaseNULL(x) do{delete x; x=nullptr;}while(0)
using IOReturn=int;
using IOInterruptState=unsigned;
using IOSimpleLock=std::mutex;
using IOLock=std::mutex;
using thread_t=void*;
static thread_local bool irq,held;
static std::atomic<bool> masked{true},blocked{false},entered{false},returned{false};
static int attaches,maskDuringAttach,deliveredDuringStart,stageNo;
static bool failAttach,failStart,failLock;
static void (*handler)(void *);
static constexpr int kIOReturnSuccess=0,kIOReturnNoInterrupt=1,kIOReturnNoResources=2,
    kIOReturnBusy=3,kIOReturnNotReady=4,kIOInterruptTypeLevel=5,KERN_SUCCESS=0;
static constexpr int kIrq=165;
IOSimpleLock *IOSimpleLockAlloc(){static std::mutex m;return failLock?nullptr:&m;}
IOLock *IOLockAlloc(){static std::mutex m;return &m;}
unsigned IOSimpleLockLockDisableInterrupt(IOSimpleLock *m){CHECK(m && !held);m->lock();held=true;return irq;}
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *m,unsigned){CHECK(held);held=false;m->unlock();}
void IODelay(unsigned){CHECK(!held && !irq);std::this_thread::yield();}
void IOSleep(unsigned){CHECK(!held && !irq);std::this_thread::yield();}
template<typename... T> void IOLog(const char *fmt,T... values){
    CHECK(!held && !irq);std::printf(fmt,values...);
}
void dispatch(){CHECK(handler && !held && !irq);irq=true;handler(nullptr);irq=false;}
int armcpu_spi_mask(unsigned line,bool mask){CHECK(line==kIrq);masked=mask;return 0;}
int armcpu_spi_attach(unsigned line,bool edge,void (*cb)(void*),void*,void*,void*){
    CHECK(line==kIrq && !edge && !held);++attaches;
    if(failAttach)return kIOReturnNoResources;
    handler=cb; masked=false;dispatch();maskDuringAttach=masked;return 0;
}
struct OSObject {std::atomic<unsigned> calls{0};};
struct OSData {static OSData *withBytes(const void*,int){return new OSData;}};
struct IODeviceMemory {static IODeviceMemory *withRange(int,int){return new IODeviceMemory;}};
struct OSArray {static OSArray *withObjects(const OSObject**,int){return new OSArray;}};
struct IOService;
using IOInterruptAction=void (*)(OSObject*,void*,IOService*,int);
struct IOService {
    static IOService *getPlatform(){static IOService obj;return &obj;}
    bool atInterruptLevel(){return irq;}
    virtual ~IOService()=default;
    virtual int getInterruptType(int,int*){return -1;}
    virtual int registerInterrupt(int,OSObject*,IOInterruptAction,void*){return -1;}
    virtual int unregisterInterrupt(int){return -1;}
    virtual int enableInterrupt(int){return -1;}
    virtual int disableInterrupt(int){return -1;}
    bool init(){return true;}
    bool attach(IOService*){return true;}
    void setDeviceMemory(OSArray*){}
    void setName(const char*){}
    template<typename... T> void setProperty(T...){}
    void registerService(){}
};
uint32_t native_usb_stats[64];
"""

HARNESS = r"""
OSObject sink,other;
int sinkCookie,otherCookie;
static std::atomic<bool> selfDisable{false};
void receive(OSObject *obj,void *cookie,IOService *source,int index) {
    CHECK(!held && source && irq && !index);
    CHECK((obj==&sink && cookie==&sinkCookie)||(obj==&other && cookie==&otherCookie));
    ++obj->calls;
    if(selfDisable){
        CHECK(source->unregisterInterrupt(0)==kIOReturnBusy);
        CHECK(source->disableInterrupt(0)==0);
    }
    if(blocked){entered=true;while(blocked)std::this_thread::yield();}
}
QcomDwc3Nub *live;
struct QcomDwc3Xdci : IOService {
    bool start(QcomDwc3Nub *nub){
        live=nub;
        if(nub->registerInterrupt(0,&sink,receive,&sinkCookie))return false;
        CHECK(nub->enableInterrupt(0)==0);
        if(!masked)dispatch();
        deliveredDuringStart=(int)sink.calls.load();
        return !failStart;
    }
};
int gGlobals,kAppleWindow,gXhciRegs,kCore,gCoreRole,gRoleApplied,kRoleNone,kRoleHost,gVbusOn=-1;
bool gForceHost,gUsbHostOnly,gDeviceStackAllowed;
struct Ucsi {int status_valid;} gUcsi;
QcomDwc3Nub *gDeviceNub;
QcomDwc3Xdci *gController;
IOLock *gRoleLock;
int roleThread,forceHostThread;
int kernel_thread_start(int,void*,thread_t*){return 0;}
void thread_deallocate(thread_t){}
void stage(int x){stageNo=x;}
void PE_parse_boot_argn(const char*,unsigned*,unsigned){}
bool mapRegion(int,int,int){return true;}
void wantRole(int){}
void cableChanged(){}
"""

TEST=r"""
int main(int argc,char **argv){
    const int variant=argc>1?std::atoi(argv[1]):0;
    failAttach=variant==1;failStart=variant==2;failLock=variant==3;
    qcom_dwc3_publish();
    if(failLock){CHECK(stageNo==-17 && !attaches && !live);return 0;}
    if(failAttach){CHECK(stageNo==-16 && !gActiveNub && !handler && !gDeviceNub);return 0;}
    if(failStart){CHECK(stageNo==-16 && !gActiveNub && masked && !gDeviceNub);return 0;}
    CHECK(stageNo==12 && live==gDeviceNub && live==gActiveNub);
    CHECK(attaches==1);
    unsigned startCount=sink.calls.load();
    CHECK(live->disableInterrupt(0)==0);
    dispatch(); // already acknowledged by the CPU before disable
    unsigned leaked=sink.calls.load()-startCount;
    std::printf("USB startup masked=%d delivered=%d ignored-disable=%u\n",
                maskDuringAttach,deliveredDuringStart,leaked);
    std::fflush(stdout);
    if(!maskDuringAttach || deliveredDuringStart!=1 || leaked)return 51;
    CHECK(live->registerInterrupt(0,&other,receive,&otherCookie)==kIOReturnNoResources);
    CHECK(live->enableInterrupt(0)==0 && !masked);
    selfDisable=true;dispatch();CHECK(masked);dispatch();CHECK(sink.calls==2);selfDisable=false;
    CHECK(live->enableInterrupt(0)==0);
    QcomDwc3Nub host;
    CHECK(host.registerInterrupt(0,&other,receive,&otherCookie)==0);
    CHECK(host.enableInterrupt(0)==0 && !masked && attaches==1);
    for(unsigned i=0;i!=12000;++i) {
        QcomDwc3Nub::route(&host);
        CHECK(!masked);dispatch();CHECK(other.calls==i+1);
        CHECK(live->disableInterrupt(0)==0 && !masked);
        QcomDwc3Nub::route(live);CHECK(masked);dispatch();
        CHECK(live->enableInterrupt(0)==0 && !masked);dispatch();CHECK(sink.calls==i+3);
    }
    for(int i=0;i!=32;++i) {
        live->enableInterrupt(0);
        blocked=true;entered=false;returned=false;
        std::thread top(dispatch);
        while(!entered)std::this_thread::yield();
        std::thread tear([i]{
            if(i%2)CHECK(live->unregisterInterrupt(0)==0);
            else QcomDwc3Nub::route(nullptr);
            returned=true;
        });
        while(!masked)std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(!returned);
        blocked=false;tear.join();top.join();CHECK(returned && masked);
        unsigned before=sink.calls.load();dispatch();CHECK(sink.calls==before);
        if(i%2)CHECK(live->registerInterrupt(0,&sink,receive,&sinkCookie)==0);
        else QcomDwc3Nub::route(live);
    }
    CHECK(live->unregisterInterrupt(0)==0 && masked);
    CHECK(live->enableInterrupt(0)!=0 && masked);
    CHECK(host.unregisterInterrupt(0)==0);
    CHECK(!gActiveNub || gActiveNub==live);
    QcomDwc3Nub::route(nullptr);
    delete live;delete gController;
    std::puts("PASS sheng USB early IRQ, disabled delivery, 12000 role pairs, 32 in-flight shutdowns");
}
"""


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top',type=Path,required=True)
    src=(parser.parse_args().top/'device/drivers/QcomDwc3/QcomDwc3.cpp').read_text(encoding='utf-8')
    nub=src[src.index('class QcomDwc3Nub;'):src.index('OSDefineMetaClassAndStructors(QcomDwc3Nub')]
    nub=nub.replace('__asm__ volatile("dmb ish" ::: "memory");','std::atomic_thread_fence(std::memory_order_seq_cst);')
    publish=src[src.index('extern "C" void qcom_dwc3_publish('):src.index('extern "C" size_t qcom_dwc3_format_diag(')]
    with tempfile.TemporaryDirectory(prefix='usb-irq-') as tmp:
        cpp=Path(tmp)/'irq.cpp'
        exe=cpp.with_suffix('.exe')
        cpp.write_text(STUB+nub+HARNESS+publish+TEST,encoding='utf-8')
        subprocess.run(['clang++','-std=c++17','-O2','-Wall','-Wextra','-Werror',
                        '-Wno-unused-const-variable','-UNDEBUG',cpp,'-o',exe],check=True,cwd=tmp)
        for variant in range(4):
            subprocess.run([exe,str(variant)],check=True,timeout=12,cwd=tmp)


if __name__=='__main__':
    main()
