// sheng 26C5035r. Persistent System/Data changes in the isolated unixnu window.
#pragma once
#include <IOKit/IODeviceTreeSupport.h>
#include "PairPersistent.h"
#include "PairBuild.h"
extern "C" { extern unsigned long gPhysBase, gPhysSize; }
struct PairAllocator {
    void *zero(uint64_t n) { return IOMallocZero(static_cast<vm_size_t>(n)); }
    void drop(void *p,uint64_t n) { IOFree(p,static_cast<vm_size_t>(n)); }
};

static_assert(kPairTotalBytes==pair102::Pages*4096, "APFS and store geometry differ");
struct PairMedia {
    bool read(uint64_t pos,uint32_t n,void *dst) {
        return native_ufs_store_read(pos,n,dst)!=0;
    }
    bool write(uint64_t pos,uint32_t n,const void *src) {
        return native_ufs_store_write(pos,n,src)!=0;
    }
    bool sync() { return native_ufs_store_sync()!=0; }
};
struct PairSession {
    PairAllocator alloc;
    PairPersistent writes;
    PairMedia media;
    uint8_t *bits=nullptr;
    uint64_t mapBytes=0;
    LabExtent *index=nullptr;
    uint8_t *seed=nullptr;
    IOLock *gate=nullptr;
    bool active=false;
    bool prepare (uint64_t original, const char *system) {
        if (active || seed || original!=kPairBaseBytes || !system ||
            strcmp(system,kPairSystem) || kPairRunCount==0 || kPairRunCount>65536 ||
            sizeof(kPairChanges)!=(kPairBaseBytes/4096+7)/8) return false;
        IORegistryEntry *map=IORegistryEntry::fromPath("/chosen/memory-map",gIODTPlane);
        if (!map) return false;
        OSData *blob=OSDynamicCast(OSData,map->getProperty("PackedRAMDisk"));
        uint64_t phys=0,length=0;
        if (blob && !map->getProperty("RAMDisk") && blob->getLength()==16) {
            memcpy(&phys,blob->getBytesNoCopy(),8);
            memcpy(&length,static_cast<const uint8_t *>(blob->getBytesNoCopy())+8,8);
        }
        map->release();
        if (length!=kPairSeedBytes || (phys&4095) || phys<gPhysBase ||
            length>gPhysSize || phys-gPhysBase>gPhysSize-length) return false;
        const void *src=reinterpret_cast<const void *>(ml_static_ptovirt(phys));
        if (!src) return false;
        gate=IOLockAlloc();
        seed=static_cast<uint8_t *>(alloc.zero(kPairSeedBytes));
        index=static_cast<LabExtent *>(alloc.zero(kPairRunCount*sizeof(*index)));
        if (!gate || !seed || !index) return false;
        memcpy(seed,src,length);
        SHA256_CTX ctx;
        uint8_t identity[32];
        SHA256_Init(&ctx);
        SHA256_Update(&ctx,seed,static_cast<uint32_t>(length));
        SHA256_Final(identity,&ctx);
        if (memcmp(identity,kPairDigest,sizeof(identity))) return false;
        struct Limit {
            uint64_t bytes;
        } source={original};
        PairedSeed<Limit> parsed(source);
        if (!parsed.open(seed,length,index,kPairRunCount) || parsed.bytes!=kPairTotalBytes ||
            parsed.n!=kPairRunCount || index[0].at!=0) return false;
        const uint8_t *super=seed+index[0].cursor;
        if (memcmp(super+32,"NXSB",4) || ramU32(super+36)!=4096 ||
            ramU64(super+40)!=kPairTotalBytes/4096 || !ramU64(super+16)) return false;
        uint32_t reset=0;
        if (!PE_parse_boot_argn("data-reset",&reset,sizeof(reset))) reset=0;
        uint64_t first=0;
        const char *why="GPT changed or wrong mode";
        if (reset>1 || native_ufs_store_mode()!=2 || native_ufs_store_gpt_check()!=0 ||
            !native_ufs_store_open(persist::windowBlocks(pair102::Pages),&first,&why)) {
            IOLog("Pair102 store refused: %s\n",why?why:"unknown");
            return false;
        }
        mapBytes=persist::bitmapBlocks(pair102::Pages)*4096;
        bits=static_cast<uint8_t *>(alloc.zero(mapBytes));
        uint8_t *header=static_cast<uint8_t *>(alloc.zero(4096));
        bool ready=writes.attach(media,pair102::Pages,kPairBaseBytes/4096,
            kPairChanges,sizeof(kPairChanges),kPairDigest,bits,header,reset==1);
        if (header) alloc.drop(header,4096);
        if (!ready || native_ufs_store_gpt_check()!=0) {
            IOLog("Pair102 attach failed: %s\n",ready?"gpt-changed":writes.reason);
            return false;
        }
        active=true;
        IOLog("Pair102 ready: %s pages=%llu present=%llu first=%llu\n",
            writes.fresh?"fresh":"resumed",(unsigned long long)pair102::Pages,
            (unsigned long long)writes.ov.present,(unsigned long long)first);
        return true;
    }
    bool flush() {
        IOLockLock(gate);
        bool ok=writes.sync(media);
        const char *why=writes.reason;
        IOLockUnlock(gate);
        if (!ok) IOLog("Pair102 sync failed: %s\n",why);
        return ok;
    }
    void release () {
        active=false;
        if (bits) alloc.drop(bits,mapBytes);
        bits=nullptr;
        if (seed) alloc.drop(seed,kPairSeedBytes);
        if (index) alloc.drop(index,kPairRunCount*sizeof(*index));
        if (gate) IOLockFree(gate);
        seed=nullptr; index=nullptr; gate=nullptr;
    }
    template<class Ops> UfsWindowResult io(Ops &ops,uint64_t absolute,bool writing,
                                           uint64_t block,uint64_t count,uint8_t *stage) {
        // Inherited pages use the very same physical read + per-page policy
        // verification as the unmodified source. Never zero-fill a failed read.
        struct Original {
            uint64_t bytes,first;
            Ops &ops;
            IOReturn result;
            bool readPages(uint64_t k,uint32_t n,uint8_t *dst) {
                if (!n || n>kDataMax/4096 || k>=bytes/4096 || n>bytes/4096-k) return false;
                result=ops.read(first+k,n,dst);
                if (result!=kIOReturnSuccess) return false;
                for(uint32_t i=0;i<n;++i) {
                    result=ops.verify(k+i,dst+4096*i,4096);
                    if (result!=kIOReturnSuccess) return false;
                }
                return true;
            }
        } source={kPairBaseBytes,absolute/4096,ops,kIOReturnSuccess};
        PairedSeed<Original> disk(source);
        disk.bytes=kPairTotalBytes; disk.n=kPairRunCount;
        disk.basePages=kPairBaseBytes/4096; disk.packed=seed; disk.runs=index;
        uint64_t done=0;
        IOLockLock(gate);
        bool ok=writes.transfer(media,disk,ops,kPairChanges,sizeof(kPairChanges),
            writing,block*512,count*512,stage,kDataMax/4096,done);
        const char *reason=writes.reason;
        IOLockUnlock(gate);
        IOReturn status=source.result;
        if (!ok && status==kIOReturnSuccess) status=kIOReturnIOError;
        if (!ok) IOLog("Pair102 request failed: %s %s block=%llu count=%llu done=%llu status=0x%x\n",reason,
                writing?"write":"read",(unsigned long long)block,(unsigned long long)count,(unsigned long long)done,status);
        return {status,done};
    }
};
