// Host fixtures for the actual reader loop extracted by test_sheng_touch_board.py.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <algorithm>
#ifdef NDEBUG
#error These tests must keep assertions enabled
#endif
extern "C" {
#include "NvtProtocol.h"
#include "NvtTouchCore.h"
#include "TouchDoze.h"
#include "TouchLid.h"
#include "TouchWake.h"
}
#if !BASELINE
#include "TouchScanSync.h"
#include "TouchContactExpiry.h"
#endif

using event_t = void *;
using wait_result_t = int;
enum {THREAD_UNINT, THREAD_AWAKENED, THREAD_WAITING, THREAD_CONTINUE_NULL};
enum {TouchFrameReady=1, TouchDisplayWake=2, TouchPowerChanged=4, TouchLidChanged=8, TouchReport=16};
enum Kind {Base, Down, Empty, Aux, Bad, Repeat, Closed, Open, Power, BusError, Wake, BusyMailbox, Residue};
struct Input {uint64_t at; Kind kind;};
struct Write {uint64_t at; unsigned cmd; unsigned value;};
static std::vector<Input> inputs;
static std::vector<Write> writes;
static std::vector<uint64_t> downs, lifts;
static std::vector<uint64_t> reloadTimes, startTimes;
static unsigned failLoads, failStarts;
static uint64_t now, deadline, lastTouchIrq;
static unsigned ix, stalls, restarts, reloads, counter, ackBusy, acks, sleeps, waits;
static bool lid, failedBus, gScriptedDown;
static uint32_t gTouchWork, *gTouchPin;
static int gTouchCharger;
static nvt_touch_core core;
static nvt_map map;
static uint8_t raw[NVT_THP_FRAME_LEN], tx[NVT_TRANSFER_LEN+8], rx[NVT_READ_MAX+2];
static uint32_t page;
static nvt_contact kNoContacts[1];
struct Session {
    nvt_chip chip;
    nvt_touch_core *core;
    unsigned bad, peeks, reads, fresh, lastType, irqHigh, irqSeen;
    int mn,mx;
    struct {unsigned va;} tlmmIrq;
    uint8_t frame[NVT_THP_FRAME_LEN], thp[24], head[24];
    int16_t matrix[NVT_NODES];
};
static Session state;
static unsigned native_touch_stage_done, native_touch_contacts, native_touch_cost[9], native_touch_loop_step;
static unsigned native_touch_wake_diag[6], native_touch_doze[4], native_touch_filter[5], native_touch_valid;
static unsigned native_touch_detect[3], native_touch_jitter[3], native_touch_hold[14], native_touch_frames;
static unsigned native_touch_snapshot_request, native_touch_last_x, native_touch_last_y, native_touch_hid_reports;
static unsigned native_touch_edge_stats[3], native_hid_input_results[7];
static struct {bool lock;} pathTrace;
struct touch_trace_row {
    uint64_t irq_us,read_us,report_us;
    unsigned counter,count,merges,peer_distance,flags,hid_result,hid_begins,hid_edge_begins;
};
static void recordPaths(const nvt_touch_core&,touch_trace_row,const nvt_contact*,int) {}
static void takeDiagSnapshot(const nvt_touch_core&,int16_t*,unsigned,int) {}
static unsigned rd32(unsigned,unsigned) {return 0;}
static void rows(const Session&) {}
static void touchCostAdd(unsigned,uint64_t) {}
static uint64_t touchUs(uint64_t t) {return t*1000;}
static uint64_t mach_absolute_time() {return now;}
static uint64_t touchTicks() {return now;}
static void nanoseconds_to_absolutetime(uint64_t ns,uint64_t *v) {*v=ns/1000000;}
static void IOSleep(unsigned ms) {now+=ms;}
static bool touchResting() {return lid;}
static void queueTouchWork(unsigned bits) {gTouchWork|=bits;}
static void publish(unsigned count,const nvt_contact*) {
    if (count) downs.push_back(now);
    else lifts.push_back(now);
}
static void IOLog(const char*,...) {}
static void *current_thread() {return nullptr;}
static void clear_wait(void*,int) {}
static int assert_wait(event_t,int) {deadline=0;return THREAD_WAITING;}
#if !BASELINE
static int assert_wait_deadline(event_t,int,uint64_t t) {deadline=t;return THREAD_WAITING;}
#endif
static void synth(Kind kind) {
    if (kind==Repeat) return;
    memset(raw,0,sizeof raw);
    ++counter;
    auto *head=raw+NVT_THP_HEADER_LEN;
    head[2]=uint8_t(counter);head[3]=uint8_t(counter>>8);
    for (int p:{12,13,16,17,18,19}) head[p]=255;
    head[24]=kind==Base?2:4;
    head[NVT_THP_DATA_TYPE]=kind==Aux?NVT_DATA_TYPE_AUX:3;
    int16_t values[NVT_NODES];
    std::fill_n(values,NVT_NODES,10000);
    if (kind==Down) {
        const int k=26*60+30;
        values[k]+=1200;
        for (int off:{-1,1,60,-60}) values[k+off]+=450;
    }
    if (kind==Residue) values[26*60+30]+=250;
    if (kind==Bad) values[0]=26000;
    memcpy(raw+NVT_THP_MATRIX_OFFSET,values,sizeof values);
}
struct Done {};
static void thread_block(int) {
    assert(++waits<1024);
    if (deadline && (ix==inputs.size() || deadline<inputs[ix].at)) {
        now=std::max(now,deadline);
        return;
    }
    if (ix==inputs.size()) throw Done{};
    Input e=inputs[ix++];
    now=std::max(now,e.at);
    if (now>e.at) ++stalls;
    failedBus=false;
    switch (e.kind) {
    case Closed: case Open: lid=e.kind==Closed; queueTouchWork(TouchLidChanged);break;
    case Power:gTouchCharger=1;queueTouchWork(TouchPowerChanged);break;
    case BusyMailbox:ackBusy=acks+10;break;
    case Wake:queueTouchWork(TouchDisplayWake);break;
    default:
        failedBus=e.kind==BusError;
        synth(e.kind);
        lastTouchIrq=now;
        queueTouchWork(TouchFrameReady);
    }
}
static void delay(void*,unsigned ms) {sleeps+=ms;now+=ms;}
static int xfer(void*,const uint8_t *b,uint8_t *dst,size_t len) {
    if (failedBus) return -1;
    if (b[0]==255 && len==3 && !dst) {
        page=uint32_t(b[1])<<15 | uint32_t(b[2])<<7;
        return 0;
    }
    const auto off=page+(b[0]&127)-map.event_buf;
    if (dst) {
        assert(len>=2 && off+len-2<sizeof raw);
        if (off==NVT_EVENT_HOST_CMD && len==3) {
            dst[2]=++acks<=ackBusy?0xbf:0;
        } else memcpy(dst+2,raw+1+off,len-2);
    } else {
        assert(off==NVT_EVENT_HOST_CMD);
        if (len==6 && b[1]==0xbf) {
            writes.push_back({now,b[2],unsigned(b[4])+(unsigned(b[5])<<8)});
        } else {
            assert(len==3 && (b[1]==0x53 || b[1]==0x51));
            writes.push_back({now,b[1],0});
        }
    }
    return 0;
}
static const nvt_bus bus={nullptr,xfer,delay};
// No firmware is used. Record that the driver reached its restore paths.
static int download(nvt_chip*,const nvt_fw*) {
    reloadTimes.push_back(now);
    if (++reloads<=failLoads) return NVT_ERR_BUS;
    failedBus=false;
    return 0;
}
static int startScanning(nvt_chip*,nvt_fw_info*) {
    startTimes.push_back(now);
    return ++restarts<=failStarts ? NVT_ERR_BUS : 0;
}
#define nvt_download_firmware download
#define nvt_start_scanning startScanning
static void reader() {
    Session *s=&state;
    struct nvt_fw fw={};
    struct nvt_fw_info info={};
    uint32_t lastCounter=0xffffffffu;
    bool hadContacts=false;
    touch_lid_feed lidFeed=TOUCH_LID_FEED_INIT;
    unsigned tick=0,rowTick=0;
    const uint64_t dozeAfter=3000;
    touch_doze_state doze={now,now,false};
    uint64_t lastDozeAsk=0;
    constexpr bool highResponse=false;
#include "reader.inc"
}
static void run(std::vector<Input> more,unsigned loads=0,unsigned starts=0) {
    inputs={{200,Base},{210,Down}};
    inputs.insert(inputs.end(),more.begin(),more.end());
    writes.clear();downs.clear();lifts.clear();
    reloadTimes.clear();startTimes.clear();failLoads=loads;failStarts=starts;
    now=ix=stalls=restarts=reloads=counter=acks=ackBusy=waits=sleeps=0;
    lid=failedBus=false;gTouchWork=0;gTouchCharger=-1;
    native_touch_valid=0;native_touch_contacts=0;
    state={};state.core=&core;state.chip.bus=&bus;state.chip.map=&map;
    state.chip.scratch=tx;state.chip.rxbuf=rx;map.event_buf=0x11c400;
    nvt_touch_reset(&core);
    try {reader();} catch (Done&) {}
    assert(!downs.empty() && downs[0]==210);
    assert(ix==inputs.size());
}
int main() {
    run({});
#if BASELINE
    assert(lifts.empty() && native_touch_contacts==1);
#else
    assert(lifts.size()==1 && lifts[0]==310 && !native_touch_contacts);
    assert(core.have_reference);
    for (const auto &slot:core.slots) assert(!slot.active);
    run({{220,Down},{310,Residue},{400,Residue},{490,Residue}});
    assert(lifts.size()==1 && lifts[0]==320);
    run({{220,Down},{310,Residue},{319,Down}});
    assert(lifts.size()==1 && lifts[0]==419);
    run({{220,Down},{310,Residue},{320,Down}});
    assert(lifts.size()==2 && lifts[0]==320 && lifts[1]==420);
    run({{225,Bad},{260,Down},{290,Repeat},{305,Aux},{310,Bad}});
    assert(lifts.size()==1 && lifts[0]==360 && native_touch_valid==3 && state.bad==2);
    run({{225,Bad},{260,Down},{275,Empty}});
    assert(lifts.size()==1 && lifts[0]==275 && !restarts);
    run({{220,Closed},{230,Open},{250,Base},{265,Down},{270,Empty}});
    assert(lifts.size()==2 && lifts[0]==220 && lifts[1]==270);
#endif
    std::vector<Input> bad;
    for (int i=0;i<20;++i) bad.push_back({220u+unsigned(i)*8u,Bad});
    run(bad);
    std::printf("bad matrices: bad=%u, valid=%u, restarts=%u, releases=%zu\n",
                state.bad,native_touch_valid,restarts,lifts.size());
#if BASELINE
    assert(state.bad==0 && native_touch_valid==22 && !restarts && lifts.empty());
#else
    assert(state.bad==20 && native_touch_valid==2 && restarts==1 && reloads==0);
    assert(lifts.size()==1 && lifts[0]==310);
#endif
    run({{220,Aux},{224,Aux},{225,Repeat},{228,Aux},{232,Aux},{238,Down},
         {270,Down},{273,Empty},{289,Power}});
    assert(downs.size()>=2 && !lifts.empty());
    std::printf("after fourth AUX: first contact=%llu ms, release=%llu ms, late events=%u\n",
                (unsigned long long)downs[1],(unsigned long long)lifts[0],stalls);
#if BASELINE
    assert(downs[1]==397 && stalls>=3);
#else
    assert(!stalls && !sleeps && downs.size()==3 && downs[1]==238 && downs[2]==270);
    assert(lifts.size()==1 && lifts[0]==273);
    assert(writes.size()==7 && writes[3].at==267 && writes[3].cmd==4 && writes[3].value==0);
    assert(writes[4].cmd==1 && writes[5].cmd==15 && writes[6].cmd==0x53 && writes[6].at>=397);
    run({{220,Aux},{224,Aux},{228,Aux},{232,Aux},{275,Power},{279,Closed},{292,Open}});
    // The panel was closed when 0x04 completed. Defer charger until the
    // response pair finishes, even if the lid opens in between.
    assert(!sleeps && !stalls && writes.size()==7 && writes[3].cmd==4);
    assert(writes[4].cmd==1 && writes[5].cmd==15 && writes[6].cmd==0x53 && writes[6].at>=397);
    assert(lifts.size()==1 && lifts[0]==279);
    run({{220,Aux},{224,Aux},{228,Aux},{232,Aux},{270,Wake}});
    assert(reloads==1 && restarts==1 && lifts.size()==1);
    run({{220,BusError},{225,BusError},{230,BusError},{235,BusError},{240,BusError}});
    assert(reloads==1 && restarts==1 && lifts.size()==1 && lifts[0]==240);
    // Firmware failure can silence the IRQ line. Recovery must not depend
    // on another frame. A failed scan start also requires a fresh download.
    const std::vector<Input> lost={{220,BusError},{225,BusError},{230,BusError},{235,BusError},{240,BusError}};
    run(lost,1);
    assert(reloadTimes==std::vector<uint64_t>({240,340}) && restarts==1);
    assert(lifts.size()==1 && lifts[0]==240 && writes.size()==6);
    run(bad,0,1);
    assert(startTimes==std::vector<uint64_t>({372,472}) && reloads==1 && lifts.size()==1);
    run(lost,100);
    assert(reloadTimes==std::vector<uint64_t>({240,340,590,1090}) && !restarts && !deadline);
    assert(lifts.size()==1 && writes.size()==3);
    auto noise=lost;
    for(unsigned i=241;i<1150;++i) noise.push_back({i,i%2 ? Down : Power});
    run(noise,4);
    assert(reloadTimes==std::vector<uint64_t>({240,340,590,1090}) && !restarts && !deadline);
    assert(lifts.size()==1 && downs.size()==1 && writes.size()==3 && state.peeks==2);
    noise.insert(noise.end(),{{1160,Wake},{1200,Base},{1210,Down},{1220,Empty}});
    run(noise,4);
    assert(reloads==5 && reloadTimes.back()==1190 && restarts==1);
    assert(downs.size()==2 && downs.back()==1210 && lifts.size()==2 && lifts.back()==1220);
    auto closed=lost;
    closed.insert(closed.end(),{{270,Closed},{350,Down},{400,Open},{410,Base},{420,Down}});
    run(closed,1);
    assert(reloadTimes==std::vector<uint64_t>({240,400}) && restarts==1 && downs.back()==420);

    // A short tap can fully end between the doze write and its first ACK.
    // The stale command must be drained even after the tap has ended.
    run({{220,Empty},{1000,Empty},{2000,Empty},{3010,Empty},{3210,Empty},{3220,BusyMailbox},
         {3250,Down},{3258,Empty}});
    assert(writes.size()==4 && writes[3].at==3245 && writes[3].cmd==1 && writes[3].value==2);
    assert(acks==8 && !deadline && !stalls && lifts.back()==3258);
    run({{220,Empty},{1000,Empty},{2000,Empty},{3010,Empty},{3210,Empty},{3220,BusyMailbox},
         {3250,Down},{3265,Down},{3285,Down},{3300,Down}});
    assert(writes.size()==4 && acks==8 && lifts.back()==3400 && !deadline && !stalls);
    run({{220,Aux},{224,Aux},{228,Aux},{232,Aux},{430,Aux},{434,Aux},{438,Aux},
         {442,Aux},{731,Aux},{732,Aux}});
    assert(writes.size()==9 && writes[6].at==767 && writes[6].cmd==4);
    assert(lifts.size()==1 && lifts[0]==310);

    for(unsigned busy:{0u,4u,5u}) {
        // The blocking boot API and the split command share the exact command,
        // retry count, and minimum delays, even with frame reads between steps.
        const int expected=busy==5 ? NVT_ERR_TIMEOUT : 0;
        const unsigned duration=35+20*std::min(busy+1,5u);
        acks=0;ackBusy=busy;now=0;sleeps=0;
        assert(nvt_set_custom_cmd(&state.chip,4,0)==expected);
        assert(now==duration && sleeps==duration);
        acks=0;now=0;sleeps=0;
        TouchScanSync modes;
        auto after=[](unsigned ms){return now+ms;};
        modes.requested=true;
        int rc=0;
        for(;now<=duration;++now) {
            uint8_t pk[NVT_THP_PEEK_LEN];
            assert(!nvt_peek_frame_header(&state.chip,pk));
            rc=modes.service(&state.chip,now,false,-1,false,false,false,after);
            if(now<duration) assert(rc==0 && modes.stage==TouchScanSync::Finger);
        }
        assert(!sleeps && rc==expected && modes.stage!=TouchScanSync::Finger);
        if(expected) {
            for(int i=0;i<4;++i) modes.auxiliary(now,500);
            assert(modes.requested);
        }
    }
    for (unsigned busy:{6u,100u}) {
        // A power change arrives while the fifth attempt is awaiting its ACK.
        // A late ACK belongs to the failed transaction, never to its successor.
        TouchScanSync modes;
        auto after=[](unsigned ms){return now+ms;};
        writes.clear();
        acks=0;ackBusy=busy;now=sleeps=0;
        modes.needFinger=false;
        modes.requested=true;
        for (;now<=235;++now) {
            if(now==121) modes.requested=true;
            if(!modes.busy()) continue;
            const int rc=modes.service(&state.chip,now,false,now<121?-1:1,false,false,false,after);
            const bool timeout=now==135 || (busy==100 && now==235);
            assert(rc==(timeout?NVT_ERR_TIMEOUT:0));
            if (now>=135 && now<175) assert(modes.uncertain && writes.size()==5);
        }
        if (busy==100) {
            assert(modes.uncertain && !modes.busy() && !modes.due && writes.size()==5);
        } else {
            assert(!modes.uncertain && writes.size()==7);
            assert(writes[5].cmd==0x53 && writes[5].at==175);
            assert(writes[6].cmd==1 && writes[6].at==210);
            assert(modes.stage==TouchScanSync::Boost);
        }
        assert(!sleeps);
    }
#endif
    std::puts(BASELINE?"PASS: baseline defects reproduced":"PASS: IRQ loss, bad matrices, AUX, mode changes, recovery and ACK timing");
}
