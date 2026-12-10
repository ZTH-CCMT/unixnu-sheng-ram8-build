#define NATIVE_GPU_TRACE_OPTIONAL
#include "NativeGpuTrace.h"
/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoSubmitDiagnostic.h"
#include "AdrenoPM4.h"
#include <IOKit/IOLib.h>

extern "C" {
extern volatile uint32_t native_adreno_wptr_fence[4];
// Per-ring handoff, plus a copy matched by fence when recovery first acts.
// Time, saved/latest fence, saved/latest SW WPTR, pending, status, HW RPTR/WPTR, valid mask, GMU write exhaustion.
volatile uint64_t native_adreno_wptr_handoff[3][11];
// Fence, time, SMMU invalidation status, ring kick status.
volatile uint64_t native_adreno_stall_actions[4];
}

template<size_t Count>
static void publishWptrSample(volatile uint64_t (&record)[Count],const uint64_t (&values)[Count])
{
    __atomic_store_n(&record[0],0,__ATOMIC_RELAXED);
    for(size_t i=1;i<Count;++i)__atomic_store_n(&record[i],values[i],__ATOMIC_RELAXED);
    __atomic_store_n(&record[0],values[0],__ATOMIC_RELEASE);
}

/* CP_INDIRECT_BUFFER is opcode 0x3f with a 3-word payload: 64-bit GPU address
 * and IB_SIZE in dwords (bits 0..19), exactly as the pinned adreno_pm4.xml
 * domain states and Linux msm_gem_submit.c converts the userspace byte size. */
enum : uint32_t {SubmitIndirectBuffer=0x3f,SubmitIbWords=3,
    SubmitMaxBuffers=(uint32_t)NativeAdrenoSubmitMaxBuffers,SubmitMaxIbBytes=0xfffffu*4u,
    SubmitAuditBytes=256u*1024u};   /* IB bytes the write-combine audit compares per submission */
extern "C" {volatile uint32_t native_adreno_coherence[8];}
/* IBs per submission: [0] submissions, [1] IBs, [2] the most in one, [3] submissions with more than 16 (one frame was several before). */
extern "C" {volatile uint32_t native_adreno_submit_ibs[4];}
/* The submission attempt (1-based native_adreno_submit_ibs[0]) where the
 * write-combine audit found a dirty IB line or failed. Zero means never. */
extern "C" {volatile uint32_t native_adreno_wc_distrusted;}
/* The write-combine audit before each submission while trusted: [0] submissions audited, [1] IB lines compared, [2] dirty lines,
 * [3] stale clean lines, [4] the last audit failure (any failure also ends the trust), [5] pages found back at the default attribute
 * and write-combined again. */
extern "C" {volatile uint32_t native_adreno_wc_audit[6];}
extern "C" boolean_t PE_parse_boot_argn(const char *,void *,int);
/* The line audits before a submission (the write-combined IBs of the first 16, the synchronized driver buffers of the first 8 and of
 * every 1024th) are diagnostics: they detect a CPU cache that holds a line the GPU should have seen, and on one they switch to
 * maintaining every such buffer. They found none in int-141, i566, run67 or run68 (dirty=0 every time); the pool BOs have no
 * cacheable alias for them to compare at all, and the write-combine re-assertion, which corrects a page that went back to the default
 * attribute, still runs at every submission. In run68 the 8 audits of the synchronized buffers took 11.9 of the 12.1 ms the phase
 * spent over the session (1.5 ms each, under the driver's lock), and every 1024th submission paid one more. `gpu-audit=1` runs them
 * again as before; this word is 0 (off), 1 (on) or ~0 before the boot argument is read. */
extern "C" {volatile uint32_t native_adreno_audit_mode=~0u;}
static bool auditsWanted()
{
    if(native_adreno_audit_mode==~0u) {
        uint32_t on=0;PE_parse_boot_argn("gpu-audit",&on,sizeof on);
        native_adreno_audit_mode=on?1:0;
    }
    return native_adreno_audit_mode!=0;
}
/* Fence waits: [0] calls, [1] timeouts, [2] the fence of the last timed-out wait, [3] the fence value the GPU had written then, [4] the newest fence handed out,
 * [5] the newest completed, [6] waits for a fence no job holds (observeFence path), [7] the last fence refused as never submitted. */
extern "C" {volatile uint32_t native_adreno_fence_wait[8];}
extern "C" {volatile uint32_t native_adreno_stall_capture_status;}
/* The CP's state once a fence stopped advancing (NativeAdrenoRing::stallState): [0] the fence, [1] the timed-out waits of it so far, then
 * the ring's words. Taken at the 10th and again at the 1000th timed-out wait of the fence that is the next to complete. native_adreno_stall_mem
 * holds, from the same moment, the SMMU context's FSR, FAR (lo, hi) and FSYNR0, then for the BR IB1, the BV IB1 and the BV IB2 17 words: the
 * dword index in the IB where the 16 words that follow start (the IB1s are found from the ring packet before each read pointer, so the index
 * counts from the IB's start; for the BV IB2 only the fetch address is known and the index is 0xffff0000 + words before it), then the words.
 * The last 4: the map handle that was next when the stalled job was submitted, then the handles of the mappings under the BR IB1, the BV IB1
 * and the BV IB2 (0: unmapped). A handle at or above the first was mapped after the submission: its memory was freed and reused under the GPU. */
extern "C" {volatile uint32_t native_adreno_stall[2+NativeAdrenoRingStallWords];volatile uint32_t native_adreno_stall_mem[4+3*17+4];}
/* Which ring that snapshot is about, taken with it. The registers of native_adreno_stall are those of the ring the CP runs, and the
 * fence it names is the one after the waited ring's last written fence, which with two rings can be a fence of the other ring or one
 * already retired: [0] the fence the snapshot names, [1] the fence the timed-out wait was for, [2] that fence's ring (0 high, 1 low),
 * [3] the ring the CP runs, [4] a ring switch in flight, [5] jobs the CP has not finished on ring 0 and [6] on ring 1, [7] whether [0]
 * has a job (bit 0), that job's ring << 8 and its priority + 1 << 16, [8] us since the waited fence's job was submitted (0: no job or
 * no clock), [9] us the snapshot's fence had been pending. A waited fence on a ring the CP does not run, with the other ring busy or
 * idle, is a job waiting for the switch, not a CP that stopped. */
extern "C" {volatile uint32_t native_adreno_stall_ring[10];}
extern "C" {volatile uint32_t native_adreno_switch_timeout[2][30];volatile uint32_t native_adreno_switch_timeouts;}
/* A slot is written once, then release-published. Later switches, recovery and
 * the circular event log must not overwrite the failure that triggered reset. */
static uint32_t switch_timeout_detail[2][NativeAdrenoSwitchTimeoutWords];
static uint32_t switch_timeout_ready;
extern "C" bool native_adreno_switch_timeout_copy(uint32_t index,uint32_t *out,size_t words)
{
    if(!out || words<NativeAdrenoSwitchTimeoutWords || index>=2 ||
        index>=__atomic_load_n(&switch_timeout_ready,__ATOMIC_ACQUIRE))return false;
    for(size_t i=0;i<NativeAdrenoSwitchTimeoutWords;++i)out[i]=switch_timeout_detail[index][i];
    return true;
}
/* V5.3 separate schema: no expansion or reinterpretation of the old 44 words. */
static NativeAdrenoSwitchEvidence switch_evidence[NativeAdrenoSwitchEvidenceSlots];
static uint32_t switch_evidence_ready;
extern "C" uint32_t native_adreno_switch_evidence_copy(uint32_t index,uint32_t *out,size_t capacity_words)
{
    if(!out || capacity_words<NativeAdrenoSwitchEvidenceWords || index>=NativeAdrenoSwitchEvidenceSlots ||
        index>=__atomic_load_n(&switch_evidence_ready,__ATOMIC_ACQUIRE))return 0;
    /* Byte copy avoids type-punning between the C schema and a uint32_t array. */
    const unsigned char *src=reinterpret_cast<const unsigned char *>(&switch_evidence[index]);
    unsigned char *dst=reinterpret_cast<unsigned char *>(out);
    for(size_t i=0;i<sizeof(NativeAdrenoSwitchEvidence);++i)dst[i]=src[i];
    return NativeAdrenoSwitchEvidenceWords;
}
extern "C" {volatile uint32_t native_adreno_preempt_nudges;}
/* 16 words of the IB at start, from 12 dwords before the dword the thread has reached (size minus what remains). */
static void peekIb(const NativeAdrenoVm *vm,uint64_t start,uint32_t size,uint32_t remaining,volatile uint32_t *slot)
{
    uint32_t words[16]={};
    const uint32_t reached=remaining<=size?size-remaining:0,first=reached>12?reached-12:0;
    if(vm->peekWordsUncached(start+4ull*first,words,16))for(unsigned i=0;i<16;++i)words[i]=0xdeadbeef;
    slot[0]=first;
    for(unsigned i=0;i<16;++i)slot[1+i]=words[i];
}
/* 16 words around a fetch address whose IB start is unknown: from 12 words before it, or nearer when that crosses into no buffer. */
static void peekFetch(const NativeAdrenoVm *vm,uint64_t fetch,volatile uint32_t *slot)
{
    uint32_t words[16]={},before=12;
    while(before && vm->peekWordsUncached(fetch-4*before,words,16))before-=4;
    if(!before && vm->peekWordsUncached(fetch,words,16))for(unsigned i=0;i<16;++i)words[i]=0xdeadbeef;
    slot[0]=0xffff0000u+before;
    for(unsigned i=0;i<16;++i)slot[1+i]=words[i];
}
enum : uint32_t {StallInitial=0, StallKicked=1, StallDrained=3, StallDrainFailed=4};
/* Where the stalled job's command buffers name the IB2 the thread stopped in: every IB1 of the job (the CP_INDIRECT_BUFFER packets
 * of its ring words) is read for a CP_INDIRECT_BUFFER whose low address word is the IB2 base register's. [0] how many were found,
 * [1] the IB1's place in the job, [2..3] its address, [4] the packet's dword offset in it, [5..10] the packet's four words and the
 * two before it, [11] IB1s read, [12] dwords read, [13] IB1s that could not be read. Nothing found with every IB1 read means the
 * address did not come from the job's commands. */
extern "C" {volatile uint32_t native_adreno_stall_find[14];}
/* The number of the hang the snapshot was taken at, 0 for one of an ordinary stall. A hang's snapshot stays until the next hang:
 * the stalls after it are short ones that end by themselves, and a hang the hang check finds has no waiter that would take one. */
extern "C" {volatile uint32_t native_adreno_stall_hang;}
static bool indirectBuffer(uint32_t header) {return (header>>28)==7u && ((header>>16)&0x7fu)==0x3fu && (header&0x3fffu)==3;}
static void findIb2(const NativeAdrenoVm *vm,const uint32_t *ring_words,size_t ring_count,uint32_t ib2_low)
{
    uint32_t out[14]={};
    static uint32_t chunk[1024];
    uint32_t index=0;
    for(size_t i=0;i+3<ring_count && index<256;++i) {
        if(!indirectBuffer(ring_words[i]))continue;
        const uint64_t ib1=(uint64_t)ring_words[i+2]<<32|ring_words[i+1];
        const uint32_t dwords=ring_words[i+3]&0xfffffu;
        i+=3;++out[11];
        uint32_t carry[2]={};
        for(uint32_t at=0;at<dwords;at+=1024) {
            const uint32_t take=dwords-at<1024?dwords-at:1024;
            if(vm->peekWordsUncached(ib1+4ull*at,chunk,take)) {++out[13];break;}
            out[12]+=take;
            for(uint32_t k=0;k+3<take;++k) {
                if(!indirectBuffer(chunk[k]) || chunk[k+1]!=ib2_low)continue;
                if(!out[0]) {
                    out[1]=index;out[2]=(uint32_t)ib1;out[3]=(uint32_t)(ib1>>32);out[4]=at+k;
                    out[5]=k>=2?chunk[k-2]:carry[0];out[6]=k>=1?chunk[k-1]:carry[1];
                    for(unsigned w=0;w<4;++w)out[7+w]=chunk[k+w];
                }
                ++out[0];
            }
            carry[0]=chunk[take>=2?take-2:0];carry[1]=chunk[take-1];
        }
        ++index;
    }
    for(unsigned i=0;i<14;++i)native_adreno_stall_find[i]=out[i];
}
/* Where the stalled job's commands hold the faulting address: every IB1 of the job and every IB2 those name (up to 512) are read for
 * dwords equal to the fault's low address word. [0] matches, [1] of those followed by a 0 word (a 64-bit address with no upper word),
 * [2] level of the first match (1 IB1, 2 IB2), [3..4] that IB's address low/high, [5] the match's dword offset in it, [6..15] the eight
 * words before it, the match and the word after. [16] the nearest dword below the fault within 1 MiB followed by a 0 word (a base the
 * faulting fetch could have offset from), [17] its distance, [18] its level, [19..20] its IB, [21] its offset, [22..29] the six words
 * before it, it and the word after. [30] IBs read, [31] dwords read. The fault low word is searched only when its upper word is 0. */
extern "C" {volatile uint32_t native_adreno_stall_fault[32];}
static void findFault(const NativeAdrenoVm *vm,const uint32_t *ring_words,size_t ring_count,uint32_t far_low)
{
    uint32_t out[32]={};
    static uint32_t chunk[1024];
    static uint64_t ib2s[512];static uint32_t ib2_size[512];
    uint32_t ib2_count=0,best=0xffffffffu;
    auto scan=[&](uint64_t ib,uint32_t dwords,uint32_t level) {
        ++out[30];
        for(uint32_t at=0;at<dwords;at+=1024) {
            const uint32_t take=dwords-at<1024?dwords-at:1024;
            if(vm->peekWordsUncached(ib+4ull*at,chunk,take))return;
            out[31]+=take;
            for(uint32_t k=0;k<take;++k) {
                const uint32_t w=chunk[k],next=k+1<take?chunk[k+1]:1;
                if(level==1 && k+3<take && indirectBuffer(w) && ib2_count<512 && chunk[k+2]) {
                    ib2s[ib2_count]=(uint64_t)chunk[k+2]<<32|chunk[k+1];ib2_size[ib2_count++]=chunk[k+3]&0xfffffu;
                }
                if(w==far_low) {
                    if(!out[0]) {
                        out[2]=level;out[3]=(uint32_t)ib;out[4]=(uint32_t)(ib>>32);out[5]=at+k;
                        for(unsigned i=0;i<10;++i) {const int x=(int)k-8+(int)i;out[6+i]=x>=0 && x<(int)take?chunk[x]:0xdeadbeef;}
                    }
                    ++out[0];if(!next)++out[1];
                }
                if(w<far_low && far_low-w<=(1u<<20) && !next && far_low-w<best) {
                    best=far_low-w;out[16]=w;out[17]=best;out[18]=level;out[19]=(uint32_t)ib;out[20]=(uint32_t)(ib>>32);out[21]=at+k;
                    for(unsigned i=0;i<8;++i) {const int x=(int)k-6+(int)i;out[22+i]=x>=0 && x<(int)take?chunk[x]:0xdeadbeef;}
                }
            }
        }
    };
    for(size_t i=0;i+3<ring_count;++i) {
        if(!indirectBuffer(ring_words[i]))continue;
        scan((uint64_t)ring_words[i+2]<<32|ring_words[i+1],ring_words[i+3]&0xfffffu,1);
        i+=3;
    }
    for(uint32_t i=0;i<ib2_count;++i)scan(ib2s[i],ib2_size[i],2);
    for(unsigned i=0;i<32;++i)native_adreno_stall_fault[i]=out[i];
}
/* How long fences stayed pending from their first timed-out wait to their last: [i] under 1 << i ms for i < 7, [7] 64 ms or more. */
extern "C" {volatile uint32_t native_adreno_fence_pending[8];}
/* What the stall handler tried: [0] attempts, [1] the fence of the last attempt, [2] attempts after which that fence completed, [3] the
 * timed-out waits that fence had seen when it did. */
/* [4] bus drain attempts, [5]/[6] client/arbiter halt acknowledge, [7] last drain fence, [9..11] ended by stage,
 * [12] longest stall in timeouts, [13] last wait timeout in us, [14] last drain IOReturn. */
extern "C" {volatile uint32_t native_adreno_unstick[15];}
// Resume requests during VM close after all tracked jobs have retired.
extern "C" {volatile uint32_t native_adreno_vm_tail_resume[NativeAdrenoPreemptRingCount];}
/* The IBs of the last submissions: [slot] fence, iova low/high, bytes, then the first 28 dwords of the first IB. The words are a
 * diagnostic (diag=1, zero otherwise) and are read through NativeAdrenoVm::headWords: the board's uncached reader makes and removes
 * a kernel mapping for every word, 28 pairs a submission under the driver's lock. */
extern "C" {volatile uint32_t native_adreno_ib_log[4][4+28];volatile uint32_t native_adreno_ib_log_count;}
/* Where an accepted submission's time under the driver's lock goes (us, summed; the clock is the caller's): [0] submissions timed,
 * [1] validation, retiring finished jobs and holding the buffers, [2] the write-combine re-assertion and the audits, [3] the pass
 * over the mappings with its cache maintenance (and every 64th time the coherence sample), [4] the submission log, [5] the table
 * switch, the ring and the job record, [6] all of it. A wait_fence before the submission is not in it. */
extern "C" {volatile uint64_t native_adreno_submit_us[8];}
extern "C" volatile uint32_t native_adreno_table_switches[8];
/* Where the last recover() stopped: [0] the step (1 fence read, 2 restart hook, 3 table write, 4 nop encode, 5 replay vm, 6 replay submit), [1] the IOReturn or value there, [2] fence, [3] last submitted. */
extern "C" {volatile uint32_t native_adreno_recover_trace[4];}
/* The newest retired jobs in the diagnostic timeline: [0] fence | indirect buffers << 32 | ring status << 58, [1] submit
 * time (us), [2] the CP's always-on counter before the job's buffers, [3] after them (19.2 MHz ticks; 0 when not stamped), [4] GPU level at submit |
 * the submitting pid << 32, [5] when the driver saw the job retired (us, the submission clock), [6] ring | (priority + 1) << 4 | GPU role << 8 |
 * ring the CP ran at submit << 16 | switch in flight << 20 | restarts that replayed it << 24, [7] when it was last replayed (us, 0 never). */
/* diag=1, set by the service before any client attaches: the driver's diagnostics (the jobs' timeline, the CP stamps) run only then. */
extern "C" {volatile uint32_t native_adreno_diag;}
using JobTimelineRow=uint64_t[8];
static constexpr size_t JobTimelineCapacity=16384;
static IOLock *timeline_lock;
static JobTimelineRow *timeline_rows;
static uint64_t timeline_total,timeline_generation;
static unsigned timeline_users;

static bool retainJobTimeline()
{
    IOLock *lock=__atomic_load_n(&timeline_lock,__ATOMIC_ACQUIRE);
    if(!lock) {
        IOLock *candidate=IOLockAlloc();
        if(!candidate)return false;
        if(__atomic_compare_exchange_n(&timeline_lock,&lock,candidate,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
            lock=candidate;
        else
            IOLockFree(candidate);
    }
    IOLockLock(lock);
    if(!timeline_rows) {
        timeline_rows=static_cast<JobTimelineRow *>(IOMallocZero(sizeof(JobTimelineRow)*JobTimelineCapacity));
        if(timeline_rows)++timeline_generation;
    }
    const bool available=timeline_rows!=nullptr;
    if(available)++timeline_users;
    IOLockUnlock(lock);
    return available;
}
static void releaseJobTimeline()
{
    IOLock *lock=__atomic_load_n(&timeline_lock,__ATOMIC_RELAXED);
    JobTimelineRow *released=nullptr;
    IOLockLock(lock);
    if(!--timeline_users) {
        released=timeline_rows;
        timeline_rows=nullptr;
        timeline_total=0;
    }
    IOLockUnlock(lock);
    if(released)IOFree(released,sizeof(JobTimelineRow)*JobTimelineCapacity);
}
static void appendJobTimeline(const JobTimelineRow &row)
{
    IOLock *lock=__atomic_load_n(&timeline_lock,__ATOMIC_RELAXED);
    IOLockLock(lock);
    __builtin_memcpy(timeline_rows[timeline_total%JobTimelineCapacity],row,sizeof(row));
    ++timeline_total;
    IOLockUnlock(lock);
}
extern "C" bool native_adreno_timeline_range(uint64_t *generation,uint64_t *first,uint64_t *end)
{
    IOLock *lock=__atomic_load_n(&timeline_lock,__ATOMIC_ACQUIRE);
    if(!lock)return false;
    IOLockLock(lock);
    const bool available=timeline_rows!=nullptr;
    if(available) {
        if(generation)*generation=timeline_generation;
        if(first)*first=timeline_total>JobTimelineCapacity?timeline_total-JobTimelineCapacity:0;
        if(end)*end=timeline_total;
    }
    IOLockUnlock(lock);
    return available;
}
extern "C" bool native_adreno_timeline_copy(uint64_t generation,uint64_t index,uint64_t out[8])
{
    IOLock *lock=__atomic_load_n(&timeline_lock,__ATOMIC_ACQUIRE);
    if(!lock || !out)return false;
    IOLockLock(lock);
    const bool available=timeline_rows && generation==timeline_generation &&
        index<timeline_total && timeline_total-index<=JobTimelineCapacity;
    if(available)__builtin_memcpy(out,timeline_rows[index%JobTimelineCapacity],sizeof(JobTimelineRow));
    IOLockUnlock(lock);
    return available;
}
/* The stall handler's actions (the newest 32): [0] time (us), [1] fence, [2] event (1 write pointer given again and translations dropped, 3 bus drain,
 * 4 snapshot, 0 the stall ended) | timed-out waits << 8, [3] time the fence had been pending (us), [4] read and write pointer before | after << 32 for
 * events 1 and 3, [5] client queue, [6] the job's first buffer handle | its buffer count << 48, [7] the sequence number. */
extern "C" {volatile uint64_t native_adreno_stall_log[32][8];volatile uint32_t native_adreno_stall_log_count;}
/* Companion rows retain the full hardware/software pointers. The legacy
 * packed 16-bit columns stay in their original locations for existing readers. */
static uint64_t stall_pointer_sequence[32];
static uint32_t stall_pointer_log[32][6];   // fence, event, before RPTR/WPTR, after RPTR/WPTR
static void recordStallPointers(uint32_t index,uint32_t fence,uint32_t event,
    uint32_t before_r,uint32_t before_w,uint32_t after_r,uint32_t after_w)
{
    const uint32_t slot=index&31;
    const uint32_t values[]={fence,event,before_r,before_w,after_r,after_w};
    __atomic_store_n(&stall_pointer_sequence[slot],UINT64_C(0),__ATOMIC_SEQ_CST);
    for(unsigned i=0;i<6;++i)__atomic_store_n(&stall_pointer_log[slot][i],values[i],__ATOMIC_SEQ_CST);
    __atomic_store_n(&stall_pointer_sequence[slot],uint64_t(index)+1,__ATOMIC_SEQ_CST);
}
extern "C" bool native_adreno_stall_pointers_copy(uint32_t index,uint32_t out[6])
{
    if(!out)return false;
    const uint32_t slot=index&31;
    const uint64_t expected=uint64_t(index)+1;
    if(__atomic_load_n(&stall_pointer_sequence[slot],__ATOMIC_SEQ_CST)!=expected)return false;
    uint32_t sample[6];
    for(unsigned i=0;i<6;++i)sample[i]=__atomic_load_n(&stall_pointer_log[slot][i],__ATOMIC_SEQ_CST);
    if(__atomic_load_n(&stall_pointer_sequence[slot],__ATOMIC_SEQ_CST)!=expected)return false;
    for(unsigned i=0;i<6;++i)out[i]=sample[i];
    return true;
}
static uint64_t packLegacyStallPointers(uint32_t before_r,uint32_t before_w,uint32_t after_r,uint32_t after_w)
{
    return uint64_t(before_r&0xffff)|uint64_t(before_w&0xffff)<<16|
        uint64_t(after_r&0xffff)<<32|uint64_t(after_w&0xffff)<<48;
}
extern "C" volatile uint32_t native_gpu_dcvs[15] __attribute__((weak_import));
extern "C" {volatile uint32_t native_adreno_job_time[8];volatile uint64_t native_adreno_long_jobs[8][8],native_adreno_slow_jobs[16][8];
    volatile uint32_t native_adreno_stall_kick[26];}
/* Every retired job, whatever the diagnostics: the duration of a job from the CP's stamps when its ring wrote them, else from the
 * driver's clock (see native_adreno_job_time). The 8 longest since boot and the newest 16 over a 120 Hz frame name the job: its
 * process, queue, ring, priority, IBs and their size. */
void NativeAdrenoSubmit::noteJobTime(const Job &job,uint32_t stamped,uint64_t start,uint64_t end)
{
    const uint64_t now=clock_now_?clock_now_(clock_cookie_):0;
    const unsigned r=job.ring<2?job.ring:0;
    const bool newest=job.fence>ring_retired_fence_[r];
    uint64_t us=0;unsigned source=0;
    /* status 31: attached, stamps on, page big enough, acquired, slot read; the stamps count 19.2 MHz ticks. A slot whose end is not
     * after its start, or that spans more than a minute, is another fence's (64 slots) and is not used. */
    if(stamped==31 && end>start && end-start<UINT64_C(19200000)*60) {us=(end-start)*10/192;source=1;}
    else if(now && job.submit_us && now>=job.submit_us) {
        uint64_t began=job.submit_us;
        if(newest && ring_retired_us_[r]>began)began=ring_retired_us_[r];
        us=now-began;source=2;
    }
    if(now && newest) {ring_retired_fence_[r]=job.fence;ring_retired_us_[r]=now;}
    if(native_adreno_stall_kick[0]==job.fence && stall_.kick_us && now>=stall_.kick_us && !native_adreno_stall_kick[21])
        native_adreno_stall_kick[21]=(uint32_t)(now-stall_.kick_us>UINT32_MAX?UINT32_MAX:now-stall_.kick_us);
    if(!source)return;
    const uint32_t n=native_adreno_job_time[0];
    native_adreno_job_time[0]=n+1;
    if(source==1)native_adreno_job_time[1]=native_adreno_job_time[1]+1;
    if(us>8000)native_adreno_job_time[2]=native_adreno_job_time[2]+1;
    if(us>16000)native_adreno_job_time[3]=native_adreno_job_time[3]+1;
    if(us>33000)native_adreno_job_time[4]=native_adreno_job_time[4]+1;
    if(us>100000)native_adreno_job_time[5]=native_adreno_job_time[5]+1;
    if(us>native_adreno_job_time[6])native_adreno_job_time[6]=(uint32_t)(us>UINT32_MAX?UINT32_MAX:us);
    const uint64_t row[8]={(uint64_t)job.fence|(uint64_t)(job.word_count/4)<<32|(uint64_t)r<<40|(uint64_t)(uint8_t(job.priority+1)&0xff)<<44|
        (uint64_t)source<<52|(uint64_t)(job.replays<15?job.replays:15)<<56,us,job.ib_bytes,
        (uint64_t)(uint32_t)job.owner|(uint64_t)(job.role&0xff)<<32|(uint64_t)(job.level&0xffff)<<40,job.queue,job.submit_us,
        now>job.submit_us && job.submit_us?now-job.submit_us:0,n};
    unsigned slot=0;
    for(unsigned i=1;i<8;++i)if(native_adreno_long_jobs[i][1]<native_adreno_long_jobs[slot][1])slot=i;
    if(us>native_adreno_long_jobs[slot][1])for(unsigned k=0;k<8;++k)native_adreno_long_jobs[slot][k]=row[k];
    if(us>8000) {
        const uint32_t m=native_adreno_job_time[7];
        for(unsigned k=0;k<8;++k)native_adreno_slow_jobs[m&15][k]=row[k];
        native_adreno_job_time[7]=m+1;
    }
}
/* M4.8 Component C: lock-free one-shot display fence watch (GopFramebuffer <-> Adreno740). */
namespace {
struct DisplayWatch {
    void (*cb)(void *);
    void *ctx;
    uint32_t r0Target;
    uint32_t r1Target;
    uint32_t globalTarget;
    uint32_t useSurface;
    uint32_t armed;
    uint32_t seq;
    uint32_t inFlight;
    uint32_t lastSeq;
    uint32_t lastValid;
    uint32_t lastRingDone[2];
    uint32_t lastGlobalRetired;
};
DisplayWatch gDisplayWatch={};

bool displayWatchReached(uint32_t r0Target,uint32_t r1Target,uint32_t globalTarget,bool useSurface,
    const uint32_t ringDone[2],uint32_t globalRetired)
{
    if(useSurface) {
        const bool r0=(r0Target==0) || (int32_t(ringDone[0]-r0Target)>=0);
        const bool r1=(r1Target==0) || (int32_t(ringDone[1]-r1Target)>=0);
        return r0 && r1;
    }
    return int32_t(globalRetired-globalTarget)>=0;
}

void publishDisplayProgress(const uint32_t ringDone[2],uint32_t globalRetired)
{
    __atomic_fetch_add(&gDisplayWatch.lastSeq,1u,__ATOMIC_ACQ_REL);
    __atomic_store_n(&gDisplayWatch.lastRingDone[0],ringDone[0],__ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.lastRingDone[1],ringDone[1],__ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.lastGlobalRetired,globalRetired,__ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.lastValid,1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&gDisplayWatch.lastSeq,1u,__ATOMIC_RELEASE);
}

void resetDisplayProgress()
{
    __atomic_fetch_add(&gDisplayWatch.lastSeq,1u,__ATOMIC_ACQ_REL);
    __atomic_store_n(&gDisplayWatch.lastValid,0u,__ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.lastRingDone[0],0u,__ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.lastRingDone[1],0u,__ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.lastGlobalRetired,0u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&gDisplayWatch.lastSeq,1u,__ATOMIC_RELEASE);
}

void fireDisplayWatchIfClaimed()
{
    uint32_t expected=1u;
    if(!__atomic_compare_exchange_n(&gDisplayWatch.armed,&expected,0u,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
        return;
    // Dekker SEQ_CST pair with unregister: either unregister sees inFlight>0 and waits, or we see cb==nullptr.
    __atomic_fetch_add(&gDisplayWatch.inFlight,1u,__ATOMIC_SEQ_CST);
    void (*cb)(void *)=__atomic_load_n(&gDisplayWatch.cb,__ATOMIC_SEQ_CST);
    void *ctx=__atomic_load_n(&gDisplayWatch.ctx,__ATOMIC_ACQUIRE);
    if(cb)cb(ctx);
    __atomic_fetch_sub(&gDisplayWatch.inFlight,1u,__ATOMIC_RELEASE);
}
}
extern "C" void native_adreno_register_display_wake(void (*cb)(void *ctx),void *ctx)
{
    if(!cb) {
        __atomic_store_n(&gDisplayWatch.armed,0u,__ATOMIC_SEQ_CST);
        __atomic_store_n(&gDisplayWatch.cb,static_cast<void (*)(void *)>(nullptr),__ATOMIC_SEQ_CST);
        while(__atomic_load_n(&gDisplayWatch.inFlight,__ATOMIC_SEQ_CST)!=0u) {}
        __atomic_store_n(&gDisplayWatch.ctx,static_cast<void *>(nullptr),__ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&gDisplayWatch.armed,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.ctx,ctx,__ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.cb,cb,__ATOMIC_RELEASE);
}
extern "C" void native_adreno_disarm_display_watch(void)
{
    __atomic_store_n(&gDisplayWatch.armed,0u,__ATOMIC_RELEASE);
}
extern "C" void native_adreno_arm_display_watch(uint32_t r0Target,uint32_t r1Target,uint32_t globalTarget,bool useSurface)
{
    __atomic_store_n(&gDisplayWatch.armed,0u,__ATOMIC_RELEASE);
    __atomic_fetch_add(&gDisplayWatch.seq,1u,__ATOMIC_ACQ_REL);
    __atomic_store_n(&gDisplayWatch.r0Target,r0Target,__ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.r1Target,r1Target,__ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.globalTarget,globalTarget,__ATOMIC_RELAXED);
    __atomic_store_n(&gDisplayWatch.useSurface,useSurface?1u:0u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&gDisplayWatch.seq,1u,__ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.armed,1u,__ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for(unsigned attempt=0;attempt<4;++attempt) {
        const uint32_t ls1=__atomic_load_n(&gDisplayWatch.lastSeq,__ATOMIC_ACQUIRE);
        if(ls1&1u)continue;
        if(!__atomic_load_n(&gDisplayWatch.lastValid,__ATOMIC_RELAXED))break;
        const uint32_t done[2]={
            __atomic_load_n(&gDisplayWatch.lastRingDone[0],__ATOMIC_RELAXED),
            __atomic_load_n(&gDisplayWatch.lastRingDone[1],__ATOMIC_RELAXED),
        };
        const uint32_t retired=__atomic_load_n(&gDisplayWatch.lastGlobalRetired,__ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if(__atomic_load_n(&gDisplayWatch.lastSeq,__ATOMIC_ACQUIRE)!=ls1)continue;
        if(displayWatchReached(r0Target,r1Target,globalTarget,useSurface,done,retired))
            fireDisplayWatchIfClaimed();
        break;
    }
}
void NativeAdrenoSubmit::checkDisplayWatch(bool forceWake)
{
    if(!__atomic_load_n(&gDisplayWatch.cb,__ATOMIC_ACQUIRE))return;
    uint32_t submitted=0,retired=0,done[2]={0,0};
    const bool known=fenceProgress(&submitted,&retired,done);
    if(known)publishDisplayProgress(done,retired);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if(!__atomic_load_n(&gDisplayWatch.armed,__ATOMIC_ACQUIRE))return;
    if(forceWake) {
        fireDisplayWatchIfClaimed();
        return;
    }
    if(!known)return;
    const uint32_t s1=__atomic_load_n(&gDisplayWatch.seq,__ATOMIC_ACQUIRE);
    if(s1&1u)return;
    const uint32_t r0Target=__atomic_load_n(&gDisplayWatch.r0Target,__ATOMIC_RELAXED);
    const uint32_t r1Target=__atomic_load_n(&gDisplayWatch.r1Target,__ATOMIC_RELAXED);
    const uint32_t globalTarget=__atomic_load_n(&gDisplayWatch.globalTarget,__ATOMIC_RELAXED);
    const bool useSurface=__atomic_load_n(&gDisplayWatch.useSurface,__ATOMIC_RELAXED)!=0u;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if(__atomic_load_n(&gDisplayWatch.seq,__ATOMIC_ACQUIRE)!=s1)return;
    if(displayWatchReached(r0Target,r1Target,globalTarget,useSurface,done,retired))
        fireDisplayWatchIfClaimed();
}
IOReturn NativeAdrenoSubmit::poison()
{
    poisoned_=true;return kIOReturnIOError;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::find(uint32_t fence)
{
    if(fence)for(auto &job:jobs_)if(job.active && job.fence==fence)return &job;
    return nullptr;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::free()
{
    for(auto &job:jobs_)if(!job.active)return &job;
    Job **items=IONewData(Job *,jobs_.count+1);
    Job *job=items?new Job:nullptr;
    if(!job) {if(items)IODeleteData(items,Job *,jobs_.count+1);return nullptr;}
    for(size_t i=0;i<jobs_.count;++i)items[i]=jobs_.items[i];
    items[jobs_.count]=job;
    if(jobs_.items)IODeleteData(jobs_.items,Job *,jobs_.count);
    jobs_.items=items;++jobs_.count;
    return job;
}
IOReturn NativeAdrenoSubmit::attach(NativeAdrenoVm *vm,NativeAdrenoRing *ring)
{
    if(attached_ || poisoned_ || vm_ || ring_)return kIOReturnBusy;
    if(!vm || !ring || vm->poisoned() || ring->poisoned())return kIOReturnBadArgument;
    vm_=vm;ring_=ring;rings_[0]=ring;ring_count_=1;attached_=true;stats_={};table_vm_=vm;
    stall_={};
    timeline_user_=native_adreno_diag && retainJobTimeline();
    resetDisplayProgress();
    resetSurfaceGenTable();
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::setTableSwitching(unsigned mode,IOReturn (*write)(void *,uint64_t),void *cookie,
    IOReturn (*read)(void *,uint64_t *))
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(mode>2 || (mode && !write) || outstanding())return kIOReturnBadArgument;
    table_mode_=mode;write_table_=write;read_table_=read;table_cookie_=cookie;table_vm_=vm_;
    for(unsigned i=0;i<ring_count_;++i) {
        if(mode==2)ring(i)->tableInstalled(vm_->ttbr0());
        if(preemption() && ring(i)->resetExecutedTable(vm_->ttbr0()))return poison();
    }
    return kIOReturnSuccess;
}
/* Makes vm the table the GPU runs for the next submission. Mode 1: once every earlier job has finished, the CPU writes TTBR0 (the bank
 * caches translations per ASID, so the switch needs no TLB operation). Mode 2: the ring's next prologue carries the switch, which the CP
 * runs after every earlier submission. */
IOReturn NativeAdrenoSubmit::useVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock,unsigned index)
{
    if(!table_mode_)return kIOReturnSuccess;
    if(table_mode_==2) {ring(index)->useTable(vm->ttbr0());table_vm_=vm;return kIOReturnSuccess;}
    if(vm==table_vm_)return kIOReturnSuccess;
    if(!clock)return kIOReturnBadArgument;
    const IOReturn status=waitAll(clock,2000000);
    return status?status:installCpuTable(vm);
}

IOReturn NativeAdrenoSubmit::installCpuTable(NativeAdrenoVm *vm)
{
    if(write_table_(table_cookie_,vm->ttbr0()))return poison();
    native_adreno_table_switches[1]=native_adreno_table_switches[1]+1;
    table_vm_=vm;return kIOReturnSuccess;
}

IOReturn NativeAdrenoSubmit::useVmForReplay(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock,uint32_t restart_fence)
{
    if(table_mode_!=1)return useVm(vm,clock);
    if(vm==table_vm_)return kIOReturnSuccess;

    /* Recovery issues all work on ring 0 in order. restart() seeds its counter
     * at restart_fence. The job list still includes work not yet reissued. */
    NativeAdrenoRing *const target=ring(0);
    const uint32_t issued=target->lastSubmitted();
    if(issued!=restart_fence) {
        const auto state=target->observeFence(issued,clock,2000000,nullptr);
        if(state==NativeAdrenoRingFenceTimeout)return kIOReturnTimeout;
        if(state!=NativeAdrenoRingFenceComplete)return kIOReturnIOError;
    }
    return installCpuTable(vm);
}
IOReturn NativeAdrenoSubmit::checkDisplacedTable(NativeAdrenoVm *vm,bool &displaced)
{
    displaced=false;
    if(table_mode_!=2 || !preemption() || !read_table_ || table_vm_==vm)return kIOReturnSuccess;
    const uint64_t retiring=vm->ttbr0();
    for(unsigned i=0;i<ring_count_;++i) {
        NativeAdrenoRing *const r=ring(i);
        const uint64_t requested=r->table();
        if(!requested || requested==retiring || r->tablePending() || r->restorePending())return kIOReturnSuccess;
        uint64_t executed=0;
        const IOReturn status=r->executedTable(&executed);
        if(status==kIOReturnNotReady)return kIOReturnSuccess;
        if(status)return r->poisoned()?poison():status;
        if(executed!=requested)return kIOReturnSuccess;
    }
    // The restore records are rewritten from executedTable before every STOP.
    // No STOP is in flight and no queued job can bring back the retiring table.
    uint64_t hardware=0;
    const IOReturn status=read_table_(table_cookie_,&hardware);
    if(status)return status;
    displaced=hardware==ring(preempt_.loaded())->table();
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoSubmit::tryForgetVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!vm || vm==vm_)return kIOReturnBadArgument;
    if(!vm->may_have_run_)return kIOReturnSuccess;
    if(preemption() && preempt_dead_)return kIOReturnTimeout;
    IOReturn status=retireCompleted();
    if(status)return status;
    if(preemption() && (preempt_.inFlight() || preempt_dead_))return kIOReturnTimeout;

    bool pending=false;
    for(const auto &job:jobs_)if(job.active) {
        if(job.vm==vm)return kIOReturnTimeout;
        pending=true;
    }
    bool displaced=false;
    status=checkDisplacedTable(vm,displaced);
    if(status || displaced)return status;
    if(pending)return kIOReturnTimeout;
    if(!table_mode_)return kIOReturnSuccess;

    // Fence retirement can precede the CP's tail packets. Before a CPU bank
    // write, prove all ring tails are consumed and the loaded ring is idle.
    const unsigned loaded=preemption()?preempt_.loaded():0u;
    status=ring(loaded)->idle(clock,0);
    if(status)return ring(loaded)->poisoned()?poison():status;
    for(unsigned i=0;i<ring_count_;++i)if(i!=loaded) {
        NativeAdrenoRing *const inactive=ring(i);
        status=inactive->commandsConsumed();
        if(status && status!=kIOReturnTimeout)return inactive->poisoned()?poison():status;
        if(!status && !inactive->restorePending())continue;
        // The regular scheduler only sees unfinished fences. Resume this
        // tail once the loaded ring is idle, so its own tail can finish
        // before we leave it. Client close polls again outside its lock.
        if(!single_ring_after_reset_) {
            __atomic_fetch_add(&native_adreno_vm_tail_resume[i],1u,__ATOMIC_RELAXED);
            startSwitch(i,false);
        }
        return kIOReturnTimeout;
    }
    status=installCpuTable(vm_);
    if(status)return status;
    const uint64_t fallback=vm_->ttbr0();
    for(unsigned i=0;i<ring_count_;++i) {
        if(table_mode_==2)ring(i)->tableInstalled(fallback);
        if(preemption() && (ring(i)->resetExecutedTable(fallback) ||
            !NativeAdrenoPreempt::writeSmmuInfo(preempt_setup_.pages.smmu_cpu[i],fallback,uint32_t(fallback>>48),0)))
            return poison();
    }
    if(preemption() && preempt_setup_.io.barrier(preempt_setup_.io.cookie))return poison();
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoSubmit::forgetVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    const uint64_t start=timeout_us && clock && clock->now_us?clock->now_us(clock->cookie):0;
    IOReturn status=tryForgetVm(vm,clock);
    while(status==kIOReturnTimeout && clock && clock->waitForPoll(start,timeout_us))status=tryForgetVm(vm,clock);
    return status;
}
/* The two rings share one fence numbering: the fence's low bits name its ring in a table the switch fills as each ring issues
 * (FenceMap entries; a fence is 32 bits, so the table is indexed by its low bits and checked against the fence it holds). Fences of
 * the first ring alone (no preemption) go to it without a lookup. */
void NativeAdrenoSubmit::noteFence(uint32_t fence,uint8_t index)
{
    const uint32_t slot=fence&(FenceMap-1);
    fence_tag_[slot]=fence;fence_ring_[slot]=index;
}
NativeAdrenoRing *NativeAdrenoSubmit::ringOfFence(uint32_t fence) const
{
    if(!preemption())return rings_[0];
    for(const auto &job:jobs_)if(job.active && job.fence==fence)return rings_[job.ring];
    if(!fence_tag_)return nullptr;
    const uint32_t slot=fence&(FenceMap-1);
    if(fence_tag_[slot]==fence) {
        const uint8_t index=fence_ring_[slot];
        return index<ring_count_?rings_[index]:rings_[0];
    }
    /* Older than the table: the fence still names its ring by which ring issued it last (each ring's numbers rise). */
    if(fence<=rings_[0]->lastSubmitted())return rings_[0];
    return ring_count_>1?rings_[1]:rings_[0];
}
/* Preferred ring for a queue with no outstanding work. */
unsigned NativeAdrenoSubmit::ringForPriority() const
{
    if(!preemption() || single_ring_after_reset_ || preempt_dead_ || table_mode_!=2)return 0;
    const int32_t p=next_priority_;
    return p==2 || p==3 || (preempt_setup_.mode>=2 && (p==1 || p<0))?1:0;
}
const NativeAdrenoSubmit::Job *NativeAdrenoSubmit::pendingOn(unsigned index)
{
    NativeAdrenoRing *const r=ring(index);
    uint32_t done=0;
    if(!r || r->fenceValue(&done))return nullptr;
    const Job *first=nullptr;
    for(const auto &job:jobs_)
        if(job.active && job.ring==index && job.fence>done && (!first || job.fence<first->fence))first=&job;
    return first;
}
/* Switch by requested priority. Queue FIFO is preserved at submission; explicit cross-queue waits are resolved by the client.
 * IB handles describe command storage, not the resources it accesses, so they cannot prove dependencies. */
void NativeAdrenoSubmit::driveSwitch(const NativeAdrenoRingClock *clock)
{
    (void)clock;
    if(!preemption() || single_ring_after_reset_)return;
    /* The watchdog owns timeout declaration; this path may nudge a proven idle switch. */
    if(preempt_.inFlight() && !completeSwitch()) {
            /* An MMIO STOP written just as the SQE finishes a ring and parks in waitin (RPTR == WPTR, RBBM_STATUS == 1) never
             * triggers a Level-1 switch until CP_RB_WPTR moves across a CP_CONTEXT_SWITCH_YIELD. Nudge at most twice before 1 s. */
            if(!preempt_dead_ && preempt_nudges_<PreemptNudgeMax) {
                const uint32_t threshold=preempt_nudges_==0?PreemptNudgeFirstUs:PreemptNudgeSecondUs;
                uint32_t hw_wptr=0;
                if(preempt_.timedOut(threshold) && preempt_.idleStuck(&hw_wptr)) {
                    NativeAdrenoRing *const loaded=ring(preempt_.loaded());
                    ++preempt_nudges_;
                    if(loaded) {
                        /* WPTR may reach the CP even if the readback fails. Preserve replay exclusion before the write. */
                        exposed_through_[preempt_.loaded()]=loaded->lastSubmitted();
                        if(loaded->nudgePreemptYield(hw_wptr)==kIOReturnSuccess)
                            native_adreno_preempt_nudges=native_adreno_preempt_nudges+1;
                    }
                }
            }
        return;
    }
    if(preempt_dead_)return;
    const uint32_t loaded=preempt_.loaded();
    const uint64_t now=clock_now_?clock_now_(clock_cookie_):0;
    if(loaded==1 && now && now<low_slice_until_ && pendingOn(1))return;
    /* Ring 0 is the high ring: while it has work the CP does not leave it for the low ring, and it takes the CP back from the low ring as
     * soon as it has some. The low ring's work still gets the GPU when the high ring is idle, and after it has waited PreemptAgingUs. */
    const Job *const high=pendingOn(0);
    for(unsigned i=0;i<ring_count_;++i) {
        if(i==loaded)continue;
        /* The oldest job waiting on `i` (one the ring's CP has not finished) and whether its buffers are clear of the running ring's. */
        const Job *const first=pendingOn(i);
        if(!first)continue;
        if(i!=0 && high) {
            const uint64_t since=first->submit_us>low_service_us_?first->submit_us:low_service_us_;
            if(!(now && since && now>since && now-since>preempt_aging_us_))continue;
        }
        startSwitch(i,i!=0 && high);
        return;
    }
}
void NativeAdrenoSubmit::startSwitch(unsigned index,bool agingGrant)
{
    NativeAdrenoRing *const incoming=ring(index);
    // Keep the CP's saved read pointer and only replace the write pointer at which it resumes.
    const auto &pages=preempt_setup_.pages;
    if(!incoming || !pages.record_cpu[index] || !pages.smmu_cpu[index] ||
        incoming->writePreemptWptr(pages.record_cpu[index])) {markPreemptDead(5);return;}
    switch_saved_wptr_=incoming->writePointer();
    switch_saved_fence_=incoming->lastSubmitted();
    // Restore the table at the saved CP position. Queued work may name a later VM.
    uint64_t ttbr0=0;
    if(incoming->executedTable(&ttbr0) ||
        !NativeAdrenoPreempt::writeSmmuInfo(pages.smmu_cpu[index],ttbr0,uint32_t(ttbr0>>48),0)) {
        markPreemptDead(5);return;
    }
    // The target's current record may become visible as soon as STOP is written.
    exposed_through_[index]=incoming->lastSubmitted();
    const bool capture=__atomic_load_n(&switch_evidence_ready,__ATOMIC_RELAXED)<NativeAdrenoSwitchEvidenceSlots;
    const auto capture_tail=[](void *cookie,NativeAdrenoPublishedTail *out) {
        static_cast<NativeAdrenoRing *>(cookie)->capturePublishedTail(out);
    };
    bool ready=false;
    if(preempt_.trigger(index,true,+capture_tail,ring(preempt_.loaded()),&ready,capture)) {
        incoming->clearRestoreWptr();preempt_nudges_=0;
        aging_grant_=agingGrant;
        ring(0)->setCurrent(false);
        ring(1)->setCurrent(false);
        // The CP can finish before the interrupt worker acquires the submission lock.
        if(ready)(void)completeSwitch();
        return;
    }
    // A failed write can leave target exposure uncertain. Leave recovery to the watchdog.
    preempt_.noteSkipped();
    markPreemptDead(1);
}
/* The interrupt's side: a completed switch makes its ring the loaded one and gives that ring's write pointer. */
bool NativeAdrenoSubmit::completeSwitch(bool *read_error)
{
    if(read_error)*read_error=false;
    if(!preemption())return false;
    const auto state=preempt_.complete();
    if(read_error)*read_error=state==NativeAdrenoSwitchState::ReadError;
    if(state!=NativeAdrenoSwitchState::Completed)return false;
    // A late completion supersedes only the timeout of this in-flight switch.
    // Retain any errors in restoring WPTR or releasing the power vote.
    if(dead_reason_==2 || dead_reason_==8) {preempt_dead_=false;dead_reason_=0;}
    const unsigned index=preempt_.loaded();
    NativeAdrenoRing *const now=ring(index);
    for(unsigned i=0;i<ring_count_;++i)ring(i)->setCurrent(false);
    if(!now) {markPreemptDead(6);return false;}
    preempt_nudges_=0;
    now->setCurrent(true);
    exposed_through_[index]=now->lastSubmitted();
    const bool restorePending=now->restorePending();
    const uint32_t latestWptr=now->writePointer();
    const uint32_t exhaustedBefore=__atomic_load_n(&native_adreno_wptr_fence[3],__ATOMIC_RELAXED);
    const IOReturn restoreStatus=now->restoreWptr();
    if((restorePending || latestWptr!=switch_saved_wptr_) && &native_gpu_trace_enabled && native_gpu_trace_enabled()) {
        uint32_t rptr,wptr;
        const uint32_t valid=now->readHardwarePointers(rptr,wptr);
        const uint64_t sampled=clock_now_?clock_now_(clock_cookie_):0;
        const uint64_t values[]={sampled,switch_saved_fence_,now->lastSubmitted(),switch_saved_wptr_,latestWptr,
            restorePending,uint32_t(restoreStatus),rptr,wptr,valid,__atomic_load_n(&native_adreno_wptr_fence[3],__ATOMIC_RELAXED)-exhaustedBefore};
        publishWptrSample(native_adreno_wptr_handoff[index],values);
    }
    if(restoreStatus) {markPreemptDead(6);return false;}
    if(restorePending)preempt_.noteRestoredWptr();
    if(!preempt_.releaseKeepalive()) {markPreemptDead(7);return false;}
    hang_[index]={};
    if(preempt_.loaded()==1) {
        low_service_us_=clock_now_?clock_now_(clock_cookie_):0;
        uint32_t slice_us=aging_grant_?PreemptAgingSliceUs:0;
        if(!aging_grant_ && preempt_min_slice_us_ && !pendingOn(0)) {
            slice_us=preempt_min_slice_us_;
        } else if(aging_grant_ && preempt_min_slice_us_>slice_us) {
            slice_us=preempt_min_slice_us_;
        }
        low_slice_until_=slice_us && low_service_us_?low_service_us_+slice_us:0;
    }
    aging_grant_=false;
    return true;
}
bool NativeAdrenoSubmit::preemptIrq()
{
    if(poisoned_ || !completeSwitch())return false;
    // Work arriving during the switch is reconsidered as soon as it completes.
    driveSwitch(nullptr);return true;
}
bool NativeAdrenoSubmit::fenceProgress(uint32_t *submitted,uint32_t *retired,uint32_t *rings)
{
    if(!attached_ || poisoned_ || !submitted || !retired)return false;
    uint32_t done[2]={},issued=fence_issued_;
    for(unsigned i=0;i<ring_count_;++i) {
        if(ring(i)->fenceValue(&done[i]))return false;
        if(ring(i)->lastSubmitted()>issued)issued=ring(i)->lastSubmitted();
    }
    uint32_t prefix=issued;
    for(const auto &job:jobs_)if(job.active && job.fence>done[job.ring] &&
        job.fence-1<prefix)prefix=job.fence-1;
    if(rings){rings[0]=done[0];rings[1]=done[1];}
    *submitted=issued;*retired=prefix;return true;
}
IOReturn NativeAdrenoSubmit::captureScanoutTargets(const uint64_t *sortedPages,size_t count,uint32_t targets[2])
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!preemption() || table_mode_!=2 || !vm_->hasScanoutAddressSpace())return kIOReturnUnsupported;
    targets[0]=targets[1]=0;
    struct AddressSpace {const NativeAdrenoVm *vm;bool mayWrite;};
    AddressSpace inspected[32];
    size_t inspectedCount=0,budget=16384;
    bool checkOwned=false;
    uint32_t completed[2]={};
    const bool validCompletion[2]={!ring(0)->fenceValue(&completed[0]),!ring(1)->fenceValue(&completed[1])};
    for(const auto &job:jobs_) {
        if(!job.active)continue;
        if(!job.vm || !job.fence || job.ring>=ring_count_)return kIOReturnNotReady;
        if(validCompletion[job.ring] && completed[job.ring]>=job.fence)continue;
        uint32_t &target=targets[job.ring];
        if(job.fence<=target)continue;
        if(job.write_unmaps==job.vm->writeUnmaps()) {
            size_t at=0;
            while(at<inspectedCount && inspected[at].vm!=job.vm)++at;
            if(at==inspectedCount && inspectedCount<sizeof(inspected)/sizeof(inspected[0])) {
                if(!inspectedCount)checkOwned=NativeAdrenoMemory::mayOwnScanoutPages(sortedPages,count);
                if(!job.vm->hasScanoutAddressSpace())return kIOReturnUnsupported;
                inspected[inspectedCount++]={job.vm,job.vm->mayWriteScanout(sortedPages,count,checkOwned,budget)};
            }
            if(at<inspectedCount && !inspected[at].mayWrite)continue;
        }
        // A removed mapping can still have writes draining from a command that used it.
        target=job.fence;
    }
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoSubmit::scanoutProgress(const uint32_t targets[2],uint32_t retired[2])
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    bool pending=false;
    retired[0]=retired[1]=0;
    for(unsigned i=0;i<2;++i) {
        if(!targets[i])continue;
        if(failedFence(targets[i]))return kIOReturnAborted;
        if(targets[i]<=retired_dual_through_) {retired[i]=retired_dual_through_;continue;}
        if(i>=ring_count_ || ring(i)->fenceValue(&retired[i]))return kIOReturnNotReady;
        pending|=retired[i]<targets[i];
    }
    return pending?kIOReturnTimeout:kIOReturnSuccess;
}

bool NativeAdrenoSubmit::softwareFenceStatus(uint32_t *submitted,uint32_t *global_retired,uint32_t ring_retired[2]) const
{
    /* A cancelled fence cannot be represented as success by this ABI snapshot. */
    if(!attached_ || failed_count_ || !submitted || !global_retired || !ring_retired)return false;
    uint32_t issued=fence_issued_;
    uint32_t r_ret[2]={ring(0)->lastSubmitted(),0};
    if(ring_count_>1) {
        const uint32_t r1_last=ring(1)->lastSubmitted();
        r_ret[1]=r1_last?r1_last:r_ret[0];
    } else {
        r_ret[1]=r_ret[0];
    }
    uint32_t g_ret=issued;
    for(const auto &job:jobs_) {
        if(!job.active)continue; /* ONLY false AFTER release(*job) + acquireImportedScoped() finished! */
        if((int32_t)((job.fence-1)-g_ret)<0)g_ret=job.fence-1;
        if(job.ring<2 && (int32_t)((job.fence-1)-r_ret[job.ring])<0)r_ret[job.ring]=job.fence-1;
    }
    if(ring_count_==1 || (ring_count_>1 && !ring(1)->lastSubmitted()))r_ret[1]=r_ret[0];
    *submitted=issued;
    *global_retired=g_ret;
    ring_retired[0]=r_ret[0];
    ring_retired[1]=r_ret[1];
    return true;
}
bool NativeAdrenoSubmit::surfaceFenceProgress(uint64_t first_pa,uint64_t mid_pa,uint64_t last_pa,NativeAdrenoSurfaceFenceInfo *info)
{
    if(!info)return false;
    *info={};
    if(!fenceProgress(&info->global_submitted,&info->global_retired,info->ring_done))return false;
    publishDisplayProgress(info->ring_done,info->global_retired);
    info->recovery_epoch=recovery_epoch_;
    if(preemption())info->flags|=(1u<<3);
    for(const auto &job:jobs_) {
        if(!job.active || job.ring>=2)continue;
        if((int32_t)(job.fence-info->ring_done[job.ring])<=0)continue;
        bool match=false;
        /* A partial import may write an interior page absent from this three-point signature. */
        if(global_imports_.hasPartialAlias() || !job.writes_complete || !first_pa) {
            match=true;
            info->flags|=(1u<<0);
        } else {
            for(uint8_t k=0;k<job.write_count;++k) {
                const NativeAdrenoWriteTarget &w=job.writes[k];
                if(w.first_pa==first_pa || (mid_pa && w.mid_pa==mid_pa) || (last_pa && w.last_pa==last_pa)) {
                    match=true;
                    break;
                }
            }
        }
        if(match) {
            info->flags|=(job.ring==0?(1u<<1):(1u<<2));
            uint32_t &t=info->surf_target[job.ring];
            if(!t || (int32_t)(job.fence-t)>0)t=job.fence;
        }
    }
    return true;
}
bool NativeAdrenoSubmit::hasAnyRetiring() const
{
    return retire_batch_active_;
}
bool NativeAdrenoSubmit::hasRetiringFenceAtOrBefore(uint32_t fence) const
{
    if(!retire_batch_active_ || !fence)return false;
    int target_ring=-1;
    for(const auto &job:jobs_) {
        if(job.active && job.fence==fence) {
            if(job.retiring)return true;
            target_ring=(int)(job.ring<2?job.ring:0);
            break;
        }
    }
    if(target_ring<0) {
        uint32_t max_issued=fence_issued_;
        for(unsigned i=0;i<ring_count_;++i)
            if(rings_[i] && (int32_t)(rings_[i]->lastSubmitted()-max_issued)>0)max_issued=rings_[i]->lastSubmitted();
        if(!max_issued || (int32_t)(fence-max_issued)>0)return false;
        if(NativeAdrenoRing *const r=ringOfFence(fence))
            target_ring=(ring_count_>1 && r==rings_[1])?1:0;
    }
    for(const auto &job:jobs_) {
        if(!job.active || !job.retiring)continue;
        const int jring=(int)(job.ring<2?job.ring:0);
        if(target_ring>=0 && jring!=target_ring)continue;
        if((int32_t)(job.fence-fence)<=0)return true;
    }
    return false;
}
bool NativeAdrenoSubmit::fencePending(uint32_t fence)
{
    if(!attached_ || poisoned_ || !fence || failedFence(fence))return false;
    if(hasRetiringFenceAtOrBefore(fence))return true;
    const Job *const job=find(fence);
    /* Two rings: a fence without a job is terminal or unknown. wait() returns its status. */
    if(!job && (preemption() || fence<=retired_dual_through_))return false;
    NativeAdrenoRing *const r=job?ring(job->ring):ringOfFence(fence);
    uint32_t done=0;
    if(!r || r->poisoned() || fence>r->lastSubmitted() || r->fenceValue(&done))return false;
    return done<fence;
}
IOReturn NativeAdrenoSubmit::setPreemption(NativeAdrenoRing *high,NativeAdrenoRing *low,const PreemptSetup &setup,bool on)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(outstanding())return kIOReturnBusy;
    if(!on) {
        if(!preempt_on_)return kIOReturnSuccess;
        if(preempt_.inFlight()) {
            bool readError=false;
            if(!completeSwitch(&readError))return preempt_.inFlight() && !readError?kIOReturnBusy:kIOReturnIOError;
        }
        if(preempt_.loaded()!=0) {
            if(preempt_dead_)return kIOReturnIOError;
            NativeAdrenoRing *const low=ring(1);
            const NativeAdrenoRingClock clock{preempt_setup_.clock,preempt_setup_.now};
            // A retired fence can precede its ring's final packets. Check CP idle
            // before asking the hardware to switch back, then keep both rings live
            // until the CP confirms the handoff and WPTR restoration succeeds.
            const IOReturn idleStatus=low->idle(&clock,0);
            if(idleStatus)return idleStatus==kIOReturnTimeout?kIOReturnBusy:idleStatus;
            startSwitch(0,false);
            if(preempt_dead_)return kIOReturnIOError;
            if(preempt_.inFlight())return kIOReturnBusy;
        }
        if(!ring(0)->current())return kIOReturnBusy;
        const IOReturn status=preempt_.detach();
        if(status)return status;
        retired_dual_through_=fence_issued_;
        preempt_nudges_=0;preempt_on_=false;ring_count_=1;rings_[1]=nullptr;preempt_setup_={};
        return kIOReturnSuccess;
    }
    if(preempt_on_)return kIOReturnBusy;
    if(!high || !low || high==low)return kIOReturnBadArgument;
    if(!setup.io.write32 || !setup.io.read32 || !setup.io.barrier || !setup.io.gmu_write32 || !setup.now)
        return kIOReturnBadArgument;
    if(!high->preemption() || !low->preemption())return kIOReturnBadArgument;
    for(unsigned i=0;i<NativeAdrenoPreemptRingCount;++i)
        if(!setup.pages.record_cpu[i] || !setup.pages.smmu_cpu[i] ||
           !setup.pages.record[i] || !setup.pages.smmu_info[i])return kIOReturnBadArgument;
    if(!fence_tag_)fence_tag_=static_cast<uint32_t *>(IOMallocZero(sizeof(uint32_t)*FenceMap));
    if(!fence_ring_)fence_ring_=static_cast<uint8_t *>(IOMallocZero(FenceMap));
    if(!fence_tag_ || !fence_ring_)return kIOReturnNoMemory;
    /* Each ring's SMMU info and record, filled once here (the switch rewrites them before every move). */
    for(unsigned i=0;i<NativeAdrenoPreemptRingCount;++i) {
        NativeAdrenoRing *const r=i==0?high:low;
        const uint64_t ttbr0=table_vm_->ttbr0();
        if(!NativeAdrenoPreempt::writeSmmuInfo(setup.pages.smmu_cpu[i],ttbr0,uint32_t(ttbr0>>48),0))return kIOReturnBadArgument;
        if(r->resetExecutedTable(ttbr0))return kIOReturnIOError;
        if(r->writePreemptRecord(setup.pages.record_cpu[i]))return kIOReturnIOError;
    }
    uint32_t aging=PreemptAgingDefaultUs;
    if(PE_parse_boot_argn("gpu-preempt-aging-us",&aging,sizeof aging)) {
        if(aging<PreemptAgingMinUs)aging=PreemptAgingMinUs;
        else if(aging>PreemptAgingMaxUs)aging=PreemptAgingMaxUs;
    }
    uint32_t min_slice=PreemptMinSliceDefaultUs;
#ifdef __APPLE__
    static const char kMinSliceArg[] __attribute__((section("__DATA_CONST,__const")))="gpu-preempt-min-slice-us";
#else
    static const char kMinSliceArg[]="gpu-preempt-min-slice-us";
#endif
    if(PE_parse_boot_argn(kMinSliceArg,&min_slice,sizeof min_slice)) {
        if(min_slice>PreemptMinSliceMaxUs)min_slice=PreemptMinSliceMaxUs;
    }
    preempt_aging_us_=aging;preempt_min_slice_us_=min_slice;preempt_nudges_=0;
    rings_[0]=high;rings_[1]=low;ring_count_=2;
    gpuTraceEvent(GpuTraceConfig,0,2,setup.mode,table_mode_,PreemptSwitchTimeoutUs,preempt_aging_us_,PreemptAgingSliceUs);
    high->setCurrent(true);low->setCurrent(false);
    preempt_setup_=setup;low_service_us_=low_slice_until_=0;aging_grant_=false;
    const IOReturn attached_preempt=preempt_.attach(&setup.io,setup.pages,0,setup.now,setup.clock);
    if(attached_preempt) {ring_count_=1;rings_[1]=nullptr;return attached_preempt;}
    preempt_on_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::release(Job &job,ReleaseMode mode)
{
    IOReturn status=kIOReturnSuccess;
    NativeAdrenoVm *vm=job.vm?job.vm:vm_;
    /* A process's address space that was taken out of use keeps every buffer it mapped (NativeAdrenoVm::failAt), so its job has
     * nothing to give back; the job ends here and the other processes go on. The kernel's own address space failing stops all. */
    if(vm!=vm_ && vm->poisoned()) {++dropped_jobs_;native_adreno_recover_trace[0]=20;native_adreno_recover_trace[1]=dropped_jobs_;job.reset();return kIOReturnSuccess;}
    for(size_t i=0;i<job.count;++i) {
        IOReturn retired=vm->retireJobAfterCompletion(job.handles[i]);
        if(retired)status=retired;else ++stats_.references_retired;
    }
    if(status)return poison();
    if(mode!=ReleaseMode::Cancelled) {
        if(mode==ReleaseMode::Completed && vm->acquireImportedScoped(job.manifest,job.is_ws))return poison();
        vm->obs3AuditComplete(job.manifest,job.is_ws);
        uint64_t start=0,end=0;
        NativeAdrenoRing *r=ring(job.ring);
        const uint32_t stamped=r?r->timeline(job.fence,&start,&end):0;
        gpuTraceEvent(GpuTraceRetire,job.owner,job.fence,job.queue,job.ring,job.submit_us,start,end,stamped,job.replays);
        noteJobTime(job,stamped,start,end);
        if(timeline_user_) {
            const JobTimelineRow row={
                (uint64_t)job.fence|(uint64_t)job.count<<32|(uint64_t)stamped<<58,
                job.submit_us,start,end,(uint64_t)job.level|(uint64_t)(uint32_t)job.owner<<32,
                clock_now_?clock_now_(clock_cookie_):0,
                (uint64_t)job.ring|(uint64_t)uint8_t(job.priority+1)<<4|(uint64_t)job.role<<8|(uint64_t)job.loaded<<16|
                    (uint64_t)job.flight<<20|(uint64_t)job.replays<<24,
                job.replay_us
            };
            appendJobTimeline(row);
        }
    }
    job.reset();return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::detach()
{
    if(poisoned_ || outstanding())return kIOReturnBusy;
    if(!attached_)return kIOReturnNotReady;
    if(preempt_on_) {
        const IOReturn status=setPreemption(nullptr,nullptr,{},false);
        if(status)return status;
    }
    if(timeline_user_) {releaseJobTimeline();timeline_user_=false;}
    if(failed_fences_)IODeleteData(failed_fences_,uint32_t,failed_capacity_);
    if(fence_tag_)IOFree(fence_tag_,sizeof(*fence_tag_)*FenceMap);
    if(fence_ring_)IOFree(fence_ring_,sizeof(*fence_ring_)*FenceMap);
    for(size_t i=0;i<jobs_.count;++i)delete jobs_.items[i];
    if(jobs_.items)IODeleteData(jobs_.items,Job *,jobs_.count);
    jobs_={};failed_fences_=nullptr;failed_count_=failed_capacity_=0;
    fence_tag_=nullptr;fence_ring_=nullptr;fence_issued_=retired_dual_through_=0;
    rings_[0]=rings_[1]=nullptr;ring_count_=0;
    resetDisplayProgress();resetSurfaceGenTable();global_imports_.release();
    attached_=false;vm_=table_vm_=nullptr;ring_=nullptr;
    table_mode_=0;write_table_=nullptr;read_table_=nullptr;table_cookie_=nullptr;
    return kIOReturnSuccess;
}
bool NativeAdrenoSubmit::queueOutstanding(uint64_t queue) const
{
    return rangeOutstanding(queue,1);
}
bool NativeAdrenoSubmit::rangeOutstanding(uint64_t first,uint64_t count) const
{
    for(const auto &job:jobs_)if(job.active && job.queue-first<count)return true;
    return false;
}
uint32_t NativeAdrenoSubmit::oldestFenceInRange(uint64_t first,uint64_t count) const
{
    uint32_t oldest=0;
    for(const auto &job:jobs_)
        if(job.active && job.fence && job.queue-first<count && (!oldest || job.fence<oldest))oldest=job.fence;
    return oldest;
}
size_t NativeAdrenoSubmit::outstanding() const
{
    size_t count=0;for(const auto &job:jobs_)if(job.active)++count;return count;
}
IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,
    uint64_t queue,uint32_t *fence)
{
    return submit(nullptr,buffers,count,queue,fence,nullptr);
}
IOReturn NativeAdrenoSubmit::submit(NativeAdrenoVm *vm,const NativeAdrenoSubmitBuffer *buffers,size_t count,
    uint64_t queue,uint32_t *fence,const NativeAdrenoRingClock *clock,const NativeAdrenoSubmitManifest *manifest)
{
    const bool is_ws=next_is_ws_;next_is_ws_=false;
    if(!fence)return kIOReturnBadArgument;*fence=0;
    if(!vm)vm=vm_;
    NativeAdrenoVm *const vm_=vm;   /* this submission's VM: every vm_ below is the job's own */
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    /* msm_ioctl_gem_submit refuses a VM a hang made unusable. */
    if(vm->unusable())return kIOReturnNotPermitted;
    if(!buffers || !count || count>SubmitMaxBuffers)return kIOReturnBadArgument;
    // External fence IDs have no generation. Exhaustion must remain terminal for this
    // numbering instead of reusing IDs that clients can still wait on.
    uint32_t base=fence_issued_;
    for(unsigned i=0;i<ring_count_;++i)if(ring(i)->lastSubmitted()>base)base=ring(i)->lastSubmitted();
    if(base==UINT32_MAX) {++stats_.fence_exhaustions;return kIOReturnNoResources;}
    const uint32_t number=base+1;
    /* The phases' clock: each lap takes the time since the one before; an accepted submission adds them to native_adreno_submit_us. */
    uint64_t lap_us=clock && clock->now_us?clock->now_us(clock->cookie):0,laps[6]={};
    const uint64_t began_us=lap_us;
    auto lap=[&](unsigned slot) {
        if(!began_us)return;
        const uint64_t now=clock->now_us(clock->cookie);
        laps[slot]=now-lap_us;lap_us=now;
    };
    const uint32_t submission=native_adreno_submit_ibs[0]+1;
    native_adreno_submit_ibs[0]=submission;native_adreno_submit_ibs[1]=native_adreno_submit_ibs[1]+(uint32_t)count;
    if(count>native_adreno_submit_ibs[2])native_adreno_submit_ibs[2]=(uint32_t)count;
    if(count>16)native_adreno_submit_ibs[3]=native_adreno_submit_ibs[3]+1;
    /* Every buffer is validated against the live VM before any reference. */
    uint64_t *handles=scratch_handles_;size_t handle_count=0;
    uint32_t *words=scratch_words_;size_t word_count=0;
    uint64_t ib_bytes=0;
    static_assert(sizeof(scratch_words_)/sizeof(scratch_words_[0])>=SubmitMaxBuffers*(1+SubmitIbWords),"ring words");
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoSubmitBuffer &buffer=buffers[i];
        if(!buffer.handle || !buffer.bytes || (buffer.bytes&3) || buffer.bytes>SubmitMaxIbBytes)
            return nativeAdrenoSubmitRejected(kIOReturnBadArgument,NativeAdrenoSubmitIbSize,
                uint32_t(i),buffer.handle,buffer.iova,buffer.bytes,0,SubmitMaxIbBytes);
        uint64_t iova=0;size_t bytes=0;unsigned permissions=0;
        IOReturn status=vm_->describe(buffer.handle,&iova,&bytes,&permissions);
        if(status)return nativeAdrenoSubmitRejected(status,NativeAdrenoSubmitMapping,
            uint32_t(i),buffer.handle,buffer.iova,buffer.bytes);
        if(!(permissions&ArmSmmu4KRead) || buffer.iova<iova ||
            buffer.iova-iova>bytes || buffer.bytes>bytes-(buffer.iova-iova))
            return nativeAdrenoSubmitRejected(kIOReturnBadArgument,NativeAdrenoSubmitRange,
                uint32_t(i),buffer.handle,buffer.iova,buffer.bytes,iova,bytes,permissions);
        uint32_t header=0;
        if(AdrenoPM4Type7(SubmitIndirectBuffer,SubmitIbWords,&header)!=AdrenoPM4Success)
            return poison();
        words[word_count++]=header;
        words[word_count++]=(uint32_t)buffer.iova;
        words[word_count++]=(uint32_t)(buffer.iova>>32);
        words[word_count++]=(uint32_t)(buffer.bytes/4);
        ib_bytes+=buffer.bytes;
        bool known=false;
        for(size_t j=0;j<handle_count;++j)if(handles[j]==buffer.handle) {known=true;break;}
        if(!known)handles[handle_count++]=buffer.handle;
    }
    /* Never run publishForDevice() (dc cvac) or enqueue GPU DMA while any unlocked dc civac is in flight
     * (excludes cross-VM owned<->imported physical aliases as well as same-VM pinned mappings). */
    if(hasAnyRetiring() || vm_->hasPinnedConflict(manifest,handles,handle_count))return kIOReturnBusy;
    IOReturn swept=retireCompleted(defer_submit_acquire_);
    if(swept)return nativeAdrenoSubmitRejected(swept,NativeAdrenoSubmitRetirement);
    if(preemption() && preempt_dead_)return kIOReturnBusy;
    if(defer_submit_acquire_ && outstanding()>=64) {
        swept=retireCompleted(false);
        if(swept)return nativeAdrenoSubmitRejected(swept,NativeAdrenoSubmitRetirement);
    }
    Job *job=free();
    if(!job && defer_submit_acquire_) {
        swept=retireCompleted(false);
        if(swept)return nativeAdrenoSubmitRejected(swept,NativeAdrenoSubmitRetirement);
        job=free();
    }
    if(!job)return hasAnyRetiring()?kIOReturnBusy:kIOReturnNoMemory;
    for(size_t i=0;i<handle_count;++i) {
        IOReturn status=vm_->holdJob(handles[i]);
        if(status) {
            const uint32_t rejected=uint32_t(i);const uint64_t handle=handles[i];
            while(i) {vm_->retireJobAfterCompletion(handles[--i]);++stats_.references_retired;}
            return nativeAdrenoSubmitRejected(status,NativeAdrenoSubmitReference,
                rejected,handle);
        }
        ++stats_.references_held;
    }
    lap(1);
    uint32_t value=0;
    /* int-070: the first IB word as the kernel's cacheable alias and DRAM see it before any maintenance, then DRAM after the CPU
     * caches over every mapped BO are cleaned and invalidated. The board shows the last submission's record on a stall. */
    uint32_t cached=~0u,before=~0u,ignored=0,after=~0u;
    /* Write-combined stores this CPU made before the call (the client's command words) complete before anything below. */
    __asm__ volatile("dsb sy":::"memory");
    /* int-098/099: with write-combined user BOs and no maintenance the CP stopped at the end of the first IB, as in int-065..069 when an
     * IB sat in a CPU cache. While write-combined BOs are trusted, every line of this submission's IBs is compared as a CPU cache and
     * DRAM hold it (bounded). A dirty line means a client view still caches its BOs: maintain every BO from now on, this submission
     * included (the audit already wrote the IB lines back; the rest of the BOs may hold more). */
    if(vm_->writeCombinedTrusted()) {
        /* int-100: the dirty IB page was back at XNU's default (cacheable) attribute. Write-combine every such page again first; the
         * pmap writes its lines back on the way, so the audit below should then find none. */
        uint32_t reset=0;
        IOReturn audited=vm_->reassertWriteCombined(&reset);
        native_adreno_wc_audit[5]=native_adreno_wc_audit[5]+reset;
        uint32_t lines=0,dirty=0,stale=0;size_t budget=SubmitAuditBytes;
        /* The re-assertion above is the correction and runs every time; the audit only detects. It found no dirty line in int-141's
         * 133798 nor in i566's 2765132 (1358 audits of every eighth submission, about 2 ms each under the publish lock, so every eighth
         * frame of every client waited), so only the first 16 submissions are compared, and only with gpu-audit=1. */
        ++audit_tick_;
        const bool audit_now=audit_tick_<=16 && auditsWanted();
        if(!audit_now)budget=0;
        for(size_t i=0;i<count && budget && !audited;++i) {   /* a failed re-assertion skips the audit and ends the trust */
            const size_t bytes=buffers[i].bytes<budget?(size_t)buffers[i].bytes:budget;
            audited=vm_->auditRange(buffers[i].iova,bytes,&lines,&dirty,&stale);budget-=bytes;
        }
        if(audit_now && audited!=kIOReturnUnsupported) {   /* no board hook (host): nothing to compare */
            native_adreno_wc_audit[0]=native_adreno_wc_audit[0]+1;
            native_adreno_wc_audit[1]=native_adreno_wc_audit[1]+lines;
            native_adreno_wc_audit[2]=native_adreno_wc_audit[2]+dirty;
            native_adreno_wc_audit[3]=native_adreno_wc_audit[3]+stale;
            if(audited)native_adreno_wc_audit[4]=audited;
        }
        if(dirty || (audited && audited!=kIOReturnUnsupported)) {
            vm_->distrustWriteCombined();
            native_adreno_wc_distrusted=submission?submission:UINT32_MAX;
        }
    }
    /* The driver's own buffers (ring, memptrs, SQE, preemption records) are not cleaned at every submission: their writers keep the
     * GPU's view current (NativeAdrenoMemory::declareSynchronized). The first 8 submissions and every 1024th after them compare the
     * head of each one as a CPU cache and DRAM hold it (the ring lines the submission before stored are among them); a dirty line (a
     * writer that stored through a cacheable mapping and did not clean) ends that trust for good, and from this submission on they
     * are cleaned every time. */
    if((submission<=8 || !(submission&1023)) && !native_adreno_sync_audit[4] && auditsWanted()) {
        uint32_t lines=0,dirty=0,stale=0;
        const IOReturn audited=vm_->auditSynchronized(&lines,&dirty,&stale);
        if(audited!=kIOReturnUnsupported) {   /* no board hook (host): nothing to compare */
            native_adreno_sync_audit[0]=native_adreno_sync_audit[0]+1;
            native_adreno_sync_audit[1]=native_adreno_sync_audit[1]+lines;
            native_adreno_sync_audit[2]=native_adreno_sync_audit[2]+dirty;
            native_adreno_sync_audit[3]=native_adreno_sync_audit[3]+stale;
            if(audited)native_adreno_sync_audit[5]=(uint32_t)audited;
            if(dirty || audited)native_adreno_sync_audit[4]=native_adreno_sync_audit[0];
        }
    }
    lap(2);
    /* The coherence sample reads the first IB's word through a fresh uncached mapping before and after the publication: every 64th
     * submission only (two such mappings per submission were CPU time on every frame). */
    static uint32_t coherence_turn;
    const bool sample=auditsWanted() && !(coherence_turn++&63);
    if(sample)(void)vm_->sampleWord(buffers[0].iova,&cached,&before);
    vm_->obs3AuditSubmit(manifest,&pending_manifest_,next_owner_,is_ws);
    IOReturn status=vm_->publishMappedScoped(&pending_manifest_,is_ws);
    if(!status && sample) {
        (void)vm_->sampleWord(buffers[0].iova,&ignored,&after);
        native_adreno_coherence[0]=native_adreno_coherence[0]+1;
        native_adreno_coherence[1]=cached;native_adreno_coherence[2]=before;native_adreno_coherence[3]=after;
        if(cached!=before || before!=after) {
            if(!native_adreno_coherence[4]) {
                native_adreno_coherence[5]=cached;native_adreno_coherence[6]=before;native_adreno_coherence[7]=after;
            }
            native_adreno_coherence[4]=native_adreno_coherence[4]+1;
        }
    }
    /* No TLB invalidation before a submission: a map fills only invalid leaves (no TLB holds an invalid descriptor), an unmap drops
     * its own pages before it returns, and the tables above the leaves never change. The TLBIALL here emptied the GPU's TLB on every
     * submission (10944 in i568), so each frame began with page walks. A stalled fence still invalidates (below). */
    if(status) {
        for(size_t i=0;i<handle_count;++i) {vm_->retireJobAfterCompletion(handles[i]);++stats_.references_retired;}
        return nativeAdrenoSubmitRejected(status,NativeAdrenoSubmitPublish);
    }
    lap(3);
    /* The ring this job goes to (the first ring alone unless the board turned the switch on). */
    unsigned index=preemption()?ringForPriority():0;
    /* A priority change cannot overtake this queue's earlier submissions. It moves
     * rings once its outstanding prefix has completed. Queue IDs are globally scoped. */
    for(const auto &earlier:jobs_)
        if(earlier.active && earlier.queue==queue) {index=earlier.ring;break;}
    NativeAdrenoRing *const target=ring(index);
    const bool sharedSequence=preemption() || retired_dual_through_;
    {
        const uint32_t slot=native_adreno_ib_log_count&3;uint32_t head[28]={};
        if(native_adreno_diag)(void)vm_->headWords(buffers[0].handle,buffers[0].iova,head,28);
        native_adreno_ib_log[slot][0]=sharedSequence?number:target->lastSubmitted()+1;native_adreno_ib_log[slot][1]=(uint32_t)buffers[0].iova;
        native_adreno_ib_log[slot][2]=(uint32_t)(buffers[0].iova>>32);native_adreno_ib_log[slot][3]=(uint32_t)buffers[0].bytes;
        for(unsigned i=0;i<28;++i)native_adreno_ib_log[slot][4+i]=head[i];
        native_adreno_ib_log_count=native_adreno_ib_log_count+1;
    }
    lap(4);
    target->useContext(ring(0)->context());
    // Mark before programming TTBR0 or making the ring doorbell visible.
    // An MMIO failure can leave a partial table switch in hardware.
    vm->may_have_run_=true;
    status=useVm(vm,clock,index);
    if(status) {
        for(size_t i=0;i<handle_count;++i) {vm_->retireJobAfterCompletion(handles[i]);++stats_.references_retired;}
        return nativeAdrenoSubmitRejected(status,NativeAdrenoSubmitTable,index,0,vm->ttbr0());
    }
    value=base;
    status=sharedSequence?target->submitFramed(words,word_count,number,&value):target->submitFramed(words,word_count,&value);
    if(status) {
        if(!value)fence_issued_=base;
        /* A poisoned ring may already have consumed the WPTR write, so the
         * referenced buffers cannot be retired here. */
        memset(&pending_manifest_,0,sizeof(pending_manifest_));
        if(target->poisoned()) {
            job->reset();++stats_.poisoned_jobs;
            for(size_t i=0;i<handle_count;++i)job->handles[i]=handles[i];
            job->count=handle_count;job->queue=queue;job->active=true;job->vm_next=vm_->nextHandle();job->vm=vm;
            return poison();
        }
        while(handle_count) {vm_->retireJobAfterCompletion(handles[--handle_count]);++stats_.references_retired;}
        /* No room in the ring yet: the caller waits for an earlier job and submits again. */
        return nativeAdrenoSubmitRejected(status==kIOReturnNoResources?kIOReturnBusy:status,
            NativeAdrenoSubmitRing,index,0,0,word_count,target->lastSubmitted(),base,number);
    }
    for(size_t i=0;i<handle_count;++i)job->handles[i]=handles[i];
    job->count=handle_count;job->fence=value;job->queue=queue;job->active=true;job->vm_next=vm_->nextHandle();job->vm=vm;
    job->write_unmaps=vm->writeUnmaps();
    job->context=target->context();job->word_count=word_count;job->ring=uint8_t(index);
    job->priority=int8_t(next_priority_);job->role=uint8_t(next_role_);
    job->ib_bytes=(uint32_t)(ib_bytes>UINT32_MAX?UINT32_MAX:ib_bytes);
    job->loaded=uint8_t(preemption()?preempt_.loaded():0);job->flight=preemption() && preempt_.inFlight()?1:0;
    if(preemption()) {
        if(target->current())exposed_through_[index]=value;
        fence_issued_=value;noteFence(value,uint8_t(index));
    }
    job->submit_us=clock && clock->now_us?clock->now_us(clock->cookie):0;
    if(clock && clock->now_us) {clock_now_=clock->now_us;clock_cookie_=clock->cookie;}
    job->level=&native_gpu_dcvs?native_gpu_dcvs[1]:0;
    job->owner=next_owner_;next_owner_=0;
    job->is_ws=is_ws;
    job->write_count=0;
    job->writes_complete=vm_->collectWriteTargets(pending_manifest_,job->writes,Job::JobWriteMax,&job->write_count);
    recordSurfaceWrites(job->writes,job->write_count,job->writes_complete);
    memcpy(&job->manifest,&pending_manifest_,sizeof(job->manifest));memset(&pending_manifest_,0,sizeof(pending_manifest_));
    gpuTraceEvent(GpuTraceSubmit,job->owner,value,queue,index,job->priority,job->role,job->loaded,job->flight,job->context,job->submit_us,handle_count);
    for(size_t i=0;i<word_count;++i)job->words[i]=words[i];
    ++stats_.submissions;
    if(outstanding()>stats_.peak_jobs)stats_.peak_jobs=outstanding();
    *fence=value;
    driveSwitch(clock);
    lap(5);
    if(began_us) {
        native_adreno_submit_us[0]=native_adreno_submit_us[0]+1;
        for(unsigned i=1;i<6;++i)native_adreno_submit_us[i]=native_adreno_submit_us[i]+laps[i];
        native_adreno_submit_us[6]=native_adreno_submit_us[6]+(lap_us-began_us);
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::observeFence(uint32_t fence,const NativeAdrenoRingClock *clock,
    uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!fence)return kIOReturnBadArgument;
    if(failedFence(fence))return kIOReturnAborted;
    if(hasRetiringFenceAtOrBefore(fence))return kIOReturnBusy;
    if(fence<=retired_dual_through_ ||
        (preemption() && fence_issued_ && fence<=fence_issued_ && !find(fence)))return kIOReturnSuccess;
    driveSwitch(clock);
    NativeAdrenoRing *const r=ringOfFence(fence);
    if(!r)return kIOReturnBadArgument;
    const NativeAdrenoRingFence result=waitOnRing(r,fence,clock,timeout_us,nullptr);
    if(result==NativeAdrenoRingFencePoisoned)return poison();
    if(result==NativeAdrenoRingFenceArgument)return kIOReturnBadArgument;
    if(result==NativeAdrenoRingFenceTimeout)return kIOReturnTimeout;
    return kIOReturnSuccess;
}
/* A stage runs once per stalled fence: when the stage before it has run and the fence has been pending long enough. */
static bool stage_due(uint32_t stage,uint32_t before,uint64_t pending,uint64_t after_us)
{
    return stage==before && pending>=after_us;
}
/* The CP snapshot is taken at 50 ms and at 1 s of one stall. */
static bool snapshot_due(uint32_t *taken,uint64_t pending)
{
    const uint32_t want=pending>=1000000?2:pending>=50000?1:0;
    if(want<=*taken)return false;
    *taken=want;return true;
}
IOReturn NativeAdrenoSubmit::noteStall(uint32_t observed,const NativeAdrenoRingClock *clock,uint32_t waited)
{
    uint32_t next=observed+1;
    NativeAdrenoRing *stalled=ring(0);
    if(preemption()) {
        const Job *const waited_job=find(waited);
        if(!waited_job || preempt_.inFlight() || preempt_dead_)return kIOReturnSuccess;
        stalled=ring(waited_job->ring);
        if(!stalled->current())return kIOReturnSuccess;
        const Job *const head=pendingOn(waited_job->ring);
        if(!head)return kIOReturnSuccess;
        next=head->fence;
    }
    const uint64_t now=clock && clock->now_us?clock->now_us(clock->cookie):0;
    auto log=[&](uint32_t fence,uint32_t event,uint64_t pending,uint32_t before_r,uint32_t before_w) {
        const uint32_t n=__atomic_load_n(&native_adreno_stall_log_count,__ATOMIC_RELAXED);volatile uint64_t *slot=native_adreno_stall_log[n&31];
        const Job *owner=find(fence);
        slot[0]=now;slot[1]=fence;slot[2]=(uint64_t)event|(uint64_t)stall_.timeouts<<8;slot[3]=pending;
        const uint32_t after_r=stalled->readPointer(),after_w=stalled->writePointer();
        slot[4]=packLegacyStallPointers(before_r,before_w,after_r,after_w);
        slot[5]=owner?owner->queue:0;slot[6]=owner?(owner->handles[0]&0xffffffffffffull)|(uint64_t)owner->count<<48:0;slot[7]=n;
        recordStallPointers(n,fence,event,before_r,before_w,after_r,after_w);
        __atomic_store_n(&native_adreno_stall_log_count,n+1,__ATOMIC_RELEASE);
    };
    if(next!=stall_.fence) {
        if(stall_.timeouts && now) {
            const uint64_t ms=(stall_.last_us-stall_.began_us)/1000;
            uint32_t bucket=0;while(bucket<7 && ms>=(1ull<<bucket))++bucket;
            native_adreno_fence_pending[bucket]=native_adreno_fence_pending[bucket]+1;
            if(stall_.last_us-stall_.began_us>=1000)log(stall_.fence,0,stall_.last_us-stall_.began_us,0,0);   /* shorter ends are ordinary jobs */
        }
        stall_.began_us=now;stall_.snapshots=0;
        /* The CP moved on: what the stall that just ended took to clear. [9] first-stage recoveries, [10] second, [11] third, [12] timeouts of the longest. */
        if(stall_.stage && stall_.timeouts) {
            if(stall_.stage!=StallDrainFailed)
                native_adreno_unstick[8+stall_.stage]=native_adreno_unstick[8+stall_.stage]+1;
            if(stall_.timeouts>native_adreno_unstick[12])native_adreno_unstick[12]=stall_.timeouts;
        }
        stall_.fence=next;stall_.timeouts=0;stall_.stage=StallInitial;
        /* Where the CP was at the fence's first timed-out wait, to tell at the first stage whether it moved since. */
        stall_begin_cp_valid_=stalled->progressState(stall_begin_cp_)==kIOReturnSuccess;
        if(!stall_begin_cp_valid_)for(unsigned i=0;i<6;++i)stall_begin_cp_[i]=UINT32_MAX;
        stall_begin_bv_valid_=stalled->bvProgressState(stall_begin_bv_)==kIOReturnSuccess;
    }
    stall_.last_us=now;
    const uint64_t pending=now-stall_.began_us;
    const bool kick_due=now && stage_due(stall_.stage,StallInitial,pending,50000);
    /* Before the first stage acts: where the CP is now and 500 us later. Unchanged since the first wait and over the 500 us, the CP
     * stopped; changed, it is still working through the job (a long job, not a lost write pointer). The snapshot below is taken
     * before the stage too, so its registers are the stall's and not the stage's result. */
    bool working=false;
    if(kick_due) {
        uint32_t at[6]={},later[6]={},bv[5]{},bvLater[5]{};
        const bool bv_valid=stalled->bvProgressState(bv)==kIOReturnSuccess;
        const bool at_valid=stalled->progressState(at)==kIOReturnSuccess;
        if(!at_valid)for(unsigned k=0;k<6;++k)at[k]=UINT32_MAX;
        IODelay(500);
        const bool later_valid=stalled->progressState(later)==kIOReturnSuccess;
        const bool bv_later_valid=stalled->bvProgressState(bvLater)==kIOReturnSuccess;
        if(!later_valid)for(unsigned k=0;k<6;++k)later[k]=UINT32_MAX;
        const bool first_interval=stall_begin_cp_valid_ && at_valid;
        const bool later_interval=at_valid && later_valid;
        // Low bits report movement. The corresponding bits at 8 and 9 mark comparisons that could not be made.
        uint32_t moved=(first_interval?0u:1u<<8) | (later_interval?0u:1u<<9);
        for(unsigned k=0;k<6;++k) {
            if(first_interval && at[k]!=stall_begin_cp_[k])moved|=1;
            if(later_interval && later[k]!=at[k])moved|=2;
            native_adreno_stall_kick[2+k]=stall_begin_cp_[k];native_adreno_stall_kick[8+k]=at[k];native_adreno_stall_kick[14+k]=later[k];
        }
        /* The BV thread: with concurrent binning BR stands at a wait for BV (CP_BV_BR_COUNT_OPS, a BV timestamp) while the visibility
         * pass runs, so BR's words alone would call a working GPU stopped and the stages below would act on it. */
        for(unsigned k=0;k<5;++k) {
            if(stall_begin_bv_valid_ && bv_valid && bv[k]!=stall_begin_bv_[k])moved|=4;
            if(bv_valid && bv_later_valid && bvLater[k]!=bv[k])moved|=8;
        }
        const Job *const owner=find(next);
        native_adreno_stall_kick[20]=moved;native_adreno_stall_kick[21]=0;
        native_adreno_stall_kick[22]=owner?(uint32_t)owner->owner:0;
        native_adreno_stall_kick[23]=owner?(uint32_t)(owner->word_count/4)|(uint32_t)owner->ring<<16|(uint32_t)uint8_t(owner->priority+1)<<24:0;
        native_adreno_stall_kick[24]=owner?owner->ib_bytes:0;
        native_adreno_stall_kick[1]=pending>UINT32_MAX?UINT32_MAX:(uint32_t)pending;
        native_adreno_stall_kick[0]=stall_.fence;
        native_adreno_stall_kick[25]=native_adreno_stall_kick[25]+1;
        /* The CP moved: a long job, not a stop (every kick of four runs found it moving, tiled passes of 100 to 160 ms). Nothing is
         * done to a working GPU: the stages below count their time from this sample, so they act only after that long without
         * progress. */
        if(moved&15u) {
            working=true;stall_.began_us=now;
            stall_begin_cp_valid_=later_valid;stall_begin_bv_valid_=bv_later_valid;
            for(unsigned k=0;k<6;++k)stall_begin_cp_[k]=later[k];
            for(unsigned k=0;k<5;++k)stall_begin_bv_[k]=bvLater[k];
        }
    }
    ++stall_.timeouts;
    if(now && snapshot_due(&stall_.snapshots,pending))snapshot(next,waited,now,pending,stalled);
    /* A fence that stops while the CP sits idle with work in the ring (int-317 hung with RBBM idle, RPTR short of WPTR, both threads at the same
     * cache clean) is nearly always a write pointer the CP never took: giving it again after a few waits ends it in a couple of milliseconds
     * (i343: 206 of 213 stalls ended at the second stage, 60 to 85 ms each, most of it the 100 waits before the write). After 10 waits now:
     * i469 stalled 143 times in about 200 s, each a visible hitch. The same value written again changes nothing when the CP is busy. */
    /* After 10 waits the translations are dropped and the write pointer is given again. i494/i495 measured what ends these: a job lasts about
     * 5 ms against 1 ms waits, so most "stalls" are ordinary jobs still running; the write pointer is never dropped (fenced writes saw no
     * drop) and invalidating at map time changed nothing. i553: the handler ran on 6712 of 6911 jobs. It now waits for 50 ms without
     * progress, measured in time (a timed-out wait is one poll, 100 us or less), and so does the snapshot below. */
    if(kick_due && !working) {
        native_adreno_unstick[0]=native_adreno_unstick[0]+1;native_adreno_unstick[1]=stall_.fence;stall_.stage=StallKicked;
        const uint32_t r0=stalled->readPointer(),w0=stalled->writePointer();
        uint64_t handoffSample[11]{};
        if(preemption() && stalled->current()) {
            const auto &handoff=native_adreno_wptr_handoff[stalled==ring(1)?1:0];
            if(handoff[0] && handoff[1]<stall_.fence && stall_.fence<=handoff[2])
                for(unsigned i=0;i<11;++i)handoffSample[i]=handoff[i];
        }
        publishWptrSample(native_adreno_wptr_handoff[2],handoffSample);
        const IOReturn invalidateStatus=vm_->invalidateTlb();
        if(preemption() && stalled->current())
            exposed_through_[stalled==ring(1)?1:0]=stalled->lastSubmitted();
        const IOReturn kickStatus=stalled->kick();
        const uint64_t actions[]={stall_.fence,now,uint32_t(invalidateStatus),uint32_t(kickStatus)};
        publishWptrSample(native_adreno_stall_actions,actions);
        stall_.kick_us=now;
        log(stall_.fence,1,pending,r0,w0);
    }
    /* Still stopped well after that: the way a6xx drains the bus before a reset, which lets a write that was never acknowledged end. */
    if(now && !working && stage_due(stall_.stage,StallKicked,pending,200000)) {
        uint32_t ack[2]={};
        native_adreno_unstick[4]=native_adreno_unstick[4]+1;native_adreno_unstick[7]=stall_.fence;
        const uint32_t r0=stalled->readPointer(),w0=stalled->writePointer();
        const IOReturn status=stalled->drainBus(ack);
        stall_.stage=status?StallDrainFailed:StallDrained;
        native_adreno_unstick[5]=ack[0];native_adreno_unstick[6]=ack[1];
        native_adreno_unstick[14]=uint32_t(status);
        log(stall_.fence,status?5u:3u,pending,r0,w0);    /* 5 = drain failed */
        // Both rings use GBIF. Freeze submissions and let the watchdog use
        // the board reset path, which requires halt acknowledgements before reset.
        if(stalled->poisoned()) {
            gbif_reset_pending_=true;
            return poison();
        }
        return status;
    }
    return kIOReturnSuccess;
}
/* The CP snapshot of a stalled fence (native_adreno_stall, _stall_mem, _stall_ring, and a stall log entry). */
void NativeAdrenoSubmit::snapshot(uint32_t next,uint32_t waited,uint64_t now,uint64_t pending,NativeAdrenoRing *stalled)
{
    uint32_t words[NativeAdrenoRingStallWords]={},fault[4]={};
    if(native_adreno_stall_hang)return;
    /* A failed register read must not expose the previous hang's CP words. */
    native_adreno_stall[0]=next;native_adreno_stall[1]=stall_.timeouts;
    for(unsigned i=0;i<NativeAdrenoRingStallWords;++i)native_adreno_stall[2+i]=0;
    const IOReturn captured=stalled->stallState(words);
    native_adreno_stall_capture_status=uint32_t(captured);
    if(captured)return;
    {
        const uint32_t n=__atomic_load_n(&native_adreno_stall_log_count,__ATOMIC_RELAXED);volatile uint64_t *slot=native_adreno_stall_log[n&31];
        const Job *owner=find(next);
        slot[0]=now;slot[1]=next;slot[2]=4u|(uint64_t)stall_.timeouts<<8;slot[3]=pending;
        const uint32_t after_r=stalled->readPointer(),after_w=stalled->writePointer();
        slot[4]=packLegacyStallPointers(words[8],words[9],after_r,after_w);
        slot[5]=owner?owner->queue:0;slot[6]=owner?(owner->handles[0]&0xffffffffffffull)|(uint64_t)owner->count<<48:0;slot[7]=n;
        recordStallPointers(n,next,4,words[8],words[9],after_r,after_w);
        __atomic_store_n(&native_adreno_stall_log_count,n+1,__ATOMIC_RELEASE);
    }
    (void)vm_->faultState(fault);
    for(uint32_t i=0;i<4;++i)native_adreno_stall_mem[i]=fault[i];
    uint64_t ib=0;uint32_t size=0;
    /* The IBs are the stalled job's: read them through its address space (the kernel's maps none of a client's BOs). */
    const Job *job=find(next);
    const NativeAdrenoVm *space=job && job->vm?job->vm:vm_;
    if(!stalled->ibBefore(words[8],&ib,&size))peekIb(space,ib,size,words[12],&native_adreno_stall_mem[4]);
    else peekFetch(space,(uint64_t)words[11]<<32|words[10],&native_adreno_stall_mem[4]);
    if(!stalled->ibBefore(words[16],&ib,&size))peekIb(space,ib,size,words[18],&native_adreno_stall_mem[4+17]);
    else peekFetch(space,(uint64_t)words[11]<<32|words[17],&native_adreno_stall_mem[4+17]);   /* BV IB1 base: the low word only */
    peekFetch(space,(uint64_t)words[21]<<32|words[20],&native_adreno_stall_mem[4+34]);
    if(job && job->word_count)findIb2(space,job->words,job->word_count,words[13]);
    for(unsigned i=0;i<32;++i)native_adreno_stall_fault[i]=0;
    if(job && job->word_count && fault[0] && !fault[2] && fault[1])findFault(space,job->words,job->word_count,fault[1]);
    {
        uint64_t brIb=(uint64_t)words[11]<<32|words[10],bvIb=(uint64_t)words[11]<<32|words[17];
        if(!stalled->ibBefore(words[8],&ib,&size))brIb=ib;
        if(!stalled->ibBefore(words[16],&ib,&size))bvIb=ib;
        native_adreno_stall_mem[55]=job?(uint32_t)job->vm_next:0;
        native_adreno_stall_mem[56]=(uint32_t)space->handleAt(brIb);
        native_adreno_stall_mem[57]=(uint32_t)space->handleAt(bvIb);
        native_adreno_stall_mem[58]=(uint32_t)space->handleAt((uint64_t)words[21]<<32|words[20]);
    }
    {
        const Job *const asked=find(waited);
        NativeAdrenoRing *const asked_ring=asked?ring(asked->ring):ringOfFence(waited);
        uint32_t done[2]={},unfinished[2]={};
        for(unsigned i=0;i<ring_count_ && i<2;++i)(void)ring(i)->fenceValue(&done[i]);
        for(const auto &other:jobs_)if(other.active && other.ring<2 && other.fence>done[other.ring])++unfinished[other.ring];
        native_adreno_stall_ring[1]=waited;
        native_adreno_stall_ring[2]=ring_count_>1 && asked_ring==rings_[1]?1:0;
        native_adreno_stall_ring[3]=preemption()?preempt_.loaded():0;
        native_adreno_stall_ring[4]=preemption() && preempt_.inFlight()?1:0;
        native_adreno_stall_ring[5]=unfinished[0];native_adreno_stall_ring[6]=unfinished[1];
        native_adreno_stall_ring[7]=job?1u|(uint32_t)job->ring<<8|(uint32_t)uint8_t(job->priority+1)<<16:0;
        native_adreno_stall_ring[8]=asked && asked->submit_us && now>asked->submit_us?
            (now-asked->submit_us>UINT32_MAX?UINT32_MAX:(uint32_t)(now-asked->submit_us)):0;
        native_adreno_stall_ring[9]=pending>UINT32_MAX?UINT32_MAX:(uint32_t)pending;
        native_adreno_stall_ring[0]=next;
    }
    for(uint32_t i=0;i<NativeAdrenoRingStallWords;++i)native_adreno_stall[2+i]=words[i];
    native_adreno_stall[1]=stall_.timeouts;
    native_adreno_stall[0]=next;
}
/* A wait that pauses is made with the caller's lock held for all of it (a connection's teardown, a CPU table switch, the board's own
 * calls), so nothing else can look at the switch between the two rings meanwhile. It looks itself after every pause: the fence may be
 * of a ring the CP is not running, which gets the CP once the other ring goes idle or its job has aged, and a switch the CP finished
 * has to be completed for the incoming ring to get its write pointer. Without that a low-ring job behind a busy high ring sat out the
 * whole timeout, and after 2 s the hang check took it for a ring the CP cannot reach and restarted the GPU. */
NativeAdrenoRingFence NativeAdrenoSubmit::waitOnRing(NativeAdrenoRing *r,uint32_t fence,const NativeAdrenoRingClock *clock,
    uint32_t timeout_us,uint32_t *observed)
{
    if(!preemption() || !timeout_us || !clock || !clock->now_us)
        return r->observeFence(fence,clock,timeout_us,observed);
    const uint64_t start=clock->now_us(clock->cookie);
    for(;;) {
        const NativeAdrenoRingFence state=r->observeFence(fence,clock,0,observed);
        if(state!=NativeAdrenoRingFenceTimeout)return state;
        if(!clock->waitForPoll(start,timeout_us))return NativeAdrenoRingFenceTimeout;
        driveSwitch(clock);
    }
}
IOReturn NativeAdrenoSubmit::wait(uint32_t fence,const NativeAdrenoRingClock *clock,
    uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(failedFence(fence))return kIOReturnAborted;
    if(hasRetiringFenceAtOrBefore(fence))return kIOReturnBusy;
    Job *job=find(fence);
    if(fence && (fence<=retired_dual_through_ ||
        (preemption() && fence_issued_ && fence<=fence_issued_ && !job)))return kIOReturnSuccess;
    driveSwitch(clock);
    uint32_t observed=0;
    native_adreno_fence_wait[0]=native_adreno_fence_wait[0]+1;native_adreno_unstick[13]=timeout_us;
    NativeAdrenoRing *const r=job?ring(job->ring):ringOfFence(fence);
    if(!r)return kIOReturnBadArgument;
    if(!job) {
        native_adreno_fence_wait[6]=native_adreno_fence_wait[6]+1;
        const NativeAdrenoRingFence passed=waitOnRing(r,fence,clock,timeout_us,&observed);
        if(passed==NativeAdrenoRingFencePoisoned)return poison();
        if(passed==NativeAdrenoRingFenceArgument) {native_adreno_fence_wait[7]=fence;return kIOReturnBadArgument;}
        if(passed==NativeAdrenoRingFenceTimeout) {
            ++stats_.timeouts;
            native_adreno_fence_wait[1]=native_adreno_fence_wait[1]+1;native_adreno_fence_wait[2]=fence;native_adreno_fence_wait[3]=observed;
            native_adreno_fence_wait[4]=r->lastSubmitted();native_adreno_fence_wait[5]=r->completedFence();
            const IOReturn status=noteStall(observed,clock,fence);
            return status?status:kIOReturnTimeout;
        }
        return kIOReturnSuccess;
    }
    const NativeAdrenoRingFence result=waitOnRing(r,fence,clock,timeout_us,&observed);
    if(result==NativeAdrenoRingFencePoisoned)return poison();
    if(result==NativeAdrenoRingFenceArgument) {native_adreno_fence_wait[7]=fence;return kIOReturnBadArgument;}
    if(result==NativeAdrenoRingFenceTimeout) {
        ++stats_.timeouts;
        native_adreno_fence_wait[1]=native_adreno_fence_wait[1]+1;native_adreno_fence_wait[2]=fence;native_adreno_fence_wait[3]=observed;
        native_adreno_fence_wait[4]=r->lastSubmitted();native_adreno_fence_wait[5]=r->completedFence();
        const IOReturn status=noteStall(observed,clock,fence);
        return status?status:kIOReturnTimeout;
    }
    IOReturn status=release(*job);
    if(status)return status;
    ++stats_.completed;
    checkDisplayWatch(false);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::waitAll(const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    while(outstanding()) {
        Job *oldest=nullptr;
        for(auto &job:jobs_)if(job.active && (!oldest || job.fence<oldest->fence))oldest=&job;
        const IOReturn status=wait(oldest->fence,clock,timeout_us);
        if(status)return status;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::waitRange(uint64_t first,uint64_t count,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    while(const uint32_t fence=oldestFenceInRange(first,count)) {
        const IOReturn status=wait(fence,clock,timeout_us);
        if(status)return status;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::retireCompleted(bool skip_acquire_jobs)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!skip_acquire_jobs && !defer_submit_acquire_) {
        // The synchronous path samples each active ring once, regardless of its queue depth.
        if(hasAnyRetiring())return kIOReturnBusy;
        uint32_t done[NativeAdrenoPreemptRingCount]={};
        bool sampled[NativeAdrenoPreemptRingCount]={};
        for(auto &job:jobs_) {
            if(!job.active || !job.fence || job.ring>=ring_count_)continue;
            const unsigned index=job.ring;
            NativeAdrenoRing *const r=ring(index);
            if(job.fence>r->lastSubmitted())continue;
            if(!sampled[index]) {
                const auto state=r->observeFence(job.fence,nullptr,0,&done[index]);
                if(state==NativeAdrenoRingFencePoisoned)return poison();
                if(state==NativeAdrenoRingFenceArgument)continue;
                sampled[index]=true;
            }
            if(job.fence>done[index])continue;
            const IOReturn status=release(job);
            if(status)return status;
            ++stats_.completed;
        }
        driveSwitch(nullptr);
        checkDisplayWatch(false);
        return kIOReturnSuccess;
    }
    /* Batch consecutive completed fallback (full-VM) jobs on the same VM into a single
     * acquireImported() pass while keeping scoped manifest jobs on their minimal per-job path. */
    Job *fallback[8];
    uint64_t fallback_vm_next[8];
    size_t fallback_count=0;
    NativeAdrenoVm *fallback_owner=nullptr;
    auto flushFallback=[&]() -> IOReturn {
        if(!fallback_count)return kIOReturnSuccess;
        for(size_t i=0;i<fallback_count;++i)fallback_vm_next[i]=fallback[i]->vm_next;
        if(fallback_owner->acquireImported(fallback_vm_next,fallback_count))return poison();
        for(size_t i=0;i<fallback_count;++i) {
            const IOReturn status=release(*fallback[i],ReleaseMode::CacheAcquired);
            if(status)return status;
            ++stats_.completed;
        }
        fallback_count=0;
        fallback_owner=nullptr;
        return kIOReturnSuccess;
    };
    /* Strict per-ring fence ordering: never retire a later job ahead of a retiring or deferred earlier job on the same ring. */
    bool ring_blocked[2]={false,false};
    for(const auto &job:jobs_)if(job.active && job.retiring)ring_blocked[job.ring<2?job.ring:0]=true;
    for(;;) {
        Job *oldest=nullptr;
        bool any_poisoned=false;
        for(auto &job:jobs_) {
            if(!job.active || job.retiring)continue;
            bool queued_fb=false;
            for(size_t fi=0;fi<fallback_count;++fi)if(fallback[fi]==&job) {queued_fb=true;break;}
            if(queued_fb)continue;
            NativeAdrenoRing *const r=ringOfFence(job.fence);
            const NativeAdrenoRingFence state=r?r->observeFence(job.fence,nullptr,0,nullptr):NativeAdrenoRingFenceArgument;
            if(state==NativeAdrenoRingFencePoisoned) {any_poisoned=true;break;}
            if(state!=NativeAdrenoRingFenceComplete)continue;
            const uint8_t rg=job.ring<2?job.ring:0;
            if(ring_blocked[rg])continue;
            if(!oldest || (int32_t)(job.fence-oldest->fence)<0)oldest=&job;
        }
        if(any_poisoned) {
            (void)flushFallback();
            return poison();
        }
        if(!oldest)break;
        Job &job=*oldest;
        const uint8_t rg=job.ring<2?job.ring:0;
        NativeAdrenoVm *vm=job.vm?job.vm:vm_;
        if(skip_acquire_jobs && (vm==vm_ || !vm->poisoned()) && vm->needsAcquireWork(job.manifest)) {
            ring_blocked[rg]=true;
            continue;
        }
        const bool is_fallback=(vm==vm_ || !vm->poisoned()) && (!job.manifest.complete || !vm->maintainScopedEnabled());
        if(is_fallback) {
            if(fallback_count && (vm!=fallback_owner || fallback_count==sizeof(fallback)/sizeof(fallback[0]))) {
                const IOReturn status=flushFallback();
                if(status)return status;
            }
            fallback_owner=vm;
            fallback[fallback_count++]=&job;
        } else {
            const IOReturn fl=flushFallback();
            if(fl)return fl;
            const IOReturn status=release(job);
            if(status)return status;
            ++stats_.completed;
        }
    }
    const IOReturn status=flushFallback();
    if(status)return status;
    /* A ring that went idle leaves the CP to the other ring's queued work (driveSwitch decides by priority). */
    driveSwitch(nullptr);
    checkDisplayWatch(false);
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::abortRetireBatch(RetireBatch &batch)
{
    for(size_t i=0;i<batch.acquire_count;++i) {
        const auto &it=batch.acquires[i];
        if(it.vm)it.vm->unpinAcquireItem(it.vm_handle);
    }
    for(size_t i=0;i<batch.job_count;++i)if(batch.jobs[i])batch.jobs[i]->retiring=false;
    if(batch.job_count)retire_batch_active_=false;
    batch.job_count=0;batch.acquire_count=0;batch.more=false;
}
IOReturn NativeAdrenoSubmit::beginRetireCompleted(RetireBatch *batch)
{
    if(!batch)return kIOReturnBadArgument;
    if(retire_batch_active_)return kIOReturnBusy;
    *batch={};
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    bool ring_blocked[2]={false,false};
    for(const auto &job:jobs_)if(job.active && job.retiring)ring_blocked[job.ring<2?job.ring:0]=true;
    bool visited_blocked=false;
    for(;;) {
        Job *oldest=nullptr;
        bool any_poisoned=false;
        for(auto &job:jobs_) {
            if(!job.active || job.retiring)continue;
            NativeAdrenoRing *const r=ringOfFence(job.fence);
            const NativeAdrenoRingFence state=r?r->observeFence(job.fence,nullptr,0,nullptr):NativeAdrenoRingFenceArgument;
            if(state==NativeAdrenoRingFencePoisoned) {any_poisoned=true;break;}
            if(state!=NativeAdrenoRingFenceComplete)continue;
            const uint8_t rg=job.ring<2?job.ring:0;
            if(ring_blocked[rg]) {visited_blocked=true;continue;}
            if(!oldest || (int32_t)(job.fence-oldest->fence)<0)oldest=&job;
        }
        if(any_poisoned) {
            abortRetireBatch(*batch);
            return poison();
        }
        if(!oldest)break;
        Job &job=*oldest;
        const uint8_t rg=job.ring<2?job.ring:0;
        NativeAdrenoVm *vm=job.vm?job.vm:vm_;
        if(vm!=vm_ && vm->poisoned()) {
            const IOReturn status=release(job,ReleaseMode::CacheAcquired);
            if(status) {abortRetireBatch(*batch);return status;}
            ++stats_.completed;
            ++batch->inline_retired;
            continue;
        }
        if(batch->job_count>=RetireBatchMaxJobs) {batch->more=true;break;}
        const bool scoped=job.manifest.complete && vm->maintainScopedEnabled();
        const NativeAdrenoVm::AcquireCollect col=scoped
            ?vm->collectAcquireScoped(job.manifest,job.is_ws,batch->acquires,RetireBatchMaxAcquires,&batch->acquire_count)
            :vm->collectAcquireFallback(job.vm_next,batch->acquires,RetireBatchMaxAcquires,&batch->acquire_count);
        if(col==NativeAdrenoVm::AcquireCollect::DoneInline) {
            const IOReturn status=release(job,ReleaseMode::CacheAcquired);
            if(status) {abortRetireBatch(*batch);return status;}
            ++stats_.completed;
            ++batch->inline_retired;
        } else if(col==NativeAdrenoVm::AcquireCollect::Collected) {
            job.retiring=true;
            ring_blocked[rg]=true; /* No later job on this ring may retire ahead of this retiring job */
            batch->jobs[batch->job_count++]=&job;
            retire_batch_active_=true;
        } else if(col==NativeAdrenoVm::AcquireCollect::Overflow) {
            if(batch->job_count>0) {batch->more=true;break;}
            /* Single job exceeds batch acquire capacity: retire synchronously inline. */
            const IOReturn status=release(job);
            if(status) {abortRetireBatch(*batch);return status;}
            ++stats_.completed;
            ++batch->inline_retired;
        } else {
            abortRetireBatch(*batch);
            return poison();
        }
    }
    if(visited_blocked && batch->job_count>0)batch->more=true;
    driveSwitch(nullptr);
    checkDisplayWatch(false);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::finishRetireCompleted(RetireBatch &batch)
{
    bool any_err=false;
    /* Always unpin every mapping first, even if an error or poison occurred while unlocked. */
    for(size_t i=0;i<batch.acquire_count;++i) {
        const auto &it=batch.acquires[i];
        if(it.vm && it.vm->finishAcquireItem(it.vm_handle,it.gpu_write_dec,it.status)!=kIOReturnSuccess)
            any_err=true;
    }
    IOReturn result=kIOReturnSuccess;
    for(size_t i=0;i<batch.job_count;++i) {
        Job *job=batch.jobs[i];
        if(!job)continue;
        job->retiring=false;
        if(!any_err && !poisoned_) {
            const IOReturn st=release(*job,ReleaseMode::CacheAcquired);
            if(st) {any_err=true;result=st;}
            else ++stats_.completed;
        }
    }
    if(batch.job_count)retire_batch_active_=false;
    batch.job_count=0;batch.acquire_count=0;
    if(any_err && !poisoned_)result=poison();
    else if(poisoned_ && !result)result=kIOReturnNotReady;
    if(!poisoned_) {
        driveSwitch(nullptr);
        checkDisplayWatch(false);
    }
    return result;
}
bool NativeAdrenoSubmit::madeProgress(unsigned index)
{
    HangProgress &check=hang_[index];
    if(check.retries>=3)return false;
    uint32_t state[6]={};
    if(ring(index)->progressState(state))return false;
    bool progress=false;
    for(unsigned i=0;i<6;++i)if(state[i]!=check.cp[i])progress=true;
    for(unsigned i=0;i<6;++i)check.cp[i]=state[i];
    uint32_t bv[5]{};
    const bool valid=ring(index)->bvProgressState(bv)==kIOReturnSuccess;
    if(valid) {
        for(unsigned i=0;i<5;++i)if(bv[i]!=check.bv[i])progress=true;
        for(unsigned i=0;i<5;++i)check.bv[i]=bv[i];
    }
    check.bv_valid=valid;
    if(!progress)return false;
    ++check.retries;
    return true;
}

void NativeAdrenoSubmit::noteSwitchTimeout(uint32_t reason)
{
    if(preempt_dead_)return;
    /* Freeze before progress/stall helpers, late completion, recovery or reset.
     * Idle pointers do not suppress SQE inspection: STOP can hang at an empty ring. */
    const uint32_t evidence_slot=__atomic_load_n(&switch_evidence_ready,__ATOMIC_RELAXED);
    if(evidence_slot<NativeAdrenoSwitchEvidenceSlots &&
        preempt_.captureTimeoutEvidence(reason,&switch_evidence[evidence_slot]))
        __atomic_store_n(&switch_evidence_ready,evidence_slot+1,__ATOMIC_RELEASE);
    uint32_t progress[6]={};
    const IOReturn progress_status=ring(preempt_.loaded())->progressState(progress);
    const uint32_t n=__atomic_load_n(&native_adreno_switch_timeouts,__ATOMIC_RELAXED);
    if(n<2) {
        uint32_t words[NativeAdrenoRingStallWords]={};
        const IOReturn stall_status=ring(preempt_.loaded())->stallState(words);
        volatile uint32_t *row=native_adreno_switch_timeout[n];
        for(uint32_t i=0;i<NativeAdrenoRingStallWords && i<24;++i)row[i]=words[i];
        for(uint32_t i=0;i<6;++i)row[24+i]=progress[i];
        uint32_t *const detail=switch_timeout_detail[n];
        detail[0]=reason;detail[2]=uint32_t(progress_status);detail[3]=uint32_t(stall_status);
        detail[1]=preempt_.noteTimeout(progress,detail+4)?1u:0u;
        for(unsigned i=0;i<2;++i) {
            detail[38+3*i]=ring(i)->writePointer();
            detail[39+3*i]=ring(i)->current()?1u:0u;
            detail[40+3*i]=ring(i)->restorePending()?1u:0u;
        }
        __atomic_store_n(&switch_timeout_ready,n+1,__ATOMIC_RELEASE);
    } else {
        (void)preempt_.noteTimeout(progress);
    }
    /* Do not wrap and reopen the immutable first-two slots after UINT32_MAX. */
    __atomic_store_n(&native_adreno_switch_timeouts,n==UINT32_MAX?n:n+1,__ATOMIC_RELEASE);
    markPreemptDead(reason);
}

IOReturn NativeAdrenoSubmit::hangCheck(bool *hung)
{
    if(!hung)return kIOReturnBadArgument;*hung=false;
    if(!attached_)return kIOReturnNotReady;
    if(gbif_reset_pending_) {
        *hung=true;
        return kIOReturnSuccess;
    }
    if(poisoned_)return kIOReturnNotReady;
    unsigned index=0;
    if(preemption()) {
        if(preempt_.inFlight() && !preempt_dead_)driveSwitch(nullptr);
        bool read_error=false;
        if(preempt_.inFlight() && !completeSwitch(&read_error) && preempt_.inFlight()) {
            if(!preempt_.timedOut(PreemptSwitchTimeoutUs))return kIOReturnSuccess;
            const Job *const waiting=pendingOn(preempt_.target());
            native_adreno_stall_hang=0;
            snapshot(waiting?waiting->fence:preempt_.target(),fence_issued_,clock_now_?clock_now_(clock_cookie_):0,0,ring(preempt_.loaded()));
            noteSwitchTimeout(read_error?8:2);
            stranded_=true;*hung=true;++stats_.hangs;
            native_adreno_stall_hang=(uint32_t)stats_.hangs;
            return kIOReturnSuccess;
        }
        index=preempt_.loaded();
        const Job *const queued=pendingOn(1-index);
        const uint64_t now=clock_now_?clock_now_(clock_cookie_):0;
        const bool aged=queued && !preempt_.inFlight() && !pendingOn(index) && now &&
            queued->submit_us && now-queued->submit_us>PreemptStrandedUs;
        if(preempt_dead_ || aged) {
            if(queued) {
                native_adreno_stall_hang=0;
                snapshot(queued->fence,fence_issued_,now,0,ring(queued->ring));
            }
            if(!preempt_dead_)markPreemptDead(3);
            stranded_=true;*hung=true;++stats_.hangs;
            if(queued)native_adreno_stall_hang=(uint32_t)stats_.hangs;
            return kIOReturnSuccess;
        }
    }
    NativeAdrenoRing *const active=ring(index);
    const uint32_t last=active->lastSubmitted();
    if(!last)return kIOReturnSuccess;
    uint32_t fence=0;
    if(active->observeFence(last,nullptr,0,&fence)==NativeAdrenoRingFencePoisoned)return poison();
    HangProgress &check=hang_[index];
    if(fence!=check.fence) {check.fence=fence;check.retries=0;return kIOReturnSuccess;}
    if(fence>=last || madeProgress(index))return kIOReturnSuccess;
    check.retries=0;++stats_.hangs;*hung=true;
    native_adreno_stall_hang=0;
    snapshot(fence+1,last,clock_now_?clock_now_(clock_cookie_):0,0,active);
    native_adreno_stall_hang=(uint32_t)stats_.hangs;
    return kIOReturnSuccess;
}

bool NativeAdrenoSubmit::failedFence(uint32_t fence) const
{
    for(size_t i=0;i<failed_count_;++i)if(failed_fences_[i]==fence)return true;
    return false;
}

extern "C" {static uint32_t adreno_reset_epoch=1;}
extern "C" uint32_t native_adreno_reset_epoch()
{
    return __atomic_load_n(&adreno_reset_epoch,__ATOMIC_ACQUIRE);
}

bool NativeAdrenoSubmit::reserveFailedFences(size_t extra)
{
    if(failed_capacity_-failed_count_>=extra)return true;
    if(extra>SIZE_MAX/sizeof(uint32_t)-failed_count_)return false;
    const size_t count=failed_count_+extra;
    uint32_t *ids=IONewData(uint32_t,count);
    if(!ids)return false;
    for(size_t i=0;i<failed_count_;++i)ids[i]=failed_fences_[i];
    if(failed_fences_)IODeleteData(failed_fences_,uint32_t,failed_capacity_);
    failed_fences_=ids;failed_capacity_=count;
    return true;
}

IOReturn NativeAdrenoSubmit::recoverDual(NativeAdrenoRestart restart,void *cookie,
    const NativeAdrenoRingClock *clock,NativeAdrenoRecovery *out)
{
    const bool unreachable=stranded_ && !out->fault_status;
    stranded_=false;last_stranded_=unreachable;
    if(!out->fault_status && preempt_.inFlight() && completeSwitch()) {
        if(unreachable && stats_.hangs) --stats_.hangs;
        last_stranded_=false;
        out->completed_late=true;
        return kIOReturnSuccess;
    }

    const unsigned loaded=preempt_.loaded();
    uint32_t done[2]={},last[2]={};
    for(unsigned i=0;i<2;++i) {
        last[i]=ring(i)->lastSubmitted();
        if(ring(i)->fenceValue(&done[i]) || done[i]>last[i])return poison();
    }
    const unsigned blocked=preempt_.inFlight()?preempt_.target():loaded;
    uint32_t oldest[2]={};
    for(const auto &job:jobs_)if(job.active && job.fence>done[job.ring] &&
        (!oldest[job.ring] || job.fence<oldest[job.ring]))oldest[job.ring]=job.fence;
    out->fence=unreachable && !preempt_.inFlight() && oldest[1-loaded]?
        oldest[1-loaded]:oldest[blocked];

    for(auto &job:jobs_)if(job.active && done[job.ring]>=job.fence) {
        IOReturn status=release(job);
        if(status)return status;
        ++stats_.completed;
    }
    // A job may consume another VM's output through imported buffers or
    // shared events. Replay only if every unresolved job can be replayed.
    bool abort_all=false;
    for(const auto &job:jobs_)if(job.active &&
        (job.fence<=exposed_through_[job.ring] || job.vm->unusable())) {
        abort_all=true;
        break;
    }
    size_t aborted=0;
    uint32_t replay_first=0;
    for(auto &job:jobs_)if(job.active) {
        job.abort_on_reset=abort_all;
        if(job.abort_on_reset)++aborted;
        else if(!replay_first || job.fence<replay_first)replay_first=job.fence;
    }
    if(!reserveFailedFences(aborted))return poison();

    const uint32_t ring_last=last[0]>last[1]?last[0]:last[1];
    const uint32_t newest=ring_last>fence_issued_?ring_last:fence_issued_;
    const uint32_t floor=replay_first?replay_first-1:newest;
    out->completed=floor;
    recovery_info_[0]=9;recovery_info_[1]=last[0];recovery_info_[2]=last[1];recovery_info_[3]=loaded;
    native_adreno_recover_trace[2]=floor;native_adreno_recover_trace[3]=newest;
    // An even epoch blocks new direct scanout until recovery has succeeded.
    __atomic_add_fetch(&adreno_reset_epoch,1,__ATOMIC_ACQ_REL);
    IOReturn status=restart(cookie,ring(0),floor);
    out->status=status;
    if(status) {native_adreno_recover_trace[0]=2;native_adreno_recover_trace[1]=uint32_t(status);return poison();}
    if(ring(1)->restartSecondary(floor))return poison();
    low_service_us_=low_slice_until_=0;aging_grant_=false;
    ring(0)->setCurrent(true);ring(1)->setCurrent(false);
    for(unsigned i=0;i<2;++i) {
        exposed_through_[i]=floor;
        hang_[i]={};
        const uint64_t ttbr0=vm_->ttbr0();
        if(table_mode_==2)ring(i)->tableInstalled(ttbr0);
        if(ring(i)->resetExecutedTable(ttbr0) ||
            ring(i)->writePreemptRecord(preempt_setup_.pages.record_cpu[i]) ||
            !NativeAdrenoPreempt::writeSmmuInfo(preempt_setup_.pages.smmu_cpu[i],ttbr0,uint32_t(ttbr0>>48),0))
            return poison();
    }
    if(preempt_.restart(0))return poison();
    preempt_dead_=false;dead_reason_=0;
    // Clearing the in-flight failure does not make the reset CP preemptible.
    // A low-priority first job must execute on ring 0, not trigger a switch
    // from its bare initialization stream. Keep the dual-ring fence ledger.
    single_ring_after_reset_=true;
    if(table_mode_) {
        if(!write_table_ || write_table_(table_cookie_,vm_->ttbr0()))return poison();
        table_vm_=vm_;
    }
    poisoned_=false;
    if(unreachable)++rescues_;

    for(auto &job:jobs_)if(job.active && job.abort_on_reset) {
        failed_fences_[failed_count_++]=job.fence;
        status=release(job,ReleaseMode::Cancelled);
        if(status)return status;
    }
    // The framed ring accepts increasing IDs with gaps. Preserve the original
    // fences and emit no fake completion packets for cancelled or retired IDs.
    for(uint32_t previous=floor;replay_first;) {
        Job *job=nullptr;
        for(auto &candidate:jobs_)if(candidate.active && candidate.fence>previous &&
            (!job || candidate.fence<job->fence))job=&candidate;
        if(!job)break;
        const uint32_t next=job->fence;
        previous=next;
        status=useVmForReplay(job->vm,clock,floor);
        if(status) {
            out->status=status;
            native_adreno_recover_trace[0]=5;native_adreno_recover_trace[1]=uint32_t(status);
            return poison();
        }
        ring(0)->useContext(job->context);
        uint32_t value=0;
        job->ring=0;noteFence(next,0);
        exposed_through_[0]=next;
        status=ring(0)->submitFramed(job->words,job->word_count,next,&value);
        if(status || value!=next)return poison();
        if(job->replays<255)++job->replays;
        job->replay_us=clock && clock->now_us?clock->now_us(clock->cookie):0;
        ++out->replayed;
    }
    __atomic_add_fetch(&adreno_reset_epoch,1,__ATOMIC_RELEASE);
    ++stats_.restarts;++recovery_epoch_;
    bumpSurfaceGenOverflow();checkDisplayWatch(true);
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoSubmit::recover(NativeAdrenoRestart restart,void *cookie,const NativeAdrenoRingClock *clock,
    NativeAdrenoRecovery *out,uint32_t fault_status)
{
    if(!out)return kIOReturnBadArgument;*out={};out->fault_status=fault_status;
    if(!attached_ || (poisoned_ && !gbif_reset_pending_))return kIOReturnNotReady;
    if(!restart)return kIOReturnUnsupported;
    // Consume the special recovery permission. An unsafe or failed reset
    // leaves the submitter disabled and must not loop in the watchdog.
    const bool gbifReset=gbif_reset_pending_;
    gbif_reset_pending_=false;
    if(gbifReset)++stats_.hangs;
    if(preemption())return recoverDual(restart,cookie,clock,out);
    const uint32_t last=ring(0)->lastSubmitted();
    uint32_t fence=0;
    const IOReturn fr=ring(0)->fenceValue(&fence);
    native_adreno_recover_trace[2]=fence;native_adreno_recover_trace[3]=last;
    if(fr || fence>last) {native_adreno_recover_trace[0]=1;native_adreno_recover_trace[1]=uint32_t(fr);return poison();}
    for(auto &job:jobs_)if(job.active && job.fence<=fence) {
        IOReturn status=release(job);if(status)return status;
        ++stats_.completed;
    }
    const uint32_t hung=fence<last?fence+1:fence;
    Job *guilty=fence<last?find(hung):nullptr;
    out->fence=hung;
    // A shared halt failure is a driver fault. Every unresolved single-ring
    // job was already exposed to the CP and may depend on partial GPU writes.
    const uint32_t resetFence=gbifReset?last:hung;
    const size_t abortCount=gbifReset?outstanding():(guilty?1u:0u);
    if(!reserveFailedFences(abortCount))return kIOReturnNoMemory;
    if(guilty && !gbifReset) {
        NativeAdrenoVm *vm=guilty->vm?guilty->vm:vm_;
        vm->noteHang();out->guilty=vm;
    }
    recovery_info_[0]=out->guilty?0:9;recovery_info_[1]=last;recovery_info_[2]=0;recovery_info_[3]=0;
    __atomic_add_fetch(&adreno_reset_epoch,1,__ATOMIC_ACQ_REL);
    IOReturn status=restart(cookie,ring(0),resetFence);
    out->status=status;
    if(status) {native_adreno_recover_trace[0]=2;native_adreno_recover_trace[1]=uint32_t(status);return poison();}
    poisoned_=false;hang_[0].fence=resetFence;hang_[0].retries=0;
    if(gbifReset) {
        for(auto &job:jobs_)if(job.active) {
            failed_fences_[failed_count_++]=job.fence;
            status=release(job,ReleaseMode::Cancelled);if(status)return status;
        }
    } else if(guilty) {
        failed_fences_[failed_count_++]=hung;
        status=release(*guilty,ReleaseMode::Cancelled);if(status)return status;
    }
    /* The GPU is idle after the restart's CP init: the CPU installs the kernel table, and each replayed job switches to its own. */
    if(table_mode_) {
        if(!write_table_) {native_adreno_recover_trace[0]=3;native_adreno_recover_trace[1]=0;return poison();}
        status=write_table_(table_cookie_,vm_->ttbr0());
        if(status) {native_adreno_recover_trace[0]=3;native_adreno_recover_trace[1]=uint32_t(status);return poison();}
        if(table_mode_==2)ring(0)->tableInstalled(vm_->ttbr0());
        table_vm_=vm_;
    }
    uint32_t nop=0;
    if(AdrenoPM4Type7(0x10,0,&nop)!=AdrenoPM4Success) {native_adreno_recover_trace[0]=4;return poison();}   /* CP_NOP */
    for(uint32_t next=resetFence+1;next && next<=last;++next) {
        Job *job=find(next);
        NativeAdrenoVm *vm=job && job->vm?job->vm:vm_;
        const bool run=job && !vm->unusable() && job->word_count;
        status=useVmForReplay(vm,clock,hung);
        if(status) {
            out->status=status;
            native_adreno_recover_trace[0]=5;native_adreno_recover_trace[1]=uint32_t(status);
            return poison();
        }
        ring(0)->useContext(job?job->context:0);
        uint32_t value=0;
        status=ring(0)->submitFramed(run?job->words:&nop,run?job->word_count:1,&value);
        if(status || value!=next) {native_adreno_recover_trace[0]=6;native_adreno_recover_trace[1]=status?uint32_t(status):value;return poison();}
        if(job) {
            if(job->replays<255)++job->replays;
            job->replay_us=clock && clock->now_us?clock->now_us(clock->cookie):0;
        }
        ++out->replayed;
    }
    ++stats_.restarts;
    __atomic_add_fetch(&adreno_reset_epoch,1,__ATOMIC_RELEASE);
    ++recovery_epoch_;
    bumpSurfaceGenOverflow();
    checkDisplayWatch(true);
    return kIOReturnSuccess;
}

void NativeAdrenoSubmit::markPreemptDead(uint32_t reason) {
    if(!preempt_dead_) {preempt_dead_=true;dead_reason_=reason;++recovery_epoch_;bumpSurfaceGenOverflow();checkDisplayWatch(true);}
}

void NativeAdrenoSubmit::resetSurfaceGenTable()
{
    memset(surface_gen_,0,sizeof(surface_gen_));
    surface_gen_overflow_=1;
    surface_gen_lru_=0;
}

void NativeAdrenoSubmit::bumpSurfaceGenOverflow()
{
    if(++surface_gen_overflow_==0)surface_gen_overflow_=1;
}

void NativeAdrenoSubmit::recordSurfaceWrites(const NativeAdrenoWriteTarget *writes,uint8_t count,bool complete)
{
    if(!complete || global_imports_.hasPartialAlias()) {
        bumpSurfaceGenOverflow();
        return;
    }
    for(uint8_t i=0;i<count;++i) {
        const NativeAdrenoWriteTarget &w=writes[i];
        if(!w.first_pa && !w.mid_pa && !w.last_pa)continue;
        uint32_t free_idx=SurfaceGenSlots;
        uint32_t oldest_idx=0;
        uint32_t oldest_lru=UINT32_MAX;
        bool matched=false;
        for(uint32_t s=0;s<SurfaceGenSlots;++s) {
            SurfaceGenEntry &e=surface_gen_[s];
            if(e.gen!=0 && e.first_pa==w.first_pa && e.mid_pa==w.mid_pa && e.last_pa==w.last_pa && e.byte_len==w.byte_len) {
                if(++e.gen==0) {e.gen=1;bumpSurfaceGenOverflow();}
                e.lru=++surface_gen_lru_;
                matched=true;
                break;
            }
            if(e.gen==0) {
                if(free_idx==SurfaceGenSlots)free_idx=s;
            } else if(e.lru<oldest_lru) {
                oldest_lru=e.lru;
                oldest_idx=s;
            }
        }
        if(matched)continue;
        if(free_idx<SurfaceGenSlots) {
            surface_gen_[free_idx]={w.first_pa,w.mid_pa,w.last_pa,w.byte_len,1u,++surface_gen_lru_};
        } else {
            bumpSurfaceGenOverflow();
            surface_gen_[oldest_idx]={w.first_pa,w.mid_pa,w.last_pa,w.byte_len,1u,++surface_gen_lru_};
        }
    }
}

uint64_t NativeAdrenoSubmit::querySurfaceGen(uint64_t first_pa,uint64_t mid_pa,uint64_t last_pa,uint64_t byte_len) const
{
    if(!attached_ || poisoned_ || (!first_pa && !mid_pa && !last_pa))return 0;
    for(uint32_t s=0;s<SurfaceGenSlots;++s) {
        const SurfaceGenEntry &e=surface_gen_[s];
        if(e.gen!=0 && e.first_pa==first_pa && e.mid_pa==mid_pa && e.last_pa==last_pa && e.byte_len==byte_len)
            return ((uint64_t)surface_gen_overflow_<<32)|(uint64_t)e.gen;
    }
    return ((uint64_t)surface_gen_overflow_<<32);
}
