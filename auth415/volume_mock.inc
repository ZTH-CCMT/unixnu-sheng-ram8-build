// Host-only IOKit and process stubs.
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <cstddef>
#define CHECK(expr) do { if(!(expr)) {std::printf("FAILED line %d\n",__LINE__); return 1;} } while(0)
using proc_t=const char *;
static proc_t current_name=nullptr;
static proc_t current_proc(){return current_name;}
static int proc_pid(proc_t p){return std::strcmp(p,"kernel")!=0;}
static const char* proc_best_name(proc_t p){return p;}
struct OSObject {virtual ~OSObject()=default;void release(){}};
struct OSString:OSObject {
 const char *s;
 OSString(const char *v):s(v){}
 const char* getCStringNoCopy()const{return s;}
 static OSString* withCString(const char *s){static char storage[80]; std::snprintf(storage,sizeof(storage),"%s",s);return withCStringNoCopy(storage);}
 static OSString* withCStringNoCopy(const char *s){static OSString v(s);v.s=s;return &v;}
};
struct OSNumber:OSObject {
 unsigned long long v;
 static OSNumber* withNumber(unsigned long long n,int){static OSNumber o;o.v=n;return &o;}
};
struct OSArray:OSObject {
 OSString* label=nullptr;
 static OSArray* withCapacity(int){static OSArray v;return &v;}
 bool setObject(OSString *v){ label=v;return true;}
};
#define OSSafeReleaseNULL(v) do {if(v) v->release();v=nullptr;}while(0)
#define OSDynamicCast(k,v) dynamic_cast<k*>(v)
static OSString dataId("10000000-0000-4000-8000-000000000001"),groupId("20000000-0000-4000-8000-000000000002");
struct IORegistryEntry:OSObject {
 const char* name;
 bool group=false;
 explicit IORegistryEntry(const char *n):name(n){}
 bool metaCast(const char*type){return !strcmp(type,"AppleAPFSVolume");}
 OSObject* copyProperty(const char *key){
   if (!strcmp(key,"VolGroupUUID")) return group?&groupId:nullptr;
   return !strcmp(key,"UUID")?&dataId:nullptr;
 }
};
static IORegistryEntry dataVolume("disk2s1"),systemVolume("disk1s1"),other("disk9s9");
static IORegistryEntry* native_rosv_find_volume_by_bsd(const char *name){return !strcmp(name,dataVolume.name)?&dataVolume:nullptr;}
static bool native_rosv_entry_matches_bsd(IORegistryEntry *entry,const char *name){return !strcmp(name,entry->name);}
static bool native_rosv_entry_is_system_phys_store(IORegistryEntry*){return false;}
static bool havePair=true;
static bool native_union_get_paired_bsd_names(char *a, size_t la,char *b,size_t lb){
 if(!havePair)return false;
 std::snprintf(a,la,"%s",systemVolume.name);std::snprintf(b,lb,"%s",dataVolume.name);return true;
}
