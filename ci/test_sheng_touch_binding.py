"""Interleave physical and scripted touch publications with HID replacement."""
import argparse
from pathlib import Path
import subprocess
import tempfile

HEAD = r"""
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include "TouchLid.h"

using IOLock=std::mutex;
static bool injectOOM;
static thread_local bool locked;
static IOLock *IOLockAlloc(){return injectOOM ? nullptr : new IOLock;}
static void IOLockFree(IOLock *m){delete m;}
static void IOLockLock(IOLock *m){assert(!locked);m->lock();locked=true;}
static void IOLockUnlock(IOLock *m){assert(locked);locked=false;m->unlock();}
struct OSObject {
    std::atomic<unsigned> refs{1}, reports{0};
    void retain(){assert(locked);++refs;}
    void release(){assert(!locked && refs>1);--refs;}
};
static constexpr unsigned NVT_SLOTS=10;
struct nvt_contact {int tracking_id,x,y;};
static uint32_t native_touch_seq, native_touch_count;
static int native_touch_ids[NVT_SLOTS], native_touch_xs[NVT_SLOTS], native_touch_ys[NVT_SLOTS];
static bool resting;
static bool touchResting(){return resting;}
static unsigned records;
static void trackStrokes(unsigned count,const int *,const int *,const int *){
    assert(locked && !(native_touch_seq&1u) && count<=NVT_SLOTS);
    ++records;
}
"""

TEST = r"""
static OSObject a,b;
static void notifyB(OSObject *owner) {
    assert(owner==&b && !locked && owner->refs>=2);
    ++owner->reports;
}
static void notifyA(OSObject *owner) {
    assert(owner==&a && !locked && owner->refs>=2);
    ++owner->reports;
}
static void handoff(OSObject *owner){
    notifyA(owner);
    assert(native_touch_set_sink(notifyB,&b));
    assert(native_touch_set_sink(nullptr,&a)); // late stop must not unbind b
    assert(owner->refs==2);
}
int main(){
    nvt_contact frame[NVT_SLOTS]={{1,470,19000}};
    injectOOM=true;
    assert(!native_touch_set_sink(handoff,&a));
    injectOOM=false;
    assert(!native_touch_set_sink(handoff,nullptr));
    assert(native_touch_set_sink(handoff,&a));
    publish(1,frame);
    assert(a.refs==1 && a.reports==1 && native_touch_count==1 && native_touch_ys[0]==1319);
    publish(0,nullptr);
    assert(b.refs==1 && b.reports==1 && native_touch_seq==4 && !native_touch_count);
    publish(1,nullptr);
    assert(native_touch_seq==4);
    publish(NVT_SLOTS+1,frame);
    assert(native_touch_count==NVT_SLOTS);
    resting=true;
    publish(1,frame);
    assert(native_touch_count==0);
    publish(1,frame);
    assert(!locked && b.reports==3);
    resting=false;
    constexpr unsigned n=16000;
    auto writer=[&](int id) {
        nvt_contact c{id,123,456};
        for(unsigned i=0;i<n;++i)publish(1,&c);
    };
    const auto start=records;
    const auto reports=a.reports+b.reports;
    std::thread panel(writer,1), script(writer,2);
    for(unsigned i=0;i<n;++i){
        assert(native_touch_set_sink(notifyA,&a));
        assert(native_touch_set_sink(nullptr,&b));
        assert(native_touch_set_sink(notifyB,&b));
        assert(native_touch_set_sink(nullptr,&a));
    }
    panel.join();script.join();
    assert(a.refs==1 && b.refs==1 && records==start+2*n);
    assert(a.reports+b.reports==reports+2*n && native_touch_seq==records*2);
    assert(native_touch_set_sink(nullptr,&b));
    assert(!gTouchOwner && !gTouchSink);
    IOLockFree(gTouchBinding);
    puts("PASS 32000 concurrent touch publications, late stop, receiver lifetime, off-screen release and frame bounds");
}
"""


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top',type=Path,required=True)
    parser.add_argument('--overlay',type=Path)
    args=parser.parse_args()
    package=args.top/'device/package'
    src=((args.overlay or args.top)/'device/package/TouchProbe.cpp').read_text(encoding='utf-8')
    body=src[src.index('using TouchSink ='):src.index('// Set while the scripted input')]
    body+=src[src.index('touch_lid_gate gTouchLidGate'):src.index('\nbool snapshot(Session')]
    body=body.replace('__asm__ volatile("dmb ish" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
    with tempfile.TemporaryDirectory(prefix='sheng-touch-bind-') as tmp:
        cpp=Path(tmp)/'touch.cpp'
        exe=cpp.with_suffix('.exe')
        cpp.write_text(HEAD+body+TEST, encoding='utf-8')
        subprocess.run(['clang++','-std=c++17','-O2','-Wall','-Wextra','-Werror','-UNDEBUG',
                        '-I',package,cpp,'-o',exe],check=True)
        subprocess.run([exe],timeout=15,check=True)


if __name__=='__main__':
    main()
