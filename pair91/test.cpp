// Portable fault-injection test of the exact volatile disk template used in NativeUfs.
#include "PairVolatile.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <algorithm>
#include <random>
#include <cstring>
#define REQUIRE(x) do{ if(!(x)){fprintf(stderr,"FAIL %d %s\n",__LINE__,#x);std::exit(1);} }while(0)
using Bytes=std::vector<uint8_t>;
static const uint64_t P=4096;
struct Heap {
    int allow=10000, live=0;
    void *zero(uint64_t n) { if(allow--<=0)return nullptr; ++live; return calloc(1,n); }
    void drop(void *p,uint64_t) {--live; free(p);}
};
struct Original {
    Bytes data;
    uint64_t bytes;
    int bad=-1;
    bool readPages(uint64_t k,uint32_t n,uint8_t *dst){
        REQUIRE(k<bytes/P && n<=bytes/P-k && n && n<=32);
        if(bad>=0 && k<=unsigned(bad) && k+n>unsigned(bad))return false;
        memcpy(dst,data.data()+k*P,n*P);return true;
    }
};
struct Buffer {
    Bytes b;
    bool fail=false;
    uint64_t read(uint64_t off,void *to,uint64_t n){
        REQUIRE(off+n<=b.size());memcpy(to,b.data()+off,n);return n-fail;
    }
    uint64_t copy(uint64_t off,const void *from,uint64_t n){
        REQUIRE(off+n<=b.size());memcpy(b.data()+off,from,n);return n-fail;
    }
};
void set64(uint8_t *p,uint64_t v){memcpy(p,&v,8);}
int main(int argc,char**){
    std::mt19937 rng(91);
    Heap heap;
    Original src{Bytes(32*P),32*P};
    for(auto &v:src.data) v=uint8_t(rng());
    auto incoming=src.data;
    Bytes ref=src.data;ref.resize(1028*P);
    uint8_t mask[4]={0xe7,255,255,255};
    Bytes delta(48+2*P);
    memcpy(delta.data(),"DBRDISK1",8); set64(&delta[8],(P<<32)|1);set64(&delta[16],ref.size());
    set64(&delta[24],1); set64(&delta[32],5*P);set64(&delta[40],2*P);
    memset(delta.data()+48+P,23,P);
    memcpy(ref.data()+5*P,delta.data()+48,2*P);
    LabExtent ext[2]; PairedSeed<Original> seed(src);
    REQUIRE(!seed.open(delta.data(),delta.size()-1,ext,2));
    REQUIRE(seed.open(delta.data(),delta.size(),ext,2));
    PairVolatile<Heap> ram;
    REQUIRE(!ram.init(heap,ref.size(),1));
    REQUIRE(ram.init(heap,ref.size(),8<<20));
    Bytes stage(32*P);
    uint64_t done=42;
    auto io=[&](bool wr,uint64_t offset,Buffer &buf){
        return ram.transfer(heap,seed,buf,mask,4,wr,offset,buf.b.size(),stage.data(),32,done);
    };
    Buffer all{Bytes(ref.size())};
    REQUIRE(io(false,0,all) && all.b==ref);
    Buffer part{Bytes(512,91)};
    REQUIRE(!io(true,3*P,part) && !done && ram.resident==0);
    REQUIRE(!io(true,ref.size(),part) && !done);
    Buffer cross{Bytes(1024,77)};
    REQUIRE(!io(true,3*P-512,cross) && !done && !ram.find(2));
    src.bad=2;
    REQUIRE(!io(false,2*P,part) && !done);
    REQUIRE(!io(true,2*P,part) && !done && !ram.find(2));
    src.bad=5;REQUIRE(io(false,5*P,part) && part.b==Bytes(512,0));
    src.bad=-1;
    part.fail=true; REQUIRE(!io(true,2*P,part) && !ram.find(2));part.fail=false;
    for(int budget:{0,1}){heap.allow=budget;REQUIRE(!io(true,2*P,part) && !ram.find(2));}
    heap.allow=10000;
    REQUIRE(io(false,0,all) && all.b==ref);
    if(argc>1)ref[0]^=1; // deliberate negative control
    REQUIRE(all.b==ref);
    for(int iteration=0;iteration<20000;++iteration){
        uint64_t start=(rng()%((iteration%3==0)?256:1028*8))*512;
        uint64_t size=std::min<uint64_t>((1+rng()%32)*512,ref.size()-start);
        Buffer b{Bytes(size)};
        bool wr=(rng()&1)!=0;
        if(wr){
            std::fill(b.b.begin(),b.b.end(),uint8_t(rng()));
            if(start<5*P && start+size>3*P){ REQUIRE(!io(true,start,b) && !done);continue; }
            REQUIRE(io(true,start,b) && done==size);memcpy(ref.data()+start,b.b.data(),size);
        } else REQUIRE(io(false,start,b) && done==size && !memcmp(b.b.data(),ref.data()+start,size));
    }
    REQUIRE(io(false,0,all) && all.b==ref && src.data==incoming);
    ram.clear(heap);REQUIRE(!heap.live);
    REQUIRE(ram.init(heap,ref.size(),8192+3*sizeof(void*)));
    REQUIRE(io(true,0,part) && !io(true,P,part));
    ram.clear(heap); REQUIRE(heap.live==0);
    puts("PASS 20000 operations, source isolation, metadata bounds, short I/O, failed reads, OOM, cap and teardown");
}