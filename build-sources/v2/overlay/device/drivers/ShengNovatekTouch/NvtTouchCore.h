// SPDX-License-Identifier: Apache-2.0
// Finger-touch processing for the NT36532E THP matrix: baseline, delta, peaks, centroid and slot tracking.
// Constants and axis mapping follow xiaomi-sheng-thp (Apache-2.0); see NOTICE.
// Adaptive thresholds, palm and edge rejection, baseline tracking and per-axis One Euro filtering
// follow SharkyWoA/NovatekTouch. Each new contact requires spatial support in its first scan.
#ifndef NVT_TOUCH_CORE_H
#define NVT_TOUCH_CORE_H
#include <stdint.h>
#include <stddef.h>

#define NVT_ROWS 40
#define NVT_COLUMNS 60
#define NVT_NODES (NVT_ROWS*NVT_COLUMNS)
#define NVT_SUPER_RESOLUTION 10
// Steps below 4 * NVT_FUZZ count as the positional noise of a resting or slow finger (jitter_*), in coordinate units (0.1 panel px).
#define NVT_FUZZ 60
// Reported positions are smoothed with an adaptive low-pass filter: its cutoff is NVT_MIN_CUTOFF_MHZ for a resting finger and rises by
// NVT_CUTOFF_PER_SPEED mHz for each coordinate unit per second of the finger's smoothed speed, so a still finger keeps its position
// through the centroid noise and a moving one is followed with a frame or two of lag. The speed itself is smoothed at NVT_SPEED_CUTOFF_MHZ.
#define NVT_FRAME_HZ 120
#define NVT_MIN_CUTOFF_MHZ 1200
#define NVT_CUTOFF_PER_SPEED 4   // mHz per (unit/s), halved per-axis: 2.0
#define NVT_SPEED_CUTOFF_MHZ 4000
// Centroid weights use a percentage of the peak with a minimum floor of NVT_COORDINATE_REDUCE.
#define NVT_CENTROID_FLOOR 10
// Merge nearby maxima of a finger, preserving separate peaks assigned to established fingers.
#define NVT_MERGE_SPAN 2
// Grace for partial dropouts (8.3 ms per scan at 120 Hz). A quiet scan releases immediately.
#define NVT_HOLD_FRAMES 3
#define NVT_SLOTS 12
#define NVT_STARTUP_FRAMES 72
// Output axes (short axis follows rows, long axis follows columns), before any display orientation.
#define NVT_LONG_AXIS_MAX 30480
#define NVT_SHORT_AXIS_MAX 20320

// Official Xiaomi Pad 6S Pro (sheng / n81a) odm/firmware/n81a_nova_thp_config.ini thresholds:
//   threshold1: filter_noise=100, domain_noise=100, mc_peak_thd=220
//   threshold3: touch_down_threshold=300, touch_up_threshold=220
#define NVT_NOISE_THRESHOLD 100
#define NVT_PEAK_THRESHOLD 220
#define NVT_DOWN_THRESHOLD 300
#define NVT_UP_THRESHOLD 220
#define NVT_COORDINATE_REDUCE 60
#define NVT_PALM_MIN_NODES 60

// Official adapt_lgm_thres (n81a_nova_thp_config.ini lines 400-409 & libtouchreport.so):
// Dynamically steps thresholds down across 6 discrete levels ONLY after sustained weak-grounded
// (LGM) single-finger interior strokes, and snaps back up immediately on normal grounded touches.
#define NVT_LGM_INTERVALS 6
#define NVT_LGM_TH_MAX 950
#define NVT_LGM_TH_MIN 500
#define NVT_LGM_PEAK_MIN 150
#define NVT_LGM_DOWN_MIN 180
#define NVT_LGM_UP_MIN 150
#define NVT_LGM_DEGRADE_SCORE_THD 15

// Official edge area anti-mistouch (n81a_nova_thp_config.ini edge section lines 49-52 &
// libtouchreport.so report_point_edge_area_filter): suppresses bezel-grip contacts spanning
// >= 9 border nodes above delta 100 within 67 panel px (670 super-res units) of the screen edge.
#define NVT_EDGE_AREA_PEAK_THD 100
#define NVT_EDGE_AREA_PEAK_NUM_THD 9
#define NVT_EDGE_AREA_AXIS_THD (67 * NVT_SUPER_RESOLUTION)

// Official big_area_param frame-level palm suppression (n81a_nova_thp_config.ini lines 334-356).
#define NVT_PALM_MC_AREA_THD 300
#define NVT_PALM_MC_NEG_AREA_THD (-300)
#define NVT_PALM_AREA_NUM_L1 110
#define NVT_PALM_NEG_AREA_NUM_L1 30
#define NVT_PALM_AREA_NUM_L2 70
#define NVT_PALM_NEG_AREA_NUM_L2 30
#define NVT_PALM_POS_NEG_AREA_SUM 120
#define NVT_PALM_RETAIN_FRAMES 40

// Official base_trace (n81a_nova_thp_config.ini lines 358-366):
// base_trace_frame_interval=83 ms (~10 frames @ 120 Hz), mc_base_trace_rate=12.
#define NVT_REFERENCE_RATE 12
#define NVT_REFERENCE_INTERVAL 10
#define NVT_BASE_ABNORMAL_NEG_THD (-700)

// Limits for sustained reference drift.
// Normal palm/multi-finger frames never reach NVT_HEAL_DELTA across 300 negative or 960 total nodes.
#define NVT_HEAL_DELTA 1000
#define NVT_HEAL_NEGATIVE_NODES 300
#define NVT_HEAL_NODES 960
#define NVT_HEAL_FRAMES 60
enum {NVT_REBUILD_LID, NVT_REBUILD_HEAL, NVT_REBUILD_KINDS};

struct nvt_contact {
    int slot, tracking_id;
    int x, y;        // x along the long axis, y along the short axis, 0 .. max-1
    int peak, area, weight;
};

struct nvt_slot {
    int active, tracking_id, age, x, y;
    int rx, ry;      // the position last reported, after the filter (x, y stay raw: tracking uses them)
    int64_t fx, fy;  // the filtered position, in 1/16 coordinate units (64-bit safe on LLP64/LP64)
    int64_t vx, vy;  // the smoothed speed, coordinate units per second
    int dx, dy;      // the last raw step per frame: tracking looks for the blob where the finger is heading
    int missed;      // consecutive frames without a matching blob (held while <= NVT_HOLD_FRAMES)
    int miss_reason; // why the first of those frames had no match (NVT_MISS_*)
    int edge_suppressed; // sticky report_point_edge_area_filter suppression until contact lifts
};

// Why a tracked finger found no blob: none at all, the nearest beyond the tracking radius, below the up threshold, palm-sized, or already
// taken by another finger.
enum {NVT_MISS_NONE, NVT_MISS_FAR, NVT_MISS_WEAK, NVT_MISS_PALM, NVT_MISS_TAKEN, NVT_MISS_KINDS};

struct nvt_touch_core {
    int16_t reference[NVT_NODES];
    int have_reference;
    unsigned startup_count;
    unsigned quiet_frames;
    // Dynamic LGM adaptive threshold state (official adapt_lgm_thres, level 0..NVT_LGM_INTERVALS-1).
    int lgm_level;
    int lgm_degrade_score;
    int lgm_pending_min_plus1; // 0 = none, otherwise (min_level + 1)
    int lgm_has_updated;
    int lgm_was_touching;
    int lgm_stroke_max_fingers;
    int lgm_stroke_frames;
    int lgm_valid_frames;
    int lgm_stroke_max_peak;
    int cur_peak_thd, cur_down_thd, cur_up_thd;
    // Frame-level palm retain countdown (official big_area_param.palm_retain_time=40).
    int palm_retain;
    uint64_t edge_suppressed_frames, palm_frames;
    int16_t startup[NVT_STARTUP_FRAMES][NVT_NODES];   // collected until the median reference is formed
    // Raw frame-to-frame movement of tracked contacts that moved less than 4 * NVT_FUZZ (a resting or slow finger): frames, summed
    // and largest step per axis, in coordinate units: the noise the filter has to cover. Smoothed: the reported steps of those frames,
    // summed and largest: what is left of that noise.
    uint64_t jitter_frames, jitter_sum;
    int jitter_max;
    uint64_t smoothed_sum;
    int smoothed_max;
    // Maxima folded into a stronger one within NVT_MERGE_SPAN nodes (one finger seen as two peaks).
    uint64_t merges;
    // Most maxima in one frame, frames with more maxima than the table holds (the weakest are dropped), and frames whose quiet nodes
    // moved the reference.
    uint64_t peaks_max, peak_overflows, reference_frames;
    uint64_t rebuilds[NVT_REBUILD_KINDS];   // reference rebuilds: after the lid opened, after an abnormal reference
    unsigned abnormal_frames;               // consecutive poisoned-reference frames so far
    // Fingers that went unseen and came back within NVT_HOLD_FRAMES, fingers lifted per miss reason, and frames by type (2 / 4).
    uint64_t holds_bridged, ends[NVT_MISS_KINDS], frames_by_type[2];
    struct nvt_slot slots[NVT_SLOTS];
    // Scratch for nvt_touch_process: 19 KB, kept here because kernel threads have 16 KiB stacks (a stack probe in the
    // function prologue faulted on hardware when these were locals).
    int delta[NVT_NODES];
    int label[NVT_NODES];
};

void nvt_touch_reset(struct nvt_touch_core *core);
// End an interrupted scan stream. Keep a completed baseline, discard partial warmup.
// The caller publishes the empty contact set before processing more scans.
void nvt_touch_cancel_all(struct nvt_touch_core *core);
// Forget the reference and every finger, keep the counters; the next NVT_STARTUP_FRAMES frames form a new reference.
void nvt_touch_rebuild(struct nvt_touch_core *core, unsigned reason);
// Feed one touch matrix (row-major, 40x60 int16). Returns the number of visible contacts written to out[0..max)
// (-1 while the startup baseline is still being collected). frame_type 2 = baseline frame.
int nvt_touch_process(struct nvt_touch_core *core, const int16_t *matrix, unsigned frame_type,
                      struct nvt_contact *out, int max);
// Edge compensation applied to a raw centroid coordinate.
int nvt_touch_map_edge_axis(int value, int maximum, int low_edge_bias);
// Row/column centre tables (before super resolution).
int nvt_touch_row_center(int row);
int nvt_touch_column_center(int column);
#endif
