#pragma once
#include "PairWindow.h"
#include "PairedSeed.h"
#include "PairPolicy.h"

// The caller serializes open, I/O and sync. Only the presence bitmap is resident.
// Store::write is write-through (FUA). A failed commit can leave RAM ahead of
// disk, so do not serve an older seed page or report a successful sync after it.
struct PairPersistent {
    persist::Overlay ov;
    const char *reason = "closed";
    bool fresh = false;
    bool failed = false;
    static constexpr uint64_t Page = 4096;
    static bool blank(const uint8_t *p, uint64_t size) {
        for (uint64_t i=0; i<size; ++i) if (p[i]) return false;
        return true;
    }
    bool stop(const char *why) {
        reason=why;
        failed=true;
        return false;
    }
    template<class Store>
    bool attach(Store &store, uint64_t pages, uint64_t basePages,
                const uint8_t *allowed, uint64_t nr, const uint8_t *identity,
                uint8_t *bits, uint8_t *header, bool create) {
        if (ov.active || failed || !header || !bits || !identity || !allowed ||
            !basePages || basePages>=pages || pages!=pair102::Pages ||
            nr!=(basePages+7)/8) return stop("bad-geometry");
        const uint32_t bb=static_cast<uint32_t>(persist::bitmapBlocks(pages));
        if (!store.read(0,1,header)) return stop("header-read");
        uint64_t gen=0;
        int state=persist::checkHeader(header,pages,identity,&gen);
        if (state) {
            if (state!=1 || !blank(header,Page)) return stop("foreign-or-damaged-header");
            if (!create) return stop("needs-initialize");
        }
        if (!store.read(1,bb,bits)) return stop("bitmap-read");
        if (state) {
            if (!blank(bits,uint64_t(bb)*Page)) return stop("nonblank-metadata");
            // Publish the header last. Never reset a valid or foreign store,
            // even if the user selected Initialize a second time.
            if (!store.write(1,bb,bits) || !store.sync()) return stop("bitmap-init");
            gen=1;
            persist::encodeHeader(header,pages,identity,gen);
            if (!store.write(0,1,header) || !store.sync()) return stop("header-init");
            fresh=true;
        }
        for (uint64_t i=0; i<nr; ++i) {
            uint8_t mask=allowed[i];
            if (i+1==nr && (basePages%8))
                mask|=static_cast<uint8_t>(0xffU<<(basePages%8));
            if (bits[i] & ~mask) return stop("protected-bit");
        }
        ov.bitmap=bits;
        ov.pages=pages;
        for (uint64_t i=pages; i<uint64_t(bb)*Page*8; ++i)
            if (ov.has(i)) return stop("bitmap-tail");
        for (uint64_t i=0; i<uint64_t(bb)*Page; ++i)
            ov.present+=__builtin_popcount(static_cast<unsigned>(bits[i]));
        ov.generation=gen;
        ov.header=0;
        ov.readOnly=false;
        ov.active=true;
        reason="ready";
        return true;
    }
    template<class Store> bool sync(Store &store) {
        if (failed || !ov.active) return false;
        if (!store.sync()) return stop("flush");
        return true;
    }
    template<class Store, class Base, class Buffer>
    bool transfer(Store &store, const PairedSeed<Base> &seed, Buffer &buf,
                  const uint8_t *allowed, uint64_t nr, bool writing, uint64_t off,
                  uint64_t length, uint8_t *stage, uint32_t capacity, uint64_t &done) {
        static const uint8_t zero[4096]={};
        done=0;
        if (failed || !ov.active) return false;
        reason="bounds";
        if (!seed.packed || seed.bytes!=ov.pages*Page || !stage || !capacity ||
            !length || off>=seed.bytes || length>seed.bytes-off) return false;
        const uint64_t last=(off+length-1)/Page;
        if (writing) {
            reason="protected";
            for (uint64_t k=off/Page; k<=last; ++k)
                if (!pairCanWrite(k,seed.basePages,allowed,nr)) return false;
        }
        while (done<length) {
            const uint64_t at=off+done, k=at/Page, skip=at%Page, left=length-done;
            uint32_t pages=1;
            const uint8_t *src=stage;
            if (!writing || skip || left<Page) {
                if (ov.has(k)) {
                    if (!writing)
                        while (pages<capacity && k+pages<=last && ov.has(k+pages)) ++pages;
                    reason="store-read";
                    if (!store.read(persist::pageBlock(ov.pages,k),pages,stage)) return false;
                } else {
                    reason="base-read";
                    src=directOriginalRead(seed,ov,k,last,stage,writing?1:capacity,zero,pages);
                    if (!src) return false;
                    if (writing && src!=stage) memcpy(stage,src,Page);
                }
            } else {
                const uint64_t full=left/Page;
                pages=full>capacity?capacity:static_cast<uint32_t>(full);
            }
            uint64_t n=uint64_t(pages)*Page-skip;
            if (n>left) n=left;
            if (writing) {
                reason="short-input";
                if (buf.read(done,stage+skip,n)!=n) return false;
                if (!ov.writePages(store,k,pages,stage)) return stop("data-write");
                if (!ov.commitRun(store,k,pages)) return stop("bitmap-commit");
            } else {
                reason="short-output";
                if (buf.copy(done,src+skip,n)!=n) return false;
            }
            done+=n;
        }
        reason="ok";
        return true;
    }
};
