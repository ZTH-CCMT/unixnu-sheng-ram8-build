// Host substitutes the PMIC bus, thread scheduler and IOHIDDevice's report sink.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "ShengSleep.h"
#include "state.inc"
#include "binding.inc"

struct Edge {unsigned at, mask; int failedBus=0;};
static unsigned now, current, nextEdge, samples;
static uint64_t due;
static int failBus, failDown, failUp, noBuffer, noDriver, errors;
static std::vector<Edge> irq;
static std::vector<unsigned> delivered;
static int native_buttons_stats[10];
static constexpr int gPon=1, gGpio=2, kRtSts=16;
static int gArb;
struct { int va; } gObs;
static int br_read8(int,int*,int apid,int,uint8_t *dst) {
    if (apid==gPon) ++samples;
    if (failBus==apid) {failBus=0; return 2;}
    *dst=apid==gPon ? ((current&2?128:0)|(current&8?64:0)) : (current&4?0:1);
    return 0;
}
#include "sample.inc"

using OSObject=void;
using IOReturn=int;
constexpr int kIOReturnSuccess=0, kIOReturnNoMemory=-1, kIODirectionNone=0;
[[maybe_unused]] constexpr int kIOReturnNotReady=-2;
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
    int runAction(int(*fn)(void*,void*,void*,void*,void*),void *self,void *p) {
        return fn(self,p,nullptr,nullptr,nullptr);
    }
} loop;
struct NativeHidInput {
    Loop *inputLoop=&loop;
    uint8_t buttons=0;
    bool down=false;
    bool hasEventDriverCached() { if (noDriver) {--noDriver;return false;} return true; }
    int submitReport(IOBufferMemoryDescriptor *report) {
        int &fail=report->mask?failDown:failUp;
        if (fail) {--fail;return -7;}
        delivered.push_back(report->mask);
        return 0;
    }
#include "handler.inc"
};
using wait_result_t=int;
using event_t=volatile void*;
static constexpr int THREAD_UNINT=1,THREAD_AWAKENED=2,THREAD_CONTINUE_NULL=0;
[[maybe_unused]] static constexpr uint64_t NSEC_PER_MSEC=1000000;
static bool setup(){return true;}
static int current_thread(){return 0;}
static void thread_set_thread_name(int,const char*){}
static void clear_wait(int,int){}
static void assert_wait(event_t,int){due=UINT64_MAX;}
[[maybe_unused]] static void assert_wait_deadline(event_t,int,uint64_t end){due=end;}
[[maybe_unused]] static uint64_t mach_absolute_time(){return now;}
[[maybe_unused]] static void nanoseconds_to_absolutetime(uint64_t ns,uint64_t *ticks){*ticks=ns/NSEC_PER_MSEC;}
struct IOService { static struct IOPMrootDomain *getPMRootDomain(){return nullptr;} };
struct IOPMrootDomain { void requestUserActive(void*,const char*){} };
struct Done {};
static void thread_block(int) {
    assert(due>now && samples<512);
    if(nextEdge<irq.size() && irq[nextEdge].at<=due) {
        const auto &e=irq[nextEdge++]; now=e.at; current=e.mask; failBus=e.failedBus;
        __atomic_fetch_add(&gEvents,1,__ATOMIC_RELEASE);
    } else if(due<=2000) now=static_cast<unsigned>(due);
    else throw Done{};
}
#include "worker.inc"

static void check(const char *why,std::vector<Edge> events,std::vector<unsigned> want,
                  int badDown=0,int badUp=0,int oom=0,int noMatch=0,int swallow=0) {
    irq=events;
    NativeHidInput hid;
    INSTALL_SINK(&NativeHidInput::buttonsNotify,&hid);
    now=current=nextEdge=samples=0;
    delivered.clear();failBus=0;failDown=badDown;failUp=badUp;noBuffer=oom;noDriver=noMatch;
    gEvents=0;gSwallowPower=swallow; if(swallow)current=2;native_buttons_stats[2]=0;
    try {buttonsThread(nullptr,0);} catch(const Done&) {}
    INSTALL_SINK(nullptr,nullptr);
    bool ok=delivered==want && (int)delivered.size()==native_buttons_stats[2];
    if(events.empty() || (events.size()==2 && !events.front().failedBus && !events.back().failedBus && !badDown && !badUp && !oom && !noMatch))
        if(!swallow && !XNU_TARGET_OS_OSX) ok &= samples==events.size()+1;
    if(why || !ok) {
        std::printf("%s %s: HID",ok?"PASS":"FAIL",why?why:"stress");
        for(auto m:delivered)std::printf(" %u",m);
        std::printf(" (rep=%d samples=%u)\n",native_buttons_stats[2],samples);
    }
    errors+=!ok;
}
int main() {
    std::printf("XNU_TARGET_OS_OSX=%d\n",XNU_TARGET_OS_OSX);
    const std::vector<Edge> up={{10,4},{110,0}};
    check("idle",{}, {});
    check("volume up",up,{4,0});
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
