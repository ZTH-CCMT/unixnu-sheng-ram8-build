#define NATIVE_GPU_TRACE_OPTIONAL
#include "NativeGpuTrace.h"
#include "NativeLegacyRequest.h"
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the unchanged original generic framebuffer implementation. Unknown
// backend leaves stop; this class is not yet a published system display.
#include "OriginalLegacyFramebufferABI.h"
#include "NativeGOPWire.h"
#include "NativeHalfCodes.h"
#include "NativeLatchSchedule.h"
#include "NativeScanReturn.h"
#include "NativeSnapshotPin.h"
#include "NativeTimedPresent.h"
#include "NativeDpuBackend.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#endif
extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);
extern "C" void native_legacy_registration_observed(IOService *);
extern "C" void native_legacy_swap_stage(unsigned);
extern "C" void native_legacy_client_enter(task_t,uint32_t);
extern "C" void native_legacy_client_observed(IOReturn,IOUserClient *);
extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
extern "C" void vc_progress_set(boolean_t enable,uint32_t vc_delay);   // osfmk/console/video_console.h
#endif
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy);
extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);
extern "C" void native_legacy_swap_validation_observed(bool,unsigned,const void *,const void *);
extern "C" void native_legacy_panel_confirmed(bool);
// The surface of a rejected swap, as the validator read it: width, height, format, planes, stride, allocation, descriptor length.
extern "C" void native_legacy_surface_rejected(uint64_t,uint64_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);
extern "C" bool native_legacy_prepare_scanout(void);
extern "C" void native_legacy_transfer_observed(IOReturn,const void *,uint64_t);
extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);
extern "C" void native_legacy_retirement_observed(IOService *);
// GPU hand-off (boot-arg fb-gpu=1): the frame is offered to the privileged GPU client instead of being copied; the swap retires when the
// client reports the GPU copy done (native_legacy_gpu_complete). A refused offer or a failed copy uses the CPU copy below and is counted.
// format: NGP_BGRX8888, or for a half-float surface NGP_RGBA16F_LINEAR / NGP_RGBA16F_ENCODED (the client converts it on the GPU).
extern "C" bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
// Optional board GPU DCVS demand hint when a direct-scanout swap enters a producer fence wait.
extern "C" void sheng_gpu_note_display_wait(void) __attribute__((weak_import));
// Optional board hardware DPU VBlank IRQ hooks.
extern "C" int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx) __attribute__((weak_import));
extern "C" void sheng_dpu_vblank_arm(bool enable) __attribute__((weak_import));
extern "C" uint64_t sheng_dpu_vblank_last_abs(void) __attribute__((weak_import));
// The compositor's swapped surfaces, for a display that fetches them itself: [0] distinct surfaces seen, [1] swaps checked; for the first four, at
// [2 + 3 * k]: allocation bytes, physical segments, largest segment (KiB). The pages are wired for the count and released.
extern "C" {volatile uint32_t native_legacy_surfaces[14];}
// Direct scanout (dpu-scanout=2): the display's two pipes fetch the compositor's surface through the display bank's window
// (NativeUfs native_ufs_dpu_map). [0] flips, [1] surfaces mapped, [2] map failures, [3] latches that took over 50 ms, [4] longest latch (us),
// [5] latch total (us, for the mean), [6] surfaces let go, [7] swaps that fell back to the copy, [8] flips back to the boot memory,
// [9] swaps held back until the GPU had written the frame (the compositor submits the swap when the command buffer is scheduled), [10] total
// and [11] longest wait (us), [12] waits that reached 250 ms, [13] waits of 8 ms or more (longer than a refresh at 120 Hz: the frame missed a flip).
extern "C" {volatile uint32_t native_legacy_direct[14]; volatile uint64_t native_legacy_last_display_wait;}
// Direct scanout v3 (40 u64, backward-compatible prefix [0..34] with v2):
// [0]=3; [19..25] active confirmed intervals in units of period; [26..30] 5 paths;
// [31] first confirmations; [32] rate changes; [33] invalid clock intervals;
// [34] unavailable validation times; [35] distinct_content_latches; [36] content_gen;
// [37] last_confirmed_latch_us; [38] duplicate_content_latches; [39] latch_ring_dropped.
static uint64_t native_legacy_phase1_obs[40];
static uint64_t phase1Sequence;
struct Phase1Write {
    Phase1Write(){__atomic_fetch_add(&phase1Sequence,1,__ATOMIC_ACQ_REL);}
    ~Phase1Write(){__atomic_fetch_add(&phase1Sequence,1,__ATOMIC_RELEASE);}
};
static void obsInc(unsigned slot,uint64_t n=1) {
    __atomic_fetch_add(&native_legacy_phase1_obs[slot],n,__ATOMIC_RELAXED);
}
static void obsSet(unsigned slot,uint64_t value) {
    __atomic_store_n(&native_legacy_phase1_obs[slot],value,__ATOMIC_RELAXED);
}
static uint64_t obsGet(unsigned slot) {
    return __atomic_load_n(&native_legacy_phase1_obs[slot],__ATOMIC_RELAXED);
}
extern "C" bool native_legacy_phase1_snapshot(uint64_t *out,unsigned count) {
    if(!out || (count!=36 && count!=40) || obsGet(0)!=3)return false;
    for(unsigned attempt=0;attempt<3;++attempt) {
        const auto seq=__atomic_load_n(&phase1Sequence,__ATOMIC_ACQUIRE);
        if(seq&1)continue;
        for(unsigned i=0;i<count;++i)out[i]=obsGet(i);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if(seq==__atomic_load_n(&phase1Sequence,__ATOMIC_RELAXED))return true;
    }
    return false;
}

struct Phase1DisplayHeader {
    char     magic[8];
    uint32_t version;
    uint32_t record_size;
    uint64_t total_written;
    uint32_t record_count;
    uint32_t dropped;
};
static_assert(sizeof(Phase1DisplayHeader) == 32, "P1DISP01 header must be 32B");

struct Phase1DisplayLatchRecord {
    uint64_t latch_confirm_us;
    uint64_t flip_submit_us;
    uint64_t validated_us;
    uint64_t content_hash64;
    uint32_t content_gen;
    uint32_t obs5_frame_id;
    uint32_t fence_wait_us;
    uint16_t vsync_hz;
    uint8_t  slot;
    uint8_t  flags;
};
static_assert(sizeof(Phase1DisplayLatchRecord) == 48, "P1DISP01 record must be 48B");

static constexpr uint32_t kPhase1LatchRingCap = 32768;
static IOLock *gPhase1LatchLock = nullptr;
static Phase1DisplayLatchRecord *gPhase1LatchRing = nullptr;
static uint64_t gPhase1LatchWritten = 0;

/* OPT-E1: per-swap shadow fence telemetry (P1E10001, 48 B/record, 8192 cap = 384 KiB). */
struct Phase1E1Record {
    uint64_t flip_submit_us;
    uint64_t flush_cleared_us;
    uint32_t validated_delta_us;   /* flip_submit_us - validated_us */
    uint32_t fence_start_delta_us; /* flip_submit_us - fence_start_us */
    uint32_t surf_wait_us;         /* surf_ready_us - fence_start_us */
    uint32_t global_wait_us;       /* global_ready_us - fence_start_us (UINT32_MAX if still pending at flip) */
    uint32_t global_target;
    uint32_t surf_target0;
    uint32_t surf_target1;
    uint16_t flags;                /* bit0 fallback, bit1 r0, bit2 r1, bit3 preempt, bit4 epoch_fb, bit5 global_pending_at_flip, bit6 mode_on, bit7 pending_latch_timeout */
    uint16_t slot;
};
static_assert(sizeof(Phase1E1Record) == 48, "P1E10001 record must be 48B");
static constexpr uint32_t kPhase1E1RingCap = 8192;
static Phase1E1Record *gPhase1E1Ring = nullptr;
static uint64_t gPhase1E1Written = 0;
/* [0] mode, [1] total queried, [2] matched_r0, [3] matched_r1, [4] zero_writer, [5] fallback,
 * [6] contended_swaps (global>surf), [7] contended_total_us, [8] contended_max_us,
 * [9] flipped_before_global (mode=1), [10] surf_wait_total_us, [11] global_wait_total_us,
 * [12] irq_wakes, [13] timer_fallback_wakes, [14..15] reserved. */
extern "C" { volatile uint64_t native_legacy_e1_stats[16]; }
/* M4.8 Component B (NativeScanReturn.h): [0] checks, [1] pages handed back to Core Animation, [2] overlaps (hard gate: 0). */
extern "C" { volatile uint32_t native_legacy_scan_return[3]; }
/* M4.8 Component D: 7-bin Requested_presentation lag histogram in rounded refresh periods
 * ([0..6] = {-2, -1, 0, +1, +2, +3, 4+}, [7] = unknown). */
extern "C" { volatile uint32_t native_legacy_frame_lag[8]; }
/* Wave 3 R3-1 (2-stage PLL-aware latchTimer): [0] coarse_sleeps, [1] fine_polls, [2] coarse_overshoots. */
extern "C" { volatile uint64_t native_legacy_latch_stats[3]; }

static inline uint16_t obs5Crc12(uint64_t top36) {
    uint16_t crc = 0;
    for (int bit = 35; bit >= 0; --bit) {
        const uint16_t msb = ((crc >> 11) ^ (uint16_t)((top36 >> bit) & 1u)) & 1u;
        crc = (uint16_t)((crc << 1) & 0xFFFu);
        if (msb) crc ^= 0x80Fu;
    }
    return crc;
}

// Decode 4-pixel BGRA8 high-nibble OBS5 stamp (16 bytes at x=0..3, y=128).
// Per pixel p=0..3: nibbles (3p+0, 3p+1, 3p+2) = (R>>4, G>>4, B>>4) = (b[4p+2]>>4, b[4p+1]>>4, b[4p+0]>>4).
static bool decodeObs5Stamp(const uint8_t px[16], uint32_t *outFrameId) {
    uint64_t val = 0;
    for (unsigned p = 0; p < 4; ++p) {
        const uint64_t r = (uint64_t)(px[4 * p + 2] >> 4);
        const uint64_t g = (uint64_t)(px[4 * p + 1] >> 4);
        const uint64_t b = (uint64_t)(px[4 * p + 0] >> 4);
        val = (val << 12) | (r << 8) | (g << 4) | b;
    }
    const uint64_t top36 = val >> 12;
    const uint16_t magic = (uint16_t)(top36 >> 24);
    const uint16_t crc = (uint16_t)(val & 0xFFFu);
    if (magic != 0xA5Cu || crc != obs5Crc12(top36)) return false;
    if (outFrameId) *outFrameId = (uint32_t)(top36 & 0xFFFFFFu);
    return true;
}

// Stratified 208 B pixel digest (4x4 grid + midline 8 pts + stamp 16 B) + optional OBS5 stamp decode.
static void sampleSurfaceDigest(IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height,
                                uint64_t *outHash, uint32_t *outObs5FrameId, bool *outObs5Valid, bool *outReadErr) {
    *outHash = 0; *outObs5FrameId = 0; *outObs5Valid = false; *outReadErr = false;
    if (!memory || width < 4 || height < 4 || stride < (uint64_t)width * 4) { *outReadErr = true; return; }
    uint64_t hash = 14695981039346656037ULL;
    auto feed = [&](const uint8_t *buf, size_t n) {
        for (size_t i = 0; i < n; ++i) hash = (hash ^ buf[i]) * 1099511628211ULL;
    };
    uint8_t chunk[16] = {};
    const uint32_t maxX2 = width - 2;
    // 1. 4x4 grid (16 x 8 B = 128 B)
    for (uint32_t r = 0; r < 4; ++r) {
        const uint32_t y = ((2 * r + 1) * height) / 8;
        for (uint32_t c = 0; c < 4; ++c) {
            uint32_t x = ((2 * c + 1) * width) / 8;
            if (x > maxX2) x = maxX2;
            const uint64_t off = (uint64_t)y * stride + (uint64_t)x * 4;
            if (memory->readBytes(off, chunk, 8) != 8) { *outReadErr = true; return; }
            feed(chunk, 8);
        }
    }
    // 2. Midline y = h/2, 8 points (8 x 8 B = 64 B)
    const uint32_t midY = height / 2;
    for (uint32_t k = 0; k < 8; ++k) {
        uint32_t x = ((2 * k + 1) * width) / 16;
        if (x > maxX2) x = maxX2;
        const uint64_t off = (uint64_t)midY * stride + (uint64_t)x * 4;
        if (memory->readBytes(off, chunk, 8) != 8) { *outReadErr = true; return; }
        feed(chunk, 8);
    }
    // 3. Top-left stamp pixels (x = 0..3, y = 128) (16 B)
    const uint32_t stampY = height > 128 ? 128 : (height - 1);
    const uint64_t stampOff = (uint64_t)stampY * stride;
    if (memory->readBytes(stampOff, chunk, 16) != 16) { *outReadErr = true; return; }
    feed(chunk, 16);
    uint32_t fid = 0;
    bool valid = decodeObs5Stamp(chunk, &fid);
    // 4. Client-center 4-cell stamp pixels (y = height/2, x = cx + {-129, -40, +40, +129}) (16 B)
    // Eliminates spatial aliasing on bordered windows (3k_bordered) where (0..3, 128) lies on wallpaper.
    if (width >= 512) {
        const uint32_t cx = width / 2;
        const uint32_t xs[4] = { cx - 129, cx - 40, cx + 40, cx + 129 };
        uint8_t centerChunk[16] = {};
        for (unsigned k = 0; k < 4; ++k) {
            const uint64_t off = (uint64_t)midY * stride + (uint64_t)xs[k] * 4;
            if (memory->readBytes(off, centerChunk + 4 * k, 4) != 4) { *outReadErr = true; return; }
        }
        feed(centerChunk, 16);
        if (!valid && decodeObs5Stamp(centerChunk, &fid)) {
            valid = true;
        }
    }
    *outHash = hash;
    if (valid) {
        *outObs5FrameId = fid;
        *outObs5Valid = true;
    }
}

extern "C" uint32_t native_legacy_phase1_latch_snapshot(void *out, uint32_t max_bytes) {
    if (!out || max_bytes < sizeof(Phase1DisplayHeader) || !gPhase1LatchLock || !gPhase1LatchRing) return 0;
    const uint32_t maxRecs = (max_bytes - (uint32_t)sizeof(Phase1DisplayHeader)) / (uint32_t)sizeof(Phase1DisplayLatchRecord);
    Phase1DisplayLatchRecord *dst = reinterpret_cast<Phase1DisplayLatchRecord *>(static_cast<uint8_t *>(out) + sizeof(Phase1DisplayHeader));
    IOLockLock(gPhase1LatchLock);
    const uint64_t written = gPhase1LatchWritten;
    const uint32_t avail = written < kPhase1LatchRingCap ? (uint32_t)written : kPhase1LatchRingCap;
    const uint32_t count = avail < maxRecs ? avail : maxRecs;
    const uint64_t dropped = written > kPhase1LatchRingCap ? written - kPhase1LatchRingCap : 0;
    const uint64_t startIdx = written - count;
    for (uint32_t i = 0; i < count; ++i) {
        dst[i] = gPhase1LatchRing[(startIdx + i) % kPhase1LatchRingCap];
    }
    IOLockUnlock(gPhase1LatchLock);
    Phase1DisplayHeader hdr = {};
    memcpy(hdr.magic, "P1DISP01", 8);
    hdr.version = 1;
    hdr.record_size = sizeof(Phase1DisplayLatchRecord);
    hdr.total_written = written;
    hdr.record_count = count;
    hdr.dropped = dropped > 0xffffffffull ? 0xffffffffu : (uint32_t)dropped;
    memcpy(out, &hdr, sizeof(hdr));
    return (uint32_t)(sizeof(hdr) + (size_t)count * sizeof(Phase1DisplayLatchRecord));
}
extern "C" uint32_t native_legacy_phase1_e1_snapshot(void *out, uint32_t max_bytes) {
    if (!out || max_bytes < sizeof(Phase1DisplayHeader) || !gPhase1LatchLock || !gPhase1E1Ring) return 0;
    const uint32_t maxRecs = (max_bytes - (uint32_t)sizeof(Phase1DisplayHeader)) / (uint32_t)sizeof(Phase1E1Record);
    Phase1E1Record *dst = reinterpret_cast<Phase1E1Record *>(static_cast<uint8_t *>(out) + sizeof(Phase1DisplayHeader));
    IOLockLock(gPhase1LatchLock);
    const uint64_t written = gPhase1E1Written;
    const uint32_t avail = written < kPhase1E1RingCap ? (uint32_t)written : kPhase1E1RingCap;
    const uint32_t count = avail < maxRecs ? avail : maxRecs;
    const uint64_t dropped = written > kPhase1E1RingCap ? written - kPhase1E1RingCap : 0;
    const uint64_t startIdx = written - count;
    for (uint32_t i = 0; i < count; ++i) {
        dst[i] = gPhase1E1Ring[(startIdx + i) % kPhase1E1RingCap];
    }
    IOLockUnlock(gPhase1LatchLock);
    Phase1DisplayHeader hdr = {};
    memcpy(hdr.magic, "P1E10001", 8);
    hdr.version = 1;
    hdr.record_size = sizeof(Phase1E1Record);
    hdr.total_written = written;
    hdr.record_count = count;
    hdr.dropped = dropped > 0xffffffffull ? 0xffffffffu : (uint32_t)dropped;
    memcpy(out, &hdr, sizeof(hdr));
    return (uint32_t)(sizeof(hdr) + (size_t)count * sizeof(Phase1E1Record));
}
struct NativeAdrenoSurfaceFenceInfo {
    uint32_t global_submitted;
    uint32_t global_retired;
    uint32_t ring_done[2];
    uint32_t surf_target[2];
    uint32_t recovery_epoch;
    uint32_t detail_state;
    uint32_t flags;
};
extern "C" bool native_adreno_both_rings_fences(uint32_t *r0_sub,uint32_t *r0_hw,uint32_t *r1_sub,uint32_t *r1_hw) __attribute__((weak_import));
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) __attribute__((weak_import));
extern "C" bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *) __attribute__((weak_import));
extern "C" bool native_adreno_surface_fence(uint64_t first_pa,uint64_t mid_pa,uint64_t last_pa,NativeAdrenoSurfaceFenceInfo *info) __attribute__((weak_import));
extern "C" void native_adreno_register_display_wake(void (*cb)(void *ctx),void *ctx) __attribute__((weak_import));
extern "C" void native_adreno_arm_display_watch(uint32_t r0Target,uint32_t r1Target,uint32_t globalTarget,bool useSurface) __attribute__((weak_import));
extern "C" void native_adreno_disarm_display_watch(void) __attribute__((weak_import));
extern "C" bool native_adreno_ring_done_lockfree(uint32_t ring_done[2],uint32_t *recovery_epoch) __attribute__((weak_import));
extern "C" bool native_dpu_ubwc_ready(void) __attribute__((weak_import));
extern "C" void native_dpu_set_scanout_slot(unsigned slot,uint64_t physical) __attribute__((weak_import));
extern "C" bool native_dpu_retain_ubwc_companion(uint64_t anchor_pa,IOMemoryDescriptor **out_comp,
    uint32_t *out_total_bytes,uint32_t *out_pixel_offset,uint32_t *out_pixel_pitch,uint32_t *out_flag_pitch) __attribute__((weak_import));
extern "C" bool native_dpu_query_ubwc_surface(uint64_t anchor_pa,uint32_t *out_total_bytes,
    uint32_t *out_pixel_offset,uint32_t *out_pixel_pitch,uint32_t *out_flag_pitch) __attribute__((weak_import));
extern "C" bool native_dpu_ubwc_layout_matches(uint64_t anchor_pa,const void *comp_desc,
    const native_dpu::UbwcInfo *layout) __attribute__((weak_import));
extern "C" bool native_dpu_ubwc_companion_matches(uint64_t anchor_pa,const IOMemoryDescriptor *comp_desc,bool cur_active) __attribute__((weak_import));
// 24A446 lacks these optional providers. A weak_import can still require an
// arm64e kernel relocation. Keep the ordinary surface and backlight paths.
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
// Optional weak IOSurface planar & attribute bindings for YUV NV12/P010 direct scanout.
extern "C" uint64_t native_legacy_surface_plane_offset(OSObject *,uint32_t) __attribute__((weak_import));
extern "C" uint64_t native_legacy_surface_plane_stride(OSObject *,uint32_t) __attribute__((weak_import));
extern "C" uint64_t native_legacy_surface_plane_width(OSObject *,uint32_t) __attribute__((weak_import));
extern "C" uint64_t native_legacy_surface_plane_height(OSObject *,uint32_t) __attribute__((weak_import));
extern "C" uint64_t native_legacy_surface_plane_element(OSObject *,uint32_t) __attribute__((weak_import));
extern "C" uint64_t native_legacy_surface_plane_size(OSObject *,uint32_t) __attribute__((weak_import));
extern "C" OSObject *native_legacy_surface_copy_value(OSObject *,const char *,uint32_t *) __attribute__((weak_import));
// Optional weak backlight hooks for IOMFBBrightnessLevel setProperties() forwarding.
extern "C" IOReturn qcom_dsi_backlight_set_level(int32_t level_q16) __attribute__((weak_import));
extern "C" IOReturn sheng_backlight_set_level(int32_t level_q16) __attribute__((weak_import));
extern "C" IOReturn qcom_dsi_backlight_set_nits(int32_t nits_q16) __attribute__((weak_import));
#endif
// Panel power/blank state exported for TouchProbe: 0 = panel on, 1 = panel off or blanked.
extern "C" {volatile uint32_t native_legacy_panel_off=0;}
static bool gPanelBlanked=false;
extern "C" void sheng_display_standby_notify(bool off) __attribute__((weak_import));
extern "C" bool sheng_display_standby_wait_awake(void) __attribute__((weak_import));
extern "C" bool sheng_display_standby_can_scanout(void) __attribute__((weak_import));
extern "C" bool sheng_display_standby_scanout_begin(void **) __attribute__((weak_import));
extern "C" void sheng_display_standby_scanout_end(void *) __attribute__((weak_import));
// The swap lifecycle: native_legacy_ring holds the newest native_legacy_ring_cap events (allocated at start: a static array of this size no longer fits the kernel's data segment), {[0] microseconds since boot (64 bit), [1] event << 56 | slot + 1 << 48 |
// swaps validated and not retired << 40 | GPU fences outstanding << 24 | the request's tag (24 bits)}. Events: 1 swap validated, 2 fence wait
// begun, 3 fence passed, 4 flipped to a slot, 5 latched, 6 retired, 7 offered to the GPU copy, 8 blank frame. native_legacy_snap is the 64
// events before the first swap whose validation to flip took over 100 ms (native_legacy_snap_count 1 once taken). native_legacy_swapstat:
// [0] swaps validated, [1] kicks, [2] kicks refused for a swap in flight (transferred), [3] refused while the display is not ready, [4] with no
// validated head, [5] direct flips refused for a latch in flight, [6] fence waits begun, [7] swaps that took the copy path, [8] blank frames,
// [9] flips, [10] latches, [11] retires, [12] validation to flip over 100 ms, [13] the longest (us), [14] their total (us), [15] most swaps
// validated and not yet retired.
extern "C" {volatile uint64_t native_legacy_center_half[2];}
// C2 type-3 telemetry: [0] supportedFrameInfo calls, [1] setNotifyTagMaskGated calls, [2] (type<<32)|mask,
// [3] collectCompletionReports accepted, [4] collect with words[0]!=0, [5] doSwapInfoNotify calls,
// [6] last non-zero doSwapInfoNotify IOReturn, [7] doSwapInfoNotify with words[0]!=0.
extern "C" {volatile uint64_t native_legacy_c2_stats[8];}
extern "C" {volatile uint64_t (*native_legacy_ring)[2]=nullptr;volatile uint32_t native_legacy_ring_cap=0;volatile uint32_t native_legacy_ring_count;volatile uint64_t native_legacy_snap[64][2];volatile uint32_t native_legacy_snap_count;volatile uint32_t native_legacy_swapstat[16];}
// What the compositor presents and where each frame goes: swaps accepted with [0] plain 'BGRA', [1] one-plane compressed '&BGA', [2] half-float
// 'RGhA'; [3] swaps refused for the surface's format and [4] that format (the last one); [5] direct submissions (including hardware
// FP16 on capable boards), [6/7] GPU offers in 8-bit/half, [8/9] completed CPU copies in 8-bit/half.
extern "C" {volatile uint32_t native_legacy_formats[10];}
// Backlight readiness needs a visible completion, not submissions plus
// latches. Exclude confirmed black fills, cancellations and failed copies.
extern "C" {volatile uint32_t native_legacy_visible_frames;}
static inline void countFormat(unsigned index) {native_legacy_formats[index]=native_legacy_formats[index]+1;}
extern "C" uint32_t native_ufs_dpu_map(unsigned slot,const uint64_t *pages,unsigned count) __attribute__((weak_import));
extern "C" volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
static void noteSurface(OSObject *surface,IOMemoryDescriptor *memory)
{
    static OSObject *seen[4];
    native_legacy_surfaces[1]=native_legacy_surfaces[1]+1;
    for(OSObject *known:seen)if(known==surface)return;
    const unsigned k=native_legacy_surfaces[0];
    native_legacy_surfaces[0]=k+1;
    if(k>=4)return;
    seen[k]=surface;
    if(memory->prepare()!=kIOReturnSuccess)return;
    uint32_t segments=0;uint64_t largest=0;
    for(IOByteCount offset=0,length=0;offset<memory->getLength() && segments<100000;offset+=length,++segments) {
        if(!memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone) || !length)break;
        if(length>largest)largest=length;
    }
    memory->complete();
    native_legacy_surfaces[2+3*k]=uint32_t(memory->getLength());native_legacy_surfaces[3+3*k]=segments;native_legacy_surfaces[4+3*k]=uint32_t(largest>>10);
}
extern "C" void native_legacy_gpu_fallback_observed(int status);
// Swaps retired when the GPU client took the frame (before its copy finished), and copies that then failed after such a retirement.
extern "C" {volatile uint64_t native_legacy_early_retires,native_legacy_early_failures;}
// Swaps the family gave up on after waiting 5 s for them (cancelSwapsAfterTimeout).
extern "C" {volatile uint64_t native_legacy_swap_timeouts;}
// Display refresh tick (boot-arg vsync=<Hz>, 0 or absent: off). The original family sends the compositor's vsync message (type 5)
// through native_legacy_vsync_notify, the unchanged original sender, but only a platform subclass calls it from the panel's vblank and
// that subclass is not part of this port: without it the render server never saw a vsync. The GOP scanout has no vblank interrupt, so a
// work-loop timer stands in for it while at least one client has vsync notifications enabled. Events: 0 armed, 1 sent, 2 idle (no client),
// 3 late (deadline passed, cadence restarted), 4 started, 5 refresh properties reported at that rate.
extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);
// The panel's refresh rate in Hz for the tick and the refresh properties below (0: none, the render server's own 1/60 s). By default
// boot-arg vsync; a platform may answer otherwise (its display device's mode).
extern "C" __attribute__((weak)) unsigned native_legacy_refresh_hz(void) {
    unsigned hz=120;PE_parse_boot_argn("vsync",&hz,sizeof(hz));return hz;
}
// The unchanged original setDisplayRefreshProperties: publishes IOMFBDisplayRefresh from slot 301 (getRefreshAttributes below).
extern "C" bool native_legacy_set_refresh_properties(void *display);
extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);
extern "C" uint64_t mach_continuous_time(void);
extern "C" void flush_dcache64(addr64_t addr,unsigned count,int phys);
// 32-bit BGRA, plain ('BGRA') or in Apple's lossless-compressed spelling ('&BGA', one plane): the GPU that renders the surface here writes plain rows
// either way (no compression is implemented), so the bytes are the same.
static inline bool nativeBgra(uint32_t format,uint32_t planes) {
    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);
}
// 64-bit RGBA half float ('RGhA', one plane): iPadOS 27's render server picks it for this panel's framebuffer once a Metal device renders
// (every Metal frame was refused while only BGRA was taken). The copy converts it to the scanout's BGRA (convertHalfRows below).
static inline bool nativeHalf(uint32_t format,uint32_t planes) {return format==0x52476841 && !planes;}
static inline bool nativeScanoutFormat(uint32_t format,uint32_t planes) {return nativeBgra(format,planes) || nativeHalf(format,planes);}
static inline bool nativeYuvPlaneBindingsPresent() {
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    return &native_legacy_surface_plane_offset && &native_legacy_surface_plane_stride &&
           &native_legacy_surface_plane_width && &native_legacy_surface_plane_height &&
           &native_legacy_surface_plane_element && &native_legacy_surface_plane_size &&
           &native_legacy_surface_copy_value;
#else
    return false;
#endif
}
static inline bool nativeDirectRgbFormat(uint32_t format,uint32_t planes,bool allow10Bit,bool allowFp16) {
    return nativeBgra(format,planes) ||
           (allow10Bit && format==native_dpu::kFmtL10r && !planes) ||
           (allowFp16 && nativeHalf(format,planes));
}
// All consumers of the V2 renderer must see the same row pitch, including
// validation, direct presentation and the copy fallback.
static inline uint64_t nativeSurfaceStride(OSObject *surface,bool legacy=false) {
    if(!surface)return 0u;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    if(!legacy && &native_legacy_surface_plane_stride &&
       native_legacy_surface_format(surface)==0x26424741u &&
       native_legacy_surface_planes(surface)==1u) {
        const uint64_t pb=native_legacy_surface_plane_stride(surface,0u);
        if(pb)return pb;
    }
    return native_legacy_surface_stride(surface);
#else
    (void)legacy;
    const uint64_t raw=native_legacy_surface_stride(surface);
    // NativeAdrenoMetalV2 imports some &BGA pitches as 16-line tile
    // rows. Ordinary linear BGRA pitches miss its tile-width window.
    if(raw<1024u || (raw&15u) || native_legacy_surface_format(surface)!=0x26424741u)return raw;
    const uint32_t planes=native_legacy_surface_planes(surface);
    const uint64_t w=native_legacy_surface_width(surface),h=native_legacy_surface_height(surface);
    if(planes>1u || !w || !h || w>16384u || h>16384u)return raw;
    const uint64_t row=raw/16u,minRow=((w+15u)&~15ull)*4u;
    if(row<minRow || row>=minRow+64u)return raw;
    const uint64_t alloc=native_legacy_surface_allocation(surface);
    if(row*h>alloc)return raw;
    // For a non-planar surface the renderer divides even when the
    // allocation also fits raw*h (e.g. 64x4 in a 16 KiB allocation).
    // Keep the separate-plane compatibility case distinct. 24A446
    // exposes neither its pitch nor its offset to this driver.
    if(planes && row*h!=alloc)return raw;
    if(row>0xffffu || (row&3u))return planes ? raw : 0u;
    return row;
#endif
}
static inline uint8_t nativeReadSurfaceTransfer(OSObject *surface,uint32_t format,uint32_t halfMode) {
    if(!surface || format==native_dpu::kFmtBgra8 || format==0x26424741u)return 0u;
    uint8_t tr=(format==native_dpu::kFmtRgba16f && halfMode!=NGP_RGBA16F_ENCODED)?1u:0u;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    if(&native_legacy_surface_copy_value) {
        uint32_t seed=0u;
        if(OSObject *attr=native_legacy_surface_copy_value(surface,"TransferFunction",&seed)) {
            if(auto *s=OSDynamicCast(OSString,attr)) {
                if(s->isEqualTo("Linear"))tr=1u;
                else if(s->isEqualTo("SMPTE_ST_2084_PQ"))tr=2u;
                else if(s->isEqualTo("ITU_R_2100_HLG"))tr=3u;
                else if(s->isEqualTo("sRGB") || s->isEqualTo("ITU_R_709_2") || s->isEqualTo("ITU_R_2020"))tr=0u;
            }
            attr->release();
        }
    }
#endif
    return tr;
}
static bool nativeReadSurfaceVideo(OSObject *surface,uint32_t format,const native_dpu::Geometry &geom,native_dpu::VideoInfo &video) {
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    if(!nativeYuvPlaneBindingsPresent() || !surface || native_legacy_surface_planes(surface)!=2u)return false;
    IOMemoryDescriptor *mem=native_legacy_surface_descriptor(surface);
    if(!mem || !mem->metaCast("IOMemoryDescriptor"))return false;
    const uint64_t bytes=native_legacy_surface_allocation(surface);
    if(bytes>mem->getLength() || mem->getLength()>(64ull<<20))return false;
    native_dpu::VideoPlane planes[2]={};
    for(unsigned i=0;i<2u;++i) {
        planes[i]={
            native_legacy_surface_plane_offset(surface,i),
            native_legacy_surface_plane_stride(surface,i),
            native_legacy_surface_plane_width(surface,i),
            native_legacy_surface_plane_height(surface,i),
            native_legacy_surface_plane_element(surface,i),
            native_legacy_surface_plane_size(surface,i)
        };
    }
    unsigned matrix=planes[0].height<=576u?601u:709u;
    uint32_t matrixSeed=0u,transferSeed=0u;
    // Matches caihong PadDpuVideo.inc: IOSurface::copyValue always writes *seed even if key is absent.
    if(OSObject *attr=native_legacy_surface_copy_value(surface,"YCbCrMatrix",&matrixSeed)) {
        auto *s=OSDynamicCast(OSString,attr);
        if(s && s->isEqualTo("ITU_R_601_4"))matrix=601u;
        else if(s && s->isEqualTo("ITU_R_709_2"))matrix=709u;
        else if(s && s->isEqualTo("ITU_R_2020"))matrix=2020u;
        else matrix=0u;
        attr->release();
    }
    uint8_t transfer=0u;
    if(OSObject *attr=native_legacy_surface_copy_value(surface,"TransferFunction",&transferSeed)) {
        auto *s=OSDynamicCast(OSString,attr);
        bool known=false;
        if(s) {
            if(s->isEqualTo("ITU_R_709_2") || s->isEqualTo("sRGB") || s->isEqualTo("ITU_R_2020") || s->isEqualTo("SMPTE_240M_1995")) {
                transfer=0u;known=true;
            } else if(s->isEqualTo("Linear")) {
                transfer=1u;known=true;
            } else if(s->isEqualTo("SMPTE_ST_2084_PQ")) {
                transfer=2u;known=true;
            } else if(s->isEqualTo("ITU_R_2100_HLG")) {
                transfer=3u;known=true;
            }
        }
        attr->release();
        if(!known)return false;
    }
    if(matrixSeed!=transferSeed)return false;
    if(!native_dpu::validateVideo(format,geom,planes,bytes,matrix,video))return false;
    video.transfer=transfer;
    return true;
#else
    (void)surface;(void)format;(void)geom;(void)video;
    return false;
#endif
}
// The DPU, GPU offer and emergency CPU copy must agree on the same transfer.
// Boot arguments are immutable. Keep the hot path free of command-line scans.
static uint32_t nativeHalfOfferFormat() {
    static uint32_t cached;
    uint32_t format=__atomic_load_n(&cached,__ATOMIC_RELAXED);
    if(!format) {
        unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
        format=mode==2?NGP_RGBA16F_ENCODED:NGP_RGBA16F_LINEAR;
        __atomic_store_n(&cached,format,__ATOMIC_RELAXED);
    }
    return format;
}
// A full 16-bit table folds sign handling into the three component lookups.
static uint8_t *halfTable() {
    static uint8_t *table;
    if(auto *ready=__atomic_load_n(&table,__ATOMIC_ACQUIRE))return ready;
    constexpr unsigned bytes=65536u;
    uint8_t *made=static_cast<uint8_t *>(IOMalloc(bytes));
    if(!made)return nullptr;
    const uint16_t *thresholds=nativeHalfOfferFormat()==NGP_RGBA16F_ENCODED?native_half::kEncoded:native_half::kLinear;
    unsigned code=0;
    for(unsigned bits=0;bits<=0x7c00;++bits) {
        while(code<255 && bits>=thresholds[code])++code;
        made[bits]=uint8_t(code);
    }
    memset(made+0x7c01,0,bytes-0x7c01); // NaNs and all negative inputs
    uint8_t *expected=nullptr;
    if(__atomic_compare_exchange_n(&table,&expected,made,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return made;
    IOFree(made,bytes);
    return expected;
}
// Rows of RGBA half floats to the scanout's BGRA rows (alpha opaque). Returns false when the table cannot be made or a row runs past either end.
static bool convertHalfRows(volatile void *dst,uint64_t dstLength,uint64_t dstStride,const void *src,uint64_t srcLength,uint64_t srcStride,
                            uint32_t width,uint32_t height) {
    const uint64_t dstRow=uint64_t(width)*4,srcRow=uint64_t(width)*8;
    if(!src || !dst || !width || !height || (uintptr_t(dst)&3u) || (dstStride&3u) ||
       dstStride<dstRow || srcStride<srcRow || dstLength<dstRow || srcLength<srcRow ||
       height-1>(dstLength-dstRow)/dstStride || height-1>(srcLength-srcRow)/srcStride)return false;
    const uint8_t *table=halfTable();
    if(!table)return false;
    for(uint32_t y=0;y<height;++y) {
        const uint8_t *in=static_cast<const uint8_t *>(src)+srcStride*y;
        volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(dst)+dstStride*y);
        for(uint32_t x=0;x<width;++x) {
            uint64_t p;
            __builtin_memcpy(&p,in+uint64_t(x)*8,8);
            out[x]=0xff000000u|(uint32_t(table[uint16_t(p)])<<16)|
                   (uint32_t(table[uint16_t(p>>16)])<<8)|table[uint16_t(p>>32)];
        }
    }
    return true;
}
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
// macOS: the family's swap-info sender (swap_info_notify_dispatch_gated, bound by the build) and this kernel's own async result
// sender (protected in IOUserClient.h).
extern "C" void native_legacy_swap_info_dispatch(void *display,void *blob);
extern "C" IOReturn native_legacy_relbufinfo_notify_dispatch(void *display,uint32_t swapID,uint64_t time1,uint64_t time2);
IOReturn nativeSendAsyncResult(io_user_reference_t *reference,IOReturn result,io_user_reference_t *args,UInt32 count,IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");
// macOS reads the display's modes from its timing and color elements (CoreDisplay, WindowServer): IOAVFamily's constructors, bound
// by the build (IOAVVideoTimingElement::withData, ::setColorElements, IOAVVideoColorElement::withCapabilities). The enumerations
// are passed as their integer values.
extern "C" OSObject *native_legacy_ioav_timing(const void *data,uint32_t standardType,uint32_t timingStandard);
extern "C" void native_legacy_ioav_timing_colors(OSObject *timing,OSArray *colors);
// IOMobileFramebufferLegacy::hotPlug_notify(unsigned long long) (macOS): the digital out state IOMobileFramebufferGetDigitalOutState answers.
extern "C" void native_legacy_hotplug_notify(void *display,uint64_t state);
// The request fields validateSwap reads (rectangles, layer masks, options, dimensions, surfaces), for the rejection report of the board probe.
extern "C" const unsigned native_legacy_request_layout[6]={kRequestRect0,kRequestRect1,kRequestMasks,kRequestOptions,kRequestDims,kRequestSurfaces};
extern "C" OSObject *native_legacy_ioav_color(uint32_t standardType,uint32_t depth,uint32_t encoding,uint32_t range,uint32_t eotf,
    uint32_t colorimetry,bool,const OSDictionary *,const OSDictionary *,const OSDictionary *,const OSSet *);
// IOAVElement: its ID (u64) and score (u32); the byte after the score marks an invalid score (IOAVElement::init clears the ID,
// copyProperties reads all three, hasValidScore tests the byte, 26C5035r).
static constexpr unsigned kIOAVElementID=16,kIOAVElementScore=24;
static constexpr uint64_t kDisplayColorID=100,kDisplayTimingID=1000;
#endif
static const NativeDpuBackendOps *gDpuBackendOps=nullptr;
extern "C" volatile uint64_t native_legacy_relbuf_notified=0;
extern "C" volatile uint64_t native_legacy_latchup_broken=0;
extern "C" IOReturn native_legacy_relbuf_notify(void *display,uint32_t swapID,uint64_t time1,uint64_t time2);
class NativeLegacyDisplay;
static NativeLegacyDisplay *gDirectDisplay=nullptr;
static IOLock *gSnapshotLock=nullptr;
extern "C" void native_legacy_direct_snapshot(void);
class NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeLegacyDisplay)
    IOMemoryMap *bootMapping=nullptr;
    void *shadow=nullptr;uint64_t shadowBytes=0;bool shadowValid=false;
    bool primary=false;
    bool logicalPM=false;
    bool transferred=false;
    // Every request the validator accepted and the family has not retired yet. A client may submit swap N+1 while swap N is still on the GPU
    // (int-131: swap 3 was validated during swap 2's GPU copy and one remembered pointer lost swap 2, which then never retired and left
    // every wait on it busy), so more than one can be pending.
    const OriginalLegacySwapRequest *validated[8]={};
    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if(!request)return false;
        if(ml)return mlIsValidated(request);
        for(auto entry: validated)if(entry==request)return true;
        return false;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {
        if(ml)mlRemoveValidated(request);
        for(unsigned i=0;i<8;++i)if(validated[i]==request){validated[i]=nullptr;validatedAt[i]=0;validatedAtMach[i]=0;traceRequestIds[i]=0;}
    }
    uint64_t traceRequestIds[8];
    uint64_t traceNextRequest=0;
    uint64_t traceId(const OriginalLegacySwapRequest *r) {
        if(ml)return mlTraceId(r);
        for(unsigned i=0;i<8;++i)if(validated[i]==r){if(!traceRequestIds[i])traceRequestIds[i]=++traceNextRequest;return traceRequestIds[i];}
        return 0;
    }
    uint64_t validatedAt[8];   // no initializer: IOKit objects are allocated zeroed, and a member memset would push the constructor's call to the original C2 out of the binding check's window
    uint64_t validatedAtMach[8];   // no initializer: mach_absolute_time() when request was validated
    uint64_t validatedMachAt(const OriginalLegacySwapRequest *request) const {
        if(ml)return mlValidatedMachAt(request);
        for(unsigned i=0;i<8;++i)if(validated[i]==request)return validatedAtMach[i];
        return 0;
    }
    static uint64_t nowUs() {uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
    unsigned validatedCount() const {
        if(ml)return mlValidatedCount();
        unsigned n=0;for(auto entry: validated)if(entry)++n;return n;
    }
    void stat(unsigned index) {native_legacy_swapstat[index]=native_legacy_swapstat[index]+1;}
    void note(unsigned event,int slot,const OriginalLegacySwapRequest *request) {
        if(&native_gpu_trace_enabled && native_gpu_trace_enabled()) {
            OSObject *surface=nullptr;
            if(request)memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
            IOMemoryDescriptor *memory=surface?native_legacy_surface_descriptor(surface):nullptr;
            uint64_t physical=0;
            // Validation precedes prepare(). Only a retained direct slot owns wired pages.
            const auto *pool=mlSlotPoolConst();
            const unsigned poolCount=mlSlotCount();
            for(unsigned k=0;k<poolCount;++k)if(pool[k].surface==surface && pool[k].memory==memory){physical=pool[k].physical;break;}
            gpuTraceEvent(GpuTraceDisplay,0,traceId(request),event,uint64_t(uintptr_t(request)),uint64_t(uintptr_t(surface)),physical,
                          slot,shownSlot,pendingSlot,validatedCount());
            if(surface && (event==1 || event==4))gpuTraceEvent(GpuTraceDisplaySurface,0,traceId(request),physical,native_legacy_surface_width(surface),
                native_legacy_surface_height(surface),native_legacy_surface_stride(surface),native_legacy_surface_format(surface),
                native_legacy_surface_allocation(surface),memory?memory->getLength():0);
        }
        uint32_t submitted=0,retired=0;uint32_t outstanding=0;
        if(&native_adreno_fences && native_adreno_fences(&submitted,&retired)){const int32_t d=int32_t(submitted-retired);outstanding=d>0?(d>255?255:uint32_t(d)):0;}
        if(!native_legacy_ring_cap)return;
        const uint32_t n=native_legacy_ring_count;volatile uint64_t *at=native_legacy_ring[n&(native_legacy_ring_cap-1)];
        at[0]=nowUs();
        at[1]=uint64_t(event)<<56|uint64_t(slot+1)<<48|uint64_t(validatedCount()&255)<<40|uint64_t(outstanding)<<24|((uintptr_t(request)>>4)&0xffffff);
        native_legacy_ring_count=n+1;
    }
    // Microseconds since this request was validated, 0 when it is not tracked.
    uint64_t sinceValidated(const OriginalLegacySwapRequest *request) const {
        if(ml)return mlSinceValidated(request);
        for(unsigned i=0;i<8;++i)if(validated[i]==request && validatedAt[i])return nowUs()-validatedAt[i];
        return 0;
    }
    void noteFlipDelay(const OriginalLegacySwapRequest *request) {
        const uint64_t us=sinceValidated(request);
        if(!us)return;
        native_legacy_swapstat[14]=native_legacy_swapstat[14]+uint32_t(us);
        if(us>native_legacy_swapstat[13])native_legacy_swapstat[13]=uint32_t(us>0xffffffffull?0xffffffffull:us);
        if(us>100000) {
            stat(12);
            if(!native_legacy_snap_count && native_legacy_ring_cap) {
                const uint32_t n=native_legacy_ring_count;
                for(unsigned i=0;i<64;++i) {
                    const uint32_t from=n>=64?n-64+i:i;
                    const uint32_t mask=native_legacy_ring_cap-1;native_legacy_snap[i][0]=from<n?native_legacy_ring[from&mask][0]:0;native_legacy_snap[i][1]=from<n?native_legacy_ring[from&mask][1]:0;
                }
                native_legacy_snap_count=1;
            }
        }
    }
    void addValidated(const OriginalLegacySwapRequest *request) {
        if(isValidated(request))return;
        const uint64_t us=nowUs(),mt=mach_absolute_time();
        for(unsigned i=0;i<8;++i)if(!validated[i]){validated[i]=request;validatedAt[i]=us;validatedAtMach[i]=mt;return;}
        validated[0]=request;validatedAt[0]=us;validatedAtMach[0]=mt;
    }
    const OriginalLegacySwapRequest *gpuRequest=nullptr;
    uint64_t gpuTraceRequest=0;
    uint64_t gpuLength=0;
    bool gpuBypass=false;
    // The swap of the frame the GPU client is copying already retired (boot-arg early-retire, default 1). Retiring the offered
    // swap releases the frame shown before it, whose copy has finished (transferred held this one back); the offered frame itself stays
    // in use until the next swap retires, so the compositor never writes a frame the GPU is still reading.
    bool gpuRetired=false;
    // How a half-float surface is encoded (boot-arg fb-half=2: values already sRGB-encoded), as the GPU client converts it.
    static uint32_t halfOfferFormat() {
        return nativeHalfOfferFormat();
    }
    // The refresh tick runs on the family's work loop, the loop of the command gate that registers and removes the vsync clients, so the
    // client queue (kLegacyVsyncClients) never changes while the sender walks it.
    IOTimerEventSource *vsyncTimer=nullptr;
    uint64_t vsyncInterval=0,vsyncNext=0,vsyncPllAnchor=0,vsyncPllMaxSlew=0;
    uint64_t measuredPeriod=0,lastConfirmedLatchAbs=0;
    native_timed_present::PeriodEstimator periodEst={};
    uint64_t latchLeadAbs=0,latchPollAbs=0;
    uint64_t latchCoarseSleeps=0,latchFinePolls=0,latchCoarseOvershoots=0;
    unsigned vsyncHz=0;
    bool vsyncArmed=false,gopVsyncPll=false,gopLatch2Stage=false,latchCoarseWake=false;
    // Direct scanout state, used on the work loop only. DPU 9.2 inside the MDP block (0xae01000): VIG 0 and 1 at 0x4000 and 0x6000 (source
    // address 0 at +0x14, stride 0 at +0x24; VIG 1 takes the right half through its own source x), CTL 0 at 0x15000 (flush at +0x18, VIG 0
    // and 1 are bits 0 and 1). i562: a flush of the two pipes latched within 5.4 ms with no start (the panel refreshes by itself).
    struct DirectSlot {
        OSObject *surface;
        IOMemoryDescriptor *memory;
        IOMemoryDescriptor *compMemory;
        uint32_t iova;
        uint32_t pages;
        uint64_t used,physical,midPhysical,lastPhysical,anchorPhysical;
        native_dpu::UbwcInfo ubwc;
    };
    static constexpr unsigned kDirectSlots=4;
    DirectSlot directSlots[kDirectSlots]={};
    // Heap-allocated multi-layer state (allocated only when dpu-layers > 1 and backend has kCapMultiLayer).
    // Keeping a single pointer with no inline initializer preserves NativeLegacyDisplay's compact constructor window.
    struct MultiLayerLayerPlan {
        bool active;
        bool updated;
        bool scaled;
        OSObject *surface;
        uint32_t format;
        uint32_t planes;
        uint8_t transfer;
        uint32_t stride;
        native_dpu::Geometry geom;
        native_dpu::VideoInfo video;
    };
    struct ValidatedPlan {
        const OriginalLegacySwapRequest *request;
        uint64_t validatedAtUs;
        uint64_t validatedAtMach;
        uint64_t traceReqId;
        MultiLayerLayerPlan layers[native_dpu::kMaxLayers];
        uint32_t activeMask;
        uint32_t background;
        bool backgroundUpdated;
        bool blank;
        bool valid;
    };
    struct LayerCurState {
        bool active;
        uint32_t format;
        uint8_t transfer;
        uint32_t stride;
        native_dpu::Geometry geom;
        native_dpu::VideoInfo video;
        native_dpu::UbwcInfo ubwc;
    };
    struct MultiLayerState {
        static constexpr unsigned kPlanSlots=32;
        static constexpr unsigned kMaxSlots=native_dpu::kMaxDirectSlots;
        unsigned maxLayers;
        uint32_t slotMask;
        bool yuvEnabled;
        bool ubwcEnabled;
        bool fp16Enabled;
        bool tenBitEnabled;
        DirectSlot slots[kMaxSlots];
        int shownSlots[native_dpu::kMaxLayers];
        int pendingSlots[native_dpu::kMaxLayers];
        int stagedSlots[native_dpu::kMaxLayers];
        uint32_t allocatingSlotMask;
        uint32_t reservedSlotMask;
        // A queue timeout does not retract a CTL write. Protect every
        // possibly scanned mapping until the next confirmed replacement.
        uint32_t cancelledMask;
        bool retiring;
        bool restoringScanout;
        bool wakeRetryPending;
        unsigned wakeRetryCount;
        const OriginalLegacySwapRequest *wakeRetryRequest;
        const OriginalLegacySwapRequest *wantedBlack;
        bool pmOff;
        bool confirmedBlack;
        LayerCurState curLayerState[native_dpu::kMaxLayers];
        LayerCurState nextLayerState[native_dpu::kMaxLayers];
        LayerCurState valLayerState[native_dpu::kMaxLayers];
        uint32_t curBackground;
        uint32_t nextBackground;
        uint32_t valBackground;
        uint32_t lastFrameCounter;
        bool haveFrameCounter;
        bool pendingHasCounter;
        uint32_t pendingStartCounter;
        uint32_t pendingActiveCount;
        bool pendingIsCursorOnly;
        ValidatedPlan plans[kPlanSlots];
        IOSimpleLock *planLock;
    };
    MultiLayerState *ml;       // no initializer: zero-allocated by IOKit
    uint32_t directPagesCap;   // no initializer: zero-allocated by IOKit
    DirectSlot *mlSlotPool() {return ml?ml->slots:directSlots;}
    const DirectSlot *mlSlotPoolConst() const {return ml?ml->slots:directSlots;}
    unsigned mlSlotCount() const {return ml?MultiLayerState::kMaxSlots:kDirectSlots;}
    IOInterruptState mlLock() const {
        return (ml && ml->planLock)?IOSimpleLockLockDisableInterrupt(ml->planLock):0;
    }
    void mlUnlock(IOInterruptState st) const {
        if(ml && ml->planLock)IOSimpleLockUnlockEnableInterrupt(ml->planLock,st);
    }
    bool mlIsLiveRequest(const OriginalLegacySwapRequest *r) const {
        return r && (r==latchRequest || r==fenceFor || r==gpuRequest || r==stagedRequest || r==pendingSwapRequest());
    }
    bool mlIsValidated(const OriginalLegacySwapRequest *request) const {
        if(!ml || !request)return false;
        const IOInterruptState st=mlLock();
        bool found=false;
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
            if(ml->plans[i].valid && ml->plans[i].request==request){found=true;break;}
        }
        mlUnlock(st);
        return found;
    }
    void mlRemoveValidated(const OriginalLegacySwapRequest *request) {
        if(!ml || !request)return;
        const IOInterruptState st=mlLock();
        if(ml->wantedBlack==request)ml->wantedBlack=nullptr;
        if(ml->wakeRetryRequest==request) {
            ml->wakeRetryRequest=nullptr;
            ml->wakeRetryPending=false;
            ml->wakeRetryCount=0u;
        }
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
            if(ml->plans[i].valid && ml->plans[i].request==request)ml->plans[i]={};
        }
        mlUnlock(st);
    }
    unsigned mlValidatedCount() const {
        if(!ml)return 0;
        const IOInterruptState st=mlLock();
        unsigned n=0;
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i)if(ml->plans[i].valid)++n;
        mlUnlock(st);
        return n;
    }
    uint64_t mlValidatedMachAt(const OriginalLegacySwapRequest *request) const {
        if(!ml || !request)return 0;
        const IOInterruptState st=mlLock();
        uint64_t mt=0;
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
            if(ml->plans[i].valid && ml->plans[i].request==request){mt=ml->plans[i].validatedAtMach;break;}
        }
        mlUnlock(st);
        return mt;
    }
    uint64_t mlSinceValidated(const OriginalLegacySwapRequest *request) const {
        if(!ml || !request)return 0;
        const IOInterruptState st=mlLock();
        uint64_t at=0;
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
            if(ml->plans[i].valid && ml->plans[i].request==request){at=ml->plans[i].validatedAtUs;break;}
        }
        mlUnlock(st);
        return at?(nowUs()-at):0;
    }
    uint64_t mlTraceId(const OriginalLegacySwapRequest *request) {
        if(!ml || !request)return 0;
        const IOInterruptState st=mlLock();
        uint64_t id=0;
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
            if(ml->plans[i].valid && ml->plans[i].request==request) {
                if(!ml->plans[i].traceReqId)ml->plans[i].traceReqId=++traceNextRequest;
                id=ml->plans[i].traceReqId;
                break;
            }
        }
        mlUnlock(st);
        return id;
    }
    // A partial swap owns only its explicit changes. The validation base
    // includes earlier queued swaps, the execution base only confirmed ones.
    static void mlResolvePlan(ValidatedPlan &plan,const LayerCurState *base,uint32_t background) {
        if(!plan.backgroundUpdated)plan.background=background;
        plan.activeMask=0u;
        for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
            auto &layer=plan.layers[l];
            if(!layer.updated) {
                const auto &cur=base[l];
                layer.active=cur.active;
                layer.format=cur.format;
                layer.transfer=cur.transfer;
                layer.stride=cur.stride;
                layer.geom=cur.geom;
                layer.video=cur.video;
                layer.scaled=cur.active && cur.geom.scaled();
                layer.surface=nullptr;
            }
            if(layer.active)plan.activeMask|=1u<<l;
        }
        plan.blank=!plan.activeMask;
    }
    void mlApplyPlanLocked(ValidatedPlan &plan) {
        mlResolvePlan(plan,ml->valLayerState,ml->valBackground);
        for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
            const auto &p=plan.layers[l];
            if(!p.updated)continue;
            auto &dst=ml->valLayerState[l];
            dst={};
            if(p.active)dst={true,p.format,p.transfer,p.stride,p.geom,p.video,{}};
        }
        ml->valBackground=plan.background;
        ml->wantedBlack=plan.blank && !(plan.background & 0x00ffffffu)?plan.request:nullptr;
    }
    bool mlStoreValidatedPlan(const OriginalLegacySwapRequest *request,ValidatedPlan &plan,bool &wake) {
        if(!ml || !request)return false;
        const uint64_t us=nowUs(),mt=mach_absolute_time();
        const IOInterruptState st=mlLock();
        if(ml->retiring){mlUnlock(st);return false;}
        int slot=-1;
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
            if(ml->plans[i].valid && ml->plans[i].request==request){slot=int(i);break;}
        }
        if(slot<0) {
            for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
                if(!ml->plans[i].valid){slot=int(i);break;}
            }
        }
        if(slot<0) {
            // Every queued request needs its own plan until retirement. The
            // family will not validate the next head a second time.
            uint64_t bestAt=UINT64_MAX;
            for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
                const auto *r=ml->plans[i].request;
                if(mlIsLiveRequest(r) || mlIsQueuedSwap(r))continue;
                if(ml->plans[i].validatedAtUs<bestAt){bestAt=ml->plans[i].validatedAtUs;slot=int(i);}
            }
            if(slot<0){mlUnlock(st);return false;}
        }
        plan.request=request;
        plan.validatedAtUs=us;
        plan.validatedAtMach=mt;
        plan.traceReqId=0;
        plan.valid=true;
        const bool wasDark=gPanelBlanked || ml->wantedBlack;
        mlApplyPlanLocked(plan);
        ml->plans[slot]=plan;
        wake=!ml->wantedBlack && !ml->pmOff && wasDark;
        mlUnlock(st);
        return true;
    }
    bool mlCopyValidatedPlan(const OriginalLegacySwapRequest *request,ValidatedPlan *out) const {
        if(!ml || !request || !out)return false;
        const IOInterruptState st=mlLock();
        bool found=false;
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
            if(ml->plans[i].valid && ml->plans[i].request==request) {
                *out=ml->plans[i];
                found=true;
                break;
            }
        }
        mlUnlock(st);
        return found;
    }
    // Only a discarded head invalidates the projection. Its family link
    // has already been removed. Slot reuse need not follow submission order.
    bool mlRebaseAfterDrop() {
        const IOInterruptState st=mlLock();
        for(unsigned l=0;l<native_dpu::kMaxLayers;++l)ml->valLayerState[l]=ml->curLayerState[l];
        ml->valBackground=ml->curBackground;
        ml->wantedBlack=nullptr;
        const auto *head=pendingSwapRequest();
        const auto *r=head;
        for(unsigned n=0;r && n<MultiLayerState::kPlanSlots;++n,r=queuedAfter(r)) {
            for(auto &plan:ml->plans) {
                if(!plan.valid || plan.request!=r)continue;
                mlApplyPlanLocked(plan);
                break;
            }
        }
        // An early wake can supersede a real black latch, then fail before
        // any new scan. Retract it only for an empty queue and known scanout.
        const bool dark=!head && ml->confirmedBlack && !ml->cancelledMask &&
                        !ml->retiring && !ml->pmOff;
        if(dark) {
            gPanelBlanked=true;
            __atomic_store_n(&native_legacy_panel_off,1u,__ATOMIC_RELEASE);
        }
        mlUnlock(st);
        return dark;
    }
    bool mlIsQueuedSwap(const OriginalLegacySwapRequest *r) const {
        if(!r)return false;
        const OriginalLegacySwapRequest *node=pendingSwapRequest();
        for(unsigned hops=0;node && hops<64u;++hops) {
            if(node==r)return true;
            node=queuedAfter(node);
        }
        return false;
    }
    // Matches caihong padPruneStaleValidated: drop abandoned plans >20 ms old not live or queued.
    void mlPruneStaleValidated() {
        if(!ml)return;
        const uint64_t now=nowUs();
        const IOInterruptState st=mlLock();
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i) {
            const OriginalLegacySwapRequest *r=ml->plans[i].request;
            if(!ml->plans[i].valid || !r || !ml->plans[i].validatedAtUs || now<=ml->plans[i].validatedAtUs+20000ull)continue;
            if(mlIsLiveRequest(r) || mlIsQueuedSwap(r))continue;
            ml->plans[i]={};
        }
        mlUnlock(st);
    }
    void mlReleaseReservations() {
        if(!ml)return;
        const bool had=(ml->reservedSlotMask!=0u);
        ml->reservedSlotMask=0u;
        if(had) {
            if(const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE)) {
                if(backendActive && nativeDpuBackendHasV2(ops) && ops->reserveScanout) {
                    ops->reserveScanout(ops->context,nullptr,0u);
                }
            }
        }
    }
    void resetMultiLayerOnCancel() {
        if(!ml)return;
        mlReleaseReservations();
        const IOInterruptState st=mlLock();
        for(unsigned i=0;i<MultiLayerState::kPlanSlots;++i)ml->plans[i]={};
        for(unsigned l=0;l<native_dpu::kMaxLayers;++l)ml->valLayerState[l]=ml->curLayerState[l];
        ml->valBackground=ml->curBackground;
        ml->wantedBlack=nullptr;
        ml->wakeRetryRequest=nullptr;
        ml->wakeRetryPending=false;
        ml->wakeRetryCount=0u;
        ml->restoringScanout=false;
        mlUnlock(st);
        for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
            const int slot=ml->pendingSlots[l];
            if(ml->pendingActiveCount && slot>=0 && slot<int(MultiLayerState::kMaxSlots))
                ml->cancelledMask|=1u<<unsigned(slot);
            ml->pendingSlots[l]=-1;
            ml->stagedSlots[l]=-1;
        }
        ml->allocatingSlotMask=0u;
        // The first counter sample may belong to the cancelled request.
        ml->haveFrameCounter=ml->haveFrameCounter || ml->pendingHasCounter;
        ml->pendingStartCounter=0u;
        ml->pendingHasCounter=false;
        ml->pendingActiveCount=0u;
        ml->pendingIsCursorOnly=false;
    }
    bool isSlotPinned(int k) const {
        if(k==shownSlot || k==pendingSlot || k==stagedSlot || snapshotPin.isPinnedSlot(k))return true;
        if(!ml)return false;
        for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
            if(k==ml->shownSlots[l] || k==ml->pendingSlots[l] || k==ml->stagedSlots[l])return true;
        }
        if(k>=0 && k<int(MultiLayerState::kMaxSlots) && ((ml->allocatingSlotMask | ml->reservedSlotMask | ml->cancelledMask) & (1u<<unsigned(k))))return true;
        return false;
    }
    IOMemoryMap *mdpMap=nullptr;
    volatile uint32_t *mdp=nullptr;
    uint64_t *directPages=nullptr;
    IOTimerEventSource *latchTimer=nullptr;
    const OriginalLegacySwapRequest *latchRequest=nullptr;
    uint64_t latchStart=0,directClock=0,lastConfirmedLatchUs=0,obsValidatedUs=0;
    uint64_t pendingFlipSubmitUs=0,pendingContentHash=0,prevConfirmedHash=0;
    uint32_t pendingObs5FrameId=0,pendingFenceWaitUs=0,lastFenceWaitUs=0,obsContentGen=0;
    uint8_t pendingDigestFlags=0;
    bool hasPrevConfirmedHash=false;
    unsigned lastConfirmedHz=0;
    bool phase1=false;
    void obsPath(unsigned path) {
        if(phase1){Phase1Write update;obsSet(8,path);obsInc(25+path);}
    }
    void confirmObservedLatch(uint64_t now) {
        const unsigned rate=vsyncHz?vsyncHz:native_legacy_refresh_hz();
        const unsigned hz=rate<=240?rate:0;
        obsSet(15,hz);
        if(!lastConfirmedLatchUs)obsInc(31);
        else if(!hz || !lastConfirmedHz)obsInc(18);
        else if(hz!=lastConfirmedHz)obsInc(32);
        else if(now<=lastConfirmedLatchUs)obsInc(33);
        else if(!obsValidatedUs)obsInc(34);
        else if(obsValidatedUs>lastConfirmedLatchUs && obsValidatedUs-lastConfirmedLatchUs>=50000)
            obsInc(17); // No validated request for at least 50 ms between these confirmations.
        else {
            const uint64_t dt=now-lastConfirmedLatchUs, scaled=dt*hz;
            const unsigned bin=scaled<=1000000?0:scaled<=1500000?1:scaled<=2000000?2:
                scaled<=2500000?3:scaled<=3000000?4:scaled<=4000000?5:6;
            obsInc(19+bin);obsInc(10);obsInc(11,dt);
            if(dt>obsGet(12))obsSet(12,dt);
            if(bin>=2)obsInc(13);
            if(bin>=4)obsInc(14);
        }
        lastConfirmedLatchUs=now;lastConfirmedHz=hz;
    }
    int shownSlot=-1,pendingSlot=-1,stagedSlot=-1;
    uint32_t shownStride=0,stagedStride=0;
    // M4.8 Component A: 3-stage direct-scanout pipeline (Stage 1 shownSlot, Stage 2 pendingSlot/latchRequest,
    // Stage 3 stagedSlot/stagedRequest pre-mapped, pre-fenced, and pre-digested in parallel with Stage 2 latch wait).
    struct Taken { const OriginalLegacySwapRequest *request; uint64_t seq; };
    Taken takenSwaps[8];   // no initializer: zero-allocated by IOKit, cleared in startDirect/cancelSwapsAfterTimeout/stop
    uint64_t takeSeq=0;
    uint64_t take(const OriginalLegacySwapRequest *request) {
        for(const Taken &t:takenSwaps)if(t.request==request)return t.seq;
        for(Taken &t:takenSwaps)if(!t.request){t={request,++takeSeq};return t.seq;}
        takenSwaps[0]={request,++takeSeq};return takenSwaps[0].seq;
    }
    void untake(const OriginalLegacySwapRequest *request) {
        for(Taken &t:takenSwaps)if(t.request==request)t={};
    }
    uint64_t seqOf(const OriginalLegacySwapRequest *request) const {
        for(const Taken &t:takenSwaps)if(request && t.request==request)return t.seq;
        return 0;
    }
    const OriginalLegacySwapRequest *firstUntaken() const {
        for(const OriginalLegacySwapRequest *r=pendingSwapRequest();r;r=queuedAfter(r)) {
            if(!seqOf(r))return r;
        }
        return nullptr;
    }
    // M4.8 Component B: Switch ScanReturn zero-tearing runtime verifier (static to keep IOKit instance/ctor lean).
    static inline native_display::ScanReturn scanReturn;
    static inline native_display::SnapshotPin snapshotPin;
    static inline const char scanBlank=0;
    void noteScanTaken(const OriginalLegacySwapRequest *request,const void *page) {
        if(!request || seqOf(request))return;
        const uint64_t seq=take(request);
        scanReturn.taken(seq,page);
    }
    int scanSlotOf(const void *page) const {
        if(!page || page==&scanBlank)return -1;
        const DirectSlot *pool=mlSlotPoolConst();
        const unsigned count=mlSlotCount();
        for(unsigned k=0;k<count;++k)if(pool[k].memory==page)return int(k);
        return -1;
    }
    const char *scanReach(int entry) const {
        const unsigned count=mlSlotCount();
        if(entry<0 || entry>=int(count))return nullptr;
        const DirectSlot *pool=mlSlotPoolConst();
        if(!ml && !directBoot && mdp && pool[entry].iova && mdp[(kVig[0]+0x14)/4]==pool[entry].iova)
            return "VIG0 active IOVA scans the page";
        if(entry==shownSlot)return "shownSlot scans the page";
        if(entry==pendingSlot)return "pendingSlot armed for latch";
        if(entry==stagedSlot)return "stagedSlot pre-staged for flip";
        if(ml) {
            if(ml->cancelledMask & (1u<<unsigned(entry)))return "cancelled slot may still be scanned";
            for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
                if(entry==ml->shownSlots[l])return "shownSlots scans the page";
                if(entry==ml->pendingSlots[l])return "pendingSlots armed for latch";
                if(entry==ml->stagedSlots[l])return "stagedSlots pre-staged for flip";
            }
        }
        return nullptr;
    }
    void scanOverlap(const char *why,int entry,uint64_t seq) {
        const uint32_t ovl=__atomic_fetch_add(&native_legacy_scan_return[2],1u,__ATOMIC_RELAXED);
        if(ovl<16u) {
            IOLog("NativeLegacyDisplay: scan return overlap #%u: %s (slot=%d seq=%llu shown=%d pending=%d staged=%d boot=%d)\n",
                  ovl+1,why,entry,(unsigned long long)seq,shownSlot,pendingSlot,stagedSlot,directBoot?1:0);
        }
    }
    void scanReturnRetired(const OriginalLegacySwapRequest *request) {
        const uint64_t seq=seqOf(request);
        if(!seq)return;
        const void *back=scanReturn.retired(seq);
        untake(request);
        if(!back || back==&scanBlank)return;
        __atomic_fetch_add(&native_legacy_scan_return[1],1u,__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_legacy_scan_return[0],1u,__ATOMIC_RELAXED);
        const int entry=scanSlotOf(back);
        if(const char *why=scanReach(entry))scanOverlap(why,entry,seq);
    }
    // Keep the first successful fence snapshot for this request across pending and busy polls.
    struct E1Snapshot {
        bool valid;
        uint32_t globalTarget,surfTarget[2];
        uint64_t startUs,surfReadyUs,globalReadyUs;
        uint16_t flags;
        uint32_t fenceWaitUs;
    };
    const OriginalLegacySwapRequest *fenceFor=nullptr;
    uint32_t fenceTarget=0,fenceTarget1=0;
    uint64_t fenceSince=0;
    bool fenceCaptured=false,fenceSlow=false;
    native_dpu::FetchLayout lastBackendLayout={};
    bool hasBackendLayout=false;
    bool backendActive=false;
    bool gopSurfaceFence=false,gopDirectPipeline=false,gopFenceIrq=false,gopTimedPresent=false,timedKickDeferred=false;
    bool e1HaveSurf=false,fenceWatchArmed=false;
    uint32_t e1SurfTarget[2]={0,0},e1SurfEpoch=0;
    uint64_t e1StartUs=0,e1SurfReadyUs=0,e1GlobalReadyUs=0;
    uint16_t e1Flags=0;
    E1Snapshot pendingE1,stagedE1;   // no initializers: zero-allocated by IOKit, explicitly assigned/cleared
    const OriginalLegacySwapRequest *stagedRequest=nullptr;
    bool stagedReady=false;
    uint64_t stagedContentHash=0;
    uint32_t stagedObs5FrameId=0,stagedFenceWaitUs=0;
    uint8_t stagedDigestFlags=0;
    void clearStaged() {
        stagedRequest=nullptr;stagedSlot=-1;stagedStride=0;stagedReady=false;
        stagedContentHash=0;stagedObs5FrameId=0;stagedFenceWaitUs=0;stagedDigestFlags=0;
        stagedE1={};
    }
    void disarmFenceWatch() {
        if(fenceWatchArmed) {
            fenceWatchArmed=false;
            if(&native_adreno_disarm_display_watch)native_adreno_disarm_display_watch();
        }
    }
    IOTimerEventSource *fenceTimer=nullptr;
    IOInterruptEventSource *fenceWakeSource=nullptr;
    bool directOn=false,directBoot=true;
    IOInterruptEventSource *vblankWakeSource; // no initializer: zero-allocated by IOKit
    bool gopHwVblank;                         // no initializer: zero-allocated by IOKit
    static void hwVblankCallback(void *ctx) {
        auto *d=static_cast<NativeLegacyDisplay *>(ctx);
        if(d && d->vblankWakeSource)d->vblankWakeSource->interruptOccurred(nullptr,nullptr,0);
    }
    static void hwVblankFired(OSObject *owner,IOInterruptEventSource *,int) {
        static_cast<NativeLegacyDisplay *>(owner)->hwVblankTick();
    }
    void hwVblankTick() {
        if(!__atomic_load_n(&gopHwVblank,__ATOMIC_ACQUIRE))return;
        const uint64_t hwTs=(&sheng_dpu_vblank_last_abs)?sheng_dpu_vblank_last_abs():0;
        const uint64_t now=hwTs?hwTs:mach_absolute_time();
        if(gopVsyncPll)vsyncPllAnchor=now;
        if(latchRequest){if(latchTimer)latchTimer->cancelTimeout();latchTick();}
        if(vsyncArmed && vsyncWanted() && vsyncTimer) {
            native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);
            native_legacy_vsync_observed(1,vsyncHz);
            vsyncNext=now+vsyncInterval;
            // Keep software timer strictly as a 25 ms watchdog fallback while HW VBlank drives vsync.
            uint64_t wd=0;nanoseconds_to_absolutetime(25000000ull,&wd);
            vsyncTimer->wakeAtTime(now+wd);
            if(timedKickDeferred){timedKickDeferred=false;kickSwapQueue();}
        } else if(vsyncArmed && !vsyncWanted()) {
            vsyncArmed=false;
            if(vsyncTimer)vsyncTimer->cancelTimeout();
            native_legacy_vsync_observed(2,vsyncHz);
        }
        if(!vsyncWanted() && !latchRequest && &sheng_dpu_vblank_arm) {
            sheng_dpu_vblank_arm(false);
        }
    }
    static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018,kBootIova=0xb8000000U,kBootStride=0x2fa0;
    static void fenceWakeCallback(void *ctx) {
        auto *d=static_cast<NativeLegacyDisplay *>(ctx);
        if(d && d->fenceWakeSource)d->fenceWakeSource->interruptOccurred(nullptr,nullptr,0);
    }
    static void fenceWakeFired(OSObject *owner,IOInterruptEventSource *,int) {
        static_cast<NativeLegacyDisplay *>(owner)->fenceTick(true);
    }
    bool presentNotDue(const OriginalLegacySwapRequest *request) {
        if(!gopTimedPresent || !request || !vsyncInterval || (!vsyncArmed && !latchRequest))return false;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        uint64_t requested=0;
        memcpy(&requested,reinterpret_cast<const unsigned char *>(request)+kRequestSwapInfoA,sizeof(requested));
        if(!requested)return false;
        uint64_t horizon=0;nanoseconds_to_absolutetime(1000000000ull,&horizon);
        const uint64_t nowCont=mach_continuous_time();
        const uint64_t nowAbs=mach_absolute_time();
        const uint64_t effPeriod=measuredPeriod?measuredPeriod:vsyncInterval;
        const native_timed_present::Clock clock={nowAbs,nowCont,vsyncPllAnchor,effPeriod,horizon,validatedMachAt(request),false,measuredPeriod!=0};
        const auto d=native_timed_present::decide(requested,clock);
        if(d==native_timed_present::Decision::LatchupBroken) {
            __atomic_fetch_add(&native_legacy_latchup_broken,1ull,__ATOMIC_RELAXED);
        }
        if(native_timed_present::due(d))return false;
        timedKickDeferred=true;
        return true;
#else
        (void)request;
        return false;
#endif
    }
    uint32_t desiredDirectLayers(const NativeDpuBackendOps **outOps=nullptr) const {
        if(outOps)*outOps=nullptr;
        unsigned mode=2;PE_parse_boot_argn("dpu-scanout",&mode,sizeof(mode));
        if(mode<2 || !directBankReady() || !primary)return 1u;
        const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
        if(!ops || !(ops->capabilities & native_dpu::kCapMultiLayer))return 1u;
        unsigned dpuLayers=0;
        const bool hasDpuLayersArg=PE_parse_boot_argn("dpu-layers",&dpuLayers,sizeof(dpuLayers));
        if(!hasDpuLayersArg)dpuLayers=nativeDpuBackendDefaultLayers(ops);
        if(dpuLayers>native_dpu::kMaxLayers)dpuLayers=native_dpu::kMaxLayers;
        if(dpuLayers<1u)dpuLayers=1u;
        if(outOps)*outOps=ops;
        return dpuLayers;
    }
    static bool directBankReady() {
        if(!&native_ufs_dpu_map || !&native_ufs_dpu_state)return false;
        const uint32_t state=native_ufs_dpu_state;
        // ShengUfs publishes bit 31 plus the 8-bit S2CR bank index.
        // Its 0xdead0001..5 failure codes also have bit 31 set.
        if(&sheng_display_standby_can_scanout)return (state & 0xffffff00u)==0x80000000u;
        return (state>>31)!=0u;
    }
    void publishInitialLayerProperties() {
        const NativeDpuBackendOps *ops=nullptr;
        const uint32_t layers=desiredDirectLayers(&ops);
        if(layers>1u && ops) {
            OSDictionary *dict=OSDictionary::withCapacity(1);
            OSNumber *count=OSNumber::withNumber(uint64_t(layers),32);
            if(dict && count && dict->setObject("MaxNumLayers",count))setProperty("IOMFBNumLayers",dict);
            OSSafeReleaseNULL(count);OSSafeReleaseNULL(dict);
            setProperty("IOMFBDisableFlip",kOSBooleanTrue);
            if(&native_dpu_ubwc_ready && native_dpu_ubwc_ready()) {
                constexpr uint64_t kMaxComp=64ULL<<20;
                setProperty("IOMFBMaxCompressedSizeInBytes",kMaxComp,64);
                setProperty("IOMFBCompressionSupport",1ULL,32);
                setProperty("IOMFBAsyncRGBCompressionSupport",0ULL,32);
            }
        } else {
            publishOneLayer();
        }
    }
    void startDirect() {
        // The firmware buffer may have changed while this service was stopped.
        shadowValid=false;
        unsigned mode=2;PE_parse_boot_argn("dpu-scanout",&mode,sizeof(mode));
        if(mode<2 || !directBankReady() || !primary) {
            publishOneLayer();removeProperty("IOMFBDisableFlip");return;
        }
        // Sheng only presents and polls via the board backend. Requiring a
        // second mapping for the unused raw VIG path can disable scanout for
        // the entire session when this first, redundant allocation fails.
        const bool requireBackend=(&sheng_display_standby_can_scanout!=nullptr);
        if(!requireBackend) {
            IODeviceMemory *memory=IODeviceMemory::withRange(0xae01000,0x8f000);
            mdpMap=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
            if(memory)memory->release();
        }
        IOWorkLoop *loop=getWorkLoop();
        latchTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::latchFired):nullptr;
        fenceTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;
        const bool addedFence=fenceTimer && loop && loop->addEventSource(fenceTimer)==kIOReturnSuccess;
        const bool addedLatch=addedFence && latchTimer && loop->addEventSource(latchTimer)==kIOReturnSuccess;
        if((!requireBackend && (!mdpMap || !mdpMap->getVirtualAddress())) || !addedLatch) {
            if(addedLatch)loop->removeEventSource(latchTimer);
            if(addedFence)loop->removeEventSource(fenceTimer);
            OSSafeReleaseNULL(mdpMap);OSSafeReleaseNULL(latchTimer);OSSafeReleaseNULL(fenceTimer);
            publishOneLayer();removeProperty("IOMFBDisableFlip");return;
        }
        mdp=mdpMap?reinterpret_cast<volatile uint32_t *>(mdpMap->getVirtualAddress()):nullptr;
        const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
        const bool claimed=requireBackend && claimScanout(ops);
        if(ops && (!requireBackend || claimed)) {
            uint32_t w=0,h=0;getDisplayDimensions(&w,&h);
            ScanoutAccess access;
            if(ops->start && (!requireBackend || access.begin()) &&
               ops->start(ops->context,w,h,vsyncHz?vsyncHz:native_legacy_refresh_hz())) {
                backendActive=true;
            }
        }
        // On sheng, limiting composition to one layer must not bypass the
        // board's clock gates, FLUSH checks or mapping lifetime protection.
        unsigned dpuLayers=0;
        const bool hasDpuLayersArg=PE_parse_boot_argn("dpu-layers",&dpuLayers,sizeof(dpuLayers));
        if(!hasDpuLayersArg)dpuLayers=(backendActive && ops)?nativeDpuBackendDefaultLayers(ops):1u;
        if(dpuLayers>native_dpu::kMaxLayers)dpuLayers=native_dpu::kMaxLayers;
        if(dpuLayers<1u)dpuLayers=1u;
        const bool wantMulti=backendActive && ops && (ops->capabilities & native_dpu::kCapMultiLayer) &&
                             (requireBackend ? ops->pollLatched!=nullptr : dpuLayers>1u);
        const uint32_t pagesCap=wantMulti?native_dpu::kMaxSlotPages:8192u;
        auto useBootMapping=[&]() {
            if(directPages)IOFreeData(directPages,size_t(pagesCap)*sizeof(uint64_t));
            directPages=nullptr;directPagesCap=0u;
            if(backendActive && ops && ops->stop)ops->stop(ops->context);
            backendActive=false;
            if(claimed)releaseScanoutClaim();
            loop->removeEventSource(latchTimer);
            loop->removeEventSource(fenceTimer);
            OSSafeReleaseNULL(mdpMap);OSSafeReleaseNULL(latchTimer);OSSafeReleaseNULL(fenceTimer);
            mdp=nullptr;
            publishOneLayer();removeProperty("IOMFBDisableFlip");
        };
        if(requireBackend && (!claimed || !wantMulti)){useBootMapping();return;}
        directPages=static_cast<uint64_t *>(IOMallocData(size_t(pagesCap)*sizeof(uint64_t)));
        if(!directPages){useBootMapping();return;}
        directPagesCap=pagesCap;
        if(wantMulti) {
            MultiLayerState *state=static_cast<MultiLayerState *>(IOMallocZero(sizeof(MultiLayerState)));
            IOSimpleLock *lock=state?IOSimpleLockAlloc():nullptr;
            if(state && lock) {
                state->maxLayers=dpuLayers;
                state->slotMask=nativeDpuBackendSlotMask(ops,true);
                state->ubwcEnabled=(&native_dpu_ubwc_ready && native_dpu_ubwc_ready());
                state->yuvEnabled=((ops->capabilities & native_dpu::kCapYuvNv12P010)!=0) && nativeYuvPlaneBindingsPresent();
                state->fp16Enabled=((ops->capabilities & native_dpu::kCapFp16Rgha)!=0);
                state->tenBitEnabled=((ops->capabilities & native_dpu::kCap10BitL10r)!=0);
                state->planLock=lock;
                for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
                    state->shownSlots[l]=-1;
                    state->pendingSlots[l]=-1;
                    state->stagedSlots[l]=-1;
                }
                ml=state;
                publishMultiLayerProperties();
            } else {
                if(lock)IOSimpleLockFree(lock);
                if(state)IOFree(state,sizeof(MultiLayerState));
                if(requireBackend){useBootMapping();return;}
                publishOneLayer();removeProperty("IOMFBDisableFlip");
            }
        } else {
            publishOneLayer();removeProperty("IOMFBDisableFlip");
        }
        unsigned sfMode=1;PE_parse_boot_argn("gop-surface-fence",&sfMode,sizeof(sfMode));
        gopSurfaceFence=(sfMode!=0);
        unsigned pipeMode=1;PE_parse_boot_argn("gop-direct-pipeline",&pipeMode,sizeof(pipeMode));
        gopDirectPipeline=(pipeMode!=0);
        unsigned irqMode=1;PE_parse_boot_argn("gop-fence-irq",&irqMode,sizeof(irqMode));
        gopFenceIrq=(irqMode!=0);
        if(gopFenceIrq && &native_adreno_register_display_wake) {
            fenceWakeSource=IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::fenceWakeFired);
            if(fenceWakeSource) {
                if(loop->addEventSource(fenceWakeSource)==kIOReturnSuccess) {
                    fenceWakeSource->enable();
                    native_adreno_register_display_wake(&NativeLegacyDisplay::fenceWakeCallback,this);
                } else {
                    OSSafeReleaseNULL(fenceWakeSource);
                }
            }
        }
        scanReturn.reset();
        snapshotPin={};
        if(!__atomic_load_n(&gSnapshotLock,__ATOMIC_ACQUIRE)) {
            IOLock *fresh=IOLockAlloc();
            IOLock *expected=nullptr;
            if(!__atomic_compare_exchange_n(&gSnapshotLock,&expected,fresh,false,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE) && fresh)
                IOLockFree(fresh);
        }
        for(auto &t:takenSwaps)t={};
        takeSeq=0;
        clearStaged();
        pendingE1={};
        latchCoarseWake=false;
        native_legacy_e1_stats[0]=gopSurfaceFence?1ull:0ull;
        directOn=true;
        __atomic_store_n(&gDirectDisplay,this,__ATOMIC_RELEASE);
    }
    // The diagnostic screenshot reads the boot memory, which the display no longer scans: draw the surface on screen into it (rows of the
    // visible width) so the picture shows what the panel shows.
    friend void native_legacy_direct_snapshot(void);
    void snapshotLocked() {
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return;
        struct BeginArgs {
            NativeLegacyDisplay *display;
            IOMemoryDescriptor *source;
            IOMemoryMap *bootMap;
            uint32_t width,height,srcStride,dstRowBytes;
            bool ok;
        } args={this,nullptr,nullptr,0,0,0,0,false};
        auto beginAction=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            auto *a=static_cast<BeginArgs *>(a0);
            NativeLegacyDisplay *d=a->display;
            if(!d->directOn || d->directBoot || d->shownSlot<0 || !d->bootMapping || !d->shownStride)return kIOReturnSuccess;
            PE_Video video={};uint32_t width=0,height=0;d->getDisplayDimensions(&width,&height);
            IOMemoryDescriptor *source=nullptr;
            if(d->ml) {
                if(!d->ml->curLayerState[0].active)return kIOReturnSuccess;
                for(unsigned l=1;l<native_dpu::kMaxLayers;++l)if(d->ml->curLayerState[l].active)return kIOReturnSuccess;
                const auto &s0=d->ml->curLayerState[0];
                if(s0.ubwc.active || s0.video.enabled() || !nativeBgra(s0.format,0) ||
                   s0.geom.sx || s0.geom.sy || s0.geom.dx || s0.geom.dy ||
                   s0.geom.sw!=width || s0.geom.sh!=height || s0.geom.dw!=width || s0.geom.dh!=height)
                    return kIOReturnSuccess;
                if(d->shownSlot>=int(MultiLayerState::kMaxSlots) || d->ml->slots[d->shownSlot].ubwc.active)return kIOReturnSuccess;
                source=d->ml->slots[d->shownSlot].memory;
            } else {
                if(d->shownSlot>=int(kDirectSlots) || d->directSlots[d->shownSlot].ubwc.active)return kIOReturnSuccess;
                source=d->directSlots[d->shownSlot].memory;
            }
            if(!source || PE_current_console(&video) || video.v_baseAddr!=d->bootMapping->getPhysicalAddress() ||
               video.v_width!=width || video.v_height!=height || video.v_rowBytes<uint64_t(width)*4)return kIOReturnSuccess;
            if(!d->snapshotPin.begin(d->shownSlot,source))return kIOReturnSuccess;
            source->retain();
            d->bootMapping->retain();
            a->source=source;
            a->bootMap=d->bootMapping;
            a->width=width;
            a->height=height;
            a->srcStride=d->shownStride;
            a->dstRowBytes=uint32_t(video.v_rowBytes);
            a->ok=true;
            return kIOReturnSuccess;
        };
        loop->runAction(beginAction,this,&args);
        if(!args.ok)return;
        uint8_t *out=reinterpret_cast<uint8_t *>(args.bootMap->getVirtualAddress());
        const uint64_t outLen=args.bootMap->getLength();
        const uint64_t rowBytes=uint64_t(args.width)*4;
        for(uint32_t y=0;y<args.height && uint64_t(y+1)*args.dstRowBytes<=outLen;++y)
            if(args.source->readBytes(uint64_t(y)*args.srcStride,out+uint64_t(y)*args.dstRowBytes,rowBytes)!=rowBytes)break;
        auto endAction=[](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            auto *d=static_cast<NativeLegacyDisplay *>(owner);
            const auto rel=d->snapshotPin.end();
            if(rel.retireRequest) {
                const auto *req=static_cast<const OriginalLegacySwapRequest *>(rel.retireRequest);
                const bool retired=d->retireSwap(req,true,rel.retireTime);
                if(!retired)d->removeValidated(req);
                if(d->stagedRequest) {
                    if(d->stagedReady)d->flipStagedNow();
                } else {
                    d->transferred=false;
                    d->timedKickDeferred=false;
                    const auto *head=d->pendingSwapRequest();
                    if(retired || (head && head!=req))d->kickSwapQueue();
                }
            } else if(rel.rekick && !d->transferred) {
                d->kickSwapQueue();
            }
            return kIOReturnSuccess;
        };
        loop->runAction(endAction,this);
        args.source->release();
        args.bootMap->release();
    }
    void flip(uint32_t iova,uint32_t stride,const DirectSlot *slot=nullptr) {
        const native_dpu::UbwcInfo ubwc=(slot && slot->ubwc.active)?slot->ubwc:native_dpu::UbwcInfo{};
        const uint32_t effStride=ubwc.active?ubwc.pixelPitch:stride;
        shownStride=effStride;
        if(backendActive) {
            if(const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE)) {
                if(ops->present) {
                    uint32_t w=0,h=0;getDisplayDimensions(&w,&h);
                    native_dpu::LayerDesc layer={};
                    layer.active=true;
                    layer.mrEligible=!ubwc.active;
                    layer.format=native_dpu::kFmtBgra8;
                    layer.stride=effStride;
                    layer.iova=iova;
                    layer.geom={0,0,w,h,0,0,w,h};
                    layer.ubwc=ubwc;
                    if(slot)layer.surface={slot->physical,slot->midPhysical,slot->lastPhysical,slot->iova,slot->pages,slot->used,slot->anchorPhysical};
                    const auto fl=native_dpu::FetchLayout::fromLayers(&layer,1u,0u);
                    const bool fastFlip=hasBackendLayout && fl.matches(lastBackendLayout);
                    if((!ops->canScanout || ops->canScanout(ops->context,&layer,1u)) &&
                       ((nativeDpuBackendHasV2(ops) && ops->presentWithBackground)
                            ? ops->presentWithBackground(ops->context,&layer,1u,0u,fastFlip,nullptr)
                            : ops->present(ops->context,&layer,1u,fastFlip,nullptr))) {
                        lastBackendLayout=fl;
                        hasBackendLayout=true;
                        if(__atomic_load_n(&gopHwVblank,__ATOMIC_ACQUIRE) && &sheng_dpu_vblank_arm)sheng_dpu_vblank_arm(true);
                        return;
                    }
                    hasBackendLayout=false;
                }
            }
        }
        // The fallback cannot program compressed pixels or bypass a sheng
        // backend which refused the flip while clocks were being gated.
        if(ubwc.active || &sheng_display_standby_can_scanout || !mdp)return;
        for(uint32_t vig:kVig){mdp[(vig+0x14)/4]=iova;mdp[(vig+0x24)/4]=effStride&0xffff;}
        __asm__ volatile("dsb sy" ::: "memory");
        mdp[kCtlFlush/4]=0x3;
        __asm__ volatile("dsb sy" ::: "memory");
        if(__atomic_load_n(&gopHwVblank,__ATOMIC_ACQUIRE) && &sheng_dpu_vblank_arm)sheng_dpu_vblank_arm(true);
    }
    // Driver teardown has no timer after stopVsync(). Do not release a
    // mapping on a void flip, or clear the backend's busy set on timeout.
    // This board has one internal scanout. At most one retired set of
    // references can survive its owner. No work loop or request survives.
    static inline unsigned scanoutOwner=0; // 0 free, 1 exclusive, 2 awaiting blank
    static inline DirectSlot stoppedSlots[MultiLayerState::kMaxSlots]={};
    static inline const NativeDpuBackendOps *stoppedBackend=nullptr;
    static void releaseScanoutClaim() {
        __atomic_store_n(&scanoutOwner,0u,__ATOMIC_RELEASE);
    }
    static void releaseMapping(unsigned k,DirectSlot &s) {
        if(!s.surface)return;
        if(&native_dpu_set_scanout_slot)native_dpu_set_scanout_slot(k,0u);
        if(s.compMemory){s.compMemory->complete();OSSafeReleaseNULL(s.compMemory);}
        else if(s.memory)s.memory->complete();
        OSSafeReleaseNULL(s.memory);
        OSSafeReleaseNULL(s.surface);
        s={};
    }
    static bool confirmStopped(const NativeDpuBackendOps *ops) {
        if(!ops || !ops->blank || !ops->pollLatched)return false;
        {
            ScanoutAccess access;
            if(!access.begin() || !ops->blank(ops->context,true))return false;
        }
        for(unsigned attempt=0;attempt<50;++attempt) {
            if(attempt)IOSleep(1);
            ScanoutAccess access;
            if(!access.begin())return false;
            uint64_t stamp=0;
            if(ops->pollLatched(ops->context,&stamp))return true;
        }
        return false;
    }
    static bool claimScanout(const NativeDpuBackendOps *ops) {
        unsigned state=0;
        if(__atomic_compare_exchange_n(&scanoutOwner,&state,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return true;
        if(state!=2u || !__atomic_compare_exchange_n(&scanoutOwner,&state,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
            return false;
        // start() resets the previous backend's frame and FLUSH history.
        // Drain it first, with fresh confirmation even after a restart.
        if(ops!=stoppedBackend || !confirmStopped(ops)) {
            __atomic_store_n(&scanoutOwner,2u,__ATOMIC_RELEASE);
            return false;
        }
        for(unsigned k=0;k<MultiLayerState::kMaxSlots;++k)releaseMapping(k,stoppedSlots[k]);
        if(ops->stop)ops->stop(ops->context);
        stoppedBackend=nullptr;
        // The last confirmed frame is black. The first confirmed visible
        // swap must reopen input even if the previous PM owner was asleep.
        gPanelBlanked=true;
        return true;
    }
    bool detachScanout(const NativeDpuBackendOps *ops) {
        uint32_t pending=0;
        for(unsigned k=0;k<MultiLayerState::kMaxSlots;++k) {
            if(ml->slots[k].surface && isSlotPinned(int(k)))pending|=1u<<k;
        }
        if(!pending || confirmStopped(ops))return true;
        for(unsigned k=0;k<MultiLayerState::kMaxSlots;++k) {
            if(!(pending & (1u<<k)))continue;
            stoppedSlots[k]=ml->slots[k];
            ml->slots[k]={};
        }
        stoppedBackend=ops;
        return false;
    }
    // Multi-layer DPU backend flip: never falls back to linear 2-pipe kVig[2] when count > 1 or non-linear/scaled/sub-rect.
    // Keep the worker out only during the register transaction. Never wait
    // for a GPU fence, a future latch, a queue callback or wake with a ticket.
    struct ScanoutAccess {
        void *ticket=nullptr;
        bool begin() {
            if(&sheng_display_standby_scanout_begin && &sheng_display_standby_scanout_end)
                return sheng_display_standby_scanout_begin(&ticket);
            return !&sheng_display_standby_can_scanout || sheng_display_standby_can_scanout();
        }
        void end() {
            if(ticket) {
                sheng_display_standby_scanout_end(ticket);
                ticket=nullptr;
            }
        }
        ~ScanoutAccess(){end();}
    };
    bool flipLayers(const native_dpu::LayerDesc *layers,uint32_t count,uint32_t background,bool waitForFrame=true) {
        if(!backendActive || !layers || count>native_dpu::kMaxLayers)return false;
        const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
        if(!ops || (!ops->present && !(nativeDpuBackendHasV2(ops) && ops->presentWithBackground)))return false;
        const auto fl=native_dpu::FetchLayout::fromLayers(layers,count,background);
        const bool fastFlip=hasBackendLayout && fl.matches(lastBackendLayout);
        if(!fastFlip && ops->canScanout && count>0 && !ops->canScanout(ops->context,layers,count)) {
            hasBackendLayout=false;
            return false;
        }
        const bool ok=(nativeDpuBackendHasV2(ops) && ops->presentWithBackground)
            ? ops->presentWithBackground(ops->context,layers,count,background,fastFlip,nullptr)
            : (ops->present && ops->present(ops->context,layers,count,fastFlip,nullptr));
        if(!ok) {
            hasBackendLayout=false;
            return false;
        }
        // Sample after wake and the FLUSH write. A boundary crossed during
        // programming must not count as a frame carrying the new addresses.
        if(ml) {
            const uint32_t fc=(waitForFrame && nativeDpuBackendHasV2(ops) && ops->frameCounter)
                ?ops->frameCounter(ops->context):0u;
            ml->pendingStartCounter=fc;
            ml->pendingHasCounter=(fc!=0u);
        }
        shownStride=(count>0 && layers[0].active)?layers[0].stride:0u;
        lastBackendLayout=fl;
        hasBackendLayout=true;
        if(__atomic_load_n(&gopHwVblank,__ATOMIC_ACQUIRE) && &sheng_dpu_vblank_arm)sheng_dpu_vblank_arm(true);
        return true;
    }
    static bool validUbwcCoverage(const native_dpu::UbwcInfo &u,uint32_t w,uint32_t h) {
        return u.active && u.totalBytes<=(64u<<20) && u.pixelOffset>=4096u && u.pixelOffset<u.totalBytes &&
               !(u.pixelOffset&4095u) && u.pixelPitch && u.pixelPitch<=0xffffu && !(u.pixelPitch&255u) &&
               u.flagPitch && u.flagPitch<=0xffffu && !(u.flagPitch&63u) && w && h &&
               w<=u.pixelPitch/4u && h<=(u.totalBytes-u.pixelOffset)/u.pixelPitch &&
               (w+15u)/16u<=u.flagPitch && (h+3u)/4u<=u.pixelOffset/u.flagPitch;
    }
    // The slot that holds this surface, mapping it into a free allowed slot (never one shown/pending/staged/pinned) the first time.
    // -1 transient, -2 hard UBWC rejection, -3 cancelled mappings block progress.
    int directSlot(OSObject *surface,IOMemoryDescriptor *memory,uint32_t reqW=0,uint32_t reqH=0,bool isVideo=false,
                   bool *mapFailed=nullptr) {
        if(mapFailed)*mapFailed=false;
        ++directClock;
        DirectSlot *pool=mlSlotPool();
        const unsigned maxSlots=mlSlotCount();
        const uint32_t allowedMask=ml?(ml->slotMask & native_dpu::kMaxAllowedSlotMask):native_dpu::kDefaultSlotMask1Layer;
        const uint32_t maxPages=directPagesCap?directPagesCap:8192u;
        uint32_t covW=reqW,covH=reqH;
        if(!covW || !covH)getDisplayDimensions(&covW,&covH);
        const auto canUseUbwc=[&] {
            return !isVideo && backendActive && &native_dpu_ubwc_ready &&
                   native_dpu_ubwc_ready() && &native_dpu_retain_ubwc_companion;
        };
        int pick=-1;
        for(unsigned k=0;k<maxSlots;++k) {
            if(!(allowedMask & (1u<<k)))continue;
            if(pool[k].surface==surface && pool[k].memory==memory) {
                const auto &cached=pool[k];
                // Video also shares this cache. A previously linear anchor may
                // have been registered as compressed since the last present.
                bool stale=cached.ubwc.active ?
                    (!&native_dpu_ubwc_layout_matches ||
                     !native_dpu_ubwc_layout_matches(cached.anchorPhysical,cached.compMemory,&cached.ubwc)) :
                    registeredUbwc(cached.anchorPhysical);
                if(!stale && cached.ubwc.active) {
                    if(!canUseUbwc())return -2;
                    stale=!validUbwcCoverage(cached.ubwc,covW,covH);
                }
                if(!stale){pool[k].used=directClock;return int(k);}
                // Matches caihong build_pad_display.py:267: mark stale slot LRU=0; if pinned, leave it live
                // until VBlank latch completes and allocate a fresh slot for the new layout.
                pool[k].used=0;
                if(!isSlotPinned(int(k))) {
                    pick=int(k);
                    break;
                }
            }
        }
        if(pick<0) {
            for(unsigned k=0;k<maxSlots;++k) {
                if(!(allowedMask & (1u<<k)))continue;
                if(isSlotPinned(int(k)))continue;
                if(pick<0 || !pool[k].surface || (pool[pick].surface && pool[k].used<pool[pick].used))pick=int(k);
            }
        }
        if(pick<0)return ml && ml->cancelledMask ? -3 : -1;
        DirectSlot &slot=pool[pick];
        if(slot.surface) {
            if(&native_dpu_set_scanout_slot)native_dpu_set_scanout_slot(unsigned(pick),0u);
            if(slot.compMemory){slot.compMemory->complete();OSSafeReleaseNULL(slot.compMemory);}
            else if(slot.memory){slot.memory->complete();}
            OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);
            slot={};
            native_legacy_direct[6]=native_legacy_direct[6]+1;
        }
        if(memory->getLength()>uint64_t(maxPages)*4096ull || memory->prepare()!=kIOReturnSuccess){native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        IOByteCount seg0Len=0;
        const addr64_t anchorPa=memory->getPhysicalSegment(0,&seg0Len,kIOMemoryMapperNone);
        IOMemoryDescriptor *compMem=nullptr;
        native_dpu::UbwcInfo ubwc={};
        if(anchorPa && !(anchorPa&0xfff)) {
            uint32_t uTotal=0,uOff=0,uPitch=0,uFlag=0;
            if(canUseUbwc() && native_dpu_retain_ubwc_companion(anchorPa,&compMem,&uTotal,&uOff,&uPitch,&uFlag)) {
                const native_dpu::UbwcInfo cand={true,uOff,uPitch,uFlag,uTotal};
                IOMemoryDescriptor *checkMem=compMem?compMem:memory;
                if(validUbwcCoverage(cand,covW,covH) && checkMem->getLength()>=uTotal && checkMem->getLength()<=uint64_t(maxPages)*4096ull) {
                    ubwc=cand;
                } else {
                    // Matches caihong build_pad_display.py:296-306: never reinterpret a registered UBWC surface as linear.
                    if(compMem){compMem->complete();compMem->release();compMem=nullptr;}
                    memory->complete();
                    return -2;
                }
            } else if(registeredUbwc(anchorPa)) {
                // The registration survives a decoder stop or restart. A
                // missing decoder or failed retain never implies linear data.
                memory->complete();
                return -2;
            }
        }
        IOMemoryDescriptor *mapMem=compMem?compMem:memory;
        if(compMem)memory->complete();
        unsigned count=0;bool ok=true;
        for(IOByteCount offset=0;offset<mapMem->getLength() && ok;) {
            IOByteCount length=0;
            const addr64_t pa=mapMem->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!pa || (pa&0xfff) || !length || (length<mapMem->getLength()-offset && (length&0xfff))){ok=false;break;}
            for(IOByteCount at=0;at<length && offset+at<mapMem->getLength();at+=4096) {
                if(count>=maxPages){ok=false;break;}
                directPages[count++]=pa+at;
            }
            offset+=length;
        }
        const uint32_t iova=ok?native_ufs_dpu_map(unsigned(pick),directPages,count):0;
        if(!iova) {
            if(mapFailed)*mapFailed=ok && count && !ubwc.active;
            if(compMem){compMem->complete();compMem->release();}
            else memory->complete();
            native_legacy_direct[2]=native_legacy_direct[2]+1;
            return ubwc.active?-2:-1;
        }
        surface->retain();memory->retain();
        const uint64_t firstPa=count?directPages[0]:0;
        const uint64_t midPa=count?directPages[count/2]:0;
        const uint64_t lastPa=count?directPages[count-1]:0;
        slot={surface,memory,compMem,iova,count,directClock,firstPa,midPa,lastPa,anchorPa,ubwc};
        if(&native_dpu_set_scanout_slot)native_dpu_set_scanout_slot(unsigned(pick),anchorPa);
        native_legacy_direct[1]=native_legacy_direct[1]+1;
        return pick;
    }
    static bool registeredUbwc(uint64_t pa) {
        if(&native_dpu_query_ubwc_surface)
            return native_dpu_query_ubwc_surface(pa,nullptr,nullptr,nullptr,nullptr);
        if(&native_dpu_ubwc_layout_matches) {
            const native_dpu::UbwcInfo linear{};
            return !native_dpu_ubwc_layout_matches(pa,nullptr,&linear);
        }
        return &native_dpu_ubwc_companion_matches && !native_dpu_ubwc_companion_matches(pa,nullptr,false);
    }
    // A full slot pool, a partial rectangle or a disabled direct path can
    // bypass the normal anchor lookup. Neither copy engine decodes UBWC.
    static bool linearCopyAllowed(IOMemoryDescriptor *memory) {
        if(!&native_dpu_query_ubwc_surface && !&native_dpu_ubwc_layout_matches &&
           !&native_dpu_ubwc_companion_matches)return true;
        if(memory->prepare()!=kIOReturnSuccess)return false;
        IOByteCount len=0;
        const addr64_t pa=memory->getPhysicalSegment(0,&len,kIOMemoryMapperNone);
        const bool linear=pa && len && !registeredUbwc(pa);
        memory->complete();
        return linear;
    }
    // Multi-layer GPU fence wait across all updated active layers (reserves scanout slots while pending).
    bool gpuWroteLayers(const OriginalLegacySwapRequest *request,const int *slots,unsigned count,E1Snapshot *outE1=nullptr) {
        traceGpuComplete=false;
        if(!outE1)outE1=&pendingE1;
        if(count==0u) {
            if(fenceFor==request) {
                disarmFenceWatch();
                if(fenceTimer)fenceTimer->cancelTimeout();
                fenceFor=nullptr;
            }
            *outE1={};
            return true;
        }
        if(fenceFor!=request) {
            disarmFenceWatch();
            fenceFor=request;fenceTarget=0;fenceTarget1=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;
            e1HaveSurf=false;e1SurfTarget[0]=e1SurfTarget[1]=0;e1SurfEpoch=0;
            e1StartUs=e1SurfReadyUs=e1GlobalReadyUs=0;e1Flags=0;
        }
        const DirectSlot *pool=mlSlotPoolConst();
        const unsigned maxSlots=mlSlotCount();
        uint32_t submitted=0,retired=0,detail[3]={0,0,4};
        const NativeDpuBackendOps *dpuOps=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
        const bool useBackendFence=dpuOps && dpuOps->querySurfaceFences;
        if(!useBackendFence && !&native_adreno_surface_fence && !&native_adreno_both_rings_fences &&
           !&native_adreno_fences_detail && !&native_adreno_fences) {
            *outE1={};fenceFor=nullptr;
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),0,0,0,0,0,0,0,4);
            return true;
        }
        NativeAdrenoSurfaceFenceInfo combinedSfi={};
        bool known=false;
        bool lockFreeOnly=false;
        bool bothRings=false;
        uint32_t r0Sub=0,r0Hw=0,r1Sub=0,r1Hw=0;
        const bool useE1Query=!useBackendFence && (&native_adreno_surface_fence!=nullptr);
        if(useBackendFence) {
            native_dpu::SurfaceKey keys[native_dpu::kMaxLayers]={};
            unsigned keyCount=0;
            for(unsigned i=0;i<count && keyCount<native_dpu::kMaxLayers;++i) {
                const int s=slots[i];
                if(s<0 || unsigned(s)>=maxSlots)continue;
                const DirectSlot &ds=pool[s];
                keys[keyCount++]={ds.physical,ds.midPhysical,ds.lastPhysical,ds.iova,
                    ds.pages?ds.pages:(ds.memory?uint32_t((ds.memory->getLength()+4095)/4096):0u),
                    ds.used,ds.anchorPhysical};
            }
            if(keyCount==0u){*outE1={};fenceFor=nullptr;return true;}
            uint32_t bStatus=0;
            known=dpuOps->querySurfaceFences(dpuOps->context,keys,keyCount,&submitted,&retired,&bStatus);
            detail[0]=retired;detail[1]=submitted;detail[2]=bStatus;
            if(!known && bStatus==native_dpu::kFenceLockContended)detail[2]=1;
        } else if(useE1Query) {
            bool allKnown=true;
            bool haveEpoch=false;
            uint32_t firstEpoch=0;
            bool epochMismatch=false;
            uint32_t maxGlobalSub=0,minGlobalRet=0;
            bool haveGlobal=false;
            for(unsigned i=0;i<count;++i) {
                const int s=slots[i];
                if(s<0 || unsigned(s)>=maxSlots)continue;
                const DirectSlot &ds=pool[s];
                NativeAdrenoSurfaceFenceInfo sfi={};
                if(!native_adreno_surface_fence(ds.physical,ds.midPhysical,ds.lastPhysical,&sfi)) {
                    combinedSfi.detail_state=sfi.detail_state;
                    allKnown=false;
                    break;
                }
                if(!haveGlobal) {
                    maxGlobalSub=sfi.global_submitted;
                    minGlobalRet=sfi.global_retired;
                    combinedSfi.ring_done[0]=sfi.ring_done[0];
                    combinedSfi.ring_done[1]=sfi.ring_done[1];
                    combinedSfi.detail_state=sfi.detail_state;
                    haveGlobal=true;
                } else {
                    if(int32_t(sfi.global_submitted-maxGlobalSub)>0)maxGlobalSub=sfi.global_submitted;
                    if(int32_t(sfi.global_retired-minGlobalRet)<0)minGlobalRet=sfi.global_retired;
                    if(int32_t(sfi.ring_done[0]-combinedSfi.ring_done[0])<0)combinedSfi.ring_done[0]=sfi.ring_done[0];
                    if(int32_t(sfi.ring_done[1]-combinedSfi.ring_done[1])<0)combinedSfi.ring_done[1]=sfi.ring_done[1];
                }
                if(!haveEpoch){firstEpoch=sfi.recovery_epoch;haveEpoch=true;}
                else if(sfi.recovery_epoch!=firstEpoch)epochMismatch=true;
                for(unsigned r=0;r<2;++r) {
                    if(sfi.surf_target[r] && (!combinedSfi.surf_target[r] || int32_t(sfi.surf_target[r]-combinedSfi.surf_target[r])>0))
                        combinedSfi.surf_target[r]=sfi.surf_target[r];
                }
                combinedSfi.flags|=sfi.flags;
            }
            if(allKnown && haveGlobal) {
                known=true;
                combinedSfi.global_submitted=maxGlobalSub;
                combinedSfi.global_retired=minGlobalRet;
                combinedSfi.recovery_epoch=firstEpoch;
                if(epochMismatch)combinedSfi.flags|=1u;
                submitted=combinedSfi.global_submitted;retired=combinedSfi.global_retired;
                detail[0]=combinedSfi.ring_done[0];detail[1]=combinedSfi.ring_done[1];detail[2]=combinedSfi.detail_state;
            } else if(!allKnown && combinedSfi.detail_state==1 && fenceCaptured && gopSurfaceFence && e1HaveSurf &&
                      !(e1Flags&((1u<<0)|(1u<<4))) && &native_adreno_ring_done_lockfree!=nullptr) {
                uint32_t lfDone[2]={0,0},lfEpoch=0;
                if(native_adreno_ring_done_lockfree(lfDone,&lfEpoch) && lfEpoch==e1SurfEpoch) {
                    combinedSfi.ring_done[0]=lfDone[0];combinedSfi.ring_done[1]=lfDone[1];
                    combinedSfi.recovery_epoch=lfEpoch;
                    detail[0]=lfDone[0];detail[1]=lfDone[1];detail[2]=2;
                    known=true;
                    lockFreeOnly=true;
                }
            }
        } else if(&native_adreno_both_rings_fences && native_adreno_both_rings_fences(&r0Sub,&r0Hw,&r1Sub,&r1Hw)) {
            known=true;bothRings=true;submitted=r0Sub;
            if(r1Sub && (!submitted || int32_t(r1Sub-submitted)>0))submitted=r1Sub;
            detail[0]=r0Hw;detail[1]=r1Hw;detail[2]=2;
        } else {
            known=&native_adreno_fences_detail?native_adreno_fences_detail(&submitted,&retired,detail):
                (&native_adreno_fences && native_adreno_fences(&submitted,&retired));
        }
        if(known && !fenceCaptured) {
            if(bothRings){fenceTarget=r0Sub;fenceTarget1=r1Sub;fenceCaptured=true;}
            else {fenceTarget=submitted;fenceTarget1=0;fenceCaptured=true;}
            if(useE1Query) {
                e1StartUs=nowUs();
                e1SurfTarget[0]=combinedSfi.surf_target[0];e1SurfTarget[1]=combinedSfi.surf_target[1];
                e1SurfEpoch=combinedSfi.recovery_epoch;
                e1Flags=(uint16_t)(combinedSfi.flags&0xFu);
                e1HaveSurf=true;
                native_legacy_e1_stats[1]=native_legacy_e1_stats[1]+1;
                if(combinedSfi.flags&1u)native_legacy_e1_stats[5]=native_legacy_e1_stats[5]+1;
                else {
                    if(combinedSfi.flags&2u)native_legacy_e1_stats[2]=native_legacy_e1_stats[2]+1;
                    if(combinedSfi.flags&4u)native_legacy_e1_stats[3]=native_legacy_e1_stats[3]+1;
                    if(!(combinedSfi.flags&6u))native_legacy_e1_stats[4]=native_legacy_e1_stats[4]+1;
                }
            }
        }
        bool globalDone=false;
        if(bothRings) {
            const bool r0Done=!fenceTarget || int32_t(r0Hw-fenceTarget)>=0;
            const bool r1Done=!fenceTarget1 || int32_t(r1Hw-fenceTarget1)>=0;
            globalDone=known && fenceCaptured && r0Done && r1Done;
            retired=globalDone?submitted:(r0Done?r1Hw:r0Hw);
        } else {
            globalDone=!lockFreeOnly && known && fenceCaptured && int32_t(retired-fenceTarget)>=0;
        }
        bool surfDone=globalDone;
        if(useE1Query && known && e1HaveSurf) {
            if(combinedSfi.recovery_epoch!=e1SurfEpoch) {
                e1Flags|=(1u<<4);
                surfDone=globalDone;
            } else if(e1Flags&1u) {
                surfDone=globalDone;
            } else {
                const bool r0=(e1SurfTarget[0]==0) || (int32_t(combinedSfi.ring_done[0]-e1SurfTarget[0])>=0);
                const bool r1=(e1SurfTarget[1]==0) || (int32_t(combinedSfi.ring_done[1]-e1SurfTarget[1])>=0);
                surfDone=r0 && r1;
            }
            const uint64_t now=nowUs();
            if(surfDone && !e1SurfReadyUs)e1SurfReadyUs=now;
            if(globalDone && !e1GlobalReadyUs)e1GlobalReadyUs=now;
        }
        const bool ready=(gopSurfaceFence && e1HaveSurf)?surfDone:globalDone;
        if(ready) {
            disarmFenceWatch();
            if(fenceTimer)fenceTimer->cancelTimeout();
            traceGpuComplete=true;
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),1,fenceTarget,submitted,retired,0,detail[0],detail[1],detail[2]);
            if(fenceSince)note(3,-1,request);
            lastFenceWaitUs=0;
            if(fenceSince) {
                uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
                const uint32_t us=uint32_t(ns/1000);
                lastFenceWaitUs=us;
                native_legacy_direct[10]=native_legacy_direct[10]+us;
                if(us>native_legacy_direct[11])native_legacy_direct[11]=us;
                if(us>=8000)native_legacy_direct[13]=native_legacy_direct[13]+1;
            }
            if(e1HaveSurf) {
                uint16_t f=e1Flags;
                if(gopSurfaceFence)f|=(1u<<6);
                if(gopSurfaceFence && !globalDone){f|=(1u<<5);native_legacy_e1_stats[9]=native_legacy_e1_stats[9]+1;}
                outE1->valid=true;outE1->globalTarget=fenceTarget;
                outE1->surfTarget[0]=e1SurfTarget[0];outE1->surfTarget[1]=e1SurfTarget[1];
                outE1->startUs=e1StartUs;outE1->surfReadyUs=e1SurfReadyUs;outE1->globalReadyUs=e1GlobalReadyUs;
                outE1->flags=f;outE1->fenceWaitUs=lastFenceWaitUs;
            } else {
                *outE1={};outE1->fenceWaitUs=lastFenceWaitUs;
            }
            fenceFor=nullptr;return true;
        }
        if(!fenceSince){fenceSince=mach_absolute_time();__atomic_store_n(&native_legacy_last_display_wait,fenceSince,__ATOMIC_RELAXED);native_legacy_direct[9]=native_legacy_direct[9]+1;stat(6);note(2,-1,request);if(&sheng_gpu_note_display_wait)sheng_gpu_note_display_wait();}
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
        if(ns>=250000000ull && !fenceSlow) {
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),2,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
            native_legacy_direct[12]=native_legacy_direct[12]+1;
            fenceSlow=true;
        }
        gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),known?3:4,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
        const bool useIrq=gopFenceIrq && known && fenceCaptured && fenceWakeSource && &native_adreno_arm_display_watch;
        if(useIrq) {
            const bool useSurf=gopSurfaceFence && e1HaveSurf && !(e1Flags&((1u<<0)|(1u<<4)));
            fenceWatchArmed=true;
            native_adreno_arm_display_watch(e1SurfTarget[0],e1SurfTarget[1],fenceTarget,useSurf);
            fenceTimer->setTimeoutUS(12000);
        } else if(fenceTimer) {
            fenceTimer->setTimeoutUS(200);
        }
        return false;
    }
    // A provider's failed query is not completion. Poll without blocking the display work loop;
    // a slow GPU leaves the previous frame on screen until completion or family cancellation.
    bool traceGpuComplete=false;
    bool gpuWrote(const OriginalLegacySwapRequest *request,const DirectSlot *slot=nullptr,E1Snapshot *outE1=nullptr) {
        traceGpuComplete=false;
        if(!outE1)outE1=&pendingE1;
        if(fenceFor!=request) {
            disarmFenceWatch();
            fenceFor=request;fenceTarget=0;fenceTarget1=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;
            e1HaveSurf=false;e1SurfTarget[0]=e1SurfTarget[1]=0;e1SurfEpoch=0;
            e1StartUs=e1SurfReadyUs=e1GlobalReadyUs=0;e1Flags=0;
        }
        uint32_t submitted=0,retired=0,detail[3]={0,0,4};
        const NativeDpuBackendOps *dpuOps=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
        const bool useBackendFence=dpuOps && dpuOps->querySurfaceFences && (slot!=nullptr);
        // Preserve the CPU-only backend when no GPU fence interface is linked.
        if(!useBackendFence && !&native_adreno_surface_fence && !&native_adreno_both_rings_fences &&
           !&native_adreno_fences_detail && !&native_adreno_fences) {
            *outE1={};fenceFor=nullptr;
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),0,0,0,0,0,0,0,4);return true;
        }
        NativeAdrenoSurfaceFenceInfo sfi={};
        bool known=false;
        bool lockFreeOnly=false;
        bool bothRings=false;
        uint32_t r0Sub=0,r0Hw=0,r1Sub=0,r1Hw=0;
        const bool useE1Query=!useBackendFence && (&native_adreno_surface_fence!=nullptr) && (slot!=nullptr);
        if(useBackendFence) {
            native_dpu::SurfaceKey key={slot->physical,slot->midPhysical,slot->lastPhysical,slot->iova,
                slot->memory?uint32_t((slot->memory->getLength()+4095)/4096):0u,slot->used};
            uint32_t bStatus=0;
            known=dpuOps->querySurfaceFences(dpuOps->context,&key,1u,&submitted,&retired,&bStatus);
            detail[0]=retired;detail[1]=submitted;detail[2]=bStatus;
            if(!known && bStatus==native_dpu::kFenceLockContended) {
                // Deferred lock-contention re-query: retry cleanly on the next poll/wake without discarding target.
                detail[2]=1;
            }
        } else if(useE1Query) {
            known=native_adreno_surface_fence(slot->physical,slot->midPhysical,slot->lastPhysical,&sfi);
            submitted=sfi.global_submitted;retired=sfi.global_retired;
            detail[0]=sfi.ring_done[0];detail[1]=sfi.ring_done[1];detail[2]=sfi.detail_state;
            if(!known && sfi.detail_state==1 && fenceCaptured && gopSurfaceFence && e1HaveSurf &&
               !(e1Flags&((1u<<0)|(1u<<4))) && &native_adreno_ring_done_lockfree!=nullptr) {
                uint32_t lfDone[2]={0,0},lfEpoch=0;
                if(native_adreno_ring_done_lockfree(lfDone,&lfEpoch) && lfEpoch==e1SurfEpoch) {
                    sfi.ring_done[0]=lfDone[0];sfi.ring_done[1]=lfDone[1];
                    sfi.recovery_epoch=lfEpoch;
                    detail[0]=lfDone[0];detail[1]=lfDone[1];detail[2]=2;
                    known=true;
                    lockFreeOnly=true;
                }
            }
        } else if(&native_adreno_both_rings_fences && native_adreno_both_rings_fences(&r0Sub,&r0Hw,&r1Sub,&r1Hw)) {
            known=true;
            bothRings=true;
            submitted=r0Sub;
            if(r1Sub && (!submitted || int32_t(r1Sub-submitted)>0))submitted=r1Sub;
            detail[0]=r0Hw;detail[1]=r1Hw;detail[2]=2;
        } else {
            known=&native_adreno_fences_detail?native_adreno_fences_detail(&submitted,&retired,detail):
                (&native_adreno_fences && native_adreno_fences(&submitted,&retired));
        }
        if(known && !fenceCaptured) {
            if(bothRings) {
                fenceTarget=r0Sub;fenceTarget1=r1Sub;fenceCaptured=true;
            } else {
                fenceTarget=submitted;fenceTarget1=0;fenceCaptured=true;
            }
            if(useE1Query) {
                e1StartUs=nowUs();
                e1SurfTarget[0]=sfi.surf_target[0];e1SurfTarget[1]=sfi.surf_target[1];
                e1SurfEpoch=sfi.recovery_epoch;
                e1Flags=(uint16_t)(sfi.flags&0xFu);
                e1HaveSurf=true;
                native_legacy_e1_stats[1]=native_legacy_e1_stats[1]+1;
                if(sfi.flags&1u)native_legacy_e1_stats[5]=native_legacy_e1_stats[5]+1;
                else {
                    if(sfi.flags&2u)native_legacy_e1_stats[2]=native_legacy_e1_stats[2]+1;
                    if(sfi.flags&4u)native_legacy_e1_stats[3]=native_legacy_e1_stats[3]+1;
                    if(!(sfi.flags&6u))native_legacy_e1_stats[4]=native_legacy_e1_stats[4]+1;
                }
            }
        }
        bool globalDone=false;
        if(bothRings) {
            const bool r0Done=!fenceTarget || int32_t(r0Hw-fenceTarget)>=0;
            const bool r1Done=!fenceTarget1 || int32_t(r1Hw-fenceTarget1)>=0;
            globalDone=known && fenceCaptured && r0Done && r1Done;
            retired=globalDone?submitted:(r0Done?r1Hw:r0Hw);
        } else {
            globalDone=!lockFreeOnly && known && fenceCaptured && int32_t(retired-fenceTarget)>=0;
        }
        bool surfDone=globalDone;
        if(useE1Query && known && e1HaveSurf) {
            if(sfi.recovery_epoch!=e1SurfEpoch) {
                e1Flags|=(1u<<4); /* recovery epoch changed -> conservative global fallback */
                surfDone=globalDone;
            } else if(e1Flags&1u) {
                surfDone=globalDone;
            } else {
                const bool r0=(e1SurfTarget[0]==0) || (int32_t(sfi.ring_done[0]-e1SurfTarget[0])>=0);
                const bool r1=(e1SurfTarget[1]==0) || (int32_t(sfi.ring_done[1]-e1SurfTarget[1])>=0);
                surfDone=r0 && r1;
            }
            const uint64_t now=nowUs();
            if(surfDone && !e1SurfReadyUs)e1SurfReadyUs=now;
            if(globalDone && !e1GlobalReadyUs)e1GlobalReadyUs=now;
        }
        const bool ready=(gopSurfaceFence && e1HaveSurf)?surfDone:globalDone;
        if(ready) {
            disarmFenceWatch();
            if(fenceTimer)fenceTimer->cancelTimeout();
            traceGpuComplete=true;
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),1,fenceTarget,submitted,retired,0,detail[0],detail[1],detail[2]);
            if(fenceSince)note(3,-1,request);
            lastFenceWaitUs=0;
            if(fenceSince) {
                uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
                const uint32_t us=uint32_t(ns/1000);
                lastFenceWaitUs=us;
                native_legacy_direct[10]=native_legacy_direct[10]+us;
                if(us>native_legacy_direct[11])native_legacy_direct[11]=us;
                if(us>=8000)native_legacy_direct[13]=native_legacy_direct[13]+1;
            }
            if(e1HaveSurf) {
                uint16_t f=e1Flags;
                if(gopSurfaceFence)f|=(1u<<6);
                if(gopSurfaceFence && !globalDone) {
                    f|=(1u<<5);
                    native_legacy_e1_stats[9]=native_legacy_e1_stats[9]+1;
                }
                const uint64_t surfWait=(e1SurfReadyUs>=e1StartUs)?(e1SurfReadyUs-e1StartUs):0;
                native_legacy_e1_stats[10]=native_legacy_e1_stats[10]+surfWait;
                if(e1GlobalReadyUs) {
                    const uint64_t globWait=(e1GlobalReadyUs>=e1StartUs)?(e1GlobalReadyUs-e1StartUs):0;
                    native_legacy_e1_stats[11]=native_legacy_e1_stats[11]+globWait;
                    if(globWait>surfWait) {
                        const uint64_t diff=globWait-surfWait;
                        native_legacy_e1_stats[6]=native_legacy_e1_stats[6]+1;
                        native_legacy_e1_stats[7]=native_legacy_e1_stats[7]+diff;
                        if(diff>native_legacy_e1_stats[8])native_legacy_e1_stats[8]=diff;
                    }
                }
                outE1->valid=true;
                outE1->globalTarget=fenceTarget;
                outE1->surfTarget[0]=e1SurfTarget[0];
                outE1->surfTarget[1]=e1SurfTarget[1];
                outE1->startUs=e1StartUs;
                outE1->surfReadyUs=e1SurfReadyUs;
                outE1->globalReadyUs=e1GlobalReadyUs;
                outE1->flags=f;
                outE1->fenceWaitUs=lastFenceWaitUs;
            } else {
                *outE1={};
                outE1->fenceWaitUs=lastFenceWaitUs;
            }
            fenceFor=nullptr;return true;
        }
        if(!fenceSince) {fenceSince=mach_absolute_time();__atomic_store_n(&native_legacy_last_display_wait,fenceSince,__ATOMIC_RELAXED);native_legacy_direct[9]=native_legacy_direct[9]+1;stat(6);note(2,-1,request);if(&sheng_gpu_note_display_wait)sheng_gpu_note_display_wait();}
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
        if(ns>=250000000ull && !fenceSlow) {
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),2,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
            native_legacy_direct[12]=native_legacy_direct[12]+1;
            fenceSlow=true;
        }
        gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),known?3:4,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
        const bool useIrq=gopFenceIrq && known && fenceCaptured && fenceWakeSource && &native_adreno_arm_display_watch;
        if(useIrq) {
            const bool useSurf=gopSurfaceFence && e1HaveSurf && !(e1Flags&((1u<<0)|(1u<<4)));
            fenceWatchArmed=true;
            native_adreno_arm_display_watch(e1SurfTarget[0],e1SurfTarget[1],fenceTarget,useSurf);
            fenceTimer->setTimeoutUS(12000);
        } else {
            fenceTimer->setTimeoutUS(200);
        }
        return false;
    }
    static void fenceFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->fenceTick(false);}
    void fenceTick(bool fromIrq=false) {
        // Until the wake timer fires, an older GPU interrupt must not
        // resubmit the head or bypass its power-state cancellation check.
        if(ml && ml->wakeRetryPending)return;
        // A queued IRQ can arrive after the producer watch was disarmed.
        // transferred can belong to the presenter until finishGpuSwap().
        if(!fenceFor && !stagedRequest)return;
        if(fromIrq) {
            if(fenceTimer)fenceTimer->cancelTimeout();
            fenceWatchArmed=false;
            if(fenceFor)native_legacy_e1_stats[12]=native_legacy_e1_stats[12]+1;
        } else if(fenceWatchArmed) {
            fenceWatchArmed=false;
            if(&native_adreno_disarm_display_watch)native_adreno_disarm_display_watch();
            if(fenceFor)native_legacy_e1_stats[13]=native_legacy_e1_stats[13]+1;
        }
        if(stagedRequest && !stagedReady) {
            advanceStagedFence();
            return;
        }
        if(!latchRequest && !stagedRequest && !snapshotPin.hasDeferredRetire()) {
            transferred=false;
            kickSwapQueue();
        }
    }
    void flipStagedNow() {
        if(!stagedRequest || stagedSlot<0)return;
        if(stagedRequest!=pendingSwapRequest()) {
            untake(stagedRequest);
            clearStaged();
            transferred=false;
            kickSwapQueue();
            return;
        }
        const OriginalLegacySwapRequest *request=stagedRequest;
        const int slot=stagedSlot;
        const uint32_t stride=stagedStride;
        if(phase1) {
            pendingContentHash=stagedContentHash;
            pendingObs5FrameId=stagedObs5FrameId;
            pendingDigestFlags=stagedDigestFlags;
            pendingFlipSubmitUs=nowUs();
            pendingFenceWaitUs=stagedFenceWaitUs;
        }
        pendingE1=stagedE1;
        clearStaged();
        native_legacy_swap_stage(1);
        flip(directSlots[slot].iova,stride,&directSlots[slot]);directBoot=false;
        native_legacy_direct[0]=native_legacy_direct[0]+1;countFormat(5);
        if(phase1) {
            Phase1Write update;
            if(obsGet(5)!=stride) {
                if(obsGet(5))obsInc(9);
                obsSet(5,stride);
            }
            obsInc(1);obsSet(8,1);obsInc(26);obsValidatedUs=0;
            for(unsigned i=0;i<8;++i)
                if(validated[i]==request){obsValidatedUs=validatedAt[i];break;}
        }
        stat(9);note(4,slot,request);noteFlipDelay(request);
        shadowValid=false;pendingSlot=slot;latchRequest=request;transferred=true;
        latchStart=mach_absolute_time();armLatchTimer(true);
        if(gopDirectPipeline)tryStageNext();
    }
    void advanceStagedFence() {
        if(!stagedRequest || stagedSlot<0 || stagedReady)return;
        if(!gpuWrote(stagedRequest,&directSlots[stagedSlot],&stagedE1))return;
        stagedFenceWaitUs=lastFenceWaitUs;
        if(phase1) {
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            bool obs5Valid=false,readErr=false;
            if(!directSlots[stagedSlot].ubwc.active) {
                sampleSurfaceDigest(directSlots[stagedSlot].memory,stagedStride,width,height,
                                    &stagedContentHash,&stagedObs5FrameId,&obs5Valid,&readErr);
            }
            stagedDigestFlags=(uint8_t)((readErr?(1u<<4):0u)|(obs5Valid?(1u<<5):0u));
        }
        stagedReady=true;
        if(!latchRequest && !snapshotPin.hasDeferredRetire())flipStagedNow();
    }
    void tryStageNext() {
        if(ml)return;
        if(!gopDirectPipeline || !directOn || !latchRequest || stagedRequest || gpuBypass)return;
        if(!logicalPM || !bootMapping || !primary)return;
        const OriginalLegacySwapRequest *next=firstUntaken();
        if(!next || !isValidated(next))return;
        if(presentNotDue(next))return;
        OSObject *surface=nullptr;
        memcpy(&surface,reinterpret_cast<const unsigned char *>(next)+kRequestSurfaces,sizeof(surface));
        if(!surface || !surface->metaCast("IOSurface"))return;
        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        uint32_t srcRect[4]={},dstRect[4]={};
        memcpy(srcRect,reinterpret_cast<const unsigned char *>(next)+kRequestRect0,sizeof(srcRect));
        memcpy(dstRect,reinterpret_cast<const unsigned char *>(next)+kRequestRect1,sizeof(dstRect));
        if(!native_legacy_is_full_rect(srcRect,width,height) ||
           !native_legacy_is_full_rect(dstRect,width,height))return;
        const uint64_t sourceStride=nativeSurfaceStride(surface,true);
        const uint64_t allocation=native_legacy_surface_allocation(surface);
        const uint32_t format=native_legacy_surface_format(surface),planes=native_legacy_surface_planes(surface);
        if(!memory || !memory->metaCast("IOMemoryDescriptor") ||
           !native_legacy_surface_bounds(width,height,sourceStride,allocation,memory->getLength()) ||
           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||
           !nativeBgra(format,planes))return;
        const int slot=directSlot(surface,memory);
        if(slot<0 || slot==shownSlot || slot==pendingSlot)return;
        noteSurface(surface,memory);
        stagedRequest=next;
        stagedSlot=slot;
        stagedStride=uint32_t(sourceStride);
        stagedReady=false;
        stagedE1={};
        noteScanTaken(next,directSlots[slot].memory);
        advanceStagedFence();
    }
    void armLatchTimer(bool initial) {
        if(!latchTimer)return;
        if(!gopVsyncPll) {
            latchCoarseWake=false;
            latchTimer->setTimeoutUS(500);
            return;
        }
        const uint64_t now=mach_absolute_time();
        const native_latch::Config cfg={gopVsyncPll,gopLatch2Stage,vsyncInterval,latchLeadAbs,latchPollAbs};
        const native_latch::Plan plan=native_latch::planArm(cfg,vsyncPllAnchor,now,initial);
        latchCoarseWake=plan.coarseWake;
        switch(plan.mode) {
        case native_latch::Mode::LegacyTimeout500US:
            latchTimer->setTimeoutUS(500);
            break;
        case native_latch::Mode::CoarseWakeAt:
            ++latchCoarseSleeps;
            __atomic_store_n(&native_legacy_latch_stats[0],latchCoarseSleeps,__ATOMIC_RELAXED);
            latchTimer->wakeAtTime(plan.deadline);
            break;
        case native_latch::Mode::FineWakeAt:
            ++latchFinePolls;
            __atomic_store_n(&native_legacy_latch_stats[1],latchFinePolls,__ATOMIC_RELAXED);
            latchTimer->wakeAtTime(plan.deadline);
            break;
        case native_latch::Mode::FineTimeout150US:
            ++latchFinePolls;
            __atomic_store_n(&native_legacy_latch_stats[1],latchFinePolls,__ATOMIC_RELAXED);
            latchTimer->setTimeoutUS(150);
            break;
        }
    }
    static void latchFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->latchTick();}
    void latchTick() {
        if(!latchRequest) {
            if(ml && ml->wakeRetryPending)retryVisibleSwap();
            return;
        }
        // Sleep may have started between submit and the timer callback.
        // Never wake for a late black frame, or mistake a gated read for ACK.
        ScanoutAccess access;
        if(!access.begin()) {
            latchTimer->setTimeoutUS(8000);
            return;
        }
        const uint64_t latchNow=mach_absolute_time();
        uint64_t ns=0;absolutetime_to_nanoseconds(latchNow-latchStart,&ns);
        const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
        // pollLatched() promotes armed scanout keys to shown. Defer it until
        // the frame gate is ready so retries cannot consume those keys twice.
        const bool useBackend=backendActive && ops && ops->pollLatched;
        if(!useBackend && (!mdp || &sheng_display_standby_can_scanout)) {
            // Only the owning backend can confirm this FLUSH. Keep the
            // previous page pinned while it is detached or being replaced.
            access.end();
            latchTimer->setTimeoutUS(8000);
            return;
        }
        const uint32_t flush=useBackend?0u:mdp[kCtlFlush/4];
        bool pending=(flush&0x3)!=0;
        uint32_t fcNow=0u;
        if(!pending && ml) {
            if(nativeDpuBackendHasV2(ops) && ops->frameCounter)fcNow=ops->frameCounter(ops->context);
            if(!fcNow) {
                // Zero means unavailable, not a frame transition. Backends
                // that never reported a count still use FLUSH alone.
                pending=ml->pendingHasCounter || ml->haveFrameCounter;
            } else if(!ml->pendingHasCounter) {
                ml->pendingStartCounter=fcNow;
                ml->pendingHasCounter=true;
                pending=true;
            } else {
                pending=(fcNow==ml->pendingStartCounter);
            }
        }
        if(!pending && useBackend) {
            uint64_t backendConfirm=0;
            pending=!ops->pollLatched(ops->context,&backendConfirm);
        }
        access.end();
        if(!pending && fcNow) {
            ml->lastFrameCounter=fcNow;
            ml->haveFrameCounter=true;
        }
        gpuTraceEvent(GpuTraceDisplayLatch,0,traceId(latchRequest),flush,ns,shownSlot,pendingSlot);
        const bool late=ns>=50000000ull;
        // A software deadline cannot release the old scanout while the DPU
        // still reports a pending flush or an unchanged frame counter.
        if(pending) {
            if(late)latchTimer->setTimeoutUS(8000);
            else armLatchTimer(false);
            return;
        }
        if(native_latch::finishLatch(gopVsyncPll,pending,late,latchNow,vsyncPllAnchor,latchCoarseWake)==native_latch::LatchOutcome::CoarseOvershoot) {
            ++latchCoarseOvershoots;
            __atomic_store_n(&native_legacy_latch_stats[2],latchCoarseOvershoots,__ATOMIC_RELAXED);
        }
        if(late)native_legacy_direct[3]=native_legacy_direct[3]+1;
        if(ml && ml->restoringScanout) {
            // The hardware confirmed the previous image, not the waiting
            // request. Reclaim cancelled mappings without retiring its head.
            ml->restoringScanout=false;
            ml->cancelledMask=0u;
            ml->pendingHasCounter=false;
            latchRequest=nullptr;
            transferred=false;
            if(ops && ops->scanoutReleased)ops->scanoutReleased(ops->context);
            kickSwapQueue();
            return;
        }
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        if(!pending) {
            if(!late && vsyncInterval) {
                if(periodEst.observe(latchNow,lastConfirmedLatchAbs,vsyncInterval)) {
                    measuredPeriod=periodEst.measured;
                }
                lastConfirmedLatchAbs=latchNow;
            } else {
                periodEst.spanCount=0;
                lastConfirmedLatchAbs=0;
            }
            uint64_t requested=0;
            memcpy(&requested,reinterpret_cast<const unsigned char *>(latchRequest)+kRequestSwapInfoA,sizeof(requested));
            const uint64_t nowCont=mach_continuous_time();
            const uint64_t nowAbs=mach_absolute_time();
            const uint64_t shownCont=native_timed_present::continuousTime(latchNow,nowAbs,nowCont);
            const unsigned bin=native_timed_present::lagBin(requested,shownCont,vsyncInterval);
            __atomic_fetch_add(&native_legacy_frame_lag[bin],1u,__ATOMIC_RELAXED);
        } else {
            periodEst.spanCount=0;
            lastConfirmedLatchAbs=0;
        }
#endif
        if(phase1) {
            const uint64_t confirmNow = nowUs();
            const unsigned rate = vsyncHz ? vsyncHz : native_legacy_refresh_hz();
            const uint16_t hz16 = rate <= 240 ? (uint16_t)rate : 0;
            uint8_t recFlags = pendingDigestFlags;
            bool distinct = false;
            {
                Phase1Write update;
                obsInc(pending?3:late?16:2);
                if(pending) {
                    recFlags |= (1u << 2); // timeout(pending)
                    if(late) recFlags |= (1u << 1);
                    lastConfirmedLatchUs=0;
                } else {
                    if(late) recFlags |= (1u << 1);
                    const bool firstConfirm = !hasPrevConfirmedHash;
                    if(firstConfirm) recFlags |= (1u << 3);
                    const bool readErr = (pendingDigestFlags & (1u << 4)) != 0;
                    distinct = !readErr && (firstConfirm || (pendingContentHash != prevConfirmedHash));
                    if(distinct) {
                        recFlags |= (1u << 0); // distinct_content
                        ++obsContentGen;
                        obsInc(35);
                        obsSet(36, obsContentGen);
                        prevConfirmedHash = pendingContentHash;
                        hasPrevConfirmedHash = true;
                    } else if(!readErr) {
                        obsInc(38);
                    }
                    obsSet(37, confirmNow);
                    confirmObservedLatch(confirmNow);
                }
            }
            if(gPhase1LatchLock && gPhase1LatchRing) {
                Phase1DisplayLatchRecord rec = {};
                rec.latch_confirm_us = confirmNow;
                rec.flip_submit_us = pendingFlipSubmitUs;
                rec.validated_us = obsValidatedUs;
                rec.content_hash64 = pendingContentHash;
                rec.content_gen = obsContentGen;
                rec.obs5_frame_id = pendingObs5FrameId;
                rec.fence_wait_us = pendingFenceWaitUs;
                rec.vsync_hz = hz16;
                rec.slot = (pendingSlot >= 0 && pendingSlot < 255) ? (uint8_t)pendingSlot : 0xFFu;
                rec.flags = recFlags;
                IOLockLock(gPhase1LatchLock);
                gPhase1LatchRing[gPhase1LatchWritten % kPhase1LatchRingCap] = rec;
                ++gPhase1LatchWritten;
                const uint64_t dropped = gPhase1LatchWritten > kPhase1LatchRingCap ? gPhase1LatchWritten - kPhase1LatchRingCap : 0;
                if(gPhase1E1Ring && pendingE1.valid) {
                    Phase1E1Record e1 = {};
                    e1.flip_submit_us = pendingFlipSubmitUs;
                    e1.flush_cleared_us = confirmNow;
                    e1.validated_delta_us = (obsValidatedUs && pendingFlipSubmitUs >= obsValidatedUs)
                        ? (uint32_t)((pendingFlipSubmitUs - obsValidatedUs) > 0xffffffffull ? 0xffffffffu : (pendingFlipSubmitUs - obsValidatedUs)) : 0;
                    e1.fence_start_delta_us = (pendingE1.startUs && pendingFlipSubmitUs >= pendingE1.startUs)
                        ? (uint32_t)((pendingFlipSubmitUs - pendingE1.startUs) > 0xffffffffull ? 0xffffffffu : (pendingFlipSubmitUs - pendingE1.startUs)) : 0;
                    e1.surf_wait_us = (pendingE1.surfReadyUs >= pendingE1.startUs)
                        ? (uint32_t)((pendingE1.surfReadyUs - pendingE1.startUs) > 0xffffffffull ? 0xffffffffu : (pendingE1.surfReadyUs - pendingE1.startUs)) : 0;
                    e1.global_wait_us = pendingE1.globalReadyUs
                        ? (uint32_t)((pendingE1.globalReadyUs >= pendingE1.startUs)
                            ? ((pendingE1.globalReadyUs - pendingE1.startUs) > 0xffffffffull ? 0xffffffffu : (pendingE1.globalReadyUs - pendingE1.startUs)) : 0)
                        : 0xffffffffu;
                    e1.global_target = pendingE1.globalTarget;
                    e1.surf_target0 = pendingE1.surfTarget[0];
                    e1.surf_target1 = pendingE1.surfTarget[1];
                    e1.flags = (uint16_t)(pendingE1.flags | (pending ? (1u << 7) : 0u));
                    e1.slot = (pendingSlot >= 0 && pendingSlot < 255) ? (uint16_t)pendingSlot : 0xFFFFu;
                    gPhase1E1Ring[gPhase1E1Written % kPhase1E1RingCap] = e1;
                    ++gPhase1E1Written;
                }
                IOLockUnlock(gPhase1LatchLock);
                obsSet(39, dropped);
            }
            pendingE1 = {};
        }
        const uint32_t us=uint32_t(ns/1000);
        if(us>native_legacy_direct[4])native_legacy_direct[4]=us;
        native_legacy_direct[5]=native_legacy_direct[5]+us;
        const int prevShown=shownSlot;
        const bool blackLatch=ml && !ml->pendingActiveCount && !(ml->nextBackground & 0x00ffffffu);
        if(ml) {
            for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
                ml->shownSlots[l]=ml->pendingSlots[l];
                ml->pendingSlots[l]=-1;
                ml->curLayerState[l]=ml->nextLayerState[l];
            }
            ml->curBackground=ml->nextBackground;
            ml->reservedSlotMask=0u;
            ml->cancelledMask=0u;
            ml->pendingHasCounter=false;
            ml->pendingActiveCount=0u;
            ml->pendingIsCursorOnly=false;
            shownSlot=ml->shownSlots[0];
            pendingSlot=-1;
        } else {
            shownSlot=pendingSlot;pendingSlot=-1;
        }
        if(ops && ops->scanoutReleased)ops->scanoutReleased(ops->context);
        if(!blackLatch)__atomic_fetch_add(&native_legacy_visible_frames,1u,__ATOMIC_RELEASE);
        stat(10);note(5,shownSlot,latchRequest);
        const OriginalLegacySwapRequest *request=latchRequest;latchRequest=nullptr;
        // Notify only after both gates, before retirement can reenter the queue.
        // A newer visible swap may already have revoked the sleep request.
        if(ml) {
            const IOInterruptState st=mlLock();
            const bool blank=blackLatch && request && ml->wantedBlack==request;
            const bool visible=!blackLatch && gPanelBlanked;
            ml->confirmedBlack=blackLatch;
            if(blank) {
                ml->wantedBlack=nullptr;
                gPanelBlanked=true;
                __atomic_store_n(&native_legacy_panel_off,1u,__ATOMIC_RELEASE);
            } else if(visible) {
                // A wake request can time out. Only a confirmed visible
                // replacement clears a previously confirmed black scanout.
                gPanelBlanked=false;
                if(!ml->pmOff)__atomic_store_n(&native_legacy_panel_off,0u,__ATOMIC_RELEASE);
            }
            mlUnlock(st);
            if(blank)native_legacy_panel_confirmed(false);
            else if(visible)native_legacy_panel_confirmed(true);
            if(blank && &sheng_display_standby_notify)sheng_display_standby_notify(true);
        }
        const uint64_t confirmedTime=pending?0:latchNow;
        if(snapshotPin.active()) {
            const uint64_t seq=seqOf(request);
            const void *wouldReturn=seq?scanReturn.peekRetired(seq):nullptr;
            if(snapshotPin.deferRetireIfNeeded(request,confirmedTime,prevShown,shownSlot,wouldReturn))return;
        }
        if(!retireSwap(request,true,confirmedTime)) {
            removeValidated(request);
            if(stagedRequest) {
                if(stagedReady)flipStagedNow();
                return;
            }
            transferred=false;
            timedKickDeferred=false;
            const OriginalLegacySwapRequest *head=pendingSwapRequest();
            if(head && head!=request)kickSwapQueue();
            return;
        }
        if(stagedRequest) {
            if(stagedReady) {
                flipStagedNow();
            }
            // Else stagedRequest is actively fencing: preserve fenceTarget/e1SurfTarget/fenceSince untouched;
            // fenceTick() will call flipStagedNow() the instant GPU work completes.
            return;
        }
        transferred=false;
        timedKickDeferred=false;
        kickSwapQueue();
    }
    // Back to the boot loader's memory (the blank frame and the copy are drawn there).
    void directToBoot() {
        latchCoarseWake=false;
        if(!directOn || directBoot)return;
        if(latchTimer)latchTimer->cancelTimeout();
        vsyncPllAnchor=0;
        if(phase1)lastConfirmedLatchUs=0;
        uint32_t bootIova=kBootIova;
        uint32_t bootStride=kBootStride;
        if(bootMapping) {
            const uint64_t bootPa=bootMapping->getPhysicalAddress();
            if(bootPa && bootPa<=0xffffffffull)bootIova=uint32_t(bootPa);
            PE_Video video={};
            if(!PE_current_console(&video) && video.v_rowBytes && video.v_rowBytes<=0xffffull) {
                bootStride=uint32_t(video.v_rowBytes);
            }
        }
        flip(bootIova,bootStride);
        directBoot=true;
        shownSlot=-1;
        if(ml) {
            for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
                ml->shownSlots[l]=-1;
                ml->pendingSlots[l]=-1;
                ml->stagedSlots[l]=-1;
                ml->curLayerState[l]={};
            }
            ml->curBackground=0u;
            ml->confirmedBlack=false;
            ml->reservedSlotMask=0u;
            ml->haveFrameCounter=false;
            ml->pendingStartCounter=0u;
            ml->pendingHasCounter=false;
        }
        native_legacy_direct[8]=native_legacy_direct[8]+1;
    }
    bool vsyncWanted() const {
        const void *head=nullptr;memcpy(&head,reinterpret_cast<const unsigned char *>(this)+kLegacyVsyncClients,sizeof(head));return head;
    }
    // Selector 72's registration of a vsync client ends in kickSwapQueue (slot 290), which arms the tick; the tick stops by itself once
    // the last client is removed.
    void armVsync() {
        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;
        vsyncArmed=true;vsyncNext=mach_absolute_time()+vsyncInterval;
        if(__atomic_load_n(&gopHwVblank,__ATOMIC_ACQUIRE) && &sheng_dpu_vblank_arm) {
            sheng_dpu_vblank_arm(true);
            uint64_t wd=0;nanoseconds_to_absolutetime(25000000ull,&wd);
            vsyncTimer->wakeAtTime(mach_absolute_time()+wd);
        } else {
            vsyncTimer->wakeAtTime(vsyncNext);
        }
        native_legacy_vsync_observed(0,vsyncHz);
    }
    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}
    void vsyncTick() {
        vsyncArmed=false;
        if(!vsyncTimer)return;
        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}
        const uint64_t now=mach_absolute_time();
        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);
        native_legacy_vsync_observed(1,vsyncHz);
        vsyncNext+=vsyncInterval;
        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}
        if(gopVsyncPll && vsyncInterval && vsyncPllMaxSlew && vsyncPllAnchor &&
           now>=vsyncPllAnchor && (now-vsyncPllAnchor)<=vsyncInterval*16ull && vsyncNext>vsyncPllAnchor) {
            const uint64_t rem=(vsyncNext-vsyncPllAnchor)%vsyncInterval;
            if(rem<=vsyncInterval/2) {
                uint64_t step=rem/2;
                if(step>vsyncPllMaxSlew)step=vsyncPllMaxSlew;
                const uint64_t minNext=now+vsyncInterval/2;
                if(vsyncNext>minNext) {
                    const uint64_t avail=vsyncNext-minNext;
                    if(step>avail)step=avail;
                    vsyncNext-=step;
                }
            } else {
                uint64_t step=(vsyncInterval-rem)/2;
                if(step>vsyncPllMaxSlew)step=vsyncPllMaxSlew;
                vsyncNext+=step;
            }
        }
        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);
        if(timedKickDeferred){timedKickDeferred=false;kickSwapQueue();}
    }
    void startVsync() {
        unsigned hz=native_legacy_refresh_hz();
        if(!hz || hz>240 || !primary || !bootMapping || vsyncTimer)return;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return;
        IOTimerEventSource *timer=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::vsyncFired);
        if(!timer)return;
        if(loop->addEventSource(timer)!=kIOReturnSuccess){timer->release();return;}
        nanoseconds_to_absolutetime(1000000000ull/hz,&vsyncInterval);
        nanoseconds_to_absolutetime(500000ull,&vsyncPllMaxSlew);
        nanoseconds_to_absolutetime(300000ull,&latchLeadAbs);
        nanoseconds_to_absolutetime(150000ull,&latchPollAbs);
        if(vsyncInterval && vsyncPllMaxSlew>vsyncInterval/4)vsyncPllMaxSlew=vsyncInterval/4;
        vsyncHz=hz;vsyncTimer=timer;native_legacy_vsync_observed(4,hz);
        unsigned hwVb=1;PE_parse_boot_argn("gop-hw-vblank",&hwVb,sizeof(hwVb));
        if(hwVb && &sheng_dpu_vblank_register) {
            vblankWakeSource=IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::hwVblankFired);
            if(vblankWakeSource && loop->addEventSource(vblankWakeSource)==kIOReturnSuccess) {
                vblankWakeSource->enable();
                if(sheng_dpu_vblank_register(&NativeLegacyDisplay::hwVblankCallback,this)==0) {
                    __atomic_store_n(&gopHwVblank,true,__ATOMIC_RELEASE);
                } else {
                    loop->removeEventSource(vblankWakeSource);
                    OSSafeReleaseNULL(vblankWakeSource);
                }
            } else {
                OSSafeReleaseNULL(vblankWakeSource);
            }
        }
        // A client may already have registered: arm under the gate, like the registration does.
        loop->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->armVsync();return kIOReturnSuccess;
        },this);
    }
    void stopVsync() {
        // Stop re-arming (including directToBoot), detach the IRQ owner,
        // then drain the event source on its work loop before releasing it.
        if(__atomic_exchange_n(&gopHwVblank,false,__ATOMIC_ACQ_REL)) {
            if(&sheng_dpu_vblank_register)(void)sheng_dpu_vblank_register(nullptr,this);
        }
        if(vblankWakeSource) {
            vblankWakeSource->disable();
            if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vblankWakeSource);
            OSSafeReleaseNULL(vblankWakeSource);
        }
        if(latchTimer)latchTimer->cancelTimeout();
        vsyncPllAnchor=0;latchCoarseWake=false;periodEst.reset();measuredPeriod=0;lastConfirmedLatchAbs=0;
        if(!vsyncTimer)return;
        vsyncTimer->cancelTimeout();
        if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vsyncTimer);
        OSSafeReleaseNULL(vsyncTimer);vsyncArmed=false;
    }
public:
    // Called by the GPU client's completion (any thread): the swap is finished on the framebuffer's work loop.
    void gpuComplete(int status) {
        struct Args {NativeLegacyDisplay *display;int status;} args={this,status};
        IOWorkLoop *loop=getWorkLoop();
        auto action=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            Args *a=static_cast<Args *>(a0);a->display->finishGpuSwap(a->status);return kIOReturnSuccess;
        };
        if(loop)loop->runAction(action,this,&args);else finishGpuSwap(status);
    }
    void free() override {
        stopVsync();
        mdp=nullptr;
        OSSafeReleaseNULL(mdpMap);
        if(shadow) {
            IOFreeAligned(shadow,shadowBytes);
            shadow=nullptr;
            shadowBytes=0;
            shadowValid=false;
        }
        if(directPages){IOFreeData(directPages,size_t(directPagesCap?directPagesCap:8192u)*sizeof(uint64_t));directPages=nullptr;directPagesCap=0;}
        if(ml) {
            if(ml->planLock){IOSimpleLockFree(ml->planLock);ml->planLock=nullptr;}
            IOFree(ml,sizeof(MultiLayerState));
            ml=nullptr;
        }
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;OSSafeReleaseNULL(bootMapping);IOMobileFramebufferLegacy::free();
    }
    void stop(IOService *provider) override {
        stopVsync();
        // The timer and cancellation must take ownership of a request on the same work loop.
        auto revoke=[](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            auto *d=static_cast<NativeLegacyDisplay *>(owner);
            if(d->ml) {
                const IOInterruptState st=d->mlLock();
                d->ml->retiring=true;
                d->mlUnlock(st);
            }
            d->transferred=false;
            for(unsigned i=0;i<8;++i) {
                d->validated[i]=nullptr;d->validatedAt[i]=0;d->validatedAtMach[i]=0;d->traceRequestIds[i]=0;
            }
            d->gpuRequest=nullptr;d->gpuRetired=false;
            d->disarmFenceWatch();
            if(d->fenceTimer)d->fenceTimer->cancelTimeout();
            if(d->latchTimer)d->latchTimer->cancelTimeout();
            const auto *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
            const bool board=(&sheng_display_standby_can_scanout!=nullptr);
            const bool owns=board && d->directOn && d->ml;
            const bool drained=!owns || d->detachScanout(ops);
            if(!board)d->directToBoot();
            if(d->latchRequest && d->phase1){Phase1Write update;obsInc(4);}
            d->latchRequest=nullptr;d->pendingSlot=-1;d->pendingE1={};
            d->vsyncPllAnchor=0;d->latchCoarseWake=false;
            d->clearStaged();
            for(auto &tk:d->takenSwaps)tk={};
            if(d->ml) {
                d->resetMultiLayerOnCancel();
                // Unused slots can belong to the external display.
                for(unsigned k=0;k<MultiLayerState::kMaxSlots;++k)releaseMapping(k,d->ml->slots[k]);
                for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
                    d->ml->shownSlots[l]=-1;
                    d->ml->curLayerState[l]={};
                    d->ml->nextLayerState[l]={};
                    d->ml->valLayerState[l]={};
                }
                d->ml->curBackground=d->ml->nextBackground=d->ml->valBackground=0u;
                d->ml->confirmedBlack=false;
            } else if(!board && d->directOn) {
                for(unsigned k=0;k<kDirectSlots;++k) {
                    if(&native_dpu_set_scanout_slot)native_dpu_set_scanout_slot(k,0u);
                }
            }
            d->scanReturn.reset();
            d->snapshotPin.cancelPendingWork();
            d->directOn=false;
            if(d->backendActive) {
                if(drained && ops && ops->stop)ops->stop(ops->context);
                d->backendActive=false;
                d->hasBackendLayout=false;
            }
            if(__atomic_load_n(&gDirectDisplay,__ATOMIC_ACQUIRE)==d)
                __atomic_store_n(&gDirectDisplay,nullptr,__ATOMIC_RELEASE);
            d->fenceFor=nullptr;d->fenceTarget=0;d->fenceTarget1=0;d->fenceSince=0;d->fenceCaptured=false;d->fenceSlow=false;d->traceGpuComplete=false;
            d->timedKickDeferred=false;
            if((owns && drained) || !board)gPanelBlanked=false;
            if(owns) {
                if(drained)releaseScanoutClaim();
                else __atomic_store_n(&scanoutOwner,2u,__ATOMIC_RELEASE);
            }
            return kIOReturnSuccess;
        };
        if(IOLock *lock=__atomic_load_n(&gSnapshotLock,__ATOMIC_ACQUIRE)) {
            IOLockLock(lock);
            if(__atomic_load_n(&gDirectDisplay,__ATOMIC_ACQUIRE)==this)
                __atomic_store_n(&gDirectDisplay,nullptr,__ATOMIC_RELEASE);
            IOLockUnlock(lock);
        }
        if(fenceWakeSource && &native_adreno_register_display_wake)native_adreno_register_display_wake(nullptr,nullptr);
        if(auto *loop=getWorkLoop())loop->runAction(revoke,this);
        else revoke(this,nullptr,nullptr,nullptr,nullptr);
        if(fenceWakeSource){fenceWakeSource->disable();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceWakeSource);OSSafeReleaseNULL(fenceWakeSource);}
        if(fenceTimer){fenceTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceTimer);OSSafeReleaseNULL(fenceTimer);}
        if(latchTimer){latchTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(latchTimer);OSSafeReleaseNULL(latchTimer);}
        vsyncPllAnchor=0;latchCoarseWake=false;periodEst.reset();measuredPeriod=0;lastConfirmedLatchAbs=0;
        directOn=false;
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;IOMobileFramebufferLegacy::stop(provider);OSSafeReleaseNULL(bootMapping);
    }
    // The panel is already lit by the firmware's GOP framebuffer, which is the one thing the original code's power-state word (the "powered" word
    // of the state pair) is meant to say; the platform subclass that normally writes it is not part of this
    // port, so without it the user client's wait (selector 6) answers kIOReturnBusy forever and the compositor never presents. This is the
    // original state setter (the virtual the original code calls with this same request shape) with only the powered word named.
    void announcePoweredByFirmware() {
        OriginalLegacyStateRequest request={1,0,0,1,1,{}};
        applyStateRequest(&request,false);
    }
    bool start(IOService *provider) override {
        unsigned observe=0;
        phase1=PE_parse_boot_argn("phase1-obs",&observe,sizeof observe) && observe==1;
        if(!startDisplay(provider))return false;
        if(phase1) {
            if(!gPhase1LatchLock) gPhase1LatchLock = IOLockAlloc();
            if(!gPhase1LatchRing) gPhase1LatchRing = static_cast<Phase1DisplayLatchRecord *>(IOMallocData(kPhase1LatchRingCap * sizeof(Phase1DisplayLatchRecord)));
            if(gPhase1LatchRing) memset(gPhase1LatchRing, 0, kPhase1LatchRingCap * sizeof(Phase1DisplayLatchRecord));
            gPhase1LatchWritten = 0;
            if(!gPhase1E1Ring) gPhase1E1Ring = static_cast<Phase1E1Record *>(IOMallocData(kPhase1E1RingCap * sizeof(Phase1E1Record)));
            if(gPhase1E1Ring) memset(gPhase1E1Ring, 0, kPhase1E1RingCap * sizeof(Phase1E1Record));
            gPhase1E1Written = 0;
            obsSet(0,3);
        }
        unsigned pllMode=1;PE_parse_boot_argn("gop-vsync-pll",&pllMode,sizeof(pllMode));
        gopVsyncPll=(pllMode!=0);
        unsigned latch2Stage=1;PE_parse_boot_argn("gop-latch-2stage",&latch2Stage,sizeof(latch2Stage));
        gopLatch2Stage=(gopVsyncPll && latch2Stage!=0);
        unsigned tpMode=0;PE_parse_boot_argn("gop-timed-present",&tpMode,sizeof(tpMode));
        gopTimedPresent=(tpMode!=0);
        startVsync();startDirect();return true;
    }
    // CoreAnimation reads how many layers the display scans out from IOMFBNumLayers (MaxNumLayers). Without the property it may hand a
    // full-screen layer (an app's Metal layer) to the display as a detached layer of its own, copied through the IOSurfaceAccelerator
    // scaler, which does not exist here (backboardd aborts: "Failed to create IOSurfaceAccelerator"). This display scans out one layer
    // unless a verified multi-layer DPU backend activates (publishMultiLayerProperties).
    void publishOneLayer() {
        OSDictionary *layers=OSDictionary::withCapacity(1);
        OSNumber *count=OSNumber::withNumber(1ULL,32);
        if(layers && count && layers->setObject("MaxNumLayers",count))setProperty("IOMFBNumLayers",layers);
        OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
    }
    void publishMultiLayerProperties() {
        if(!ml)return;
        OSDictionary *layers=OSDictionary::withCapacity(1);
        OSNumber *count=OSNumber::withNumber(uint64_t(ml->maxLayers),32);
        if(layers && count && layers->setObject("MaxNumLayers",count))setProperty("IOMFBNumLayers",layers);
        OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
        setProperty("IOMFBDisableFlip",kOSBooleanTrue);
        if(ml->ubwcEnabled) {
            constexpr uint64_t kMaxComp=64ULL<<20;
            setProperty("IOMFBMaxCompressedSizeInBytes",kMaxComp,64);
            setProperty("IOMFBCompressionSupport",1ULL,32);
            setProperty("IOMFBAsyncRGBCompressionSupport",0ULL,32);
            if(OSDictionary *srcOrig=OSDynamicCast(OSDictionary,getProperty("IOMFBMaxSrcPixels"))) {
                if(OSDictionary *srcCopy=OSDictionary::withDictionary(srcOrig)) {
                    OSNumber *nBytes=OSNumber::withNumber(kMaxComp,64);
                    OSNumber *nComp=OSNumber::withNumber(1ULL,32);
                    OSNumber *nAsync=OSNumber::withNumber(0ULL,32);
                    if(nBytes && nComp && nAsync &&
                       srcCopy->setObject("IOMFBMaxCompressedSizeInBytes",nBytes) &&
                       srcCopy->setObject("IOMFBCompressionSupport",nComp) &&
                       srcCopy->setObject("IOMFBAsyncRGBCompressionSupport",nAsync)) {
                        setProperty("IOMFBMaxSrcPixels",srcCopy);
                    }
                    OSSafeReleaseNULL(nBytes);OSSafeReleaseNULL(nComp);OSSafeReleaseNULL(nAsync);
                    srcCopy->release();
                }
            }
        }
        if(ml->yuvEnabled) {
            setProperty("IOMFBYUVSupportKey",kOSBooleanTrue);
            setProperty("IOMFBYUV420UnSupported",kOSBooleanFalse);
            setProperty("IOMFBYUVPackedUnSupported",kOSBooleanTrue);
            if(OSDictionary *limOrig=OSDynamicCast(OSDictionary,getProperty("IOMFBScalingLimits"))) {
                if(OSDictionary *limCopy=OSDictionary::withDictionary(limOrig)) {
                    OSNumber *nMin=OSNumber::withNumber(4ULL,32);
                    OSNumber *nMax=OSNumber::withNumber(4ULL,32);
                    if(nMin && nMax &&
                       limCopy->setObject("YUVLayer_MinScaleFraction",nMin) &&
                       limCopy->setObject("YUVLayer_MaxScale",nMax)) {
                        setProperty("IOMFBScalingLimits",limCopy);
                    }
                    OSSafeReleaseNULL(nMin);OSSafeReleaseNULL(nMax);
                    limCopy->release();
                }
            }
        }
    }
    IOReturn setProperties(OSObject *properties) override {
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        if(OSDictionary *dict=OSDynamicCast(OSDictionary,properties)) {
            if(OSNumber *lvl=OSDynamicCast(OSNumber,dict->getObject("IOMFBBrightnessLevel"))) {
                const int32_t raw=static_cast<int32_t>(lvl->unsigned32BitValue());
                setProperty("IOMFBBrightnessLevel",lvl);
                if(&qcom_dsi_backlight_set_level)(void)qcom_dsi_backlight_set_level(raw);
                else if(&sheng_backlight_set_level)(void)sheng_backlight_set_level(raw);
                else if(&qcom_dsi_backlight_set_nits)(void)qcom_dsi_backlight_set_nits(raw);
                if(dict->getCount()==1)return kIOReturnSuccess;
            }
        }
#endif
        return IOMobileFramebufferLegacy::setProperties(properties);
    }
    bool startDisplay(IOService *provider) {
        if(!IOMobileFramebufferLegacy::start(provider))return false;
        if(!native_legacy_ring) {
            const uint32_t cap=65536;
            volatile uint64_t (*memory)[2]=(volatile uint64_t (*)[2])IOMallocZero(sizeof(uint64_t)*2*cap);
            if(memory) {native_legacy_ring=memory;native_legacy_ring_cap=cap;}
        }
        if(primary && bootMapping)announcePoweredByFirmware();
        if(!&sheng_display_standby_can_scanout || __atomic_load_n(&scanoutOwner,__ATOMIC_ACQUIRE)==0u) {
            gPanelBlanked=false;__atomic_store_n(&native_legacy_panel_off,0u,__ATOMIC_RELEASE);
        }
        unsigned enabled=1;PE_parse_boot_argn("offline-legacy-pm",&enabled,sizeof(enabled));
        if(!enabled)return true;
        unsigned phase=4;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {
            native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;
        }
        // Actual IOKit PM lifecycle for logical scanout scheduling only. GOP
        // provides no panel power switch: neither state advertises physical
        // power output, power control or a hardware power transition.
        static IOPMPowerState states[2]={};
        states[0].version=states[1].version=1;
        states[1].capabilityFlags=kIOPMDeviceUsable;
        PMinit();logicalPM=initialized;
        if(!logicalPM){native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;}
        provider->joinPMtree(this);
        IOReturn status=registerPowerDriver(this,states,2);native_legacy_pm_observed(1,status,0);
        if(status==kIOReturnSuccess){status=changePowerStateToPriv(1);native_legacy_pm_observed(2,status,1);}
        if(status!=kIOReturnSuccess){PMstop();logicalPM=false;IOMobileFramebufferLegacy::stop(provider);return false;}
        return true;
    }
    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {
        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}
        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);
        IOReturn status=IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        if(status==kIOReturnSuccess) {
            const IOInterruptState st=mlLock();
            if(ml && ml->retiring){mlUnlock(st);return status;}
            if(ml)ml->pmOff=(ordinal==0);
            // A visible successor can revoke a pending black FLUSH while
            // PM is off. Unpark the worker to drain that head as well.
            // A final black intent alone must never wake the panel.
            const bool resumeLatch=ml && latchRequest && (ml->restoringScanout ||
                ml->pendingActiveCount || (ml->nextBackground & 0x00ffffffu) || !ml->wantedBlack);
            const bool updateGate=ordinal==0 || !gPanelBlanked;
            if(updateGate)__atomic_store_n(&native_legacy_panel_off,ordinal==0?1u:0u,__ATOMIC_RELEASE);
            mlUnlock(st);
            if((updateGate || resumeLatch) && &sheng_display_standby_notify)sheng_display_standby_notify(ordinal==0);
        }
        native_legacy_pm_observed(4,status,ordinal);return status;
    }
    // The explicit offline system-client experiment publishes only the real
    // GOP mode. Unknown backend calls retain their stop-with-caller guards.
    void registerService(IOOptionBits options=0) override {
        unsigned enabled=1;PE_parse_boot_argn("offline-legacy-register",&enabled,sizeof(enabled));
        if(enabled!=1)native_legacy_backend_guard(84,this,__builtin_return_address(0));
        // Nothing in the family publishes IOMFBDisplayRefresh (its platform subclass does), and without it the render server keeps its own
        // 1/60 s heartbeat (int-210: refresh=0). Publish it before any client can find the display, only when vsync asks for more.
        unsigned hz=native_legacy_refresh_hz();
        if(primary && hz>60 && hz<=240)native_legacy_set_refresh_properties(this);
        {
            unsigned blCtrl=1;PE_parse_boot_argn("backlight-control",&blCtrl,sizeof(blCtrl));
            if(blCtrl!=0)setProperty("NativeSandboxGrantProcess","backboardd,WindowServer,corebrightnessd");
        }
        publishInitialLayerProperties();
        IOService::registerService(options);native_legacy_registration_observed(this);
    }
    bool isMainDisplay() override {return primary;}
#if defined(NATIVE_LEGACY_PROTECTION_BITS) && NATIVE_LEGACY_PROTECTION_BITS
    // IOMobileFramebuffer::protection_bits() defaults to 0x7, causing QuartzCore/WindowServer to allocate
    // CPU-unmappable protected IOSurfaces (base == NULL) during DolbyVision/protected playback and abort in
    // WSCompositeDestinationCreateWithMetalTexture. Advertise 0 (no Apple DCP hardware content protection).
    uint64_t protectionBits() override {return 0;}
#endif
    // The render server paces its display timer by the minimum refresh interval in IOMFBDisplayRefresh (int-209: no vsync client ever
    // registered, frames came every 16.7 ms), and the generic slot 301 fixes it at 1/60 s. With vsync=<Hz> it reports the panel's
    // own rate instead; the maximum interval and the step keep the original values. Words in 32.32 seconds, then their mach times.
    // The original maximum interval is 1/24 s (int-240), which offers the render server a 24 to vsync Hz range. The panel has no
    // variable refresh, so vsync-fixed=1 reports the maximum interval equal to the minimum: one fixed rate.
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        if(!IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed) || !words)return false;
        unsigned hz=native_legacy_refresh_hz();
        if(hz<=60 || hz>240)return true;
        unsigned locked=1;PE_parse_boot_argn("vsync-fixed",&locked,sizeof(locked));
        const uint64_t interval=(1ull<<32)/hz;
        uint64_t machTime=0;nanoseconds_to_absolutetime(interval*1000000000ull>>32,&machTime);
        words[0]=interval;words[1]=machTime;
        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}
        native_legacy_vsync_observed(5,hz);
        return true;
    }
    // A swap the client submitted while the previous one was still on its way (transferred) is not kicked by the family again: without the
    // re-kick after each retirement it waited for the next submission (int-143: every offer came one frame late, a still screen showed the
    // previous frame until the user touched it again). A retirement inside a kick only asks the running kick to loop.
    bool kicking=false,rekick=false;
    void kickSwapQueue() override {
        armVsync();
        if(kicking){rekick=true;return;}
        kicking=true;
        do {
            rekick=false;
            kickOnce();
            gpuBypass=false;
        } while(rekick && !transferred);
        kicking=false;
    }
    // Multi-layer direct scanout execution path. Returns true when handled (flipped, blanked, deferred on fence,
    // or retired); return false for a fenced linear layer eligible for a copy to the active boot buffer.
    bool wakeReplacedLocked(const OriginalLegacySwapRequest *request) const {
        // Check the immediate successor only on a failed attempt or a retry.
        // A partial update may still depend on the failed frame's new pages.
        const auto *next=queuedAfter(request);
        if(!next)return false;
        const ValidatedPlan *head=nullptr,*tail=nullptr;
        for(const auto &p:ml->plans) {
            if(!p.valid)continue;
            if(p.request==request)head=&p;
            if(p.request==next)tail=&p;
            if(head && tail)break;
        }
        if(!head || !tail)return false;
        for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
            if(head->layers[l].updated && head->layers[l].active && !tail->layers[l].updated)return false;
        }
        return tail->activeMask || tail->backgroundUpdated;
    }
    bool deferVisibleSwap(const OriginalLegacySwapRequest *request) {
        if(!latchTimer || latchRequest || !ml || !request)return false;
        const IOInterruptState st=mlLock();
        if(ml->wakeRetryRequest!=request) {
            ml->wakeRetryRequest=request;
            ml->wakeRetryCount=0u;
        }
        const bool retry=!ml->pmOff && !ml->wantedBlack && ml->wakeRetryCount<3u && !wakeReplacedLocked(request);
        unsigned delay=0;
        if(retry) {
            delay=8000u<<(2u*ml->wakeRetryCount++);
            ml->wakeRetryPending=true;
        }
        mlUnlock(st);
        if(!retry)return false;
        transferred=true;
        latchTimer->setTimeoutUS(delay);
        return true;
    }
    void retryVisibleSwap() {
        const IOInterruptState st=mlLock();
        const OriginalLegacySwapRequest *request=ml->wakeRetryRequest;
        const bool revoked=ml->pmOff || ml->wantedBlack ||
            (request && pendingSwapRequest()==request && wakeReplacedLocked(request));
        ml->wakeRetryPending=false;
        mlUnlock(st);
        if(!request)return;
        transferred=false;
        if(pendingSwapRequest()!=request)return;
        if(revoked) {
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);
            transferred=true;
            finishTransfer(request,true,0);
            return;
        }
        kickSwapQueue();
    }
    bool shownLayer(unsigned l,native_dpu::LayerDesc &ld) const {
        const int prev=ml->shownSlots[l];
        const LayerCurState &cur=ml->curLayerState[l];
        if(prev<0 || unsigned(prev)>=MultiLayerState::kMaxSlots || !cur.active)return false;
        const DirectSlot &ds=ml->slots[prev];
        ld.active=true;
        ld.format=cur.format;
        ld.transfer=cur.transfer;
        ld.stride=cur.stride;
        ld.iova=ds.iova;
        ld.geom=cur.geom;
        ld.ubwc=cur.ubwc;
        ld.video=cur.video;
        ld.mrEligible=!cur.video.enabled() && !cur.ubwc.active && !cur.geom.scaled() &&
                      cur.format!=native_dpu::kFmtRgba16f && cur.transfer==0u;
        ld.surface={ds.physical,ds.midPhysical,ds.lastPhysical,ds.iova,ds.pages,ds.used,ds.anchorPhysical};
        return true;
    }
    bool restoreForSlots(const OriginalLegacySwapRequest *request,native_dpu::LayerDesc *layers) {
        // Reuse the confirmed layout and its pinned mappings. A confirmed
        // zero-layer background needs no slot either. Never re-map a page
        // speculatively or complete the queued frame for this internal flip.
        if(!ml->cancelledMask || ml->pmOff || !latchTimer || latchRequest)return false;
        bool active=false;
        for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
            layers[l]={};
            if(!ml->curLayerState[l].active)continue;
            if(!shownLayer(l,layers[l]))return false;
            active=true;
        }
        ScanoutAccess access;
        if((&sheng_display_standby_wait_awake && !sheng_display_standby_wait_awake()) ||
           !access.begin() ||
           !flipLayers(layers,active?native_dpu::kMaxLayers:0u,ml->curBackground))return false;
        access.end();
        ml->restoringScanout=true;
        latchRequest=request;
        transferred=true;
        latchStart=mach_absolute_time();
        armLatchTimer(true);
        return true;
    }
    bool kickOnceMultiLayer(const OriginalLegacySwapRequest *request) {
        if(!ml || !request)return false;
        ValidatedPlan plan={};
        if(!mlCopyValidatedPlan(request,&plan)){removeValidated(request);return true;}
        mlResolvePlan(plan,ml->curLayerState,ml->curBackground);
        // A prequeued wake suppresses panel-off, but the DPU may already be
        // scanning black. Its sole visible successor needs the same retries.
        const bool fromBlack=gPanelBlanked || ml->confirmedBlack;
        if(plan.blank) {
            // Black is a zero-layer hardware commit too. A store into the boot
            // framebuffer does not prove that the old scanout has stopped.
            const bool black=(plan.background & 0x00ffffffu)==0u;
            if(latchRequest){stat(5);return true;}
            if(black && snapshotPin.deferFallbackKickIfActive())return true;
            // prepare_scanout may sleep behind a diagnostic writer. Check
            // power after it returns, immediately before entering the DPU.
            ScanoutAccess access;
            if(((black || !gpuBypass) && !native_legacy_prepare_scanout()) ||
               (!black && &sheng_display_standby_wait_awake && !sheng_display_standby_wait_awake()) ||
               !access.begin()) {
                // No scan was taken: retain the previous page and its sequence.
                if(!black && fromBlack && deferVisibleSwap(request))return true;
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);
                transferred=true;finishTransfer(request,true,0);return true;
            }
            native_dpu::LayerDesc empty[native_dpu::kMaxLayers]={};
            const bool submitted=flipLayers(empty,0u,plan.background);
            access.end();
            if(submitted) {
                directBoot=false;
                for(unsigned l=0;l<native_dpu::kMaxLayers;++l){ml->pendingSlots[l]=-1;ml->nextLayerState[l]={};}
                ml->nextBackground=plan.background;
                ml->pendingActiveCount=0u;ml->pendingIsCursorOnly=false;
                pendingSlot=-1;
                noteScanTaken(request,&scanBlank);
                native_legacy_swap_stage(1);
                native_legacy_direct[0]=native_legacy_direct[0]+1;
                stat(9);note(4,-1,request);noteFlipDelay(request);
                shadowValid=false;latchRequest=request;transferred=true;
                latchStart=mach_absolute_time();armLatchTimer(true);
                return true;
            }
            if(!black && fromBlack && deferVisibleSwap(request))return true;
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);
            transferred=true;finishTransfer(request,true,0);
            return true;
        }
        if(latchRequest){stat(5);return true;}
        if(!gpuBypass && !native_legacy_prepare_scanout()) {
            mlReleaseReservations();
            if(deferVisibleSwap(request))return true;
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);
            transferred=true;finishTransfer(request,true,0);return true;
        }
        int slots[native_dpu::kMaxLayers]={-1,-1,-1,-1};
        int updatedSlots[native_dpu::kMaxLayers]={-1,-1,-1,-1};
        unsigned updatedCount=0u,activeCount=0u;
        native_dpu::LayerDesc descs[native_dpu::kMaxLayers]={};
        bool ok=true;
        bool hardUbwcReject=false;
        bool mapFailed=false;
        ml->allocatingSlotMask=0u;
        for(unsigned l=0;l<native_dpu::kMaxLayers && ok;++l) {
            if(!plan.layers[l].active)continue;
            if(!plan.layers[l].updated) {
                const int prev=ml->shownSlots[l];
                if(!shownLayer(l,descs[l])) {
                    plan.layers[l].active=false;
                    continue;
                }
                slots[l]=prev;
                ml->allocatingSlotMask|=(1u<<unsigned(prev));
                ++activeCount;
                continue;
            }
            OSObject *surf=plan.layers[l].surface;
            IOMemoryDescriptor *mem=surf?native_legacy_surface_descriptor(surf):nullptr;
            if(!surf || !mem || !mem->metaCast("IOMemoryDescriptor")){ok=false;break;}
            const auto &g=plan.layers[l].geom;
            const bool isVid=plan.layers[l].video.enabled();
            noteSurface(surf,mem);
            int s=directSlot(surf,mem,g.sx+g.sw,g.sy+g.sh,isVid,&mapFailed);
            // Retry a transient single-layer failure once, in the same
            // slot pool and with the same coverage and layout checks.
            if(mapFailed && plan.activeMask==1u && !isVid &&
               nativeScanoutFormat(plan.layers[l].format,plan.layers[l].planes))
                s=directSlot(surf,mem,g.sx+g.sw,g.sy+g.sh,isVid,&mapFailed);
            if(s==-3) {
                ml->allocatingSlotMask=0u;
                mlReleaseReservations();
                if(restoreForSlots(request,descs) || deferVisibleSwap(request))return true;
            }
            if(s<0){if(s==-2)hardUbwcReject=true;ok=false;break;}
            slots[l]=s;
            ml->allocatingSlotMask|=(1u<<unsigned(s));
            updatedSlots[updatedCount++]=s;
            const DirectSlot &ds=ml->slots[s];
            native_dpu::LayerDesc &ld=descs[l];
            ld.active=true;
            ld.format=plan.layers[l].format;
            ld.transfer=plan.layers[l].transfer;
            ld.geom=g;
            ld.video=plan.layers[l].video;
            ld.iova=ds.iova;
            const bool pitchOk=ds.compMemory?(plan.layers[l].stride<=ds.ubwc.pixelPitch):(plan.layers[l].stride==ds.ubwc.pixelPitch);
            const bool useUbwc=!isVid && ds.ubwc.active && pitchOk &&
                               validUbwcCoverage(ds.ubwc,g.sx+g.sw,g.sy+g.sh);
            // Matches caihong PadDpuScanout.inc:3265: a slot carrying UBWC must never be scanned as linear.
            if(ds.ubwc.active && !useUbwc){hardUbwcReject=true;ok=false;break;}
            ld.ubwc=useUbwc?ds.ubwc:native_dpu::UbwcInfo{};
            ld.stride=useUbwc?ds.ubwc.pixelPitch:plan.layers[l].stride;
            ld.mrEligible=!isVid && !ld.ubwc.active && !g.scaled() &&
                          ld.format!=native_dpu::kFmtRgba16f && ld.transfer==0u;
            ld.surface={ds.physical,ds.midPhysical,ds.lastPhysical,ds.iova,ds.pages,ds.used,ds.anchorPhysical};
            ++activeCount;
        }
        ml->allocatingSlotMask=0u;
        if(ok && activeCount>0u) {
            // Matches caihong padReserveScanout (v382/v404): publish preparing scanout keys BEFORE
            // querying GPU fences so any concurrent producer sees scanoutBusy() without a race window.
            uint32_t resMask=0u;
            native_dpu::SurfaceKey prepKeys[native_dpu::kMaxLayers]={};
            uint32_t prepCount=0u;
            for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
                if(slots[l]<0)continue;
                resMask|=(1u<<unsigned(slots[l]));
                const DirectSlot &ds=ml->slots[slots[l]];
                if(plan.layers[l].updated && !descs[l].video.enabled() &&
                   (descs[l].geom.scaled() || ds.compMemory!=nullptr)) {
                    prepKeys[prepCount++]=descs[l].surface;
                }
            }
            ml->reservedSlotMask=resMask;
            const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
            if(prepCount>0u && nativeDpuBackendHasV2(ops) && ops->reserveScanout) {
                ops->reserveScanout(ops->context,prepKeys,prepCount);
            }
            if(!gpuWroteLayers(request,updatedSlots,updatedCount,&pendingE1)) {
                transferred=true;
                return true;
            }
            const bool cursorOnly=!ml->cancelledMask && !plan.layers[0].updated && !descs[2].active && !descs[3].active &&
                                  !ml->curLayerState[2].active && !ml->curLayerState[3].active &&
                                  !descs[0].video.enabled() && !descs[1].video.enabled() &&
                                  descs[0].active && slots[0]>=0 && slots[0]==ml->shownSlots[0] &&
                                   plan.background==ml->curBackground && plan.layers[1].updated &&
                                   descs[1].active && ml->shownSlots[1]>=0 && slots[1]==ml->shownSlots[1];
            ScanoutAccess access;
            if((&sheng_display_standby_wait_awake && !sheng_display_standby_wait_awake()) ||
               !access.begin()) {
                mlReleaseReservations();
                if(fromBlack && deferVisibleSwap(request))return true;
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);
                transferred=true;finishTransfer(request,true,0);return true;
            }
            if(directBoot && ops && ops->blank)(void)ops->blank(ops->context,false);
            const bool submitted=flipLayers(descs,native_dpu::kMaxLayers,plan.background,!cursorOnly);
            access.end();
            if(submitted) {
                // Backend present() published armed keys; release preparing reservations now.
                mlReleaseReservations();
                directBoot=false;
                if(cursorOnly) {
                    ml->curLayerState[1]={true,descs[1].format,descs[1].transfer,descs[1].stride,
                                          descs[1].geom,descs[1].video,descs[1].ubwc};
                    native_legacy_swap_stage(1);
                    native_legacy_direct[0]=native_legacy_direct[0]+1;countFormat(5);
                    stat(9);note(4,slots[0],request);noteFlipDelay(request);
                    shadowValid=false;transferred=true;
                    native_legacy_transfer_observed(kIOReturnSuccess,request,0);
                    finishTransfer(request,true,mach_absolute_time());
                    return true;
                }
                for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
                    ml->pendingSlots[l]=slots[l];
                    if(descs[l].active) {
                        ml->nextLayerState[l]={true,descs[l].format,descs[l].transfer,descs[l].stride,
                                               descs[l].geom,descs[l].video,descs[l].ubwc};
                    } else {
                        ml->nextLayerState[l]={};
                    }
                }
                ml->nextBackground=plan.background;
                ml->pendingActiveCount=activeCount;
                ml->pendingIsCursorOnly=false;
                pendingSlot=slots[0];
                const void *scanPage=(slots[0]>=0 && ml->slots[slots[0]].memory)?static_cast<const void *>(ml->slots[slots[0]].memory):static_cast<const void *>(&scanBlank);
                noteScanTaken(request,scanPage);
                native_legacy_swap_stage(1);
                native_legacy_direct[0]=native_legacy_direct[0]+1;countFormat(5);
                stat(9);note(4,slots[0],request);noteFlipDelay(request);
                shadowValid=false;latchRequest=request;transferred=true;
                latchStart=mach_absolute_time();armLatchTimer(true);
                return true;
            }
        }
        mlReleaseReservations();
        // A valid first visible frame may be the only wake request. A
        // transient route/present rejection has no armed page to poll.
        if(ok && activeCount && fromBlack && deferVisibleSwap(request))return true;
        // Only copy an identified linear surface after its producer fence,
        // and only while the boot framebuffer is already on screen. Never
        // replace an active multilayer scanout with an unconfirmed boot flip.
        if(ok && directBoot && plan.activeMask==1u && slots[0]>=0 && !descs[0].ubwc.active &&
           plan.layers[0].updated && plan.layers[0].surface && !plan.layers[0].video.enabled() &&
           nativeScanoutFormat(plan.layers[0].format,plan.layers[0].planes)) {
            return false;
        }
        // A remap can fail on a retry while the old fence watch is armed.
        (void)gpuWroteLayers(request,nullptr,0u,&pendingE1);
        // This may be the only bright frame. Retry only a backend mapping
        // refusal with valid physical pages, never a malformed or UBWC buffer.
        if(mapFailed && fromBlack && deferVisibleSwap(request))return true;
        native_legacy_transfer_observed(hardUbwcReject?kIOReturnBadArgument:(ok?kIOReturnNotReady:kIOReturnNoMemory),request,0);
        transferred=true;
        finishTransfer(request,true,0);
        return true;
    }
    void kickOnce() {
        if(ml && ml->retiring)return;
        unsigned enabled=1;PE_parse_boot_argn("offline-legacy-transfer",&enabled,sizeof(enabled));
        stat(1);
        if(enabled!=1 || !logicalPM || !bootMapping || !primary){stat(3);return;}
        if(transferred) {
            if(!ml && gopDirectPipeline && directOn && latchRequest && !stagedRequest) {
                tryStageNext();
                return;
            }
            stat(2);return;
        }
        const OriginalLegacySwapRequest *request=pendingSwapRequest();
        if(!request || !isValidated(request)){stat(4);return;}
        if(presentNotDue(request))return;
        if(ml && kickOnceMultiLayer(request))return;
        // There is no latch, fence or timer to retry a terminal copy
        // failure. Release exactly this head with no presentation time.
        auto reject=[&](IOReturn status) {
            if(fenceFor==request) {
                disarmFenceWatch();
                if(fenceTimer)fenceTimer->cancelTimeout();
                fenceFor=nullptr;
            }
            transferred=true;
            native_legacy_transfer_observed(status,request,0);
            finishTransfer(request,true,0);
        };
        // This bounded first-frame transfer preserves the original queue's
        // resource ownership. Separately gated retirement follows the copy;
        // neither path signals a hardware fence, announces a vblank or
        // claims general producer synchronization.
        // The owned GPU instrument completes its work before submission.
        // The separate original software-renderer experiment uses completed
        // synchronous CPU surfaces, with no GPU or display fence fabricated.
        OSObject *surface=nullptr;
        memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
        if(!surface) {
            // Validated blank swap (all layers disabled over black): solid-fill the actual GOP.
            PE_Video blank={};
            uint32_t bw=0,bh=0;getDisplayDimensions(&bw,&bh);
            uint64_t blankLength=(uint64_t)bw*bh*4;
            if(PE_current_console(&blank) || blank.v_baseAddr!=bootMapping->getPhysicalAddress() ||
               blank.v_width!=bw || blank.v_height!=bh || blank.v_depth!=32 || blank.v_rotate ||
               !native_legacy_surface_bounds(bw,bh,blank.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
                return reject(kIOReturnNotReady);
            }
            if(snapshotPin.deferFallbackKickIfActive())return;
            if(!native_legacy_prepare_scanout())return reject(kIOReturnNotReady);
            if(directOn && !directBoot && &sheng_display_standby_wait_awake &&
               !sheng_display_standby_wait_awake())return reject(kIOReturnNotReady);
            if(!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),blank.v_rowBytes,bw,bh,0xff000000U)) {
                return reject(kIOReturnBadArgument);
            }
            __asm__ volatile("dsb sy" ::: "memory");
            directToBoot();
            noteScanTaken(request,&scanBlank);
            shadowValid=false;
            transferred=true;
            native_legacy_frame_observed(1,0,0,0,0,0);
            stat(8);note(8,-1,request);
            {const uint32_t colors[4]={0xff000000U,0,0,0};const uint64_t counts[4]={(uint64_t)bw*bh,0,0,0};native_legacy_frame_colors_observed(colors,counts,0);}
            native_legacy_transfer_observed(kIOReturnSuccess,request,blankLength);
            // Finish all off-side effects before completion can submit the
            // next bright frame. A failed fill leaves input and light alone.
            gPanelBlanked=true;
            __atomic_store_n(&native_legacy_panel_off,1u,__ATOMIC_RELEASE);
            native_legacy_panel_confirmed(false);
            if(&sheng_display_standby_notify)sheng_display_standby_notify(true);
            finishTransfer(request,false,mach_absolute_time());
            return;
        }
        if(!surface->metaCast("IOSurface"))return reject(kIOReturnBadArgument);
        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
        PE_Video video={};
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        uint32_t srcRect[4]={},dstRect[4]={};
        memcpy(srcRect,reinterpret_cast<const unsigned char *>(request)+kRequestRect0,sizeof(srcRect));
        memcpy(dstRect,reinterpret_cast<const unsigned char *>(request)+kRequestRect1,sizeof(dstRect));
        const uint64_t surfW=native_legacy_surface_width(surface),surfH=native_legacy_surface_height(surface);
        const uint32_t format=native_legacy_surface_format(surface),planes=native_legacy_surface_planes(surface);
        const bool half=nativeHalf(format,planes);
        const uint32_t bpp=half?8u:4u;
        uint64_t length=(uint64_t)width*height*4;
        uint64_t sourceStride=nativeSurfaceStride(surface,true);
        uint64_t allocation=native_legacy_surface_allocation(surface);
        if(!memory || !memory->metaCast("IOMemoryDescriptor") ||
           !nativeScanoutFormat(format,planes) ||
           !native_legacy_rect_in_bounds(srcRect,surfW,surfH) ||
           !native_legacy_rect_in_bounds(dstRect,width,height) ||
           !native_legacy_surface_bounds_bpp(srcRect[0]+srcRect[2],srcRect[1]+srcRect[3],bpp,sourceStride,allocation,memory->getLength()) ||
           PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_width!=width || video.v_height!=height || video.v_depth!=32 || video.v_rotate ||
           !native_legacy_surface_bounds(width,height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
            return reject(kIOReturnNotReady);
        }
        const bool nativeFull=native_legacy_is_full_rect(srcRect,width,height) &&
            native_legacy_is_full_rect(dstRect,width,height) && surfW>=width && surfH>=height;
        const bool legacyDirect=!ml && nativeFull && directOn && !half && !gpuBypass && !latchRequest;
        // A rejected copy must not join a global fence wait that cannot
        // turn a registered compressed surface into a linear one.
        if(!legacyDirect && !linearCopyAllowed(memory))return reject(kIOReturnBadArgument);
        // A full-size RGhA buffer also uses the copy path. Keep even the
        // diagnostic centre-pixel read behind the producer completion.
        // Direct BGRA and the multi-layer path use their own slot fences.
        if(!ml && (!nativeFull || half) && directOn && fenceTimer && !latchRequest) {
            if(!gpuWrote(request,nullptr,&pendingE1)) {transferred=true;return;}
        }
        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much
        // as the CPU copy (int-093: accepted swaps were GPU-copied under a page that kept drawing).
        if(!gpuBypass) {
            if(!native_legacy_prepare_scanout())return reject(kIOReturnNotReady);
        }
        noteSurface(surface,memory);
        if(half) {
            // Every 32nd half-float frame: the centre pixel's four raw components and the sample count, for the boot log. They tell
            // whether a compositor writes linear or encoded values (a mid grey is 0.214 linear and 0.5 encoded).
            static uint32_t tick;
            if((tick++&31)==0) {
                uint16_t pixel[4]={};
                IOMemoryDescriptor *descriptor=OSDynamicCast(IOMemoryDescriptor,memory);
                const uint64_t offset=(uint64_t)(srcRect[1]+srcRect[3]/2)*sourceStride+(uint64_t)(srcRect[0]+srcRect[2]/2)*8;
                if(descriptor && offset+8<=descriptor->getLength() && descriptor->readBytes(offset,pixel,8)==8) {
                    native_legacy_center_half[0]=(uint64_t)pixel[0]|(uint64_t)pixel[1]<<16|(uint64_t)pixel[2]<<32|(uint64_t)pixel[3]<<48;
                    native_legacy_center_half[1]=native_legacy_center_half[1]+1;
                }
            }
        }
        if(!ml && nativeFull && directOn && !half && !gpuBypass && latchRequest)stat(5);
        if(phase1) {
            Phase1Write update;
            if(obsGet(5)!=sourceStride) {
                if(obsGet(5))obsInc(9);
                obsSet(5,sourceStride);
            }
            obsSet(6,format);obsSet(7,planes);
        }
        // In multilayer mode a fallthrough authorizes only a bounded copy.
        // directSlot() would index ml->slots, never directSlots[] below.
        if(legacyDirect) {
            const int slot=directSlot(surface,memory);
            if(slot==-2 || (slot<0 && !linearCopyAllowed(memory)))return reject(kIOReturnBadArgument);
            if(!gpuWrote(request,slot>=0?&directSlots[slot]:nullptr,&pendingE1)) {transferred=true;return;}
            if(slot>=0) {
                if(phase1) {
                    bool obs5Valid=false, readErr=false;
                    if(!directSlots[slot].ubwc.active) {
                        sampleSurfaceDigest(directSlots[slot].memory, sourceStride, width, height,
                                            &pendingContentHash, &pendingObs5FrameId, &obs5Valid, &readErr);
                    }
                    pendingDigestFlags = (uint8_t)((readErr ? (1u << 4) : 0u) | (obs5Valid ? (1u << 5) : 0u));
                    pendingFlipSubmitUs = nowUs();
                    pendingFenceWaitUs = lastFenceWaitUs;
                }
                if(gPanelBlanked && &sheng_display_standby_notify)sheng_display_standby_notify(false);
                if(&sheng_display_standby_wait_awake && !sheng_display_standby_wait_awake())
                    return reject(kIOReturnNotReady);
                noteScanTaken(request,directSlots[slot].memory);
                native_legacy_swap_stage(1);
                flip(directSlots[slot].iova,uint32_t(sourceStride),&directSlots[slot]);directBoot=false;
                confirmLegacyVisible();
                native_legacy_direct[0]=native_legacy_direct[0]+1;countFormat(5);
                if(phase1) {
                    Phase1Write update;
                    obsInc(1);obsSet(8,1);obsInc(26);obsValidatedUs=0;
                    for(unsigned i=0;i<8;++i)
                        if(validated[i]==request){obsValidatedUs=validatedAt[i];break;}
                }
                stat(9);note(4,slot,request);noteFlipDelay(request);
                shadowValid=false;pendingSlot=slot;latchRequest=request;transferred=true;
                latchStart=mach_absolute_time();armLatchTimer(true);
                if(gopDirectPipeline)tryStageNext();
                return;
            }
        }
        if(snapshotPin.deferFallbackKickIfActive())return;
        if(!ml && gPanelBlanked && &sheng_display_standby_notify)sheng_display_standby_notify(false);
        if(&sheng_display_standby_wait_awake && !sheng_display_standby_wait_awake())
            return reject(kIOReturnNotReady);
        stat(7);note(7,-1,request);
        if(nativeFull && !gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {
            directToBoot();
            noteScanTaken(request,&scanBlank);
            // The GPU writes the scanout memory behind the CPU's back: the differential copy's picture of it is stale from now on.
            native_legacy_swap_stage(1);countFormat(half?7:6);
            obsPath(half?3:2);
            shadowValid=false;gpuRequest=request;gpuTraceRequest=traceId(request);gpuLength=length;transferred=true;
            // The compositor renders the next frame only after this swap retires, so retiring at the end of the copy serialized render and
            // copy (int-243: about 4.4 ms render then about 3 ms copy per frame). Retire now: the presenter holds its own reference to this
            // frame's memory, the previous frame's copy has finished (transferred held this one back), and the next swap still waits for
            // the copy because transferred stays set until finishGpuSwap.
            unsigned early=1;PE_parse_boot_argn("early-retire",&early,sizeof(early));
            if(early==1 && retireSwap(request,true,0)) {
                gpuRetired=true;native_legacy_early_retires=native_legacy_early_retires+1;
            }
            return;
        }
        // Surfaces may be write-combined (iPadOS 27 display surfaces are): reading them uncached costs seconds per frame. Read through
        // a cacheable view, after cleaning and invalidating it so lines from the previous frame are not reused.
        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {
            OSSafeReleaseNULL(source);return reject(kIOReturnNoMemory);
        }
        auto failedCopy=[&](IOReturn status) {
            OSSafeReleaseNULL(source);
            reject(status);
        };
        auto copied=[&]() {
            OSSafeReleaseNULL(source);
            directToBoot();
            noteScanTaken(request,&scanBlank);
            transferred=true;
            __atomic_fetch_add(&native_legacy_visible_frames,1u,__ATOMIC_RELEASE);
            confirmLegacyVisible();
            native_legacy_direct[7]=native_legacy_direct[7]+1;
            native_legacy_transfer_observed(kIOReturnSuccess,request,length);
            finishTransfer(request,false,mach_absolute_time());
        };
        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);
        if(!nativeFull) {
            if(!native_legacy_prepare_scanout())return failedCopy(kIOReturnNotReady);
            uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
            const int blitted=native_legacy_blit_scaled(
                reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),video.v_rowBytes,width,height,
                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,
                srcRect,dstRect,half?1:0,half?halfTable():nullptr,0xff000000U);
            if(!blitted)return failedCopy(kIOReturnBadArgument);
            __asm__ volatile("dsb sy" ::: "memory");
            {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,length);}
            shadowValid=false;countFormat(half?9:8);obsPath(half?5:4);
            return copied();
        }
        if(half) {
            if(!native_legacy_prepare_scanout())return failedCopy(kIOReturnNotReady);
            uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
            if(!convertHalfRows(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,
                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height)) {
                return failedCopy(kIOReturnBadArgument);
            }
            __asm__ volatile("dsb sy" ::: "memory");
            {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,length);}
            shadowValid=false;countFormat(9);
            obsPath(5);
            return copied();
        }
        if(!native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
            bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
            source->getLength(),sourceStride,width,height)) {
            return failedCopy(kIOReturnBadArgument);
        }
        if(!native_legacy_prepare_scanout()) {
            return failedCopy(kIOReturnNotReady);
        }
        uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
        uint64_t stored=UINT64_MAX;
        {
            // Store only what changed since the previous frame (the scanout memory is slow device memory).
            uint64_t need=(uint64_t)width*height*4;
            // Differential copy is opt-in (fb-diff=1): on hardware it reads the whole source every frame and was not faster
            // than the plain copy (143-285 ms per swap either way), and the first boots with it were followed by an unresponsive
            // lock screen that disappeared with the plain copy (int-005).
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!diffOff && !shadow && need<=(64ull<<20)){shadow=IOMallocAligned((vm_size_t)need,16384);if(shadow){shadowBytes=need;shadowValid=false;}}
            if(!diffOff && shadow && shadowBytes>=need)
                stored=native_legacy_copy_diff(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                    source->getLength(),sourceStride,width,height,shadow,shadowValid);
            if(stored!=UINT64_MAX)shadowValid=true;
        }
        if(stored==UINT64_MAX) {
            shadowValid=false;
            if(!native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(),sourceStride,width,height)) {
                return failedCopy(kIOReturnBadArgument);
            }
            stored=length;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}
        countFormat(8);obsPath(4);
        copied();
    }
    void confirmLegacyVisible() {
        if(ml || !gPanelBlanked)return;
        gPanelBlanked=false;
        __atomic_store_n(&native_legacy_panel_off,0u,__ATOMIC_RELEASE);
        native_legacy_panel_confirmed(true);
    }
    // The GPU client reported its copy (status 0) or lost it. Success retires the swap like a finished copy; anything else uses the CPU copy.
    void finishGpuSwap(int status) {
        const OriginalLegacySwapRequest *request=gpuRequest;
        if(!request)return;
        gpuRequest=nullptr;
        // "copied" counts completed transfers. A rejected direct present,
        // an accepted GPU offer, or returning a dropped frame is not a copy.
        if(status==0) {
            native_legacy_direct[7]=native_legacy_direct[7]+1;
            __atomic_fetch_add(&native_legacy_visible_frames,1u,__ATOMIC_RELEASE);
            confirmLegacyVisible();
        }
        if(gpuRetired) {
            // The swap retired when the client took it; its copy ending only releases the next frame. A failed copy loses this frame
            // (the next one takes the CPU copy).
            gpuRetired=false;
            if(status==0)native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            else {native_legacy_early_failures=native_legacy_early_failures+1;native_legacy_gpu_fallback_observed(status);gpuBypass=true;}
            transferred=false;kickSwapQueue();return;
        }
        if(status==0) {
            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            finishTransfer(request,true,mach_absolute_time());return;
        }
        native_legacy_gpu_fallback_observed(status);
        transferred=false;gpuBypass=true;kickSwapQueue();
    }
    // Hands the pending head to the unchanged family's completion. Leaves transferred alone: the callers decide when the next frame may go.
    uint64_t pendingSwapTime;    // no initializer: IOKit objects are zero-allocated
    uint64_t pendingSwapAbsTime; // mach_absolute_time for relbufinfo_notify_dispatch
    bool retirementEnabled(bool force) const {
        if(force)return true;
        unsigned retire=0,cpuPresent=1;
        PE_parse_boot_argn("offline-legacy-retire",&retire,sizeof(retire));
        PE_parse_boot_argn("offline-legacy-cpu-present",&cpuPresent,sizeof(cpuPresent));
        return retire==1 || cpuPresent==1;
    }
    bool retireSwap(const OriginalLegacySwapRequest *request,bool force,uint64_t confirmedTime=0) {
        if(!retirementEnabled(force))return false;
        if(!activateOnlyPendingSwap(request))return false;
        // Cursor notifications have a timestamp and early GPU handoff has
        // a scan sequence. Neither represents a dropped multi-layer offer.
        if(ml && !confirmedTime && !seqOf(request) && mlRebaseAfterDrop()) {
            native_legacy_panel_confirmed(false);
            if(&sheng_display_standby_notify)sheng_display_standby_notify(true);
        }
        scanReturnRetired(request);
        stat(11);note(6,-1,request);
        removeValidated(request);
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        // Verified against macOS 26C5035r IOMobileFramebuffer.framework: _iomfb_SwapSetTimestamps converts
        // Requested_presentation abs->cont via _kern_ingest_timestamp (0x1b5edca10), and _FrameInfoNotifyFunc
        // (0x1b5ee0b28) -> _adjust_ni_timestamp (0x1b5edfedc) -> _kern_egest_timestamp (0x1b5edca54) converts
        // Presentation_time & Requested_presentation cont->abs (matching SwitchFrameInfo.h:10-13).
        const uint64_t nowAbs=mach_absolute_time();
        pendingSwapAbsTime=confirmedTime?confirmedTime:nowAbs;
        if(confirmedTime) {
            const uint64_t nowCont=mach_continuous_time();
            pendingSwapTime=native_timed_present::continuousTime(confirmedTime,nowAbs,nowCont);
        } else {
            pendingSwapTime=0;
        }
#else
        pendingSwapTime=confirmedTime;
#endif
        IOMobileFramebufferLegacy::completeCurrentSwap();
        pendingSwapTime=0;
        pendingSwapAbsTime=0;
        if(ml && validatedCount()>8u)mlPruneStaleValidated();
        native_legacy_retirement_observed(this);
        return true;
    }
    // Separately gated retirement after a real scanout store, shared by copied and blank frames.
    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false,uint64_t confirmedTime=0) {
        // Only after the real copy and store barrier: select the actual pending head and let the unchanged family release it and wake
        // waiters. This reports memory scanout completion, not a panel vblank or hardware fence.
        if(!retireSwap(request,force,confirmedTime)) {
            if(!retirementEnabled(force))return;
            removeValidated(request);
            transferred=false;
            timedKickDeferred=false;
            const OriginalLegacySwapRequest *head=pendingSwapRequest();
            if(head && head!=request)kickSwapQueue();
            return;
        }
        // The unchanged family has retired this generation and released its current reference. Permit the next independently validated
        // single pending frame. Keep the latch set while completion can reenter this method, and whenever retirement remains disabled.
        transferred=false;
        kickSwapQueue();
    }
#if defined(NATIVE_LEGACY_CANCEL_SWAPS) && NATIVE_LEGACY_CANCEL_SWAPS
    // swap_wait_gated gives up on a swap that has not completed in 5 s ("CommandWake didn't happen even after 5 seconds ... cancelling
    // swaps") and calls this first, then cancels its own queue. Forget the swaps this class tracks: a GPU copy that ends later finds no
    // request (finishGpuSwap), a request the family cancelled is no longer its queue's head, so nothing completes twice and the next
    // frame is not held behind the cancelled one. The family only logs the result; the slot used to be a guard that panicked.
    bool cancelSwapsAfterTimeout() override {
        native_legacy_swap_timeouts=native_legacy_swap_timeouts+1;
        disarmFenceWatch();
        if(fenceTimer)fenceTimer->cancelTimeout();
        if(latchTimer)latchTimer->cancelTimeout();
        if(latchRequest && phase1){Phase1Write update;obsInc(4);}
        // Validation can start a wake before a producer fence completes.
        // Undo it only if the last confirmed black is still authoritative.
        // An armed or previously cancelled page can still become visible.
        bool cancelWake=false;
        if(ml && !latchRequest && pendingSwapRequest()) {
            const IOInterruptState st=mlLock();
            if(ml->confirmedBlack && !ml->retiring && !ml->cancelledMask) {
                for(const auto &p:ml->plans) {
                    if(p.valid && (!p.blank || (p.background & 0x00ffffffu)) && mlIsQueuedSwap(p.request)) {
                        cancelWake=true;
                        gPanelBlanked=true;
                        __atomic_store_n(&native_legacy_panel_off,1u,__ATOMIC_RELEASE);
                        break;
                    }
                }
            }
            mlUnlock(st);
        }
        latchRequest=nullptr;pendingSlot=-1;pendingE1={};
        vsyncPllAnchor=0;latchCoarseWake=false;periodEst.reset();measuredPeriod=0;lastConfirmedLatchAbs=0;
        clearStaged();
        for(auto &tk:takenSwaps)tk={};
        // takeSeq never repeats. Forget the cancelled requests but keep the
        // last confirmed multi-layer page for the next hand-back check.
        if(!ml)scanReturn.reset();
        snapshotPin.cancelPendingWork();
        fenceFor=nullptr;fenceTarget=0;fenceTarget1=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;traceGpuComplete=false;
        hasBackendLayout=false;
        resetMultiLayerOnCancel();
        if(cancelWake) {
            native_legacy_panel_confirmed(false);
            if(&sheng_display_standby_notify)sheng_display_standby_notify(true);
        }
        for(unsigned i=0;i<8;++i){validated[i]=nullptr;validatedAt[i]=0;validatedAtMach[i]=0;traceRequestIds[i]=0;}
        gpuRequest=nullptr;gpuRetired=false;transferred=false;pendingSwapTime=0;timedKickDeferred=false;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        // macOS names this slot are_timings_enabled: disp_has_no_clients_gated reprograms the display with a dummy swap when it is
        // true. The virtual-machine display answers false, as a display with no timing generator does.
        return false;
#else
        return true;
#endif
    }
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    // macOS: the family calls this slot (notify_swap_done_gated) as the current swap completes. Its swap info goes to the clients
    // that asked for it (swap_info_notify_dispatch_gated, which calls doSwapInfoNotify per request) unless notifications are held,
    // then the held ones go first. Layout and words as the virtual-machine display fills them: swap ID, then the family's swap time,
    // 0, and the swap's two completion words.
    struct SwapInfo {uint32_t swapID,pad;uint64_t words[5];};
    static_assert(sizeof(SwapInfo)==48,"IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing=6;
    SwapInfo swapInfo[kSwapInfoRing];   // no initializers: IOKit objects are allocated zeroed (see validatedAt)
    unsigned swapInfoRead,swapInfoWrite;
    static bool legacySwapTimeEnabled() {
        static int cached=-1;
        if(cached<0) {
            static const char kArg[] __attribute__((section("__DATA_CONST,__const")))="legacy-swap-time";
            unsigned v=1;PE_parse_boot_argn(kArg,&v,sizeof v);
            cached=(v!=0)?1:0;
        }
        return cached!=0;
    }
    static bool legacyRelbufInfoEnabled() {
        static int cached=-1;
        if(cached<0) {
            static const char kArg[] __attribute__((section("__DATA_CONST,__const")))="legacy-relbuf-info";
            unsigned v=1;PE_parse_boot_argn(kArg,&v,sizeof v);
            cached=(v!=0)?1:0;
        }
        return cached!=0;
    }
    IOReturn collectCompletionReports(uint32_t swapID,void *,uint32_t *,uint32_t) override {
        auto self=reinterpret_cast<unsigned char *>(this);
        const unsigned char *swap=nullptr;memcpy(&swap,self+kLegacyCurrentSwap,sizeof(swap));
        uint32_t dropped=0;
        if(swap)memcpy(&dropped,swap+kRequestDropReasons,4);
        if(!swap || dropped)return kIOReturnUnsupported;
        if(swapID && legacyRelbufInfoEnabled()) {
            const uint64_t absTs=pendingSwapAbsTime?pendingSwapAbsTime:mach_absolute_time();
            (void)native_legacy_relbuf_notify(this,swapID,absTs,absTs);
        }
        SwapInfo &info=swapInfo[swapInfoWrite];
        info={};info.swapID=swapID;
        if(legacySwapTimeEnabled()) info.words[0]=pendingSwapTime;
        else memcpy(&info.words[0],self+kLegacySwapInfoTime,8);
        native_legacy_c2_stats[3]=native_legacy_c2_stats[3]+1;
        if(info.words[0])native_legacy_c2_stats[4]=native_legacy_c2_stats[4]+1;
        memcpy(&info.words[2],swap+kRequestSwapInfoA,8);
        uint32_t second=0;memcpy(&second,swap+kRequestSwapInfoB,4);info.words[3]=second;
        uint16_t held=0;memcpy(&held,self+kLegacySwapInfoHeld,2);
        if(held){
            const unsigned next=(swapInfoWrite+1)%kSwapInfoRing;
            if(next==swapInfoRead)swapInfoRead=(swapInfoRead+1)%kSwapInfoRing;
            swapInfoWrite=next;
            return kIOReturnSuccess;
        }
        for(;swapInfoRead!=swapInfoWrite;swapInfoRead=(swapInfoRead+1)%kSwapInfoRing)native_legacy_swap_info_dispatch(this,&swapInfo[swapInfoRead]);
        native_legacy_swap_info_dispatch(this,&info);
        return kIOReturnSuccess;
    }
    // The client's async result: the mask, the swap ID and each word the mask asks for (word 1 is the time since its previous
    // notification), as 64-bit values or, with mask bit 31, 32-bit halves; at most 12 values.
    IOReturn doSwapInfoNotify(void *request,const void *blob) override {
        auto r=static_cast<unsigned char *>(request);
        auto info=static_cast<const SwapInfo *>(blob);
        uint32_t mask=0;memcpy(&mask,r+kNotifyMask,4);
        uint64_t last=0;memcpy(&last,r+kNotifyLastTime,8);
        io_user_reference_t args[12]={mask,info->swapID};
        unsigned count=2;
        for(unsigned word=0;word<5;++word) {
            if(!(mask>>word&1))continue;
            const uint64_t value=word==1?((last && info->words[0]>=last)?(info->words[0]-last):0):info->words[word];
            const unsigned need=mask>>31?2:1;
            if(count+need>12){IOLog("IOMFB Packer put: ran out of space\n");continue;}
            if(need==2){args[count++]=uint32_t(value);args[count++]=value>>32;}
            else args[count++]=value;
        }
        native_legacy_c2_stats[5]=native_legacy_c2_stats[5]+1;
        if(info->words[0]){native_legacy_c2_stats[7]=native_legacy_c2_stats[7]+1;memcpy(r+kNotifyLastTime,&info->words[0],8);}
        const IOReturn sendErr=nativeSendAsyncResult(reinterpret_cast<io_user_reference_t *>(r+kNotifyAsyncReference),kIOReturnSuccess,args,count,
                                                     kIOUserNotifyOptionCanDrop);
        if(sendErr)native_legacy_c2_stats[6]=(uint32_t)sendErr;
        return sendErr;
    }
    // Swap info notifications (type 3) keep their word mask in the request; the display has no other notification type.
    IOReturn setNotifyTagMaskGated(uint32_t type,void *request,uint32_t mask) override {
        native_legacy_c2_stats[1]=native_legacy_c2_stats[1]+1;
        native_legacy_c2_stats[2]=((uint64_t)type<<32)|mask;
        if(type!=3)return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request)+kNotifyMask,&mask,4);return kIOReturnSuccess;
    }
    // Classic OSAsyncReference64 is the only type-3 transport NativeLegacyDisplay implements;
    // base IOMobileFramebufferLegacy::finfo_support_io_shared_queue (slot 461) returns true and
    // skips setAsyncReference64(), which leaves kNotifyAsyncReference zeroed.
    bool finfoSupportIOSharedQueue() override {return false;}
    static bool legacyFrameInfoEnabled() {
        static int cached=-1;
        if(cached<0) {
            static const char kArg[] __attribute__((section("__DATA_CONST,__const")))="legacy-frame-info";
            unsigned v=1;PE_parse_boot_argn(kArg,&v,sizeof v);
            cached=(v!=0)?1:0;
        }
        return cached!=0;
    }
    // No factory calibration or CRC on a GOP scanout; reset type-3 notify mask & last_time on unsubscribe
    // so re-subscription starts with delta == 0 and no stale mask persists.
    IOReturn factoryPortal(void *,task_t) override {return kIOReturnUnsupported;}
    IOReturn executeFactoryConfigurations() override {return kIOReturnUnsupported;}
    IOReturn setFrameInfoNotificationState(void *request,bool enable) override {
        if(!enable && request) {
            auto r=static_cast<unsigned char *>(request);
            uint32_t zeroMask=0;uint64_t zeroTime=0;
            memcpy(r+kNotifyMask,&zeroMask,4);
            memcpy(r+kNotifyLastTime,&zeroTime,8);
        }
        return kIOReturnSuccess;
    }
    IOReturn notifyCrcReady(uint32_t) override {return kIOReturnSuccess;}
#else
    IOReturn collectCompletionReports(uint32_t,void *,uint32_t *count,uint32_t) override {
        // The original completion helper passes null optional outputs and
        // ignores this IOReturn. GOP exposes no hardware completion telemetry.
        if(count)*count=0;
        return kIOReturnUnsupported;
    }
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    bool consoleReleased=false;
    // The OS's compositor now owns the panel: the kernel console stops drawing into the framebuffer and stays on the serial
    // console, as IOFramebuffer does when the window server takes a Mac's display over. With vc-text=1 (text console on the
    // boot framebuffer), console lines kept landing over the compositor's frames (macOS run35).
    // The kernel's progress meter goes first. macOS starts it when the kernel takes the screen at boot, and its timer draws the
    // next piece of the bar (low on the screen, up to the middle) into the boot framebuffer every 125 ms for about 24 minutes;
    // pausing the console stops neither (vc_progressmeter_task looks at the meter only). A display that went to sleep in that
    // time, which blanks the boot framebuffer and shows it, got a white mark that grew at the bottom centre (kern.progressmeterenable
    // still read 3 an hour and a half after boot). Stopped before the pause, the kernel also cancels the timer.
    void handOffConsole() {
        if(consoleReleased)return;
        consoleReleased=true;
        vc_progress_set(FALSE,0);
        PE_initialize_console(nullptr,kPEDisableScreen);
    }
#endif
    bool validateSwapMultiLayer(const OriginalLegacySwapRequest *request) {
        auto bytes=reinterpret_cast<const unsigned char *>(request);
        auto word=[&](unsigned offset){uint32_t value=0;memcpy(&value,bytes+offset,4);return value;};
        OSObject *firstSurface=nullptr;unsigned reason=1;bool accepted=false;
        ValidatedPlan plan={};
        unsigned enabled=1;PE_parse_boot_argn("offline-legacy-validate",&enabled,sizeof(enabled));
        if(enabled==1 && logicalPM && primary && bootMapping && request && ml) {
            reason=2;
            OSObject *surfaces[4]={};memcpy(surfaces,bytes+kRequestSurfaces,sizeof(surfaces));
            firstSurface=surfaces[0];
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            const uint32_t updated=word(kRequestMasks);
            const uint32_t completed=word(kRequestMasks+4);
            const uint32_t background=word(kRequestMasks+8);
            if(native_legacy_multi_layer_state(updated,completed,background)) {
                reason=3;
                bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
                if(width && height && options && word(kRequestDims)==width && word(kRequestDims+4)==height) {
                    plan.backgroundUpdated=(updated & 0x80000000u)!=0;
                    plan.background=background;
                    bool layersOk=true;
                    for(unsigned l=0;l<native_dpu::kMaxLayers && layersOk;++l) {
                        const bool upd=((updated>>l)&1u)!=0u;
                        if(l>=ml->maxLayers) {
                            if(upd && surfaces[l]){reason=2;layersOk=false;break;}
                            plan.layers[l].active=false;
                            continue;
                        }
                        if(!upd)continue;
                        plan.layers[l].updated=true;
                        OSObject *surf=surfaces[l];
                        if(!surf) {
                            // Disabled layer is detected strictly by surfaces[l] == nullptr (not completed mask).
                            plan.layers[l].active=false;
                            continue;
                        }
                        if(!firstSurface)firstSurface=surf;
                        if(!surf->metaCast("IOSurface")){reason=2;layersOk=false;break;}
                        uint32_t srect[4]={},drect[4]={};
                        memcpy(srect,bytes+kRequestRect0+l*16u,sizeof(srect));
                        memcpy(drect,bytes+kRequestRect1+l*16u,sizeof(drect));
                        if(!native_legacy_rect_in_bounds(srect,16384,16384) ||
                           !native_legacy_rect_in_bounds(drect,width,height) ||
                           drect[2]>srect[2]*4u || srect[2]>drect[2]*4u ||
                           drect[3]>srect[3]*4u || srect[3]>drect[3]*4u) {
                            reason=3;layersOk=false;break;
                        }
                        const native_dpu::Geometry geom={srect[0],srect[1],srect[2],srect[3],drect[0],drect[1],drect[2],drect[3]};
                        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surf);
                        const uint64_t surfW=native_legacy_surface_width(surf),surfH=native_legacy_surface_height(surf);
                        const uint32_t format=native_legacy_surface_format(surf),planes=native_legacy_surface_planes(surf);
                        const uint64_t stride=nativeSurfaceStride(surf),alloc=native_legacy_surface_allocation(surf);
                        if(!native_legacy_rect_in_bounds(srect,surfW,surfH) || !memory || !memory->metaCast("IOMemoryDescriptor")) {
                            reason=4;layersOk=false;
                            native_legacy_surface_rejected(surfW,surfH,format,planes,stride,alloc,memory?memory->getLength():0);
                            break;
                        }
                        if(native_dpu::isVideoFormat(format)) {
                            native_dpu::VideoInfo vid={};
                            if(!ml->yuvEnabled || !nativeReadSurfaceVideo(surf,format,geom,vid)) {
                                reason=4;layersOk=false;
                                countFormat(3);native_legacy_formats[4]=format;
                                native_legacy_surface_rejected(surfW,surfH,format,planes,stride,alloc,memory->getLength());
                                break;
                            }
                            plan.layers[l].active=true;
                            plan.layers[l].surface=surf;
                            plan.layers[l].format=format;
                            plan.layers[l].planes=planes;
                            plan.layers[l].transfer=vid.transfer;
                            plan.layers[l].stride=vid.yPitch;
                            plan.layers[l].geom=geom;
                            plan.layers[l].video=vid;
                            plan.layers[l].scaled=geom.scaled();
                        } else {
                            const bool fmtOk=nativeDirectRgbFormat(format,planes,ml->tenBitEnabled,ml->fp16Enabled);
                            const uint32_t bpp=nativeHalf(format,planes)?8u:4u;
                            if(!fmtOk || stride>0xffffu || (stride&3u) ||
                               stride*(uint64_t(srect[1])+srect[3])>UINT32_MAX ||
                               memory->getLength()>uint64_t(native_dpu::kMaxSlotPages)*4096ull ||
                               !native_legacy_surface_bounds_bpp(srect[0]+srect[2],srect[1]+srect[3],bpp,stride,alloc,memory->getLength())) {
                                reason=4;layersOk=false;
                                if(!fmtOk){countFormat(3);native_legacy_formats[4]=format;}
                                native_legacy_surface_rejected(surfW,surfH,format,planes,stride,alloc,memory->getLength());
                                break;
                            }
                            plan.layers[l].active=true;
                            plan.layers[l].surface=surf;
                            plan.layers[l].format=format;
                            plan.layers[l].planes=planes;
                            plan.layers[l].transfer=nativeReadSurfaceTransfer(surf,format,
                                nativeHalf(format,planes)?halfOfferFormat():NGP_BGRX8888);
                            plan.layers[l].stride=uint32_t(stride);
                            plan.layers[l].geom=geom;
                            plan.layers[l].video={};
                            plan.layers[l].scaled=geom.scaled();
                            if(l==0)countFormat(nativeHalf(format,planes)?2:format==0x26424741?1:0);
                        }
                    }
                    if(layersOk) {
                        const IOInterruptState st=mlLock();
                        mlResolvePlan(plan,ml->valLayerState,ml->valBackground);
                        mlUnlock(st);
                        if(plan.blank) {
                            // The backlight observer treats reason 5 as power
                            // off. A non-black solid fill is a visible swap.
                            if(updated & 0x8000000fu){reason=(plan.background & 0x00ffffffu)?0u:5u;accepted=true;}
                            else reason=2;
                        } else {
                            bool routeOk=true;
                            if(const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE)) {
                                if(backendActive && ops->canScanout) {
                                    native_dpu::LayerDesc dry[native_dpu::kMaxLayers]={};
                                    for(unsigned l=0;l<native_dpu::kMaxLayers;++l) {
                                        if(!plan.layers[l].active)continue;
                                        dry[l].active=true;
                                        dry[l].format=plan.layers[l].format;
                                        dry[l].transfer=plan.layers[l].transfer;
                                        dry[l].stride=plan.layers[l].stride;
                                        dry[l].iova=0x10000000u+l*0x01000000u;
                                        dry[l].geom=plan.layers[l].geom;
                                        dry[l].video=plan.layers[l].video;
                                        dry[l].mrEligible=!plan.layers[l].video.enabled() && !plan.layers[l].geom.scaled() &&
                                                          plan.layers[l].format!=native_dpu::kFmtRgba16f &&
                                                          plan.layers[l].transfer==0u;
                                    }
                                    routeOk=ops->canScanout(ops->context,dry,native_dpu::kMaxLayers);
                                }
                            }
                            if(routeOk){reason=0;accepted=true;}
                            else reason=3;
                        }
                    }
                }
            }
        }
        bool wake=false;
        if(accepted && !mlStoreValidatedPlan(request,plan,wake)) {
            native_legacy_swap_validation_observed(false,3,request,firstSurface);
            return false;
        }
        if(accepted) {
            reason=plan.blank && !(plan.background & 0x00ffffffu)?5u:0u;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
            handOffConsole();
#endif
            if(wake && &sheng_display_standby_notify)sheng_display_standby_notify(false);
            stat(0);note(1,-1,request);
            const unsigned depth=validatedCount();if(depth>native_legacy_swapstat[15])native_legacy_swapstat[15]=depth;
        } else {
            removeValidated(request);
        }
        native_legacy_swap_validation_observed(accepted,reason,request,firstSurface);
        return accepted;
    }
    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        if(ml)return validateSwapMultiLayer(request);
        // Qualified original request fields are packed; use memcpy for each
        // access. Accept one untransformed, nonplanar BGRA/'&BGA'/'RGhA' surface
        // with real original backing memory covering srcRect and dstRect inside
        // the display dimensions. Native 1:1 full-frame swaps take DPU direct
        // scanout; scaled/letterboxed swaps (e.g., AirPlay mirror Mode 37) use
        // the CPU scaled blit onto bootMapping.
        auto bytes=reinterpret_cast<const unsigned char *>(request);
        auto word=[&](unsigned offset){uint32_t value=0;memcpy(&value,bytes+offset,4);return value;};
        OSObject *surface=nullptr;unsigned reason=1;bool accepted=false;
        unsigned enabled=1;PE_parse_boot_argn("offline-legacy-validate",&enabled,sizeof(enabled));
        if(enabled==1 && logicalPM && primary && bootMapping && request) {
            reason=2;OSObject *surfaces[4]={};memcpy(surfaces,bytes+kRequestSurfaces,sizeof(surfaces));surface=surfaces[0];
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            if(surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3] &&
               native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=3;
                uint32_t srcRect[4]={},dstRect[4]={};
                memcpy(srcRect,bytes+kRequestRect0,sizeof(srcRect));
                memcpy(dstRect,bytes+kRequestRect1,sizeof(dstRect));
                bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
                if(width && height &&
                   native_legacy_rect_in_bounds(srcRect,16384,16384) &&
                   native_legacy_rect_in_bounds(dstRect,width,height) &&
                   options && word(kRequestDims)==width && word(kRequestDims+4)==height) {
                    reason=4;
                    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
                    const uint64_t surfW=native_legacy_surface_width(surface),surfH=native_legacy_surface_height(surface);
                    const uint32_t format=native_legacy_surface_format(surface),planes=native_legacy_surface_planes(surface);
                    const uint32_t bpp=nativeHalf(format,planes)?8u:4u;
                    if(native_legacy_rect_in_bounds(srcRect,surfW,surfH) &&
                       nativeScanoutFormat(format,planes) &&
                       memory && memory->metaCast("IOMemoryDescriptor") &&
                       native_legacy_surface_bounds_bpp(srcRect[0]+srcRect[2],srcRect[1]+srcRect[3],bpp,
                           nativeSurfaceStride(surface,true),
                           native_legacy_surface_allocation(surface),memory->getLength())) {
                        reason=0;accepted=true;
                        countFormat(nativeHalf(format,planes)?2:format==0x26424741?1:0);
                    } else {
                        if(!nativeScanoutFormat(format,planes)) {countFormat(3);native_legacy_formats[4]=format;}
                        native_legacy_surface_rejected(surfW,surfH,format,planes,native_legacy_surface_stride(surface),
                            native_legacy_surface_allocation(surface),memory?memory->getLength():0);
                    }
                }
            }
        }
        if(!accepted && reason==2 && !surface && enabled==1) {
            // No surface in any slot and every updated layer disabled over black: present a blank screen.
            OSObject *none[4]={};memcpy(none,bytes+kRequestSurfaces,sizeof(none));
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
            if(!none[0] && !none[1] && !none[2] && !none[3] && width && height && options &&
               word(kRequestDims)==width && word(kRequestDims+4)==height && native_legacy_blank_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=5;accepted=true;
            }
        }
        if(accepted){
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
            handOffConsole();
#endif
            addValidated(request);stat(0);note(1,-1,request);const unsigned depth=validatedCount();if(depth>native_legacy_swapstat[15])native_legacy_swapstat[15]=depth;}
        else removeValidated(request);
        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;
    }
    // The original slot-188 caller passes a uint32_t output and consumes an
    // IOReturn. Its implementation assumes an AppleARMIODevice provider.
    // Query our actual generic provider instead; GOP supplies no dot pitch.
    IOReturn getDotPitch(uint32_t *pitch) override {
        if(!pitch)return kIOReturnBadArgument;
        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;
        OSObject *property=provider->getProperty("dot-pitch");
        if(!property)return kIOReturnNotFound;
        OSData *data=OSDynamicCast(OSData,property);
        if(!data || data->getLength()!=sizeof(*pitch))return kIOReturnBadArgument;
        memcpy(pitch,data->getBytesNoCopy(),sizeof(*pitch));return kIOReturnSuccess;
    }
    // Selector 74: advertise the 3 FrameInfo keys that map 1:1 to SwapInfo & doSwapInfoNotify
    // with *mask=0 (*flags=0 -> classic OSAsyncReference64 transport). Gate with legacy-frame-info=0/1.
    IOReturn supportedFrameInfo(uint32_t index,uint32_t *count,char *key,uint32_t *mask) override {
        native_legacy_c2_stats[0]=native_legacy_c2_stats[0]+1;
        if(!count || !key || !mask)return kIOReturnBadArgument;
        *count=0;*mask=0;bzero(key,64);
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        if(!legacyFrameInfoEnabled())return kIOReturnUnsupported;
        static const char kKeys[3][24] __attribute__((section("__DATA_CONST,__const")))={
            "Presentation_time",
            "Presentation_delta",
            "Requested_presentation",
        };
        *count=3;
        if(index>=3)return kIOReturnBadArgument;
        memcpy(key,kKeys[index],sizeof(kKeys[index]));
        return kIOReturnSuccess;
#else
        (void)index;
        return kIOReturnUnsupported;
#endif
    }
    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
    bool startHardware() override {
        unsigned enabled=1;
        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));
        if(enabled!=1)return false;
        PE_Video video={};IOService *provider=getProvider();
        if(!provider || PE_current_console(&video) || !video.v_baseAddr ||
           !video.v_width || !video.v_height || video.v_depth!=32 || video.v_rotate ||
           video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4 ||
           video.v_rowBytes>UINT64_MAX/video.v_height)return false;
        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);
        if(!mapping)return false;
        bool valid=mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr &&
                   mapping->getLength()==video.v_rowBytes*video.v_height;
        if(valid) {
            installBootDimensions((uint32_t)video.v_width,(uint32_t)video.v_height);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==video.v_width && height==video.v_height;
            if(valid) {
                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;mapping=nullptr;primary=video.v_display==1;
                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);
#if defined(NATIVE_LEGACY_DEFAULT_SURFACE) && NATIVE_LEGACY_DEFAULT_SURFACE
                // The family calls its void slot 316 after startHardware. Our backend supplies the client's default surface.
                if(valid)valid=installDefaultSurface(width,height);
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
                if(valid && !publishDisplayAttributes(width,height))IOLog("NativeLegacyDisplay: display attributes not published\n");
                if(valid)publishDisplayContainer(width,height);
                // The panel is always connected: reported plugged in, as Apple's virtual-machine display does in start_hardware. While the
                // state stays unplugged, WindowServer keeps this display disabled and composites a virtual main display (macOS-DroidVM).
                if(valid && legacyRelbufInfoEnabled())setProperty("SupportRelbufInfoCb",1ULL,32);
                if(valid)native_legacy_hotplug_notify(this,1);
#endif
            }
        }
        OSSafeReleaseNULL(mapping);return valid;
    }
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    static bool putNumber(OSDictionary *d,const char *key,uint64_t value,unsigned bits=32) {
        OSNumber *n=OSNumber::withNumber(value,bits);bool ok=n && d->setObject(key,n);OSSafeReleaseNULL(n);return ok;
    }
    static bool putString(OSDictionary *d,const char *key,const char *value) {
        OSString *v=OSString::withCString(value);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    static OSDictionary *point(uint32_t x,uint32_t y) {
        OSDictionary *d=OSDictionary::withCapacity(3);
        if(d && (!putNumber(d,"X",x) || !putNumber(d,"Y",y)))OSSafeReleaseNULL(d);
        return d;
    }
    static bool putPoint(OSDictionary *d,const char *key,uint32_t x,uint32_t y) {
        OSDictionary *v=point(x,y);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    // The display as macOS reads it: one timing element and one color element, the display attributes, the transport and the
    // source and scaling limits, as the virtual-machine display (AppleParavirtDisplay) publishes them for its single mode.
    // What is measured: the active size is the GOP mode this backend scans out, the refresh rate is the rate of its own refresh
    // tick (vsync=, 60 by default). What is derived: the blanking, from the CVT reduced-blanking rule for that size (a GOP display
    // has no timing generator), and the pixel clock from it. The color element is 8-bit RGB SDR with sRGB chromaticities. The
    // physical size comes only from the provider's dot pitch; without one it is left out, as no panel size is known here.
    bool publishDisplayAttributes(uint32_t width,uint32_t height) {
        unsigned hz=120;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=120;
        uint8_t timingData[80]={};
        uint32_t hTotal=width+160,vTotal=height+23;
        auto word=[&](unsigned offset,uint32_t value){memcpy(timingData+offset,&value,4);};
        word(4,hTotal);word(8,width);word(12,32);word(16,80);word(20,48);word(28,1);
        word(36,vTotal);word(40,height);word(44,6);word(48,14);word(52,3);word(56,hz<<16);
        word(68,(uint32_t)((uint64_t)hTotal*vTotal*hz));
        OSObject *timing=native_legacy_ioav_timing(timingData,2,4);
        OSObject *color=native_legacy_ioav_color(2,8,0,0,0,16,false,nullptr,nullptr,nullptr,nullptr);
        OSDictionary *attributes=OSDictionary::withCapacity(16),*product=OSDictionary::withCapacity(8),*chromaticity=OSDictionary::withCapacity(3);
        OSDictionary *white=point(20493,21561),*transport=OSDictionary::withCapacity(2),*source=OSDictionary::withCapacity(5),*scaling=OSDictionary::withCapacity(2);
        OSArray *colors=OSArray::withCapacity(1),*timings=OSArray::withCapacity(1),*timingColors=OSArray::withCapacity(1);
        bool done=false;
        do {
            if(!timing || !color || !attributes || !product || !chromaticity || !white || !transport || !source || !scaling ||
               !colors || !timings || !timingColors)break;
            auto ident=[](OSObject *element,uint64_t id){
                auto base=reinterpret_cast<uint8_t *>(element);uint32_t score=(uint32_t)id;
                memcpy(base+kIOAVElementID,&id,8);memcpy(base+kIOAVElementScore,&score,4);
            };
            ident(color,kDisplayColorID);ident(timing,kDisplayTimingID);
            if(!colors->setObject(color) || !timingColors->setObject(color) || !timings->setObject(timing))break;
            native_legacy_ioav_timing_colors(timing,timingColors);
            if(!putString(product,"ManufacturerID","UNX") || !putNumber(product,"ProductID",0) || !putNumber(product,"SerialNumber",0) ||
               !putString(product,"ProductName","UniXNU Display"))break;
            if(!putPoint(chromaticity,"Red",41943,21627) || !putPoint(chromaticity,"Green",19661,39322) ||
               !putPoint(chromaticity,"Blue",9830,3932) || !putNumber(white,"Gamma",144179))break;
            if(!attributes->setObject("SupportsPQEOTF",kOSBooleanFalse) || !attributes->setObject("ProductAttributes",product) ||
               !attributes->setObject("Chromaticity",chromaticity) || !attributes->setObject("DefaultColorSpaceIsSRGB",kOSBooleanFalse) ||
               !attributes->setObject("DefaultWhitePoint",white) || !attributes->setObject("SupportsStandby",kOSBooleanTrue) ||
               !putNumber(attributes,"ContinuousFrequencySupport",3) ||
               !putNumber(attributes,"NativeFormatHorizontalPixels",width) || !putNumber(attributes,"NativeFormatVerticalPixels",height) ||
               !putNumber(attributes,"PreciseAspectRatio",((uint64_t)width<<16)/height))break;
            uint32_t pitch=0;
            if(getDotPitch(&pitch)==kIOReturnSuccess && pitch) {
                // Dot pitch in dots per inch; image size in centimetres.
                if(!putNumber(attributes,"MaxHorizontalImageSize",(width*254ULL/pitch+50)/100) ||
                   !putNumber(attributes,"MaxVerticalImageSize",(height*254ULL/pitch+50)/100))break;
            }
            if(!putString(transport,"Upstream","Other") || !putString(transport,"Downstream","Other"))break;
            if(!putNumber(source,"MaxSrcBufferWidth",16384) || !putNumber(source,"MaxSrcBufferHeight",16384) ||
               !putNumber(source,"MaxSrcRectWidth",8192) || !putNumber(source,"MaxSrcRectTotal",0) ||
               !putNumber(source,"IOMFBMaxCompressedSizeInBytes",0))break;
            if(!putNumber(scaling,"RGBLayer_MinScaleFraction",4) || !putNumber(scaling,"RGBLayer_MaxScale",4))break;
            done=setProperty("DisplayAttributes",attributes) && setProperty("Transport",transport) && setProperty("ColorElements",colors) &&
                 setProperty("TimingElements",timings) && setProperty("IOMFBMaxSrcPixels",source) && setProperty("IOMFBScalingLimits",scaling);
        } while(false);
        OSSafeReleaseNULL(attributes);OSSafeReleaseNULL(product);OSSafeReleaseNULL(chromaticity);OSSafeReleaseNULL(white);
        OSSafeReleaseNULL(transport);OSSafeReleaseNULL(source);OSSafeReleaseNULL(scaling);OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(timings);OSSafeReleaseNULL(timingColors);OSSafeReleaseNULL(color);OSSafeReleaseNULL(timing);
        return done;
    }
    // The display's container identifier, as macOS ties a touch screen to its display: WindowServer (WSHIDDisplayEventListener) takes
    // a digitizer's kUSBContainerID string as a UUID and finds the display whose CoreDisplay container ID equals it
    // (CGXDisplayDeviceWithContainerID). CoreDisplay reads that ID (IODisplayCreateInfoDictionary, "ContainerID") from the IODisplayEDID of
    // the first IODisplay at or below the display's service: the Container ID data block (tag 0x29, revision 0, 16 bytes) of a
    // DisplayID extension (tag 0x70). So a display object of the original IOGraphicsFamily class, never started or registered (no
    // IOGraphics display behavior), sits below this framebuffer with a 256-byte EDID: a base block describing the scanned-out mode
    // (the same derived timing as the timing element) and that extension. The touch screen (ShengHidInput) publishes the same UUID.
    static void containerID(uint8_t uuid[16]) {
        // FNV-1a of /chosen/unique-chip-id, then of the label; name-based (version 5 bits), RFC 4122 variant. The touch device makes it the
        // same way (NativeHidInput.cpp); without a chip id both use the label alone.
        uint64_t seed=0;
        if(IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane)) {
            OSData *id=OSDynamicCast(OSData,chosen->getProperty("unique-chip-id"));
            if(id && id->getLength()>=sizeof(seed))memcpy(&seed,id->getBytesNoCopy(),sizeof(seed));
            chosen->release();
        }
        static const char label[]="builtin-display-container";
        uint64_t h=0xcbf29ce484222325ull;
        for(unsigned i=0;i<8;++i)h=(h^((seed>>(8*i))&0xff))*0x100000001b3ull;
        for(unsigned half=0;half<2;++half) {
            for(const char *c=label;*c;++c)h=(h^(uint8_t)*c)*0x100000001b3ull;
            h=(h^half)*0x100000001b3ull;
            for(unsigned i=0;i<8;++i)uuid[half*8+i]=(uint8_t)(h>>(8*i));
        }
        uuid[6]=(uint8_t)((uuid[6]&0x0f)|0x50);uuid[8]=(uint8_t)((uuid[8]&0x3f)|0x80);
    }
    void publishDisplayContainer(uint32_t width,uint32_t height) {
        uint8_t edid[256]={};
        static const uint8_t header[8]={0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00};
        memcpy(edid,header,8);
        edid[8]=0x55;edid[9]=0xd8;            // manufacturer "UNX", as the display attributes' ManufacturerID
        edid[10]=0x01;                         // product 1
        edid[17]=2026-1990;edid[18]=1;edid[19]=4;   // EDID 1.4
        edid[20]=0xa0;                         // digital, 8 bits per color
        uint32_t pitch=0;
        uint32_t widthMm=0,heightMm=0;
        if(getDotPitch(&pitch)==kIOReturnSuccess && pitch){widthMm=(uint32_t)(width*254ULL/pitch/10);heightMm=(uint32_t)(height*254ULL/pitch/10);}
        edid[21]=(uint8_t)((widthMm+5)/10>255?255:(widthMm+5)/10);edid[22]=(uint8_t)((heightMm+5)/10>255?255:(heightMm+5)/10);
        edid[23]=120;                          // gamma 2.2
        edid[24]=0x02;                         // RGB 4:4:4; the preferred timing is the native mode
        static const uint8_t srgb[10]={0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,0x0f,0x50,0x54};
        memcpy(edid+25,srgb,10);
        for(unsigned i=38;i<54;++i)edid[i]=0x01;   // no standard timings
        // Detailed timing: the derived reduced-blanking timing of publishDisplayAttributes (blanking 160 x 23, sync 32 x 6, front 48 x 3).
        unsigned hz=120;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=120;
        const uint32_t hBlank=160,vBlank=23,hFront=48,hSync=32,vFront=3,vSync=6;
        uint64_t clock=(uint64_t)(width+hBlank)*(height+vBlank)*hz/10000;if(clock>0xffff)clock=0xffff;
        uint8_t *d=edid+54;
        d[0]=(uint8_t)clock;d[1]=(uint8_t)(clock>>8);
        d[2]=(uint8_t)width;d[3]=(uint8_t)hBlank;d[4]=(uint8_t)(((width>>8)&0xf)<<4|((hBlank>>8)&0xf));
        d[5]=(uint8_t)height;d[6]=(uint8_t)vBlank;d[7]=(uint8_t)(((height>>8)&0xf)<<4|((vBlank>>8)&0xf));
        d[8]=(uint8_t)hFront;d[9]=(uint8_t)hSync;d[10]=(uint8_t)((vFront&0xf)<<4|(vSync&0xf));d[11]=0;
        d[12]=(uint8_t)widthMm;d[13]=(uint8_t)heightMm;d[14]=(uint8_t)(((widthMm>>8)&0xf)<<4|((heightMm>>8)&0xf));
        d[17]=0x1a;                            // digital separate sync, h- v+ (CVT reduced blanking)
        static const uint8_t name[18]={0,0,0,0xfc,0,'U','n','i','X','N','U','\n',' ',' ',' ',' ',' ',' '};
        memcpy(edid+72,name,18);
        for(unsigned at=90;at<126;at+=18)edid[at+3]=0x10;   // dummy descriptors
        edid[126]=1;
        uint8_t *x=edid+128;
        x[0]=0x70;x[1]=0x20;x[2]=19;x[3]=0;x[4]=0;   // DisplayID 2.0 section: 19 bytes of data blocks
        x[5]=0x29;x[6]=0;x[7]=16;containerID(x+8);
        unsigned sum=0;for(unsigned i=1;i<24;++i)sum+=x[i];x[24]=(uint8_t)(0x100-(sum&0xff));
        for(unsigned block=0;block<2;++block) {
            unsigned total=0;for(unsigned i=0;i<127;++i)total+=edid[block*128+i];edid[block*128+127]=(uint8_t)(0x100-(total&0xff));
        }
        // The display's UUID, read by QuartzCore's IOMFB display (IOMobileFramebufferCopyProperty "IOMFBUUID", a string) before it makes
        // one up. WindowServer ties a touch screen to the display whose UUID is the digitizer's "displayUUID" property
        // (WSHIDDisplayEventListener::handle_digitizer_added; macOS run41: "no usable displayUUID property; treating as no digitizer
        // added"), so the framebuffer gives the one the touch device publishes: the container UUID.
        {
            uint8_t u[16];containerID(u);char text[37];
            snprintf(text,sizeof(text),"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],
                     u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
            setProperty("IOMFBUUID",text);
        }
        OSData *data=OSData::withBytes(edid,sizeof(edid));
        if(!data)return;
        setProperty("NativeDisplayEDID",data);   // kept for the worker below, which attaches the display object
        data->release();
        retain();
        thread_t thread=nullptr;
        if(kernel_thread_start(attachDisplayObject,this,&thread)==KERN_SUCCESS)thread_deallocate(thread);
        else release();
    }
    // The IODisplay class is IOGraphicsFamily's, loaded here if nothing has loaded it yet (outside the framebuffer's start).
    static void attachDisplayObject(void *context,wait_result_t) {
        NativeLegacyDisplay *self=static_cast<NativeLegacyDisplay *>(context);
        const OSReturn loaded=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *object=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)?OSMetaClass::allocClassWithName("IODisplay"):nullptr;
        IOService *display=OSDynamicCast(IOService,object);
        OSData *edid=OSDynamicCast(OSData,self->getProperty("NativeDisplayEDID"));
        bool attached=false;
        if(display && edid && display->init()) {
            const uint8_t *bytes=static_cast<const uint8_t *>(edid->getBytesNoCopy());
            display->setProperty("IODisplayEDID",edid);
            display->setProperty("DisplayVendorID",(unsigned long long)(bytes[8]<<8|bytes[9]),32);
            display->setProperty("DisplayProductID",(unsigned long long)(bytes[10]|bytes[11]<<8),32);
            display->setName("NativeDisplay");
            attached=display->attach(self);
        }
        IOLog("NativeLegacyDisplay: display object %s (kext %d)\n",attached?"attached":"not attached",(int)loaded);
        OSSafeReleaseNULL(object);
        self->release();
        thread_terminate(current_thread());
    }
    // Family slots whose IOMobileFramebufferLegacy code answers kIOReturnUnsupported and that macOS's display clients call to bring
    // the display up, implemented as the virtual-machine display does. The mode is the one color and timing element published
    // above; the active size stays the GOP mode the backend scans out.
    // Real Apple Silicon Macs report 0 (no color remap); a non-zero value makes QuartzCore's IOMFBDisplay::copy_surface()
    // disable Metal GPU cloning and require an AppleM2Scaler device, freezing the built-in screen when mirroring.
    uint32_t colorRemapMode=0;
    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {
        if(colorID!=kDisplayColorID || timingID!=kDisplayTimingID)return kIOReturnBadArgument;
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        setProperty("DisplayWidth",width,32);setProperty("DisplayHeight",height,32);setProperty("DPTimingModeId",timingID,32);
        return kIOReturnSuccess;
    }
    IOReturn setDisplayDevice(uint32_t) override {return kIOReturnSuccess;}
    // No gamma or color-matrix hardware: the scanout is the surface as given. By default (legacy-hw-color=1),
    // accept gamma and color-matrix calls with kIOReturnSuccess (as Apple's virtual-machine display does):
    // returning kIOReturnUnsupported causes macOS WindowServer to log "IOMFB was not able to set accessibility
    // matrix." every ~18 ms and spin continuously. Pass legacy-hw-color=0 to answer kIOReturnUnsupported for
    // color-pipeline experiments.
    int8_t hwColorCached=-1;
    bool legacyHwColorEnabled() {
        int8_t cached=__atomic_load_n(&hwColorCached,__ATOMIC_ACQUIRE);
        if(cached<0) {
            static const char kArg[] __attribute__((section("__DATA_CONST,__const")))="legacy-hw-color";
            unsigned v=1;PE_parse_boot_argn(kArg,&v,sizeof v);
            cached=(v!=0)?1:0;
            __atomic_store_n(&hwColorCached,cached,__ATOMIC_RELEASE);
        }
        return cached!=0;
    }
    IOReturn setGammaTable(void *) override {return legacyHwColorEnabled()?kIOReturnSuccess:kIOReturnUnsupported;}
    IOReturn setColorRemapMode(uint32_t mode) override {colorRemapMode=mode;return kIOReturnSuccess;}
    IOReturn getColorRemapMode(uint32_t *mode) override {if(!mode)return kIOReturnBadArgument;*mode=colorRemapMode;return kIOReturnSuccess;}
    IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t) override {return legacyHwColorEnabled()?kIOReturnSuccess:kIOReturnUnsupported;}
#endif
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override { native_legacy_backend_guard(n,this,__builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};
OSDefineMetaClassAndStructors(NativeLegacyDisplay,IOMobileFramebufferLegacy)
extern "C" IOReturn native_legacy_relbuf_notify(void *display,uint32_t swapID,uint64_t time1,uint64_t time2) {
    if(!display || !swapID)return kIOReturnBadArgument;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    const IOReturn rc=native_legacy_relbufinfo_notify_dispatch(display,swapID,time1,time2);
    if(rc==kIOReturnSuccess)__atomic_fetch_add(&native_legacy_relbuf_notified,1ull,__ATOMIC_RELAXED);
    return rc;
#else
    (void)time1;(void)time2;
    return kIOReturnUnsupported;
#endif
}
extern "C" int native_dpu_register_backend(const NativeDpuBackendOps *ops) {
    if(!nativeDpuBackendOpsValid(ops))return -1;
    __atomic_store_n(&gDpuBackendOps,ops,__ATOMIC_RELEASE);
    return 0;
}
extern "C" void native_dpu_unregister_backend(const NativeDpuBackendOps *ops) {
    const NativeDpuBackendOps *expected=ops;
    (void)__atomic_compare_exchange_n(&gDpuBackendOps,&expected,nullptr,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
}
extern "C" const NativeDpuBackendOps *native_dpu_active_backend(void) {
    return __atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
}
extern "C" void native_adreno_scanout_released(void) __attribute__((weak_import));
extern "C" bool native_dpu_scanout_busy(uint64_t surfaceKey) {
    const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
    return (ops && ops->scanoutBusy)?ops->scanoutBusy(ops->context,surfaceKey):false;
}
extern "C" bool native_adreno_scanout_busy(uint64_t surfaceKey) {
    return native_dpu_scanout_busy(surfaceKey);
}
extern "C" void native_dpu_scanout_released(void) {
    const NativeDpuBackendOps *ops=__atomic_load_n(&gDpuBackendOps,__ATOMIC_ACQUIRE);
    if(ops && ops->scanoutReleased)ops->scanoutReleased(ops->context);
    if(&native_adreno_scanout_released)native_adreno_scanout_released();
}
extern "C" void native_legacy_direct_snapshot(void) {
    IOLock *lock=__atomic_load_n(&gSnapshotLock,__ATOMIC_ACQUIRE);
    if(!lock)return;
    IOLockLock(lock);
    if(NativeLegacyDisplay *d=__atomic_load_n(&gDirectDisplay,__ATOMIC_ACQUIRE))d->snapshotLocked();
    IOLockUnlock(lock);
}
IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}
extern "C" void native_legacy_gpu_complete(void *display,int status) {if(display)static_cast<NativeLegacyDisplay *>(display)->gpuComplete(status);}
