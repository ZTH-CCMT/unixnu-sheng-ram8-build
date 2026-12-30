// Volatile paired disk experiment. No store or physical write callback exists.
#pragma once
#include "PairedSeed.h"

// The original file data is immutable. Writers can allocate in the former free
// space, update APFS checkpoint metadata and use the new capacity.
inline bool pairCanWrite(uint64_t k,uint64_t oldPages,const uint8_t *bits,uint64_t n) {
    if (k>=oldPages) return true;
    return bits && k/8<n && (bits[k/8] & (1U<<(k%8)));
}

// Serialized per disk by the provider, including flush. Stage is per request.
// A failed original read or short buffer copy cannot publish a partial page.
template<class Alloc> struct PairVolatile {
    static constexpr uint64_t Page=4096, Fan=512;
    uint8_t ***segments=nullptr;
    uint64_t size=0, leaves=0, resident=0, charged=0, limit=0;
    bool init(Alloc &a, uint64_t bytes, uint64_t budget) {
        if (segments || !bytes || (bytes&4095) || bytes>(1ull<<40)) return false;
        leaves=((bytes/Page)+Fan-1)/Fan;
        uint64_t cost=leaves*sizeof(*segments);
        if (budget<cost) return false;
        segments=static_cast<uint8_t ***>(a.zero(cost));
        if (!segments) return false;
        charged=cost; limit=budget; size=bytes;
        return true;
    }
    void clear(Alloc &a) {
        if (!segments) return;
        for (uint64_t i=0;i<leaves;++i) {
            auto *chunk=segments[i];
            if (!chunk) continue;
            for (uint64_t j=0;j<Fan;++j) if(chunk[j]) a.drop(chunk[j],Page);
            a.drop(chunk,Fan*sizeof(*chunk));
        }
        a.drop(segments,leaves*sizeof(*segments));
        segments=nullptr; size=leaves=charged=resident=limit=0;
    }
    const uint8_t *find(uint64_t k) const {
        if (k>=size/Page || !segments[k/Fan]) return nullptr;
        return segments[k/Fan][k%Fan];
    }
    bool has(uint64_t k) const { return find(k)!=nullptr; }
    bool put(Alloc &a,uint64_t k,const uint8_t *page) {
        if (k>=size/Page || !page) return false;
        auto &leaf=segments[k/Fan];
        constexpr uint64_t indexBytes=Fan*sizeof(uint8_t *);
        if (!leaf) {
            if (limit-charged<indexBytes+Page) return false;
            leaf=static_cast<uint8_t **>(a.zero(indexBytes));
            if (!leaf) return false;
            charged+=indexBytes;
        }
        auto &dst=leaf[k%Fan];
        if (!dst) {
            if (limit-charged<Page) return false;
            dst=static_cast<uint8_t *>(a.zero(Page));
            if (!dst) return false;
            charged+=Page; ++resident;
        }
        memcpy(dst,page,Page);
        return true;
    }
    template<class Base,class Buffer>
    bool transfer(Alloc &alloc,const PairedSeed<Base> &seed,Buffer &buf,
           const uint8_t *ranges,uint64_t nr,bool writing,uint64_t off,uint64_t length,
           uint8_t *page,uint32_t stagingPages,uint64_t &done) {
        static const uint8_t zero[4096]={};
        done=0;
        if (!segments || !seed.packed || seed.bytes!=size || !page || !stagingPages ||
            !length || off>=size || length>size-off || (nr && !ranges)) return false;
        const uint64_t finalPage=(off+length-1)/Page;
        if (writing) for(uint64_t k=off/Page;k<=finalPage;++k)
            if (!pairCanWrite(k,seed.basePages,ranges,nr)) return false;
        while (done<length) {
            const uint64_t at=off+done, k=at/Page, skip=at%Page;
            const uint64_t left=length-done;
            uint32_t pages=1;
            const uint8_t *prior=find(k);
            if (!prior && (!writing || skip || left<Page)) {
                prior=directOriginalRead(seed,*this,k,finalPage,page,writing?1:stagingPages,zero,pages);
                if (!prior) return false;
            }
            uint64_t n=Page*pages-skip;
            if (n>left) n=left;
            if (writing) {
                if ((n!=Page || skip) && prior!=page) memcpy(page,prior,Page);
                if (buf.read(done,page+skip,n)!=n || !put(alloc,k,page)) return false;
            } else if (buf.copy(done,prior+skip,n)!=n) return false;
            done+=n;
        }
        return true;
    }
};
