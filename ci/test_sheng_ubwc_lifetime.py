"""Run freeBo/setMetadata against the sheng scanout registry, including failed releases."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from test_sheng_scanout_mode import block

STUB = r'''
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cassert>
#include <initializer_list>
#include "NativeAdrenoABI.h"
using IOReturn=int;
constexpr int kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnBusy=2,kIOReturnNotReady=3,
              kIOReturnUnsupported=4,kIOReturnNoResources=5,kIOReturnIOError=6,kIOReturnNotFound=7;
using IOLock=int;
static bool locked,watchPublication;
static unsigned errors,checks;
void check(bool ok,const char *test) {
    ++checks;
    if(!ok && errors++<12)std::printf("FAIL %s\n",test);
}
void IOLockLock(IOLock *l){assert(!locked && l);locked=true;}
void IOLockUnlock(IOLock *);
void syncUbwcDiag(){}
struct IOMemoryDescriptor {
    unsigned refs=1,prepared=0;
    bool fail=false;
    void retain(){assert(refs);++refs;}
    void release(){assert(!locked && refs);--refs;}
    IOReturn prepare(){assert(!locked && refs);if(fail)return kIOReturnIOError;++prepared;return 0;}
    void complete(){assert(!locked && prepared);--prepared;}
};
struct Span {uint64_t physical=0;};
struct Mem {
    Span span;
    IOMemoryDescriptor desc;
    bool quarantine=false,fail=false;
    unsigned refs=0;
    unsigned spanCount()const{return 1;}
    const Span *spans()const{return &span;}
    bool imported()const{return true;}
    bool readOnly()const{return false;}
    bool quarantined()const{return quarantine;}
    unsigned deviceReferences()const{return refs;}
    size_t bytes()const{return 262144;}
    IOMemoryDescriptor *importedDescriptor(){return &desc;}
    IOReturn release(){
        if(quarantine || refs)return kIOReturnBusy;
        if(fail){quarantine=true;return kIOReturnIOError;}
        return 0;
    }
    IOReturn releaseSystemInto(void*){return release();}
};
static unsigned native_adreno_trace_stage,native_adreno_client_bytes[5][2],native_adreno_import_live[3];
void noteFreeRefused(bool,uint64_t,int){}
void noteImportState(uint64_t,unsigned){}
struct VM {int rc=0;int unmap(uint64_t){return rc;}};
struct Submit {void retireCompleted(){} void trackImportedSurfaceUnmap(Mem*){}};
struct NativeAdrenoUserClient {
    struct Entry {
        Mem memory;
        bool imported=true,unreleasable=false,mapped_state=false;
        uint64_t handle=0,mapped=0,iova=0;
        unsigned mapping_leases=0,metadata_bytes=0;
        unsigned char metadata[NativeAdrenoAbiMetadataBytes]{};
    };
    Entry entries[3]{};
    VM vm;
    VM *vm_=&vm;
    Submit submit;
    Submit *submit_=&submit;
    unsigned stats_slot_=0;
    size_t owned_bytes_=0;
    bool open_=true;
    void *freed_pages_=nullptr;
    NativeAdrenoUserClient(){
        for(unsigned i=0;i<3;++i){
            entries[i].handle=i+1;
            entries[i].memory.span.physical=i<2?0x31000000:0x41000000;
        }
        native_adreno_import_live[0]=3;
    }
    Entry *find(uint64_t h){for(auto &e:entries)if(h && e.handle==h)return &e;return nullptr;}
    void clear(Entry &e){e.handle=0;}
    IOReturn freeBo(const NativeAdrenoAbiBoFree *);
    IOReturn setMetadata(const NativeAdrenoAbiMetadata *);
    IOReturn drop(uint64_t handle){NativeAdrenoAbiBoFree req{handle};return freeBo(&req);}
    IOReturn tag(uint64_t h,bool pair=false) {
        NativeAdrenoAbiMetadata m{};
        const uint32_t layout[]={4096,1024,64,262144};
        const uint64_t other=3;
        m.handle=h;m.bytes=pair?28:20;
        std::memcpy(m.text,pair?"UBWC":"UBW4",4);
        if(pair)std::memcpy(m.text+4,&other,8);
        std::memcpy(m.text+(pair?12:4),layout,sizeof(layout));
        return setMetadata(&m);
    }
};
bool native_adreno_dpu_ubwc_ready(){return true;}
bool native_adreno_is_dpu_scanout_surface(uint64_t){return false;}
'''

TEST = r'''
void IOLockUnlock(IOLock *l){
    assert(locked && l);
    if(watchPublication) {
        auto *p=static_cast<IOMemoryDescriptor*>(gUbwcEntries[0].compDesc);
        check(p && p->refs==2,"registry visible before acquiring companion ownership");
        watchPublication=false;
    }
    locked=false;
}
int main() {
    IOLock lock=1;
    gUbwcLock=&lock;
    for(unsigned variant=0;variant<64;++variant) {
        NativeAdrenoUserClient c;
        assert(!c.tag(1) && !c.tag(1) && !c.tag(2));
        auto &e=c.entries[0];
        auto users=[](){return gUbwcEntries[0].users;};
        check(users()==2,"two imports are two owners, repeated metadata is not a third");
        if(variant&1) {
            e.mapped_state=true;c.vm.rc=kIOReturnBusy;
            check(c.drop(1)==kIOReturnBusy && users()==2,"failed unmap retained");
            c.vm.rc=0;
        }
        if(variant&2) {
            e.mapping_leases=1;
            check(c.drop(1)==kIOReturnBusy && users()==2,"CPU lease retained");
            e.mapping_leases=0;
        }
        if(variant&4) {
            e.memory.refs=1;
            check(c.drop(1)==kIOReturnBusy && users()==2,"device reference retained");
            e.memory.refs=0;
        }
        if(variant&8)c.freed_pages_=&lock;
        if(variant&16) {
            e.memory.fail=true;
            check(c.drop(1)==kIOReturnIOError && users()==1,"release failure detaches exactly once");
            for(unsigned n=0;n<16;++n)assert(c.drop(1)==kIOReturnBusy);
            check(c.tag(1)!=kIOReturnSuccess,"quarantined import cannot republish");
        } else {
            check(!c.drop(1),"first clean release");
        }
        check(users()==1 && native_dpu_query_ubwc_surface(0x31000000,nullptr,nullptr,nullptr,nullptr),
              "second owner still describes a compressed image");
        check(!c.drop(2) && !gUbwcEntryCount,"last owner detached");
        NativeAdrenoUserClient p;
        auto &md=p.entries[2].memory.desc;
        watchPublication=true;
        assert(!p.tag(1,true) && !watchPublication && !p.tag(1,true));
        check(md.refs==2,"one backing retained after repeat pair");
        const bool noReceiver=native_dpu_retain_ubwc_companion(0x31000000,nullptr,nullptr,nullptr,nullptr,nullptr);
        check(!noReceiver && md.refs==2 && !md.prepared,"missing output cannot consume a reference");
        if(noReceiver){md.complete();md.release();}
        IOMemoryDescriptor *pin=nullptr;
        md.fail=true;
        check(!native_dpu_retain_ubwc_companion(0x31000000,&pin,nullptr,nullptr,nullptr,nullptr)
              && !pin && md.refs==2 && !md.prepared,"prepare failed and rolled back");
        md.fail=false;
        assert(native_dpu_retain_ubwc_companion(0x31000000,&pin,nullptr,nullptr,nullptr,nullptr));
        if(variant&32){
            p.entries[2].memory.fail=true;
            check(p.drop(3)==kIOReturnIOError && p.drop(3)==kIOReturnBusy,"paired release failure and retry");
        } else check(!p.drop(3),"paired clean release");
        check(!gUbwcEntryCount && pin==&md && md.prepared==1 && md.refs==2,"scanout outlives deregistration");
        pin->complete();pin->release();
        check(md.refs==1 && !md.prepared && !locked,"all temporary holds balanced");
    }
    std::printf("UBWC owners: 64 variants, %u checks, %u mismatches\n",checks,errors);
    return errors?53:0;
}
'''


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--top',type=Path,required=True)
    p.add_argument('--overlay',type=Path)
    args=p.parse_args()
    overlay=args.overlay or args.top
    kit=overlay/'UniXNU/drivers/Adreno740'
    gpu=(kit/'NativeAdrenoUserClient.cpp').read_text(encoding='utf-8')
    dpu=(overlay/'device/package/ShengDpu9Backend.cpp').read_text(encoding='utf-8')
    plane=(args.top/'UniXNU-sm8550-common/kits/Sm8550Platform/dpu/Sm8550Dpu9Planes.h').read_text(encoding='utf-8')
    # Keep the real IOKit branches (including retain/prepare), with only the
    # descriptor, mutex and VM peers supplied by the host.
    registry=dpu.index('constexpr unsigned kUbwcMaxEntries')
    hooks=dpu.index('bool native_adreno_note_ubwc_surface(')
    code=STUB+'\nnamespace sm8550_dpu9 {\n'+block(plane,'inline bool ubwcCovers(')+'\n}\n'
    code+=dpu[registry:dpu.index('} // namespace',registry)]
    code+=dpu[hooks:dpu.index('static bool ubwcMatches(',hooks)]
    code+=block(gpu,'IOReturn NativeAdrenoUserClient::freeBo(')+'\n'
    code+=block(gpu,'IOReturn NativeAdrenoUserClient::setMetadata(')+'\n'+TEST
    with tempfile.TemporaryDirectory(prefix='sheng-ubwc-') as tmp:
        src=Path(tmp)/'registry.cpp'
        exe=src.with_suffix('.exe')
        src.write_text(code,encoding='utf-8')
        subprocess.run(['clang++','-std=c++17','-O2','-Wall','-Wextra','-Werror','-UNDEBUG',
                        '-I',kit,src,'-o',exe],check=True)
        subprocess.run([exe],check=True,timeout=10)


if __name__=='__main__':
    main()
