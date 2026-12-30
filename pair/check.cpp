// Host integration build. Accept regular images only. No IOService or device writes.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <algorithm>
#include <vector>
#include "PairedSeed.h"
#include "DirectDisk.h"
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"failure %d: %s\n",__LINE__,#x);std::exit(1);}}while(false)
using V=std::vector<uint8_t>;
constexpr uint64_t page=4096,window=1u<<20;
struct Source {
  std::ifstream &f; uint64_t bytes;
  bool readPages(uint64_t start,uint32_t n,uint8_t *to) {
    if(!n || start>=bytes/page || n>bytes/page-start)return false;
    return !!f.seekg(start*page).read(reinterpret_cast<char*>(to),n*page);
  }
};
struct NoStore {
  bool read(uint64_t,uint32_t,void*){return false;}
  bool write(uint64_t,uint32_t,const void*){return false;}
};
struct Result {
  V data=V(window);
  uint64_t read(uint64_t,void*,uint64_t){return 0;}
  uint64_t copy(uint64_t off,const void *ptr,uint64_t n){
    CHECK(off<=window && n<=window-off);memcpy(data.data()+off,ptr,n);return n;
  }
};
int main(int argc,char **argv){
  CHECK(argc==4);
  constexpr auto mode=std::ios::binary|std::ios::ate;
  std::ifstream orig(argv[1],mode),patch(argv[2],mode),reference(argv[3],mode);
  CHECK(orig && patch && reference && orig.tellg()>0 && patch.tellg()>=32 && patch.tellg()<=0x10000000);
  V packed(static_cast<size_t>(patch.tellg()));
  CHECK(patch.seekg(0).read(reinterpret_cast<char*>(packed.data()),packed.size()));
  Source base{orig,static_cast<uint64_t>(orig.tellg())};
  PairedSeed<Source> disk(base);
  std::vector<LabExtent> extents(65536);
  CHECK(disk.open(packed.data(),packed.size(),extents.data(),extents.size()));
  CHECK(static_cast<uint64_t>(reference.tellg())==disk.bytes);
  persist::Overlay overlay{}; V bits(persist::bitmapBlocks(disk.bytes/page)*page);
  overlay.active=true;overlay.readOnly=true;overlay.pages=disk.bytes/page;overlay.bitmap=bits.data();
  V scratch(64*page),ref(window);
  Result out; NoStore store;
  uint64_t examined=0;
  auto check=[&](uint64_t at,uint64_t size){
    while(size){
      bool error=true;
      auto len=std::min(window,size);
      CHECK(directDiskIO(disk,overlay,store,scratch.data(),64,false,at,len,out,&error)==len && !error);
      CHECK(reference.seekg(at).read(reinterpret_cast<char*>(ref.data()),len));
      CHECK(!memcmp(out.data.data(),ref.data(),len));
      at+=len;size-=len;examined+=len;
    }
  };
  check(0,base.bytes);
  for(uint64_t i=0;i<disk.n;++i){
    auto first=std::max(base.bytes,extents[i].at*page),end=extents[i].end*page;
    if(end>first)check(first,end-first);
  }
  if(disk.bytes>=base.bytes+window)check(disk.bytes-window,window);
  std::printf("PASS compiled DirectDisk original region, extension changes and tail (%llu bytes checked)\n",
              (unsigned long long)examined);
}
