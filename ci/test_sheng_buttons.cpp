// Host substitutes the PMIC bus, thread scheduler and IOHIDDevice's report sink.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "ShengSleep.h"
#if defined(_MSC_VER) && defined(__clang__)
// The MS ABI treats BR_VERSION_V8_MIN (0x80000000u) as a signed enumerator in br_find.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
#endif
#include "BootResetCore.h"
#if defined(_MSC_VER) && defined(__clang__)
#pragma clang diagnostic pop
#endif
struct IOMemoryMap;
struct IOLock { bool held=false; };
static IOLock fixtureLock;
static bool failLock=false;
static IOLock *IOLockAlloc(){return failLock?nullptr:&fixtureLock;}
static void IOLockFree(IOLock *){assert(false);}
static void IOLockLock(IOLock *l){assert(l && !l->held);l->held=true;}
static void IOLockUnlock(IOLock *l){assert(l && l->held);l->held=false;}
struct OSObject {
    unsigned refs=1;
    void retain(){assert(refs && fixtureLock.held); ++refs;}
    void release(){assert(refs>1 && !fixtureLock.held);--refs;}
};
using event_t=volatile void*;
static void thread_wakeup(event_t){assert(!fixtureLock.held);}
static void IOSleep(uint32_t);
static int32_t native_buttons_stats[10];
static uint64_t mach_absolute_time();
#include "state.inc"
#include "binding.inc"

struct Edge {
    unsigned at, mask;
    int failedBus=0;
    bool deferWorker=false;
    unsigned workerDelay=0;
    bool failClear=false;
};
static unsigned now, current, nextEdge, samples;
static uint64_t mach_absolute_time(){return now;}
static constexpr uint64_t NSEC_PER_MSEC=1000000;
static void nanoseconds_to_absolutetime(uint64_t ns,uint64_t *ticks){*ticks=ns/NSEC_PER_MSEC;}
static uint64_t due;
static int failBus, failDown, failUp, noBuffer, noDriver, errors;
static std::vector<Edge> irq;
static std::vector<unsigned> delivered;
static uint32_t coreRegs[0x3000/4],cnfgRegs[0x4000/4],intrRegs[0x1000/4],pdcRegs[0x2000/4];
static uint32_t channelRegs[64*BR_CHNL_APID_STRIDE/4],observeRegs[0x1000/4];
static bool mapWindow(Window &win,uint64_t base,uint64_t) {
    win.va=base==kCore?coreRegs:base==kCnfg?cnfgRegs:base==kIntr?intrRegs:
           base==kPdc?pdcRegs:base==kChnls?channelRegs:base==kObsrvr?observeRegs:nullptr;
    return win.va!=nullptr;
}
static constexpr int kIOReturnNotReady=-2;
static int (*armcpu_spi_attach)(uint32_t,bool,void(*)(void*),void*,uint32_t*,uint64_t*)=
    [](uint32_t spi,bool,void(*)(void*),void*,uint32_t*,uint64_t*){assert(spi==513);return 0;};
static unsigned gpioTries, gpioStep, gpioFault, gpioFailures, gpioReads, ponFault;
static int command(int apid,uint8_t reg) {
    if (apid==gPon) return reg==kSetType && ponFault?2:0;
    assert(apid==gGpio && apid>=0);
    if (reg==kSetType && gpioStep!=3){++gpioTries;gpioStep=0;}
    ++gpioStep;
    if (gpioTries<=gpioFailures && gpioStep==gpioFault){gpioStep=0;return 2;}
    return 0;
}
static int modelRead(volatile uint32_t*,br_arbiter*,int apid,uint8_t reg,uint8_t *dst) {
    if(reg!=kRtSts){*dst=0;return command(apid,reg);}
    if (apid==gPon) ++samples;
    else {assert(apid==gGpio && gGpioArmed);++gpioReads;}
    if (failBus==apid) {failBus=0; return 2;}
    *dst=apid==gPon ? ((current&2?128:0)|(current&8?64:0)) : (current&4?0:1);
    return 0;
}
static bool badClear;
static int modelWrite(volatile uint32_t*,int apid,uint8_t reg,uint8_t) {
    if(badClear && reg==kLatchedClr)return 2;
    return command(apid,reg);
}
#define br_read8 modelRead
#define br_write8 modelWrite
#include "sample.inc"
#undef br_read8
#undef br_write8

using IOReturn=int;
constexpr int kIOReturnSuccess=0, kIOReturnNoMemory=-1, kIODirectionNone=0;
#define OSDynamicCast(type, p) static_cast<type *>(p)
#define OSSafeReleaseNULL(p) do { delete p; p=nullptr; } while(0)
struct IOBufferMemoryDescriptor {
    unsigned mask;
    static IOBufferMemoryDescriptor *withBytes(unsigned char *p, unsigned n, int) {
        assert(n==2 && p[0]==2);
        if (noBuffer) {--noBuffer; return nullptr;}
        return new IOBufferMemoryDescriptor{p[1]};
    }
};
static void native_hid_input_observed(int e,int){assert(e==4);}
struct Loop {
    int runAction(int(*fn)(OSObject*,void*,void*,void*,void*),OSObject *self,void *p) {
        assert(!fixtureLock.held && self->refs==2);
        return fn(self,p,nullptr,nullptr,nullptr);
    }
} loop;
struct NativeHidInput : OSObject {
    Loop *inputLoop=&loop;
    bool buttonDeliveryActive=true;
    uint8_t buttons=0;
    bool down=false;
    static bool hasEventDriver(OSObject *,unsigned) { if (noDriver) {--noDriver;return false;} return true; }
    int submitReport(IOBufferMemoryDescriptor *report) {
        int &fail=report->mask?failDown:failUp;
        if (fail) {--fail;return -7;}
        delivered.push_back(report->mask);
        return 0;
    }
#include "handler.inc"
};
static NativeHidInput *combined,*primary;
static void IOSleep(uint32_t mode) {
    if(mode==1)INSTALL_SINK(&NativeHidInput::buttonsNotify,primary,true);
    if(mode==2)INSTALL_SINK(nullptr,primary,true);
}
using wait_result_t=int;
static constexpr int THREAD_UNINT=1,THREAD_AWAKENED=2,THREAD_CONTINUE_NULL=0;
static unsigned logged, logSysArg=1;
static bool PE_parse_boot_argn(const char*,unsigned *v,unsigned){*v=logSysArg;return true;}
static void IOLog(const char*,...){assert(!fixtureLock.held && logged<16);++logged;}
static int current_thread(){return 0;}
static void thread_set_thread_name(int,const char*){}
static void clear_wait(int,int){}
static void assert_wait(event_t,int){due=UINT64_MAX;}
[[maybe_unused]] static void assert_wait_deadline(event_t,int,uint64_t end){due=end;}
struct IOService { static struct IOPMrootDomain *getPMRootDomain(){return nullptr;} };
struct IOPMrootDomain { void requestUserActive(void*,const char*){} };
struct Done {};
// A busy worker may miss both transitions even though the PMIC interrupt
// handler acknowledged each of them. Drive the actual APID status path.
static void raiseButtonIrq(unsigned changed) {
    assert(gPon==1 && gGpio==2 && !intrRegs[0]);
    if(changed & 10) {
        intrRegs[0] |= 1u<<gPon;
        *apidReg(gPon,kIrqStatus)=((changed&2)?kPowerBit:0)|((changed&8)?kResinBit:0);
    }
    if(changed & 4) {
        intrRegs[0] |= 1u<<gGpio;
        *apidReg(gGpio,kIrqStatus)=kGpioBit;
    }
    const unsigned n=gEvents;
    buttonsIrq(nullptr);
    assert(gEvents==n+1);
    intrRegs[0]=0;
}
static void thread_block(int) {
    assert(due>now && samples<512);
    if(nextEdge<irq.size() && irq[nextEdge].at<=due) {
        if(irq[nextEdge].deferWorker) {
            for(;;) {
                assert(nextEdge<irq.size());
                const auto &e=irq[nextEdge++];
                now=e.at;
                badClear=e.failClear;
                raiseButtonIrq(current^e.mask);
                badClear=false;
                current=e.mask;
                if(e.failedBus==-1)INSTALL_SINK(&NativeHidInput::buttonsNotify,primary,true);
                if(!e.deferWorker) {failBus=e.failedBus;now+=e.workerDelay;break;}
            }
            return;
        }
        const auto &e=irq[nextEdge++]; now=e.at; current=e.mask; failBus=e.failedBus;
        if(e.failedBus==-1)INSTALL_SINK(&NativeHidInput::buttonsNotify,primary,true);
        if(e.failedBus==-2)INSTALL_SINK(nullptr,primary,true);
        if(e.failedBus==-3)INSTALL_SINK(nullptr,combined,false);
        __atomic_fetch_add(&gEvents,1,__ATOMIC_RELEASE);
    } else if(due<=6000) now=static_cast<unsigned>(due);
    else throw Done{};
}
#include "worker.inc"

static void check(const char *why,std::vector<Edge> events,std::vector<unsigned> want,
                  int badDown=0,int badUp=0,int oom=0,int noMatch=0,int swallow=0) {
    irq=events;
    NativeHidInput hid;
    NativeHidInput fresh;
    primary=&fresh;
    combined=&hid;
    INSTALL_SINK(&NativeHidInput::buttonsNotify,&hid,false);
    now=current=nextEdge=samples=logged=0;
    gGpioArmed=false;gpioTries=gpioStep=gpioReads=0;
    native_buttons_stats[8]=0;
    delivered.clear();failBus=0;failDown=badDown;failUp=badUp;noBuffer=oom;noDriver=noMatch;
    gEvents=0;gSwallowPower=swallow; if(swallow)current=2;native_buttons_stats[2]=0;
    try {buttonsThread(nullptr,0);} catch(const Done&) {}
    INSTALL_SINK(nullptr,&fresh,true);
    INSTALL_SINK(nullptr,&hid,false);
    assert(fresh.refs==1 && hid.refs==1 && !gDedicated.owner && !gCombined.owner);
    bool ok=delivered==want && (int)delivered.size()==native_buttons_stats[2];
    if(events.empty() || (events.size()==2 && !events.front().failedBus && !events.back().failedBus && !badDown && !badUp && !oom && !noMatch))
        if(!swallow && !XNU_TARGET_OS_OSX && !gpioFault && (events.empty()||!events.front().deferWorker))
            ok &= samples==events.size()+1;
    if(why || !ok) {
        std::printf("%s %s: HID",ok?"PASS":"FAIL",why?why:"stress");
        for(auto m:delivered)std::printf(" %u",m);
        std::printf(" (rep=%d samples=%u)\n",native_buttons_stats[2],samples);
    }
    errors+=!ok;
}
int main() {
    coreRegs[0]=BR_VERSION_V7_MIN;coreRegs[BR_FEATURES/4]=33;
    coreRegs[BR_APID_MAP/4+1]=(1u<<24)|(kPonPpid<<8);
    coreRegs[BR_APID_MAP/4+2]=(1u<<24)|(kGpioPpid<<8);
    pdcRegs[kPdcVersion/4]=0x30200;
    std::printf("XNU_TARGET_OS_OSX=%d\n",XNU_TARGET_OS_OSX);
    {
        NativeHidInput a,b,stale;
        primary=&b;combined=&a;
        failLock=true;
        INSTALL_SINK(&NativeHidInput::buttonsNotify,&a,false);
        assert(!gButtonLock && !sheng_buttons_press(4,0) && native_buttons_stats[8]==-12);
        failLock=false;
        INSTALL_SINK(&NativeHidInput::buttonsNotify,&a,false);
        assert(sheng_buttons_press(4,1) && !a.buttons && !b.buttons);
        INSTALL_SINK(nullptr,&a,false);
        INSTALL_SINK(nullptr,&stale,true);
        assert(gDedicated.owner==&b && sheng_buttons_press(4,0));
        INSTALL_SINK(&NativeHidInput::buttonsNotify,&a,false);
        assert(!sheng_buttons_press(4,2) && !a.buttons && b.buttons==4);
        assert(sheng_buttons_press(8,0) && !a.buttons);
        a.buttonDeliveryActive=false;
        assert(!sheng_buttons_press(8,0));
        INSTALL_SINK(nullptr,&a,false);
        assert(a.refs==1 && b.refs==1 && !gDedicated.owner && !gCombined.owner);
        std::puts("PASS owner-specific stop, fallback, detached reports and registered recipient continuity");
    }
    ponFault=1;
    assert(!setup() && native_buttons_stats[0]==-5 && gpioTries==0);
    ponFault=0;
    for(gpioFault=1;gpioFault<=8;++gpioFault) {
        for(gpioFailures=1;gpioFailures<=4;++gpioFailures) {
            const bool recover=gpioFailures<4;
            check(nullptr,{{10,8},{90,0},{350,2},{950,0},{5500,4},{5700,0}},
                  recover?std::vector<unsigned>{8,0,2,0,4,0}:std::vector<unsigned>{8,0,2,0});
            assert(native_buttons_stats[0]==3 && gGpioArmed==recover && (gpioReads!=0)==recover);
            assert(gpioTries==(recover?gpioFailures+1:4) && due==UINT64_MAX);
            assert(native_buttons_stats[8]==int((recover?0x200:0x100)|(gpioFault<<2)|2));
        }
    }
    gpioFault=gpioFailures=0;
    coreRegs[BR_APID_MAP/4+2]=0;
    check("no GPIO present",{{10,8},{80,0}},{8,0});
    assert(gGpio<0 && !gpioTries && !gpioReads && due==UINT64_MAX);
    coreRegs[BR_APID_MAP/4+2]=(1u<<24)|(kGpioPpid<<8);
    // A pending bit above the 33-APID mapping must never cause a register access.
    intrRegs[1]=1u<<31;
    buttonsIrq(nullptr);
    assert(*apidReg(63,kIrqClear)==0);
    assert(!sheng_buttons_sleep_check() && *apidReg(63,kIrqClear)==0);
    intrRegs[1]=0;
    std::puts("PASS optional GPIO: 32 command failures, absent peripheral and IRQ register bounds");
    check("combined press across dedicated attach",{{10,4},{20,4,-1},{80,0}},{4,0});
    check("stale combined stop",{{10,4,-1},{20,4,-3},{80,0}},{4,0});
    check("retired power key, volume still works",{{10,2,-1},{20,2,-2},{40,6},{80,2},{100,0},{200,2},{740,0}},{2,4,0,2,0});
    check("release on retired device",{{10,4,-1},{20,0,-2},{40,8},{80,0}},{4,8,0});
    const std::vector<Edge> up={{10,4},{110,0}};
    check("idle",{}, {});
    check("volume up",up,{4,0});
    assert(logged==3);
    logSysArg=0;
    check("volume, logging off",up,{4,0});
    assert(!logged);
    logSysArg=1;
    {
        std::vector<Edge> edges;
        std::vector<unsigned> want;
        for(unsigned i=0;i<80;i++){edges.push_back({10+10*i,i%2?0u:4u});want.push_back(i%2?0u:4u);}
        check(nullptr,edges,want);
        assert(logged==16);
    }
    check("volume down",{{10,8},{90,0}},{8,0});
    check("power",{{10,2},{130,0}},{2,0});
    check("volume up read failed",{{10,4,gGpio},{110,0}},{4,0});
    check("volume down read failed",{{10,8,gPon},{110,0}},{8,0});
    check("other bus failed while held",{{10,4},{30,12,gGpio},{60,4},{110,0}},{4,12,4,0});
    check("failed release read",{{10,4},{100,0,gGpio}},{4,0});
    check("submit down rejected",up,{4,0},1);
    check("submit up rejected",up,{4,0},0,1);
    check("buffer allocation refused",up,{4,0},0,0,1);
    check("event driver late",up,{4,0},0,0,0,1);
    check("no stale down",{{10,4},{11,0}},{0},1);
    check("driver unavailable",up,{},0,0,0,1000);
    check("wake key swallowed",{{10,2},{50,0},{100,4},{120,0}},{4,0},0,0,0,0,1);
    check("two IRQs in one worker turn, volume up",{{10,4,0,true},{70,0}},{4,0});
    check("two IRQs in one worker turn, volume down",{{10,8,0,true},{110,0}},{8,0});
    check("paired tap after regular tap",{{10,4},{90,0},{140,4,0,true},{210,0}},{4,0,4,0});
    check("paired release retries",{{10,4,0,true},{70,0}},{4,0},0,5);
    check("no stale down after rejection",{{10,4,0,true},{70,0}},{},1);
    check("dropped acknowledgment",{{10,8,0,true,0,true},{110,0}},{});
    check("second acknowledgment fails",{{10,4,0,true},{110,0,0,false,0,true}},{});
    check("replaced receiver",{{10,8,-1,true},{110,0}},{});
    check("late dispatch",{{10,4,0,true},{60,0,0,false,251}},{});
    check("read unavailable during pair",{{10,4,0,true},{70,0,gGpio}},{});
    check("key still held",{{10,4,0,true},{60,0,0,true},{90,4},{240,0}},{4,0});
    check("four transitions are ambiguous",{{10,4,0,true},{40,0,0,true},{65,4,0,true},{120,0}},{});
    check("moving between buttons",{{10,4,0,true},{50,8,0,true},{100,0}},{});
    check("short electrical glitch",{{10,4,0,true},{11,0}},{});
    check("power must not be invented",{{10,2,0,true},{70,0}},{});
    check("ambiguous chord",{{10,12,0,true},{70,0}},{});
    unsigned pairs=0;
    for(unsigned key: {4u,8u}) for(unsigned delay: {0u,1u,50u,249u,250u,251u,1000u}) {
        for(unsigned duration=1;duration<=300;++duration) {
            bool good=duration>=16 && duration<=250 && delay<=250;
            check(nullptr,{{10,key,0,true},{10+duration,0,0,false,delay}},
                  good?std::vector<unsigned>{key,0}:std::vector<unsigned>{});
            ++pairs;
        }
    }
    std::printf("%u volume pulse and dispatch timing cases, %d errors\n",pairs,errors);
    if(errors)return 1;
    unsigned count=0;
    for(unsigned mask: {2u,4u,8u,12u}) for(int bus: {0,gPon,gGpio}) {
        for(int bad=0;bad<=3;++bad) for(int badRelease=0;badRelease<=5;++badRelease) {
            for(int oom=0;oom<=1;++oom) {
                // One input may be sampled before the other. Single presses
                // and released pairs must preserve the order of real edges.
                if(mask==12u && bus)continue;
                check(nullptr,{{10,mask,bus},{520,0,bus}},{mask,0},bad,badRelease,oom);
                ++count;
            }
        }
    }
    std::printf("%u mixed failure cases, %d errors\n",count,errors);
    return errors?1:0;
}
