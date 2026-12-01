/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoPreempt.h"
#include <IOKit/IOLib.h>

/* Pinned definitions, all from registers/adreno/a6xx.xml (dword register indices) and a6xx_preempt.c:
 *   CP_CONTEXT_SWITCH_CNTL 0x08a0, CP_CONTEXT_SWITCH_SMMU_INFO 0x08a1, CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR 0x08a3,
 *   RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE 0x8e50.
 * The control word: STOP at bit 0, LEVEL at bits 6..7, USES_GMEM at bit 8, SKIP_SAVE_RESTORE at bit 9 (a6xx_cp_context_switch_cntl).
 * a6xx_preempt_trigger writes LEVEL(1) | USES_GMEM | SKIP_SAVE_RESTORE | STOP with the incoming ring's SMMU info and record
 * already programmed, and keeps the GPU awake with GMU_PWR_COL_PREEMPT_KEEPALIVE until a6xx_preempt_irq finds STOP cleared.
 * A record's magic is A6XX_PREEMPT_RECORD_MAGIC 0xAE399D6E (a6xx_gpu.h) and the SMMU info's GEN7_CP_SMMU_INFO_MAGIC 0x241350d5. */
enum : uint32_t {
    PreemptCntl = 0x08a0,
    PreemptSmmuInfo = 0x08a1,
    PreemptRestoreAddr = 0x08a3,
    PreemptGmemSaveRestore = 0x8e50,
    CntlStop = 1u << 0,
    CntlLevel1 = 1u << 6,
    CntlUsesGmem = 1u << 8,
    CntlSkipSaveRestore = 1u << 9,
    RecordMagic = 0xAE399D6Eu,
    SmmuInfoMagic = 0x241350d5u,
    GmuPreemptKeepalive = 0x1f8c4,   /* a6xx_gmu.xml GMU_PWR_COL_PREEMPT_KEEPALIVE (dword offset in the GMU's window) */
    RecordCntlOffset = 16,      /* magic, info, errno, data, cntl */
    RecordRptrOffset = 20,
    RecordWptrOffset = 24,
    RecordRptrAddrOffset = 32,
    RecordRbaseOffset = 40,
    RecordCounterOffset = 48,
    RecordBvRptrAddrOffset = 56
};
extern "C" {volatile uint32_t native_adreno_switch_log[NativeAdrenoSwitchLogRows][NativeAdrenoSwitchLogWords];volatile uint32_t native_adreno_switch_count;}
enum : uint32_t {RegRbbmStatus=0x0210,RegRbbmInt0Status=0x0201,RegCpHwFault=0x0821,RegCpRbRptr=0x0806,RegCpRbWptr=0x0807};
enum : uint32_t {SwitchCompleted=1,SwitchTimedOut=2,SwitchRefused=3,SwitchReset=4};
static void put32(uint8_t *at,uint32_t value)
{
    at[0]=(uint8_t)value;at[1]=(uint8_t)(value>>8);at[2]=(uint8_t)(value>>16);at[3]=(uint8_t)(value>>24);
}
static void put64(uint8_t *at,uint64_t value)
{
    put32(at,(uint32_t)value);put32(at+4,(uint32_t)(value>>32));
}
static uint32_t get32(const volatile uint8_t *at)
{
    return uint32_t(at[0])|uint32_t(at[1])<<8|uint32_t(at[2])<<16|uint32_t(at[3])<<24;
}
bool NativeAdrenoPreempt::writeRecord(uint8_t *record,uint64_t rbase,uint64_t rptr_addr,uint64_t bv_rptr_addr,uint32_t cntl,uint32_t wptr)
{
    if(!record || !rbase || !rptr_addr)return false;
    put32(record+0,RecordMagic);
    put32(record+4,0);              /* info: written by the CP */
    put32(record+8,0);              /* errno: written by the CP */
    put32(record+12,0);             /* data: the YIELD and SET_MARKER payload, written by the CP */
    put32(record+RecordCntlOffset,cntl);
    put32(record+RecordRptrOffset,0);
    put32(record+RecordWptrOffset,wptr);
    put32(record+28,0);
    put64(record+RecordRptrAddrOffset,rptr_addr);
    put64(record+RecordRbaseOffset,rbase);
    put64(record+RecordCounterOffset,0);   /* the preemption counters: 0 disables the block, as msm's A7XX rings do */
    put64(record+RecordBvRptrAddrOffset,bv_rptr_addr);
    return true;
}
bool NativeAdrenoPreempt::setRecordWptr(uint8_t *record,uint32_t wptr)
{
    if(!record)return false;
    put32(record+RecordWptrOffset,wptr);
    return true;
}
uint32_t NativeAdrenoPreempt::recordWord(const uint8_t *record,uint32_t byte_offset)
{
    return record && byte_offset<=64-sizeof(uint32_t)?get32(record+byte_offset):0;
}
uint32_t NativeAdrenoPreempt::recordWptr(const uint8_t *record)
{
    return record?get32(record+RecordWptrOffset):0;
}
bool NativeAdrenoPreempt::writeSmmuInfo(uint8_t *page,uint64_t ttbr0,uint32_t asid,uint32_t context_idr)
{
    if(!page || !ttbr0)return false;
    put32(page+0,SmmuInfoMagic);
    put32(page+4,0);
    put64(page+8,ttbr0);
    put32(page+16,asid);
    put32(page+20,context_idr);
    put32(page+24,0);               /* context_bank: the GPU's bank is 0 */
    return true;
}
IOReturn NativeAdrenoPreempt::attach(const NativeAdrenoPreemptIo *io,const NativeAdrenoPreemptRings &rings,
    uint32_t loaded,uint64_t (*now)(void *),void *clock)
{
    if(attached_)return kIOReturnBusy;
    if(!io || !io->write32 || !io->read32 || !io->barrier || !io->gmu_write32 || !now)return kIOReturnBadArgument;
    if(loaded>=NativeAdrenoPreemptRingCount)return kIOReturnBadArgument;
    for(uint32_t i=0;i<NativeAdrenoPreemptRingCount;++i)
        if(!rings.record[i] || !rings.smmu_info[i])return kIOReturnBadArgument;
    io_=*io;rings_=rings;loaded_=loaded;next_=loaded;armed_=false;timed_out_=false;
    now_us_=now;clock_cookie_=clock;
    const IOReturn status=programSwitchRegisters();
    if(status)return status;
    attached_=true;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoPreempt::programSwitchRegisters()
{
    /* a6xx_preempt_hw_init: enable GMEM save/restore with no SMMU switch pending. */
    if(io_.write32(io_.cookie,PreemptGmemSaveRestore,1) ||
        io_.write32(io_.cookie,PreemptSmmuInfo,0) || io_.write32(io_.cookie,PreemptSmmuInfo+1,0) ||
        io_.barrier(io_.cookie))return kIOReturnIOError;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoPreempt::restart(uint32_t ring)
{
    if(!attached_)return kIOReturnNotReady;
    if(ring>=NativeAdrenoPreemptRingCount)return kIOReturnBadArgument;
    if(event_) {
        // The hardware is already reset. Keep the pre-reset row and leave its end registers unavailable.
        ++stats_.faulted;
        closeEvent(SwitchReset,false);
    }
    loaded_=ring;next_=ring;armed_=false;timed_out_=false;
    if(!releaseKeepalive())return kIOReturnIOError;
    return programSwitchRegisters();
}
IOReturn NativeAdrenoPreempt::detach()
{
    if(!attached_)return kIOReturnNotReady;
    if(armed_)return kIOReturnBusy;
    if(!releaseKeepalive())return kIOReturnIOError;
    attached_=false;io_={};return kIOReturnSuccess;
}
/* Both rings' records as the CPU sees them: read pointer, write pointer, errno, info. */
void NativeAdrenoPreempt::snapshot(volatile uint32_t *row,unsigned first) const
{
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ volatile("dsb sy":::"memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // Host tests use regular RAM for the record.
#endif
    for(unsigned r=0;r<NativeAdrenoPreemptRingCount;++r) {
        const uint8_t *rec=rings_.record_cpu[r];
        row[first+r*4+0]=recordWord(rec,20);row[first+r*4+1]=recordWord(rec,24);
        row[first+r*4+2]=recordWord(rec,8);row[first+r*4+3]=recordWord(rec,4);
    }
}
volatile uint32_t *NativeAdrenoPreempt::openEvent(uint32_t to)
{
    const uint32_t n=native_adreno_switch_count;
    volatile uint32_t *row=native_adreno_switch_log[n&(NativeAdrenoSwitchLogRows-1)];
    for(unsigned i=0;i<NativeAdrenoSwitchLogWords;++i)row[i]=0;
    const uint64_t now=now_us_?now_us_(clock_cookie_):0;
    row[0]=n+1;row[1]=uint32_t(now);row[2]=uint32_t(now>>32);
    row[5]=loaded_|to<<8;
    snapshot(row,12);
    native_adreno_switch_count=n+1;
    return row;
}
void NativeAdrenoPreempt::closeEvent(uint32_t outcome,bool sampleEnd)
{
    volatile uint32_t *row=event_;
    if(!row)return;
    const uint64_t now=now_us_?now_us_(clock_cookie_):0;
    row[3]=uint32_t(now);row[4]=uint32_t(now>>32);
    row[5]=(row[5]&0xffffu)|outcome<<16;
    if(sampleEnd) {
        uint32_t v=UINT32_MAX;
        row[7]=readCntl();
        row[8]=io_.read32(io_.cookie,RegRbbmStatus,&v)?UINT32_MAX:v;
        row[9]=io_.read32(io_.cookie,RegRbbmInt0Status,&v)?UINT32_MAX:v;
        row[10]=io_.read32(io_.cookie,RegCpHwFault,&v)?UINT32_MAX:v;
        uint32_t rptr=0xffff,wptr=0xffff;
        if(!io_.read32(io_.cookie,RegCpRbRptr,&v))rptr=v&0xffff;
        if(!io_.read32(io_.cookie,RegCpRbWptr,&v))wptr=v&0xffff;
        row[11]=rptr|wptr<<16;
        snapshot(row,20);
    } else {
        for(unsigned i=7;i<12;++i)row[i]=UINT32_MAX;
        for(unsigned i=20;i<28;++i)row[i]=UINT32_MAX;
    }
    event_=nullptr;evidence_valid_=false;
}
static void evidenceTime(uint32_t out[2],uint64_t value)
{
    out[0]=uint32_t(value);out[1]=uint32_t(value>>32);
}
static uint32_t diagnosticRead32(const volatile uint8_t *at)
{
    /* Production record/SMMU mappings are page aligned; capturePages accepts only
     * aligned mappings and uses 4-byte offsets. One volatile word load avoids
     * combining bytes across a GPU write. The whole capture is still non-atomic. */
    return *reinterpret_cast<const volatile uint32_t *>(at);
}
void NativeAdrenoPreempt::capturePages(NativeAdrenoPreemptPages *out) const
{
    *out={};
    for(unsigned r=0;r<2;++r) {
        for(unsigned i=0;i<16;++i)out->record[r][i]=UINT32_MAX;
        for(unsigned i=0;i<7;++i)out->smmu[r][i]=UINT32_MAX;
    }
    out->barrier_status=io_.barrier(io_.cookie);
    if(out->barrier_status)return;
    for(unsigned r=0;r<2;++r) {
        if(rings_.record_cpu[r] && !(reinterpret_cast<uintptr_t>(rings_.record_cpu[r])&3u)) {
            for(unsigned i=0;i<16;++i)out->record[r][i]=diagnosticRead32(rings_.record_cpu[r]+4*i);
            out->valid_mask|=1u<<r;
        }
        if(rings_.smmu_cpu[r] && !(reinterpret_cast<uintptr_t>(rings_.smmu_cpu[r])&3u)) {
            for(unsigned i=0;i<7;++i)out->smmu[r][i]=diagnosticRead32(rings_.smmu_cpu[r]+4*i);
            out->valid_mask|=4u<<r;
        }
    }
}
void NativeAdrenoPreempt::beginEvidence(const NativeAdrenoPublishedTail &tail)
{
    evidence_={};evidence_.version=NativeAdrenoSwitchEvidenceVersion;
    evidence_.word_count=NativeAdrenoSwitchEvidenceWords;
    evidence_.sequence=event_[0];evidence_.from_ring=event_[5]&255u;evidence_.to_ring=(event_[5]>>8)&255u;
    evidence_.clock_present=now_us_?1:0;
    evidence_.trigger_us[0]=event_[1];evidence_.trigger_us[1]=event_[2];
    evidence_.published_tail=tail;
    for(unsigned r=0;r<2;++r) {
        evidenceTime(evidence_.record_iova[r],rings_.record[r]);
        evidenceTime(evidence_.smmu_iova[r],rings_.smmu_info[r]);
    }
    capturePages(&evidence_.before);
    evidence_valid_=true;
}
bool NativeAdrenoPreempt::captureTimeoutEvidence(uint32_t reason,NativeAdrenoSwitchEvidence *out)
{
    if(!out || !armed_ || !event_ || !evidence_valid_ || evidence_captured_)return false;
    evidence_captured_=true;evidence_.reason=reason;
    evidenceTime(evidence_.begin_us,now_us_?now_us_(clock_cookie_):0);
    static const uint32_t regs[NativeAdrenoEvidenceRegs]={0x08a0,0x08a1,0x08a2,0x08a3,0x08a4,0x08ab,0x0806,0x0807,0x08a0};
    evidence_.register_valid_mask=0;
    for(unsigned i=0;i<NativeAdrenoEvidenceRegs;++i) {
        evidence_.registers[i]=UINT32_MAX;evidence_.register_status[i]=-1;
    }
    for(unsigned i=0;i<NativeAdrenoEvidenceRegs-1;++i) {
        uint32_t value=UINT32_MAX;
        evidence_.register_status[i]=io_.read32(io_.cookie,regs[i],&value);
        if(!evidence_.register_status[i]) {evidence_.registers[i]=value;evidence_.register_valid_mask|=1u<<i;}
    }
    NativeAdrenoSqeSnapshotInit(&evidence_.sqe);
    evidence_.sqe_status=io_.sqe_snapshot?io_.sqe_snapshot(io_.cookie,&evidence_.sqe):-1;
    capturePages(&evidence_.after);
    uint32_t value=UINT32_MAX;
    evidence_.register_status[8]=io_.read32(io_.cookie,regs[8],&value);
    if(!evidence_.register_status[8]) {evidence_.registers[8]=value;evidence_.register_valid_mask|=1u<<8;}
    evidenceTime(evidence_.end_us,now_us_?now_us_(clock_cookie_):0);
    *out=evidence_;
    return true;
}
bool NativeAdrenoPreempt::noteTimeout(const uint32_t progress[6],uint32_t *event_out)
{
    if(!armed_ || !event_)return false;
    const volatile uint32_t *const closed=event_;
    if(progress)for(unsigned i=0;i<6;++i)event_[28+i]=progress[i];
    timed_out_=true;
    ++stats_.faulted;
    closeEvent(SwitchTimedOut);
    if(event_out)for(unsigned i=0;i<NativeAdrenoSwitchLogWords;++i)event_out[i]=closed[i];
    return true;
}
bool NativeAdrenoPreempt::trigger(uint32_t ring,bool uses_gmem,
    void (*capture_tail)(void *,NativeAdrenoPublishedTail *),void *tail_cookie,bool *ready,bool capture_evidence)
{
    if(ready)*ready=false;
    if(!attached_ || armed_ || ring>=NativeAdrenoPreemptRingCount || ring==loaded_)return false;
    // A failed rollback can leave a vote on the GMU. Retry clearing it
    // before programming another switch, and remember an uncertain set.
    if(!releaseKeepalive())return false;
    keepalive_=true;
    if(io_.gmu_write32(io_.gmu_cookie,GmuPreemptKeepalive,1)) {
        releaseKeepalive();
        return false;
    }
    if(io_.barrier(io_.cookie)) {releaseKeepalive();return false;}
    const uint64_t info=rings_.smmu_info[ring],record=rings_.record[ring];
    event_=openEvent(ring);
    evidence_valid_=false;evidence_captured_=false;
    if(capture_evidence) {
        NativeAdrenoPublishedTail tail{};
        tail.hw_rptr=tail.hw_wptr=tail.first=UINT32_MAX;
        tail.read_status[0]=tail.read_status[1]=tail.barrier_status=-1;
        for(auto &word:tail.words)word=UINT32_MAX;
        if(capture_tail) {
            const uint64_t begin=now_us_(clock_cookie_);
            capture_tail(tail_cookie,&tail);
            evidenceTime(tail.begin_us,begin);
            evidenceTime(tail.end_us,now_us_(clock_cookie_));
        }
        beginEvidence(tail);
    }
    if(io_.write32(io_.cookie,PreemptSmmuInfo,(uint32_t)info) ||
        io_.write32(io_.cookie,PreemptSmmuInfo+1,(uint32_t)(info>>32)) ||
        io_.write32(io_.cookie,PreemptRestoreAddr,(uint32_t)record) ||
        io_.write32(io_.cookie,PreemptRestoreAddr+1,(uint32_t)(record>>32)))
        {++stats_.faulted;closeEvent(SwitchRefused);releaseKeepalive();return false;}
    if(io_.barrier(io_.cookie)) {++stats_.faulted;closeEvent(SwitchRefused);releaseKeepalive();return false;}
    const uint32_t cntl=CntlStop|CntlLevel1|CntlSkipSaveRestore|(uses_gmem?CntlUsesGmem:0);
    // Submit and completion are serialized by the caller's lock. Record the new switch before ringing the doorbell.
    next_=ring;armed_=true;
    trigger_us_=now_us_(clock_cookie_);
    if(evidence_valid_)evidenceTime(evidence_.trigger_us,trigger_us_);
    if(io_.write32(io_.cookie,PreemptCntl,cntl)) {
        armed_=false;next_=loaded_;
        ++stats_.faulted;closeEvent(SwitchRefused);releaseKeepalive();
        return false;
    }
    const uint32_t observed=readCntl();
    event_[6]=observed;
    if(ready)*ready=!(observed&CntlStop);
    ++stats_.triggers;
    return true;
}
bool NativeAdrenoPreempt::timedOut(uint32_t limit_us) const
{
    if(!armed_ || !now_us_)return false;
    const uint64_t now=now_us_(clock_cookie_);
    return now>trigger_us_ && now-trigger_us_>limit_us;
}
bool NativeAdrenoPreempt::idleStuck(uint32_t *hw_wptr) const
{
    if(!attached_ || !armed_ || !hw_wptr)return false;
    uint32_t cntl=0,status=0,rptr=0,wptr=0;
    if(io_.read32(io_.cookie,PreemptCntl,&cntl) || !(cntl&CntlStop))return false;
    if(io_.read32(io_.cookie,RegRbbmStatus,&status) || (status&~1u))return false;
    if(io_.read32(io_.cookie,RegCpRbRptr,&rptr) || io_.read32(io_.cookie,RegCpRbWptr,&wptr))return false;
    if(rptr!=wptr)return false;
    *hw_wptr=wptr;
    return true;
}
uint32_t NativeAdrenoPreempt::readCntl() const
{
    uint32_t value=UINT32_MAX;
    if(!attached_ || io_.read32(io_.cookie,PreemptCntl,&value))return UINT32_MAX;
    return value;
}
NativeAdrenoSwitchState NativeAdrenoPreempt::complete()
{
    if(!attached_ || !armed_)return NativeAdrenoSwitchState::Idle;
    uint32_t cntl=0;
    if(io_.read32(io_.cookie,PreemptCntl,&cntl))return NativeAdrenoSwitchState::ReadError;
    if(cntl&CntlStop)return NativeAdrenoSwitchState::Pending;
    closeEvent(SwitchCompleted);
    loaded_=next_;armed_=false;
    if(timed_out_) {
        // The diagnostic row stays frozen, but this resolved switch contributes only to completed.
        --stats_.faulted;
        timed_out_=false;
    }
    const uint64_t now=now_us_(clock_cookie_);
    const uint64_t us=now>trigger_us_?now-trigger_us_:0;
    stats_.last_us=uint32_t(us>UINT32_MAX?UINT32_MAX:us);
    ++stats_.completed;
    return NativeAdrenoSwitchState::Completed;
}

bool NativeAdrenoPreempt::releaseKeepalive()
{
    if(!keepalive_)return true;
    if(io_.gmu_write32(io_.gmu_cookie,GmuPreemptKeepalive,0))return false;
    if(io_.barrier && io_.barrier(io_.cookie))return false;
    keepalive_=false;return true;
}
