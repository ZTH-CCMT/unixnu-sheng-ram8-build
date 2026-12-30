#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <vector>
#include <random>
#include <algorithm>
#include "PairedSeed.h"
#include "DirectDisk.h"
#define CK(x) do{if(!(x)){fprintf(stderr,"FAIL L%d: %s\n",__LINE__,#x);exit(1);}}while(false)
using Bytes=std::vector<uint8_t>;
constexpr uint64_t P=4096,N=64;
struct Store {
  Bytes d=Bytes(persist::windowBlocks(N)*P);
  bool read(uint64_t i,uint32_t n,void *to){CK(i+n<=d.size()/P);memcpy(to,d.data()+i*P,P*n);return true;}
  bool write(uint64_t i,uint32_t n,const void *p){CK(i+n<=d.size()/P);memcpy(d.data()+i*P,p,P*n);return true;}
  bool sync(){return true;}
};
struct Base {
  Bytes orig=Bytes((N-12)*P);
  uint64_t bytes=orig.size();
  bool fail=false;
  uint64_t blocked=UINT64_MAX;
  bool readPages(uint64_t i,uint32_t count,uint8_t *dst)const {
    CK(blocked<i || blocked-i>=count);
    if(fail||i>=bytes/P||!count||count>bytes/P-i)return false;
    memcpy(dst,orig.data()+P*i,P*count);return true;
  }
};
struct Buffer {
  uint8_t *p;
  uint64_t read(uint64_t at,void *dst,uint64_t n){memcpy(dst,p+at,n);return n;}
  uint64_t copy(uint64_t at,const void *src,uint64_t n){memcpy(p+at,src,n);return n;}
};
struct Lab {
  Store store;
  Bytes bits=Bytes(4096);
  uint8_t tag[32]={1};
  persist::Overlay ov{};
  Bytes stage=Bytes(4*P);
  bool ioError=false;
  void open(bool fresh) {
    ov=persist::Overlay{};
    CK(ov.open(store,N,tag,false,bits.data(),fresh)==(fresh?persist::Open::Fresh:persist::Open::Resumed));
  }
  template<class S> uint64_t io(const S&seed,bool write,uint64_t pos,Bytes &data){
    Buffer buf{data.data()};
    return directDiskIO(seed,ov,store,stage.data(),4,write,pos,data.size(),buf,&ioError);
  }
};
static void put(Bytes& b,size_t off,uint64_t val){memcpy(b.data()+off,&val,8);}
int main(int argc,char **argv){
  CK(argc==2);
  Base base;
#ifdef _WIN32
  FILE *in=nullptr;CK(!fopen_s(&in,argv[1],"rb") && in);
#else
  FILE *in=fopen(argv[1],"rb");CK(in);
#endif
  CK(fread(base.orig.data(),1,base.bytes,in)==base.bytes);
  CK(!memcmp(base.orig.data()+32,"NXSB",4));
  CK(fseek(in,long(107194*P),SEEK_SET)==0);
  CK(fread(base.orig.data()+7*P,1,P,in)==P);
  CK(!memcmp(base.orig.data()+7*P+32,"APSB",4));
  fclose(in);
  const Bytes frozen=base.orig;
  // Synthetic delta clears a formerly populated sample page and replaces the next.
  Bytes delta(48+2*P);
  memcpy(delta.data(),"DBRDISK1",8);put(delta,8,(P<<32)|1);
  put(delta,16,N*P);put(delta,24,1);put(delta,32,7*P);put(delta,40,2*P);
  std::fill(delta.begin()+48+P,delta.end(),0x72);
  uint64_t nonzero=0;
  CK(seedCountNonzero(delta.data(),delta.size(),&nonzero)&&nonzero==1);
  uint8_t one[P];uint64_t idx[1];uint8_t *pages[1];
  SeedDisk old{N*P,0,1,0,idx,pages};
  struct Alloc {uint8_t *p;uint8_t *allocate(){return p;}} alloc{one};
  CK(seedImportSparse(old,delta.data(),delta.size(),alloc));
  CK(old.find(0)==nullptr && old.find(7)==nullptr && old.find(8)!=nullptr);
  Lab lab; lab.open(true);
  Bytes io(P);
  CK(lab.io(old,false,0,io)==P && io==Bytes(P));
  CK(memcmp(io.data(),frozen.data(),P)!=0);
  puts("REPRO stock sparse loader drops explicit zero and stock sparse reader returns zero for an omitted base page");
  LabExtent ext[1];
  PairedSeed<Base> paired{base};
  CK(!paired.open(delta.data(),delta.size()-1,ext,1));
  CK(!paired.open(delta.data(),delta.size(),ext,0));
  CK(paired.open(delta.data(),delta.size(),ext,1));
  Bytes expected=frozen;expected.resize(N*P);
  memcpy(expected.data()+7*P,delta.data()+48,2*P);
  Bytes full(N*P);
  CK(lab.io(paired,false,0,full)==full.size() && full==expected);
  for(auto i:{7,8}){
    base.blocked=i;
    CK(lab.io(paired,false,0,full)==full.size() && full==expected);
  }
  base.blocked=UINT64_MAX;
  puts("PASS runs do not fetch replaced or explicitly zeroed original pages");
  // First writes smaller than a page must retain the old bytes, including explicitly cleared ones.
  Bytes small(512,0x12);
  for(auto i:{0,7,8,61}){
    CK(lab.io(paired,true,P*i+512,small)==512);
    memcpy(expected.data()+P*i+512,small.data(),512);
  }
  lab.open(false);
  CK(lab.io(paired,false,0,full)==full.size() && full==expected);
  puts("PASS exact readback after partial writes to original, cleared, replaced and tail pages, including reopen");
  // A run may not read through a changed page even if that base page is inaccessible.
  Bytes partial(5*P+512);
  for(auto i:{uint64_t(7),uint64_t(8),uint64_t(16)}){
    if(i==16){
      CK(lab.io(paired,true,16*P+1024,small)==small.size());
      memcpy(expected.data()+16*P+1024,small.data(),small.size());
      lab.open(false);
    }
    base.blocked=i;
    uint64_t offset=P*(i-2)+512;
    CK(lab.io(paired,false,offset,partial)==partial.size()&&!lab.ioError);
    CK(!memcmp(expected.data()+offset,partial.data(),partial.size()));
    base.blocked=UINT64_MAX;
  }
  puts("PASS misaligned reads stop at persisted pages even when underlying pages are inaccessible");
  Bytes saved=lab.store.d;
  base.fail=true;
  CK(!lab.io(paired,true,P*9+512,small)&&lab.ioError);
  CK(!lab.io(paired,false,P*9,small)&&lab.ioError);
  CK(saved==lab.store.d&&!lab.ov.has(9));
  CK(lab.io(paired,false,P*7,small)==512&&!lab.ioError);
  CK(!lab.io(paired,false,N*P-100,small));
  base.fail=false;
  puts("PASS failed original read does not publish zero, merge or mark page dirty; past-end rejected");
  std::mt19937 rng(4279);
  for(unsigned i=0;i<20000;++i){
    size_t n=1+rng()%(9*P),pos=rng()%(expected.size()-n+1);
    Bytes data(n,static_cast<uint8_t>(rng()));
    if(i%3==0){
      CK(lab.io(paired,true,pos,data)==n&&!lab.ioError);
      memcpy(expected.data()+pos,data.data(),n);
    }else{
      CK(lab.io(paired,false,pos,data)==n&&!lab.ioError);
      CK(!memcmp(expected.data()+pos,data.data(),n));
    }
    if(i%200==199)lab.open(false);
  }
  CK(lab.io(paired,false,0,full)==full.size()&&full==expected&&base.orig==frozen);
  puts("PASS 20000 mixed I/Os, 100 simulated reopens, byte-identical reference and unchanged base");
}
