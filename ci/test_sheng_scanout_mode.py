"""Exercise sheng's actual QUERY producer and the pinned iPadOS mode consumer."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def block(source, start, stop='\n}'):
    pos = source.index(start)
    return source[pos:source.index(stop, pos) + len(stop)]


def fixture(top, overlay):
    adreno = overlay / 'UniXNU/drivers/Adreno740'
    client = (adreno / 'NativeAdrenoUserClient.cpp').read_text(encoding='utf-8')
    dpu = (overlay / 'device/package/ShengDpu9Backend.cpp').read_text(encoding='utf-8')
    metal = top / 'NativeMetal'
    rust = metal / 'rust/backend-xnu-adreno/src'
    abi = (rust / 'abi.rs').read_text(encoding='utf-8')
    reader = (rust / 'lib.rs').read_text(encoding='utf-8')
    objc = (metal / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm').read_text(encoding='utf-8')
    # Mirror exactly the wire decoder. Fail closed if the Rust side changes.
    if '(p.flags >> params_flags::DPU_UBWC_MODE_SHIFT) & params_flags::DPU_UBWC_MODE_MASK' not in reader:
        raise ValueError('Recheck Rust scanout mode decoder')
    shift, mask = [int(re.search(r'pub const DPU_UBWC_MODE_' + name + r': u32 = (\d+);', abi)[1])
                   for name in ('SHIFT', 'MASK')]
    query = block(client, 'IOReturn NativeAdrenoUserClient::query(')
    hook = 'uint32_t native_adreno_dpu_ubwc_mode(void)'
    provider = '\n'.join(block(dpu, fn+' {') for fn in (
        'bool native_dpu_ubwc_ready(void)', 'bool native_adreno_dpu_ubwc_ready(void)', hook))
    consumer = block(objc, 'static inline int nm_v2_dpu_ubwc_scanout_mode(')
    # Select the device branch only in the extracted expression. Apple
    # Clang already defines TARGET_OS_IPHONE for the host SDK.
    eligible = block(objc, 'const BOOL producerEligible =', ';').replace(
        '#if TARGET_OS_IPHONE', '#if 1')
    src = r'''
#define _CRT_SECURE_NO_WARNINGS 1
#include <initializer_list>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include "NativeAdrenoABI.h"
using IOReturn=int;
using BOOL=bool;
#define NO false
#define YES true
constexpr int kIOReturnSuccess=0, kIOReturnNotReady=-1, kIOReturnBadArgument=-2;
static struct { uint32_t publishedUbwcHbb; } gDpu9;
static bool gUbwcLock=true, gDpu9HwLock=true;
static int32_t native_dpu9_ubwc_mode;
@PROVIDER@
static unsigned options;
struct NativeAdrenoMemory {static bool memoryPressure(){return options&2u;}};
struct NativeAdrenoUserClient {
    bool open_=true;
    uint32_t input_bits_=36,output_bits_=40;
    bool ownedCoherent(){return options&1u;}
    bool statusPageEnabled(){return options&4u;}
    bool importRwCoherentAllowed(){return options&8u;}
    uint64_t maxBoBytes(){return 1ull<<28;}
    IOReturn query(NativeAdrenoAbiParams *);
};
@QUERY@
using NmV2Device=NativeAdrenoUserClient;
static uint64_t ticks=1;
static unsigned denials=0, queries=0;
static uint64_t nm_v2_uptime_ns(){return ticks;}
static int32_t nm_v2_device_dpu_ubwc_scanout_mode(NmV2Device *dev){
    NativeAdrenoAbiParams p{};
    ++queries;
    assert(!dev->query(&p));
    return (p.flags>>@SHIFT@)&@MASK@;
}
static int sysctlbyname(const char*,void*,size_t*,const void*,size_t){++denials;return -1;}
@CONSUMER@
static bool nm_v2_is_replayd_proc(){return false;}
static bool candidate(int ubwcMode,bool isWs,bool ubwcFourCCOk,bool wantRo){
    constexpr unsigned MTLTextureUsageUnknown=0, MTLTextureUsageRenderTarget=4, MTLTextureUsageShaderWrite=2;
    struct {unsigned usage;} desc{MTLTextureUsageRenderTarget};
    @ELIGIBLE@
    return producerEligible;
}
int main(){
    static_assert(sizeof(NativeAdrenoAbiParams)==24);
    NmV2Device dev;
    unsigned errors=0, cases=0;
    for(int m: {2,1,0,-1,3}) for(unsigned state=0;state<8;++state) {
        const bool ready=state&1;
        gDpu9.publishedUbwcHbb=ready?16u:0u;
        gUbwcLock=state&2; gDpu9HwLock=state&4;
        const bool available=ready && gUbwcLock && gDpu9HwLock;
        if(native_dpu_ubwc_ready()!=available || native_adreno_dpu_ubwc_ready()!=available)++errors;
        native_dpu9_ubwc_mode=m;
        const unsigned expected=ready && gUbwcLock && gDpu9HwLock && (m==1 || m==2) ? unsigned(m) : 0;
        for(options=0;options<16;++options) {
            NativeAdrenoAbiParams p{};
            assert(dev.query(&p)==0 && p.input_bits==36 && p.output_bits==40 &&
                   p.abi_version==2 && p.max_bo_bytes==(1ull<<28));
            const unsigned other=1u|8u|16u|64u|256u|((options&1)?2u:0u)|
                ((options&2)?4u:0u)|((options&4)?32u:0u)|((options&8)?128u:0u);
            assert((p.flags & ~(@MASK@u<<@SHIFT@))==other);
            errors+=((p.flags>>@SHIFT@)&@MASK@)!=expected;
            ++cases;
        }
        ticks+=2000000001ull;
        const auto d0=denials,q0=queries;
        const int got=nm_v2_dpu_ubwc_scanout_mode(&dev);
        for(unsigned j=0;j<120;++j)assert(nm_v2_dpu_ubwc_scanout_mode(&dev)==got);
        assert(queries==q0+1 && denials-d0==(got?0u:2u));
        const bool bgra=candidate(got,true,true,false);
        assert(!candidate(got,true,false,false) && !candidate(got,true,true,true) &&
               !candidate(got,false,true,false));
        if(state==7 && m>=0 && m<=2)
            printf("ready mode=%d Metal=%d sysctl attempts=%u backboardd BGRA candidate=%d\n",
                   m,got,denials-d0,int(bgra));
        if(unsigned(got)!=expected || bgra!=(expected==2))++errors;
    }
    dev.open_=false;
    NativeAdrenoAbiParams p{};
    assert(dev.query(&p)==kIOReturnNotReady && !p.flags && dev.query(nullptr)==kIOReturnBadArgument);
    printf("query combinations=%u total contract errors=%u\n",cases,errors);
    return errors?1:0;
}
'''
    for tag, value in dict(QUERY=query,PROVIDER=provider,CONSUMER=consumer,ELIGIBLE=eligible,
                           SHIFT=shift,MASK=mask).items():
        src=src.replace('@'+tag+'@', str(value))
    return src, adreno


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top',type=Path,required=True)
    parser.add_argument('--overlay',type=Path)
    args=parser.parse_args()
    code, inc=fixture(args.top,args.overlay or args.top)
    with tempfile.TemporaryDirectory(prefix='sheng-query-') as folder:
        src=Path(folder)/'mode.cpp'
        exe=src.with_suffix('.exe' if os.name=='nt' else '')
        src.write_text(code,encoding='utf-8')
        subprocess.run(['clang++','-std=c++17','-O2','-UNDEBUG','-Wall','-Wextra','-Werror',
                        '-I',inc,src,'-o',exe],check=True)
        env=os.environ.copy()
        env.pop('NM_DISABLE_UBWC_SCANOUT',None)
        subprocess.run([exe],check=True,timeout=15,env=env)
