from pathlib import Path
import sys,subprocess
import integrate

def sl(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]

def fixture(board, events, patched):
    # Compile the actual board load function, open hook and FV request path.
    # I/O is synthetic. No credentials, secrets, permission checks or crypto are tested here.
    load = sl(board, 'static '+('bool' if patched else 'void')+' native_aks_keybag_try_load(', '\n#endif\nstatic void aks_publish(')
    opened = sl(board,'void native_aks_opened(void) {','void native_aks_call(uint32_t selector')
    method = sl(events,'    IOReturn fvRequest(', '\n#endif\n')
    return r"""
#include <sys/types.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <atomic>
#include <thread>
#include <chrono>
#include <vector>
#define SHENG_HAVE_AKS_KEYBAG_FILE 1
#define IOLog(...) ((void)0)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n",__LINE__,#x); return 1; } } while (0)
using IOReturn = int;
struct IOExternalMethodArguments {};
enum { kAksNotPermitted=11, kAksUnsupported=12, kIOReturnNotReady=13, kAksError=14 };
static bool emptyFile=false, remounted=false, ready=false, granted=true, hasLock=true, reset=false, failAlloc=false;
static int ioErr=0, slotRc=0, native_owner_data_device=11;
static std::atomic<int> attempts(0), reads(0), loads(0), verified(0), releases(0);
static std::atomic<bool> hold(false), inRead(false);
static thread_local bool locked=false;
static std::atomic<int> waits(0);
static int onceRead=0;
static bool lockOnce=false, allocOnce=false, swapOnSleep=false;
static void IOSleep(unsigned ms){
    if(locked || ms!=1) abort();
    ++waits;
    if(swapOnSleep) ++native_owner_data_device;
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
struct Store {
    std::atomic<bool> loaded{false}, corrupt{false};
    bool isInitialized() const { return loaded; }
    bool isCorrupted() const { return corrupt; }
} gKeybag;
struct KeybagLockGuard { KeybagLockGuard(){ if (locked) abort(); locked=true; } ~KeybagLockGuard(){locked=false;} };
static int keybagModeEnabled(){return 1;}
static int native_aks_keybag_enabled(){return 1;}
static int native_aks_passcode_reset(){return reset;}
static bool keybag_data_ready(){return ready;}
static bool keybag_lock_get(){if(lockOnce){lockOnce=false;return false;}return hasLock;}
static volatile uint32_t native_aks_opens;
static void aks_publish(){}
static void* IOMallocData(size_t n){++attempts;if(allocOnce){allocOnce=false;return nullptr;}return failAlloc?nullptr:malloc(n);}
static void native_aks_keybag_free_scratch(void *b,size_t n){++releases;memset(b,0,n);free(b);}
namespace unixnu {
namespace aks_keybag {constexpr size_t kSlotSize=4096,kDualSlotBytes=2*kSlotSize;}
namespace aks_keybag_file {
static int loadDualSlots(int d, uint8_t *p) {
    if (locked || !ready || d!=11) abort();
    ++reads;
    if(onceRead){int err=onceRead; onceRead=0; return err;}
    inRead=true;
    while(hold) std::this_thread::yield();
    if(ioErr==0 && !emptyFile) p[0]=123; if(remounted) ++native_owner_data_device;
    return ioErr;
}
}
}
static int32_t loadSlots(const uint8_t *a,const uint8_t *b) {
    if (locked || b!=a+4096 || (!ioErr && a[0]!=123)) abort();
    ++loads;
    gKeybag.corrupt=(slotRc!=0);
    gKeybag.loaded=true;
    return slotRc;
}
#define native_aks_keybag_load_slots loadSlots
#define NODEV -1
static int current_task(){return 1;}
namespace sheng_auth415 {
constexpr uint32_t kCapFileVault=1;
static uint32_t permissions(int){return granted?1u:0u;}
struct Requests {
    explicit Requests(uint32_t){}
    int perform(uint32_t,IOExternalMethodArguments*)const{
        if(!granted) return kAksNotPermitted;
        if(locked || !gKeybag.loaded || gKeybag.corrupt) abort();
        ++verified;
        return 0;
    }
};
}
""" + load + "\n" + opened + """
struct Client {
    uint32_t fvPermissions=1;
""" + method + """
};
int main(int argc,char** argv) {
    if(argc!=2) return 2;
    Client c;
    IOExternalMethodArguments args;
    auto fv=[&]() {return c.fvRequest(75,&args);};
    const char* scenario=argv[1];
    auto which=[&](const char* s){return !strcmp(scenario,s);};
    bool baseline=""" + ('false' if patched else 'true') + r""";
    if(which("warm")){
        ready=true; native_aks_opened(); REQUIRE(fv()==0); REQUIRE(fv()==0);
        REQUIRE(loads==1 && reads==1 && verified==2);
    }else if(which("busy")){
        ready=true; hold=true;
        std::thread other(native_aks_opened);
        while (!inRead) std::this_thread::yield();
        int first=fv(); hold=false; other.join();
        REQUIRE(first!=0 && loads==1 && verified==0); REQUIRE(fv()==0); REQUIRE(reads==1);
    }else{
        native_aks_opened(); REQUIRE(reads==0);
        REQUIRE(fv()!=0 && verified==0 && reads==0);
        ready=true;
        if(which("late")){
            if(baseline){
                REQUIRE(fv()!=0 && fv()!=0 && reads==0 && verified==0);puts("old late: two requests refused before reopen; no reads");
                native_aks_opened(); REQUIRE(fv()==0 && reads==1);
            }else{
                REQUIRE(fv()==0 && fv()==0 && reads==1 && verified==2);
            }
        }else if(which("denied")){
            granted=false; REQUIRE(fv()!=0 && reads==0);
            granted=true;c.fvPermissions=0; REQUIRE(fv()!=0 && reads==0);
        }else if(which("transient")){
            failAlloc=true; REQUIRE(fv()!=0 && reads==0);
            failAlloc=false; ioErr=EINTR; REQUIRE(fv()!=0 && reads==1);
            ioErr=EAGAIN; REQUIRE(fv()!=0 && reads==2);
            ioErr=0; REQUIRE(fv()==0 && reads==3 && verified==1);
        }else if(which("corrupt")){
            slotRc=11; REQUIRE(fv()!=0 && fv()!=0 && verified==0 && loads==1);
        }else if(which("io") || which("owner")){
            ioErr=which("io")?EIO:EACCES; REQUIRE(fv()!=0);ioErr=0;
            REQUIRE(fv()!=0 && reads==1 && verified==0 && loads==0);
        }else if(which("enoent")){
            ioErr=ENOENT; REQUIRE(fv()!=0 && loads==0 && reads==1 && verified==0);
            ioErr=0; REQUIRE(fv()==0 && loads==1);
        }else if(which("zero") || which("remount")){
            emptyFile=which("zero");remounted=which("remount");
            REQUIRE(fv()!=0 && fv()!=0 && loads==0 && reads==1);
        }else if(which("changed")){
            REQUIRE(fv()==0); ++native_owner_data_device; REQUIRE(fv()!=0 && verified==1 && reads==1);
        }else if(which("reset")){
            reset=true; REQUIRE(fv()!=0 && reads==0 && loads==0);
        }else if(which("lock")){
            hasLock=false; REQUIRE(fv()!=0 && reads==0); hasLock=true; REQUIRE(fv()==0);
        }else if(which("concurrent")){
            std::vector<std::thread> callers;
            for (int i=0;i<48;i++) callers.emplace_back([&](){(void)fv();});
            for(auto& t: callers)t.join();
            REQUIRE(fv()==0 && loads==1 && reads==1 && verified>=2);
        }else if(which("interrupted") || which("again") || which("nomem") ||
                 which("allocOnce") || which("lockOnce") || which("existingOnce")){
            allocOnce=which("allocOnce"); lockOnce=which("lockOnce");
            onceRead=(allocOnce||lockOnce)?0:which("nomem")?ENOMEM:which("again")?EAGAIN:EINTR;
            ioErr=which("existingOnce")?0:ENOENT;
            native_aks_opened();
            REQUIRE(waits==1 && loads==1 && reads==(which("allocOnce")||which("lockOnce")?1:2));
            for(int i=0;i<16;++i) REQUIRE(fv()==0);
            REQUIRE(verified==16 && loads==1 && reads==releases);
        }else if(which("overlap") || which("timeout")){
            ioErr=ENOENT; hold=true; int late=0;
            std::thread reader([&](){late=fv();});
            while (!inRead) std::this_thread::yield();
            std::thread opening(native_aks_opened);
            if(which("timeout")) opening.join();
            else while (waits==0) std::this_thread::yield();
            hold=false; reader.join();
            if(opening.joinable()) opening.join();
            REQUIRE(late!=0 && verified==0);
            if(which("timeout")){
                REQUIRE(waits==32 && loads==0 && reads==1 && fv()!=0);
                native_aks_opened();
            }
            REQUIRE(fv()==0 && loads==1 && verified==1);
        }else if(which("hardOpen") || which("emptyOpen") || which("deniedOpen")){
            emptyFile=which("emptyOpen");
            ioErr=emptyFile?0:which("deniedOpen")?EACCES:EIO;
            native_aks_opened(); ioErr=ENOENT; native_aks_opened();
            REQUIRE(fv()!=0 && reads==1 && loads==0 && waits==0);
        }else if(which("exhaust")){
            ioErr=EAGAIN; native_aks_opened(); REQUIRE(reads==3 && waits==2 && loads==0);
            ioErr=ENOENT; REQUIRE(fv()!=0 && loads==0); native_aks_opened();
            REQUIRE(fv()==0 && loads==1 && verified==1);
        }else if(which("swap")){
            ioErr=ENOENT; onceRead=EINTR; swapOnSleep=true; native_aks_opened();
            REQUIRE(reads==1 && loads==0 && waits==1);
        }else if(which("ordinary")){
            ioErr=ENOENT;native_aks_opened();REQUIRE(loads==1 && fv()==0);
        }else return 3;
    }
    REQUIRE(releases==reads);
    printf("%s %s: reads=%d, loads=%d, forwarded=%d\n",baseline?"old":"new",scenario,
        int(reads),int(loads),int(verified));
}
"""

if __name__=="__main__":
    root=Path(sys.argv[1]).resolve()
    board=(root/'KeyStoreProbe.cpp').read_text()
    events=integrate.integrate((root/'NativeKeyStoreEvents.cpp').read_text(),(root/'KeyStoreStandIn.cpp').read_text())
    import os
    for patched in (False,True):
        if patched:
            if '--base' in sys.argv: break
            import store_ready
            board,events=store_ready.patch(board,events)
        out='new' if patched else 'old'
        src=Path(out+'.cpp')
        src.write_text(fixture(board,events,patched))
        exe=Path(out+('.exe' if os.name=='nt' else '')).resolve()
        subprocess.run(['clang++','-std=c++17','-fno-exceptions','-Wno-pointer-bool-conversion','-O2',str(src),'-o',str(exe)],check=True)
        cases=['warm','late','busy']
        if patched:
            cases.extend('denied transient corrupt io owner enoent zero remount changed reset lock concurrent ordinary interrupted again nomem allocOnce lockOnce existingOnce overlap timeout hardOpen deniedOpen emptyOpen exhaust swap'.split())
        for name in cases:
            subprocess.run([str(exe),name],check=True,timeout=10)
