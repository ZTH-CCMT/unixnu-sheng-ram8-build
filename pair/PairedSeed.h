#pragma once
#include "SparseDisk.h"
// Lab-only view. The owner pins the DBR bytes and extent array throughout I/O.
// This must be opted into explicitly, never inferred from a legacy disk's size.
// A returned error cannot be interpreted as a sparse hole.
struct LabExtent { uint64_t at, end, cursor; };
template<class Base> struct PairedSeed {
  Base &base;
  uint64_t bytes=0, n=0, basePages=0;
  const uint8_t *packed=nullptr;
  LabExtent *runs=nullptr;
  explicit PairedSeed(Base &b):base(b){}
  bool open(const uint8_t *p,uint64_t length,LabExtent *space,uint64_t capacity) {
    uint64_t size=0;
    if (packed || !space || !ramPackedLayout(p,length,&size) || !base.bytes ||
        base.bytes>size || (base.bytes & 4095)) return false;
    const uint64_t count=ramU64(p+24);
    if(count>capacity) return false;
    uint64_t cursor=32+count*16;
    for(uint64_t i=0;i<count;++i) {
      uint64_t off=ramU64(p+32+16*i),len=ramU64(p+40+16*i);
      space[i]={off/4096,(off+len)/4096,cursor};
      cursor+=len;
    }
    runs=space; n=count; bytes=size; packed=p; basePages=base.bytes/4096;
    return true;
  }
  uint64_t firstEndingAfter(uint64_t i) const {
    uint64_t lo=0,hi=n;
    while(lo<hi) {
      uint64_t mid=lo+(hi-lo)/2;
      if (runs[mid].end<=i) lo=mid+1;
      else hi=mid;
    }
    return lo;
  }
  const uint8_t *page(uint64_t i,uint8_t *stage,const uint8_t *zero) const {
    if (!packed || !stage || !zero || i>=bytes/4096) return nullptr;
    uint64_t lo=firstEndingAfter(i);
    if (lo<n && runs[lo].at<=i)
      return packed + runs[lo].cursor + (i-runs[lo].at)*4096; // includes explicit zero pages
    if(i>=basePages) return zero;
    return base.readPages(i,1,stage) ? stage : nullptr;
  }
};
template<class Base>
inline const uint8_t *directOriginal(const PairedSeed<Base> &s,uint64_t index,uint8_t *stage,const uint8_t *zero) {
  return s.page(index,stage,zero);
}

// Only inherited pages can be coalesced. Neither explicit zero pages nor
// later writes are holes. An unsuccessful run must not reach the caller.
template<class Base,class Overlay>
inline const uint8_t *directOriginalRead(const PairedSeed<Base> &s,const Overlay &ov,
    uint64_t index,uint64_t last,uint8_t *stage,uint32_t cap,const uint8_t *zero,uint32_t &pages) {
  pages=1;
  if (!s.packed || !stage || !zero || !cap || index>last || last>=s.bytes/4096) return nullptr;
  uint64_t lo=s.firstEndingAfter(index);
  if (lo<s.n && s.runs[lo].at<=index)
    return s.packed+s.runs[lo].cursor+(index-s.runs[lo].at)*4096;
  if (index>=s.basePages) return zero;
  uint64_t stop=s.basePages;
  if (lo<s.n && s.runs[lo].at<stop) stop=s.runs[lo].at;
  if (last+1<stop) stop=last+1;
  while (pages<cap && index+pages<stop && !ov.has(index+pages)) ++pages;
  return s.base.readPages(index,pages,stage) ? stage : nullptr;
}
