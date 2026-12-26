#!/usr/bin/env python3
"""Exercise the production window acquisition path, including partial failures."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

HARNESS = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <initializer_list>
#include "Sm8550Dpu9Catalog.h"

#ifdef NDEBUG
#error Assertions must remain enabled
#endif

static unsigned pageSize;
#define PAGE_SIZE pageSize
enum { kIOMapAnywhere=1, kIOMapInhibitCache=2, OSNoRetain=0 };
enum Fault { NoDevice, NoMap, Empty, Short };
static unsigned live, devices, attempts, failures, target, maxFailures, part;
static Fault fault;
struct IOMemoryMap {
    uintptr_t base;
    uint64_t span;
    IOMemoryMap(uintptr_t addr, uint64_t n) : base(addr), span(n) { ++live; }
    ~IOMemoryMap() { assert(live); --live; }
    uintptr_t getVirtualAddress() const { return base; }
    uint64_t getLength() const { return span; }
};
template<class T> struct OSSharedPtr : std::shared_ptr<T> {
    OSSharedPtr() = default;
    OSSharedPtr(T *p,int) : std::shared_ptr<T>(p) {}
};
struct IODeviceMemory {
    uintptr_t phys;
    uint64_t size;
    bool fail;
    static IODeviceMemory *withRange(uint64_t base,uint64_t len) {
        assert(!(base&(PAGE_SIZE-1)) && !(len&(PAGE_SIZE-1)));
        // Retry, if any, must start a fresh set of four windows.
        ++attempts;
        if(base==sm8550_dpu9::kMdssPhysBase && len==PAGE_SIZE)part=0;
        ++part;
        assert(part<=4);
        if(part==1)assert(!live && !devices);
        bool fail=(part==target && failures<maxFailures);
        if(fail)++failures;
        if(fail && fault==NoDevice)return nullptr;
        ++devices;
        return new IODeviceMemory{uintptr_t(base),len,fail};
    }
    IOMemoryMap *map(unsigned flags) {
        assert(flags==(kIOMapAnywhere|kIOMapInhibitCache));
        if(fail && fault==NoMap)return nullptr;
        return new IOMemoryMap(fail && fault==Empty?0:phys,fail && fault==Short?size/2:size);
    }
    void release(){ assert(devices); --devices; delete this; }
};
@MAPPING@
int main(){
    int bad=0, trials=0;
    for(auto p:{4096u,16384u})for(auto which:{NoDevice,NoMap,Empty,Short})
    for(unsigned i=1;i<=4;++i)for(auto misses:{0u,1u,2u}){
        ++trials;
        KernelMmio hw{};
        pageSize=p; target=i; fault=which; maxFailures=misses; attempts=failures=0;
        bool ok=hw.mapAll();
        const bool pointers=uintptr_t(hw.mdss.va)==sm8550_dpu9::kMdssPhysBase &&
            uintptr_t(hw.mdp.va)==sm8550_dpu9::kMdpPhysBase &&
            uintptr_t(hw.dsi[0].va)==sm8550_dpu9::kDsi0PhysBase &&
            uintptr_t(hw.dsi[1].va)==sm8550_dpu9::kDsi1PhysBase;
        const bool clean=!hw.mdss.va && !hw.mdp.va && !hw.dsi[0].va && !hw.dsi[1].va;
        if(devices || failures!=misses || attempts!=i*misses+(misses==2?0:4) ||
           ok!=(misses<2) || (ok?(!pointers || live!=4):(!clean || live))){
            if(bad<8)std::printf("page=%u fault=%u window=%u misses=%u result=%u attempts=%u held=%u\n",
                p,unsigned(which),i,misses,unsigned(ok),attempts,live);
            ++bad;
        }
        hw.unmapAll();hw.unmapAll();
        assert(!devices && !live);
    }
    std::printf("DPU window tests: %d/%d passed\n",trials-bad,trials);
    return bad!=0;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', required=True, type=Path)
    top = parser.parse_args().top.resolve()
    source = (top / 'device/package/ShengDpu9Backend.cpp').read_text(encoding='utf-8')
    begin = source.index('struct MmioRegion {')
    mapping = source[begin:source.index('KernelMmio gKernelMmio;', begin)]
    directory = top / 'UniXNU-sm8550-common/kits/Sm8550Platform/dpu'
    with tempfile.TemporaryDirectory(prefix='sheng-mmio-') as temp:
        cpp = Path(temp) / 'map.cpp'
        exe = cpp.with_suffix('.exe' if os.name == 'nt' else '')
        cpp.write_text(HARNESS.replace('@MAPPING@', mapping), encoding='utf-8')
        subprocess.run(['clang++', '-std=c++17', '-O1', '-Wall', '-Wextra', '-Werror', '-UNDEBUG',
                        '-I', directory, cpp, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=15)


if __name__ == '__main__':
    main()
