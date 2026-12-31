// Portable sheng paired disk regression. No device or raw disk is opened.
#include "PairPersistent.h"
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <vector>
#include <map>
#include <algorithm>
#include <random>
#include <cstring>
#define CHECK(c) do { if (!(c)) {fprintf(stderr,"FAIL at %d: %s\n",__LINE__,#c);std::exit(1);} } while(0)
using U=uint64_t;
using Bytes=std::vector<uint8_t>;
constexpr U P=4096, N=pair102::Pages, G=pair102::GiBPages;
struct Base {
    U bytes=32*P;
    bool fail=false;
    unsigned reads=0;
    bool readPages(U k,uint32_t n,uint8_t *p) {
        CHECK(k+n<=bytes/P && n);
        ++reads;
        if (fail) return false;
        for (unsigned i=0;i<n;i++) memset(p+P*i,int(k+i+22),P);
        return true;
    }
};
struct Buffer {
    Bytes b;
    bool shortIO=false;
    U read(U off,void *p,U n) {
        CHECK(n && off+n<=b.size());memcpy(p,b.data()+off,n);return n-shortIO;
    }
    U copy(U off,const void *p,U n) {
        CHECK(n && off+n<=b.size());memcpy(b.data()+off,p,n);return n-shortIO;
    }
};
struct Medium {
    std::map<U,Bytes> media;
    U reads=0,writes=0,syncs=0,failRead=0,failWrite=0,failSync=0;
    bool sequential=false;
    U run=0;
    bool read(U at,uint32_t n,void *p) {
        CHECK(n && at+n<=persist::windowBlocks(N));
        if (++reads==failRead) return false;
        for (U i=0;i<n;i++) {
            uint8_t *q=static_cast<uint8_t *>(p)+i*P;
            auto it=media.find(at+i);
            if (it!=media.end()) memcpy(q,it->second.data(),P);
            else memset(q,0,P);
        }
        return true;
    }
    bool write(U at,uint32_t n,const void *p) {
        CHECK(n && at+n<=persist::windowBlocks(N));
        if (++writes==failWrite) return false;
        auto q=static_cast<const uint8_t *>(p);
        // Count real calls through the driver without retaining a GiB in CI.
        if (sequential && at>=persist::pageBlock(N,0)) {
            CHECK(at==persist::pageBlock(N,run) && q[0]==0xb2 && q[P*n-1]==0xb2);
            run+=n;
            return true;
        }
        for (U i=0;i<n;i++) media[at+i]=Bytes(q+i*P,q+(i+1)*P);
        return true;
    }
    bool sync() { return ++syncs!=failSync; }
};
struct Test {
    Base base;
    Bytes packed=Bytes(2*P);
    LabExtent spans[1]={{5,7,0}};
    PairedSeed<Base> seed{base};
    uint8_t id[32]={41};
    uint8_t allow[4]={0xf7,255,255,255}; // immutable page 3
    Bytes bits=Bytes(persist::bitmapBlocks(N)*P),head=Bytes(P),stage=Bytes(32*P);
    PairPersistent disk;
    Medium store;
    U done=0;
    Test() {
        memset(packed.data()+P,37,P);
        seed.bytes=N*P;seed.n=1;seed.basePages=32;seed.packed=packed.data();seed.runs=spans;
    }
    bool boot(bool init=false) {
        disk=PairPersistent{};
        std::fill(bits.begin(),bits.end(),0xad);
        return disk.attach(store,N,32,allow,4,id,bits.data(),head.data(),init);
    }
    bool io(bool w,U at,Buffer &buf) {
        return disk.transfer(store,seed,buf,allow,4,w,at,buf.b.size(),stage.data(),32,done);
    }
};
int main(int argc,char **) {
    const U first=1234567,last=first+320*G-1,root=17603493888ULL,win=persist::windowBlocks(N);
    U pos=0;
    CHECK(pair102::window(first,last,root,G,win,pos) && pos==first+24*G);
    CHECK(pos>first+root/P && pos+win<=last+1-G-persist::windowBlocks(210*G));
    CHECK(!pair102::window(first,last-1,root,G,win,pos));
    CHECK(!pair102::window(first,last,root,0,win,pos));
    CHECK(!pair102::window(first,last,24*G*P,G,win,pos));
    CHECK(!pair102::window(first,last,root,G,win+1,pos));
    CHECK(!pair102::window(first,~U(0),root,G,win,pos));
    puts("PASS dedicated window, root, legacy and log exclusion, bad geometry");
    // Synthetic policy with a deferred run ending at page 2, followed by
    // live System page 3. A reused page must stay readable after restart.
    {
        Test reclaimed;
        CHECK(reclaimed.boot(true));
        Buffer input{Bytes(2*P,0xa5)},output{Bytes(2*P)};
        CHECK(reclaimed.io(true,P,input) && reclaimed.done==2*P);
        CHECK(reclaimed.disk.sync(reclaimed.store) && reclaimed.boot());
        CHECK(reclaimed.io(false,P,output) && output.b==input.b);
        U writes=reclaimed.store.writes;
        CHECK(!reclaimed.io(true,2*P,input) && !reclaimed.done &&
              !strcmp(reclaimed.disk.reason,"protected") && reclaimed.store.writes==writes);
        CHECK(reclaimed.boot() && reclaimed.io(false,P,output) && output.b==input.b);
        puts("PASS reused pages 1-2 and protected neighbor across restart");
    }
    Test t;
    CHECK(!t.boot() && !t.store.writes);
    CHECK(t.boot(true) && t.disk.fresh && !t.disk.ov.present);
    U count=t.store.writes;
    CHECK(t.boot(true) && !t.disk.fresh && t.store.writes==count);
    ++t.id[0];CHECK(!t.boot(true) && t.store.writes==count);--t.id[0];
    t.store.media[0][60]^=1;CHECK(!t.boot(true) && t.store.writes==count);t.store.media[0][60]^=1;
    t.store.media[1][0]|=8;CHECK(!t.boot() && t.store.writes==count);t.store.media[1][0]=0;
    CHECK(t.boot());
    Buffer half{Bytes(512,76)},two{Bytes(1024,8)},one{Bytes(P,0)};
    CHECK(!t.io(true,3*P-512,two) && t.done==0 && t.store.writes==count);
    CHECK(!t.io(true,N*P-512,two) && !t.done && t.store.writes==count);
    t.base.fail=true;CHECK(!t.io(true,2*P+512,half) && !t.done && t.store.writes==count);
    t.base.fail=false;
    for (U k : {2ULL,5ULL,6ULL,100ULL,N-1ULL}) {
        CHECK(t.io(true,k*P+512,half) && t.done==512);
        CHECK(t.disk.sync(t.store) && t.boot());
        CHECK(t.io(false,k*P,one) && t.done==P);
        for (U i=0;i<P;i++) CHECK(one.b[i]==(i>=512 && i<1024 ? 76 : (k==2?24:k==6?37:0)));
    }
    CHECK(t.io(true,6*P+1024,half) && t.boot(true) && !t.disk.fresh);
    CHECK(t.io(false,6*P,one) && one.b[512]==76 && one.b[1024]==76 && one.b[2048]==37);
    t.store.failRead=t.store.reads+1;
    CHECK(!t.io(false,6*P,one) && !t.done && !strcmp(t.disk.reason,"store-read"));
    one.shortIO=true;count=t.store.writes;
    CHECK(!t.io(true,8*P,one) && t.store.writes==count && !t.done);
    CHECK(!t.io(false,8*P,one) && !t.done);
    one.shortIO=false;
    puts("PASS blank, resume, wrong seed, corrupt metadata, partial write, zero, inherited and last pages");
    for (unsigned f=1;f<=2;f++) {
        Test v;v.store.failWrite=f;CHECK(!v.boot(true));CHECK(!v.boot());
        Test q;q.store.failSync=f;CHECK(!q.boot(true));
        Test r;r.store.failRead=f;CHECK(!r.boot(true) && !r.store.writes);
        Test u;CHECK(u.boot(true));u.store.failWrite=u.store.writes+f;
        CHECK(!u.io(true,8*P,one) && !u.done && u.disk.failed);
        CHECK(!u.io(false,8*P,one) && !u.disk.sync(u.store));
        CHECK(u.boot() && !u.disk.ov.has(8));
        CHECK(u.io(false,8*P,one) && one.b[0]==30);
    }
    Test bad;bad.store.media[1]=Bytes(P,2);CHECK(!bad.boot(true) && !bad.store.writes);
    t.store.failSync=t.store.syncs+1;CHECK(!t.disk.sync(t.store) && !t.io(true,0,one));
    CHECK(t.boot());
    puts("PASS data, bitmap, header, flush and read failures, no false success");
    std::mt19937 rand(102);
    constexpr U span=2048*P,offset=32000*P;
    Bytes ref(span);
    for(unsigned i=0;i<20000;++i) {
        U at=(rand()%(span/512))*512;
        U n=std::min<U>((1+rand()%300)*512,span-at);
        Buffer b{Bytes(n,uint8_t(rand()))};
        if ((rand()&1)!=0) {
            CHECK(t.io(true,offset+at,b) && t.done==n);
            memcpy(ref.data()+at,b.b.data(),n);
        } else {
            CHECK(t.io(false,offset+at,b) && t.done==n && !memcmp(ref.data()+at,b.b.data(),n));
        }
        if (i%500==499) CHECK(t.disk.sync(t.store) && t.boot());
    }
    Buffer all{Bytes(span)};
    if (argc>1) ref[0]^=1;
    CHECK(t.io(false,offset,all) && all.b==ref);
    puts("PASS 20000 operations across bitmap boundaries, 40 reopens, full comparison");
    Test bulk;CHECK(bulk.boot(true));bulk.store.sequential=true;
    bulk.store.run=1024;Buffer big{Bytes(32*P,0xb2)};
    for(unsigned i=0;i<8192;++i) CHECK(bulk.io(true,bulk.store.run*P,big) && bulk.done==big.b.size());
    CHECK(bulk.store.run==1024+G && bulk.disk.sync(bulk.store));
    CHECK(bulk.boot() && bulk.disk.ov.present==G && bulk.bits.size()==2621440);
    puts("PASS 1 GiB sequential writes counted and bitmap reopened with 262144 pages");
}
