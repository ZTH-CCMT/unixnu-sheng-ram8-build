// SPDX-License-Identifier: Apache-2.0
// NT36532E finger tracking. See NvtTouchCore.h and NOTICE.
#include "NvtTouchCore.h"
#include <string.h>

static const int kRowMap[NVT_ROWS] = {
    26, 78, 130, 182, 234, 286, 338, 390, 442, 494,
    546, 598, 650, 702, 754, 806, 856, 906, 956, 1006,
    1056, 1106, 1156, 1206, 1256, 1306, 1356, 1406, 1456, 1506,
    1556, 1606, 1656, 1706, 1756, 1806, 1856, 1906, 1956, 2006,
};
static const int kColumnMap[NVT_COLUMNS] = {
    25, 75, 125, 175, 225, 275, 325, 375, 425, 476,
    528, 580, 632, 684, 736, 788, 840, 892, 944, 996,
    1048, 1099, 1149, 1199, 1249, 1299, 1349, 1399, 1449, 1499,
    1549, 1599, 1649, 1699, 1749, 1799, 1849, 1899, 1949, 2000,
    2052, 2104, 2156, 2208, 2260, 2312, 2364, 2416, 2468, 2520,
    2572, 2623, 2673, 2723, 2773, 2823, 2873, 2923, 2973, 3023,
};
#define AXIS_BASE 2700
#define AXIS_EDGE 600
#define AXIS_GAIN 4350
#define MAX_PEAKS 24
#define TRACK_RADIUS (NVT_SUPER_RESOLUTION*50*4)
// Across an unobserved frame only rejoin within the measured jitter range of
// the predicted position. A nearby new keystroke can be inside TRACK_RADIUS.
#define REJOIN_RADIUS (4*NVT_FUZZ)

int nvt_touch_row_center(int row) {return row>=0 && row<NVT_ROWS ? kRowMap[row] : 0;}
int nvt_touch_column_center(int column) {return column>=0 && column<NVT_COLUMNS ? kColumnMap[column] : 0;}

int nvt_touch_map_edge_axis(int value, int maximum, int low_edge_bias) {
    if (value < AXIS_EDGE) {
        int mapped = AXIS_GAIN * (AXIS_EDGE - value) / AXIS_BASE;
        if (mapped > AXIS_EDGE - 1) mapped = AXIS_EDGE - 1;
        return AXIS_EDGE - mapped - (low_edge_bias ? 1 : 0);
    }
    int edge_start = maximum - AXIS_EDGE;
    if (value > edge_start) {
        int mapped = AXIS_GAIN * (value - edge_start) / AXIS_BASE;
        if (mapped > AXIS_EDGE - 1) mapped = AXIS_EDGE - 1;
        return edge_start + mapped;
    }
    return value;
}

void nvt_touch_reset(struct nvt_touch_core *core) {
    memset(core, 0, sizeof(*core));
    core->cur_peak_thd = NVT_PEAK_THRESHOLD;
    core->cur_down_thd = NVT_DOWN_THRESHOLD;
    core->cur_up_thd   = NVT_UP_THRESHOLD;
}

// Official adapt_lgm_thres tables (odm/firmware/n81a_nova_thp_config.ini + odm/lib64/libtouchreport.so):
//   lgm_intervals=6, th_max=950, th_min=500 -> step = (950-500)/(6-2) = 112 -> {950, 838, 726, 614, 502}
//   peak: 220..150 (step 14), down: 300..180 (step 24), up: 220..150 (step 14)
static const int kLgmTh[NVT_LGM_INTERVALS - 1] = { 950, 838, 726, 614, 502 };
static const int kLgmPeak[NVT_LGM_INTERVALS]   = { 220, 206, 192, 178, 164, 150 };
static const int kLgmDown[NVT_LGM_INTERVALS]   = { 300, 276, 252, 228, 204, 180 };
static const int kLgmUp[NVT_LGM_INTERVALS]     = { 220, 206, 192, 178, 164, 150 };

static void lgm_apply_level(struct nvt_touch_core *core, int lvl) {
    if (lvl < 0) lvl = 0;
    if (lvl >= NVT_LGM_INTERVALS) lvl = NVT_LGM_INTERVALS - 1;
    core->lgm_level    = lvl;
    core->cur_peak_thd = kLgmPeak[lvl];
    core->cur_down_thd = kLgmDown[lvl];
    core->cur_up_thd   = kLgmUp[lvl];
}

static int lgm_level_for_peak(int peak) {
    int lvl = NVT_LGM_INTERVALS - 1;
    while (lvl > 0 && peak >= kLgmTh[lvl - 1]) --lvl;
    return lvl;
}

static void lgm_reset_stroke(struct nvt_touch_core *core) {
    core->lgm_was_touching       = 0;
    core->lgm_stroke_max_fingers = 0;
    core->lgm_stroke_frames      = 0;
    core->lgm_valid_frames       = 0;
    core->lgm_stroke_max_peak    = 0;
}

void nvt_touch_cancel_all(struct nvt_touch_core *core) {
    core->startup_count = 0;
    core->quiet_frames = 0;
    core->abnormal_frames = 0;
    core->palm_retain = 0;
    lgm_reset_stroke(core);
    memset(core->slots, 0, sizeof(core->slots));
}

void nvt_touch_rebuild(struct nvt_touch_core *core, unsigned reason) {
    nvt_touch_cancel_all(core);
    core->have_reference = 0;
    core->lgm_degrade_score = 0;
    core->lgm_pending_min_plus1 = 0;
    core->lgm_has_updated = 0;
    lgm_apply_level(core, 0);
    if (reason < NVT_REBUILD_KINDS) ++core->rebuilds[reason];
}

static int is_in_edge_zone(int x, int y) {
    return x <= NVT_EDGE_AREA_AXIS_THD ||
           x >= (NVT_LONG_AXIS_MAX - 1) - NVT_EDGE_AREA_AXIS_THD ||
           y <= NVT_EDGE_AREA_AXIS_THD ||
           y >= (NVT_SHORT_AXIS_MAX - 1) - NVT_EDGE_AREA_AXIS_THD;
}

// A report may retire a finger and start another. The HID consumer compares
// consecutive sets of IDs, so a retiring ID must be absent for this report.
static int free_tracking_id(uint32_t reserved_ids, int previous) {
    int fallback=0;
    for (int id=1;id<=NVT_SLOTS;++id) {
        if (reserved_ids & (1u<<id)) continue;
        if (id!=previous) return id;
        fallback=id;
    }
    return fallback;
}

// Smoothing factor (1/65536) of a first-order low-pass filter with this cutoff, sampled once a frame: w / (1 + w), w = 2 pi fc / rate.
static int64_t filter_alpha(int64_t cutoff_mhz) {
    const int64_t w=cutoff_mhz*411775LL/(1000LL*NVT_FRAME_HZ);   // 2 pi * 65536 = 411775
    return w*65536LL/(65536LL+w);
}

// The reported position of a tracked finger for its raw one: an adaptive low-pass filter whose cutoff follows the finger's smoothed
// speed (NvtTouchCore.h). Continuous; weak frames below down_thd hold position so lift-off centroids do not drag.
static void follow(struct nvt_slot *slot, int x, int y, int weak) {
    if (weak) return;
    /* True raw-derivative per-axis 1-Euro filter with direction-reversal reset:
     * 1) Uses raw step (slot->dx/dy) instead of (x - fx) to eliminate feedback oscillation.
     * 2) Per-axis adaptive cutoff prevents fast motion on one axis from disabling noise
     *    filtering on the orthogonal axis (eliminates X wobble during vertical drags).
     * 3) On genuine direction reversal (|dx| >= 15 = 1.5 px opposite to vx), immediately flips
     *    vx to raw_sx (preventing signed-vx zero-crossing freeze -> alpha collapse -> snap)
     *    and skips pulling fx in the old direction while raw x crosses fx. */
    const int64_t raw_sx = (int64_t)slot->dx * (int64_t)NVT_FRAME_HZ;
    const int64_t raw_sy = (int64_t)slot->dy * (int64_t)NVT_FRAME_HZ;
    const int64_t speed_alpha = filter_alpha(NVT_SPEED_CUTOFF_MHZ);
    const int64_t tx = (int64_t)x * 16LL;
    const int64_t ty = (int64_t)y * 16LL;

    if ((slot->dx >= 15 && slot->vx < 0) || (slot->dx <= -15 && slot->vx > 0)) {
        slot->vx = raw_sx;
    } else {
        slot->vx += (raw_sx - slot->vx) * speed_alpha / 65536LL;
    }

    if ((slot->dy >= 15 && slot->vy < 0) || (slot->dy <= -15 && slot->vy > 0)) {
        slot->vy = raw_sy;
    } else {
        slot->vy += (raw_sy - slot->vy) * speed_alpha / 65536LL;
    }

    const int64_t ax_spd = (slot->vx < 0 ? -slot->vx : slot->vx);
    const int64_t ay_spd = (slot->vy < 0 ? -slot->vy : slot->vy);
    const int64_t alpha_x = filter_alpha(NVT_MIN_CUTOFF_MHZ + ax_spd * NVT_CUTOFF_PER_SPEED / 2LL);
    const int64_t alpha_y = filter_alpha(NVT_MIN_CUTOFF_MHZ + ay_spd * NVT_CUTOFF_PER_SPEED / 2LL);
    if (!((slot->dx >= 15 && tx < slot->fx) || (slot->dx <= -15 && tx > slot->fx))) {
        slot->fx += (tx - slot->fx) * alpha_x / 65536LL;
    }
    if (!((slot->dy >= 15 && ty < slot->fy) || (slot->dy <= -15 && ty > slot->fy))) {
        slot->fy += (ty - slot->fy) * alpha_y / 65536LL;
    }
    slot->rx = (int)((slot->fx + 8LL) / 16LL);
    slot->ry = (int)((slot->fy + 8LL) / 16LL);
}

// Before merging, area=0 denotes an unmeasured peak. Once measured, an
// isolated node is only dropout evidence, even if it exceeds the up threshold.
static int weak_blob(const struct nvt_contact *contact, int up_thd) {
    return contact->area==1 || contact->peak<up_thd;
}

// The reason a tracked finger at (x, y) matched none of this frame's blobs, judged by the nearest blob of any kind.
static int miss_reason(const struct nvt_slot *slot, const struct nvt_contact *found, const int *used, int nfound,
                       const int (*palms)[2], int npalms, int up_thd) {
    int64_t best=-1;int reason=NVT_MISS_NONE;
    for (int c=0;c<nfound;++c) {
        const int64_t dx=(int64_t)found[c].x-slot->x,dy=(int64_t)found[c].y-slot->y,d=dx*dx+dy*dy;
        if (best>=0 && d>=best) continue;
        best=d;reason=used[c] ? NVT_MISS_TAKEN : weak_blob(&found[c],up_thd) ? NVT_MISS_WEAK : NVT_MISS_FAR;
    }
    for (int p=0;p<npalms;++p) {
        const int64_t dx=(int64_t)palms[p][0]-slot->x,dy=(int64_t)palms[p][1]-slot->y,d=dx*dx+dy*dy;
        if (best<0 || d<best) {best=d;reason=NVT_MISS_PALM;}
    }
    if (best>(int64_t)TRACK_RADIUS*TRACK_RADIUS && reason!=NVT_MISS_NONE) reason=NVT_MISS_FAR;
    if (reason == NVT_MISS_WEAK && best > (int64_t)REJOIN_RADIUS * REJOIN_RADIUS) reason = NVT_MISS_FAR;
    return reason;
}

// The cost of giving a finger blob j (j >= nfound: no blob).
static int64_t track_cost(const struct nvt_slot *slot, const struct nvt_contact *found, int nfound, int j, int predict, int up_thd) {
    const int64_t r2=(int64_t)TRACK_RADIUS*TRACK_RADIUS;
    if (j>=nfound) return r2;
    if (weak_blob(&found[j],up_thd)) return 4LL*r2;
    const int steps = predict ? slot->missed + 1 : 0;
    const int64_t px=slot->x+(int64_t)slot->dx*steps,py=slot->y+(int64_t)slot->dy*steps;
    const int64_t dx=(int64_t)found[j].x-px,dy=(int64_t)found[j].y-py;
    int64_t d=dx*dx+dy*dy;
    const int64_t limit = slot->missed ? (int64_t)REJOIN_RADIUS * REJOIN_RADIUS : r2;
    // A finger may stop on the weak scan. Keep the same narrow rejoin
    // radius around the last supported point when prediction overshoots.
    if (d>limit && predict && slot->missed && slot->miss_reason==NVT_MISS_WEAK) {
        const int64_t x=(int64_t)found[j].x-slot->x,y=(int64_t)found[j].y-slot->y;
        d=x*x+y*y;
    }
    return d <= limit ? d : 4LL*r2;
}

// Least-cost assignment of the active fingers (rows) to the blobs plus one "no blob" column per finger (Hungarian method).
static void assign_tracks(const struct nvt_touch_core *core, const struct nvt_contact *found, int nfound, int *match, int up_thd) {
    enum {COLUMNS=MAX_PEAKS+NVT_SLOTS};
    int rows[NVT_SLOTS+1],n=0;
    for (int s=0;s<NVT_SLOTS;++s) {match[s]=-1;if (core->slots[s].active) rows[++n]=s;}
    if (!n) return;
    // During a four/five-finger pinch the fingers can stop together. Extrapolating
    // all their velocities through the stop can swap neighbours at the centre.
    const int predict = n <= 3;
    const int m=nfound+n;
    int64_t u[NVT_SLOTS+1]={0},v[COLUMNS+1]={0},minv[COLUMNS+1];
    int p[COLUMNS+1]={0},way[COLUMNS+1]={0};char used[COLUMNS+1];
    for (int i=1;i<=n;++i) {
        p[0]=i;int j0=0;
        for (int j=0;j<=m;++j) {minv[j]=INT64_MAX;used[j]=0;}
        do {
            used[j0]=1;
            const int i0=p[j0];int64_t delta=INT64_MAX;int j1=0;
            for (int j=1;j<=m;++j) {
                if (used[j]) continue;
                const int64_t cur=track_cost(&core->slots[rows[i0]],found,nfound,j-1,predict,up_thd)-u[i0]-v[j];
                if (cur<minv[j]) {minv[j]=cur;way[j]=j0;}
                if (minv[j]<delta) {delta=minv[j];j1=j;}
            }
            for (int j=0;j<=m;++j) {
                if (used[j]) {u[p[j]]+=delta;v[j]-=delta;}
                else minv[j]-=delta;
            }
            j0=j1;
        } while (p[j0]);
        do {const int j1=way[j0];p[j0]=p[j1];j0=j1;} while (j0);
    }
    const int64_t r2=(int64_t)TRACK_RADIUS*TRACK_RADIUS;
    for (int j=1;j<=nfound;++j) {
        if (!p[j]) continue;
        const int s=rows[p[j]];
        if (track_cost(&core->slots[s],found,nfound,j-1,predict,up_thd)<=r2) match[s]=j-1;
    }
}

static void sort_i16(int16_t *v, unsigned n) {
    for (unsigned i=1;i<n;++i) {int16_t x=v[i];unsigned j=i;while(j>0 && v[j-1]>x){v[j]=v[j-1];--j;}v[j]=x;}
}

static void form_reference(struct nvt_touch_core *core) {
    int16_t column[NVT_STARTUP_FRAMES];
    for (unsigned node=0;node<NVT_NODES;++node) {
        for (unsigned s=0;s<NVT_STARTUP_FRAMES;++s) column[s]=core->startup[s][node];
        sort_i16(column,NVT_STARTUP_FRAMES);
        core->reference[node]=(int16_t)(((int)column[NVT_STARTUP_FRAMES/2-1]+(int)column[NVT_STARTUP_FRAMES/2])/2);
    }
    core->have_reference=1;core->startup_count=0;
}

struct peak {int index, value;};
struct blob {
    int64_t sum_w, sum_row, sum_col;
    int peak, area, label;
    int min_row, max_row, min_col, max_col;
    int peak_row, peak_col, edge_len;
};
struct contact_meta {
    int min_row, max_row, min_col, max_col;
    int peak_row, peak_col, edge_len;
};

static int delta_at(const int16_t *m, const int16_t *ref, int index) {return (int)m[index]-(int)ref[index];}

static int can_start(const struct nvt_contact *contact, int down_thd) {
    return contact->peak >= down_thd && contact->area >= 2;
}

int nvt_touch_process(struct nvt_touch_core *core, const int16_t *matrix, unsigned frame_type,
                      struct nvt_contact *out, int max) {
    if (core->cur_down_thd <= 0) lgm_apply_level(core, core->lgm_level);
    if (frame_type != 2 && frame_type != 4) return 0;
    if (frame_type == 2 && !core->have_reference) {
        memcpy(core->reference, matrix, sizeof(core->reference));
        core->have_reference=1;core->startup_count=0;return -1;
    }
    if (!core->have_reference) {
        memcpy(core->startup[core->startup_count++], matrix, sizeof(core->reference));
        if (core->startup_count < NVT_STARTUP_FRAMES) return -1;
        form_reference(core);
        return -1;
    }
    ++core->frames_by_type[frame_type==4];
    const int peak_thd = core->cur_peak_thd;
    const int down_thd = core->cur_down_thd;
    const int up_thd   = core->cur_up_thd;

    int *delta=core->delta;
    int peak_active=0, pos_300=0, neg_300=0;
    int heal_neg=0, heal_abs=0;
    for (int i=0;i<NVT_NODES;++i) {
        const int d = delta_at(matrix,core->reference,i);
        delta[i]=d;
        if (d >= peak_thd) peak_active=1;
        if (d >= NVT_PALM_MC_AREA_THD) ++pos_300;
        else if (d <= NVT_PALM_MC_NEG_AREA_THD) ++neg_300;
        if (d <= -NVT_HEAL_DELTA) ++heal_neg;
        if (d >= NVT_HEAL_DELTA || d <= -NVT_HEAL_DELTA) ++heal_abs;
    }

    // Rebuild after sustained panel-wide drift or saturation of all tracking slots.
    int all_slots = 1;
    for (int s=0;s<NVT_SLOTS;++s) if (!core->slots[s].active) {all_slots=0;break;}
    if (heal_neg >= NVT_HEAL_NEGATIVE_NODES || heal_abs >= NVT_HEAL_NODES || all_slots) {
        if (++core->abnormal_frames >= NVT_HEAL_FRAMES) {
            nvt_touch_rebuild(core, NVT_REBUILD_HEAL);
            return 0;
        }
    } else {
        core->abnormal_frames = 0;
    }

    // Official big_area_param frame-level palm suppression (n81a_nova_thp_config.ini lines 334-356).
    const int frame_palm =
        (pos_300 >= NVT_PALM_AREA_NUM_L1) ||
        (pos_300 >= NVT_PALM_AREA_NUM_L2 && neg_300 >= NVT_PALM_NEG_AREA_NUM_L2) ||
        ((pos_300 + neg_300) >= NVT_PALM_POS_NEG_AREA_SUM && neg_300 >= NVT_PALM_NEG_AREA_NUM_L1);
    if (frame_palm) {
        core->palm_retain = NVT_PALM_RETAIN_FRAMES;
        ++core->palm_frames;
    } else if (core->palm_retain > 0) {
        if (pos_300 == 0 && !peak_active) core->palm_retain = 0;
        else --core->palm_retain;
    }
    if (core->palm_retain > 0) {
        for (int s=0;s<NVT_SLOTS;++s) {
            if (core->slots[s].active) {
                ++core->ends[NVT_MISS_PALM];
                core->slots[s].active = 0;
                core->slots[s].edge_suppressed = 0;
            }
        }
        core->quiet_frames = 0;
        lgm_reset_stroke(core);
        return 0;
    }

    // Steepest-ascent labelling: every node above the noise floor flows to the local maximum above it.
    int *label=core->label;
    struct peak peaks[MAX_PEAKS];int npeaks=0,overflow=0;
    int replaced[MAX_PEAKS];
    for (int i=0;i<NVT_NODES;++i) label[i]=-1;
    for (int i=0;i<NVT_NODES;++i) {
        if (delta[i] < NVT_NOISE_THRESHOLD) continue;
        int cur=i;
        for (;;) {
            int best=cur,bv=delta[cur],r=cur/NVT_COLUMNS,c=cur%NVT_COLUMNS;
            for (int dr=-1;dr<=1;++dr) for (int dc=-1;dc<=1;++dc) {
                if (!dr && !dc) continue;
                int rr=r+dr,cc=c+dc;
                if (rr<0||rr>=NVT_ROWS||cc<0||cc>=NVT_COLUMNS) continue;
                int n=rr*NVT_COLUMNS+cc;
                if (delta[n] > bv || (delta[n]==bv && n>best && delta[n]>delta[cur])) {bv=delta[n];best=n;}
            }
            if (best==cur) break;
            cur=best;
        }
        // cur is a local maximum; register it as a peak the first time we see it.
        int found=-1;
        for (int p=0;p<npeaks;++p) if (peaks[p].index==cur) {found=p;break;}
        if (found<0) {
            if (npeaks==MAX_PEAKS) {
                overflow=1;
                int weakest=0;
                for (int p=1;p<npeaks;++p) if (peaks[p].value<peaks[weakest].value) weakest=p;
                if (peaks[weakest].value>=delta[cur]) continue;
                peaks[weakest].index=cur;peaks[weakest].value=delta[cur];++replaced[weakest];found=weakest;
            } else {
                replaced[npeaks]=0;peaks[npeaks].index=cur;peaks[npeaks].value=delta[cur];found=npeaks++;
            }
        }
        label[i]=found | replaced[found]<<8;
    }
    if (overflow) ++core->peak_overflows;
    if ((uint64_t)npeaks>core->peaks_max) core->peaks_max=(uint64_t)npeaks;
    // A label names its peak and the peak's generation: nodes that flowed to a dropped maximum belong to nothing.
    for (int i=0;i<NVT_NODES;++i) if (label[i]>=0) label[i]=(label[i]>>8)==replaced[label[i]&0xff] ? (label[i]&0xff) : -1;
    // Merge nearby maxima of a finger while preserving separate peaks assigned to established fingers.
    struct nvt_contact found[MAX_PEAKS];
    int match[NVT_SLOTS], reserved[MAX_PEAKS] = {0};
    int established = 0;
    for (int s = 0; s < NVT_SLOTS; ++s)
        if (core->slots[s].active && core->slots[s].age >= 2) ++established;
    if (established >= 2 && npeaks >= 2) {
        for (int p = 0; p < npeaks; ++p) {
            int node = peaks[p].index;
            found[p].x = nvt_touch_map_edge_axis(kColumnMap[node % NVT_COLUMNS] * NVT_SUPER_RESOLUTION, NVT_LONG_AXIS_MAX, 0);
            found[p].y = nvt_touch_map_edge_axis(kRowMap[node / NVT_COLUMNS] * NVT_SUPER_RESOLUTION, NVT_SHORT_AXIS_MAX, 1);
            found[p].peak = peaks[p].value;
            found[p].area = 0;
        }
        assign_tracks(core, found, npeaks, match, up_thd);
        for (int s = 0; s < NVT_SLOTS; ++s)
            if (match[s] >= 0 && core->slots[s].age >= 2) reserved[match[s]] = 1;
    }
    int into[MAX_PEAKS];
    for (int p=0;p<npeaks;++p) {
        into[p]=p;
        if (reserved[p]) continue;
        int pr=peaks[p].index/NVT_COLUMNS,pc=peaks[p].index%NVT_COLUMNS;
        for (int q=0;q<npeaks;++q) {
            if (q==p) continue;
            int dr=peaks[q].index/NVT_COLUMNS-pr,dc=peaks[q].index%NVT_COLUMNS-pc;
            if (dr<-NVT_MERGE_SPAN||dr>NVT_MERGE_SPAN||dc<-NVT_MERGE_SPAN||dc>NVT_MERGE_SPAN) continue;
            const int best = into[p];
            if (reserved[q] != reserved[best]) {
                if (reserved[q]) into[p] = q;
            } else if (peaks[q].value > peaks[best].value ||
                       (peaks[q].value == peaks[best].value && q < best)) {
                into[p] = q;
            }
        }
    }
    for (int p=0;p<npeaks;++p) {
        int r=p;
        while (into[r]!=r) r=into[r];
        if (r!=p) ++core->merges;
        into[p]=r;
    }
    for (int i=0;i<NVT_NODES;++i) if (label[i]>=0) label[i]=into[label[i]];
    struct blob blobs[MAX_PEAKS];
    for (int p=0;p<npeaks;++p) {
        memset(&blobs[p],0,sizeof(blobs[p]));
        blobs[p].peak=peaks[p].value;
        blobs[p].label=p;
        blobs[p].min_row=NVT_ROWS;
        blobs[p].min_col=NVT_COLUMNS;
        blobs[p].max_row=-1;
        blobs[p].max_col=-1;
        blobs[p].peak_row=peaks[p].index/NVT_COLUMNS;
        blobs[p].peak_col=peaks[p].index%NVT_COLUMNS;
    }
    for (int i=0;i<NVT_NODES;++i) {
        if (label[i]<0) continue;
        struct blob *b=&blobs[label[i]];
        const int r=i/NVT_COLUMNS, c=i%NVT_COLUMNS;
        if (r<b->min_row) b->min_row=r;
        if (r>b->max_row) b->max_row=r;
        if (c<b->min_col) b->min_col=c;
        if (c>b->max_col) b->max_col=c;
        if ((r==0 || r==NVT_ROWS-1 || c==0 || c==NVT_COLUMNS-1) && delta[i]>=NVT_EDGE_AREA_PEAK_THD) {
            ++b->edge_len;
        }
        int floor=peaks[label[i]].value*NVT_CENTROID_FLOOR/100;if (floor<NVT_COORDINATE_REDUCE) floor=NVT_COORDINATE_REDUCE;
        int w=delta[i]-floor;if (w<0) w=0;
        b->sum_w+=w;b->sum_row+=(int64_t)w*kRowMap[r]*NVT_SUPER_RESOLUTION;
        b->sum_col+=(int64_t)w*kColumnMap[c]*NVT_SUPER_RESOLUTION;++b->area;
    }
    int nfound=0;
    struct contact_meta meta[MAX_PEAKS];
    int palms[MAX_PEAKS][2];int npalms=0;
    for (int p=0;p<npeaks;++p) {
        struct blob *b=&blobs[p];
        if (!b->sum_w) continue;
        int x=(int)((b->sum_col + b->sum_w/2) / b->sum_w);
        int y=(int)((b->sum_row + b->sum_w/2) / b->sum_w);
        if (x<0) x=0; if (x>NVT_LONG_AXIS_MAX-1) x=NVT_LONG_AXIS_MAX-1;
        if (y<0) y=0; if (y>NVT_SHORT_AXIS_MAX-1) y=NVT_SHORT_AXIS_MAX-1;
        x=nvt_touch_map_edge_axis(x,NVT_LONG_AXIS_MAX,0);
        y=nvt_touch_map_edge_axis(y,NVT_SHORT_AXIS_MAX,1);
        if (b->area>=NVT_PALM_MIN_NODES) {palms[npalms][0]=x;palms[npalms][1]=y;++npalms;continue;}
        found[nfound].slot=-1;found[nfound].tracking_id=0;found[nfound].x=x;found[nfound].y=y;
        found[nfound].peak=b->peak;found[nfound].area=b->area;found[nfound].weight=(int)b->sum_w;
        meta[nfound].min_row=b->min_row;meta[nfound].max_row=b->max_row;
        meta[nfound].min_col=b->min_col;meta[nfound].max_col=b->max_col;
        meta[nfound].peak_row=b->peak_row;meta[nfound].peak_col=b->peak_col;
        meta[nfound].edge_len=b->edge_len;
        ++nfound;
    }
    int used_contact[MAX_PEAKS]={0};
    assign_tracks(core,found,nfound,match,up_thd);
    for (int s=0;s<NVT_SLOTS;++s) if (match[s]>=0) used_contact[match[s]]=1;
    // A warm node or a sub-threshold patch away from the fingers must not
    // hold a released contact or prevent reference updates.
    peak_active = peak_active && npalms != 0;
    for (int c=0;c<nfound;++c)
        if (used_contact[c] || can_start(&found[c], down_thd)) peak_active = 1;

    if (!peak_active) {
        if (++core->quiet_frames >= NVT_REFERENCE_INTERVAL) {
            core->quiet_frames = 0;
            for (int i=0;i<NVT_NODES;++i) {
                if (delta[i] < NVT_BASE_ABNORMAL_NEG_THD) continue;
                const int step=delta[i]/NVT_REFERENCE_RATE;
                core->reference[i]=(int16_t)(core->reference[i]+(step ? step : delta[i]>0 ? 1 : delta[i]<0 ? -1 : 0));
            }
            ++core->reference_frames;
        }
    } else {
        core->quiet_frames = 0;
    }

    uint32_t reserved_ids=0;
    for (int s=0;s<NVT_SLOTS;++s) {
        struct nvt_slot *slot=&core->slots[s];
        if (!slot->active) continue;
        reserved_ids |= 1u<<slot->tracking_id;
        const int best=match[s];
        if (best<0) {
            const int reason = miss_reason(slot, found, used_contact, nfound, (const int (*)[2])palms, npalms, up_thd);
            if (!slot->missed) slot->miss_reason = reason;
            // Keep a partial dropout, including a fading signal at the finger.
            // An otherwise quiet matrix with only distant noise is a release.
            ++slot->missed;
            if ((peak_active || reason == NVT_MISS_WEAK) && slot->age >= 2 && slot->missed <= NVT_HOLD_FRAMES) continue;
            ++core->ends[slot->miss_reason];slot->active=0;slot->edge_suppressed=0;continue;
        }
        const int dx=found[best].x-slot->x,dy=found[best].y-slot->y,ax=dx<0?-dx:dx,ay=dy<0?-dy:dy;
        slot->dx=dx/(slot->missed+1);slot->dy=dy/(slot->missed+1);
        if (slot->missed) {++core->holds_bridged;slot->missed=0;}
        found[best].slot=s;found[best].tracking_id=slot->tracking_id;
        const int px=slot->rx,py=slot->ry;
        slot->x=found[best].x;slot->y=found[best].y;++slot->age;
        follow(slot,found[best].x,found[best].y,found[best].peak<down_thd);
        found[best].x=slot->rx;found[best].y=slot->ry;
        if (ax<4*NVT_FUZZ && ay<4*NVT_FUZZ) {
            const int ox=slot->rx>px?slot->rx-px:px-slot->rx,oy=slot->ry>py?slot->ry-py:py-slot->ry;
            ++core->jitter_frames;core->jitter_sum+=(uint64_t)(ax+ay);core->smoothed_sum+=(uint64_t)(ox+oy);
            if (ax>core->jitter_max) core->jitter_max=ax;
            if (ay>core->jitter_max) core->jitter_max=ay;
            if (ox>core->smoothed_max) core->smoothed_max=ox;
            if (oy>core->smoothed_max) core->smoothed_max=oy;
        }
    }
    for (int c=0;c<nfound;++c) {
        // Qualify the first scan spatially. An isolated hot node can exceed down_thd.
        if (used_contact[c] || !can_start(&found[c], down_thd)) continue;
        for (int s=0;s<NVT_SLOTS;++s) {
            if (core->slots[s].active) continue;
            const int id=free_tracking_id(reserved_ids,core->slots[s].tracking_id);
            if (!id) break; // Report the release now. A surviving new finger can start next scan.
            reserved_ids |= 1u<<id;
            core->slots[s].active=1;core->slots[s].tracking_id=id;core->slots[s].age=1;core->slots[s].missed=0;
            core->slots[s].edge_suppressed=0;
            core->slots[s].x=found[c].x;core->slots[s].y=found[c].y;
            core->slots[s].rx=found[c].x;core->slots[s].ry=found[c].y;
            core->slots[s].fx=(int64_t)found[c].x*16LL;core->slots[s].fy=(int64_t)found[c].y*16LL;core->slots[s].vx=core->slots[s].vy=0;
            core->slots[s].dx=core->slots[s].dy=0;
            found[c].slot=s;found[c].tracking_id=core->slots[s].tracking_id;used_contact[c]=1;break;
        }
    }

    // Official report_point_edge_area_filter (n81a_nova_thp_config.ini edge section & libtouchreport.so @ 0x8c2c0):
    // Suppress contacts within 67 panel px (670 units) of the screen border when border contact span >= 9 nodes
    // (delta >= 100), sticky while remaining in the edge zone until lift. Normal fingertip edge taps (edge_len < 9)
    // pass unaffected.
    int contact_suppressed[MAX_PEAKS] = {0};
    for (int c=0;c<nfound;++c) {
        const int s = found[c].slot;
        if (s < 0) continue;
        struct nvt_slot *slot = &core->slots[s];
        if (is_in_edge_zone(slot->rx, slot->ry)) {
            if (meta[c].edge_len >= NVT_EDGE_AREA_PEAK_NUM_THD || slot->edge_suppressed) {
                slot->edge_suppressed = 1;
                contact_suppressed[c] = 1;
                ++core->edge_suppressed_frames;
            }
        }
    }

    // Official adapt_lgm_thres state machine (libtouchreport.so @ 0x302e8..0x30cec):
    // Tracks clean interior single-finger strokes to detect weak grounding (LGM), promotes down through
    // 6 discrete levels only after degrade_score >= 15, and snaps back immediately on strong grounded
    // single-finger lift or multi-finger touch (max_peak - 100).
    int active_vis_slots = 0, matched_vis = 0, single_c = -1, max_active_peak = 0;
    for (int s=0;s<NVT_SLOTS;++s) {
        const struct nvt_slot *slot = &core->slots[s];
        if (!slot->active) continue;
        if (slot->edge_suppressed && is_in_edge_zone(slot->rx, slot->ry)) continue;
        ++active_vis_slots;
    }
    for (int c=0;c<nfound;++c) {
        if (found[c].slot < 0 || contact_suppressed[c]) continue;
        ++matched_vis;
        single_c = c;
        if (found[c].peak > max_active_peak) max_active_peak = found[c].peak;
    }
    if (active_vis_slots > 0) {
        if (active_vis_slots >= 2 && max_active_peak > 0) {
            const int mlvl = lgm_level_for_peak(max_active_peak - 100);
            if (mlvl < core->lgm_level) {
                lgm_apply_level(core, mlvl);
                core->lgm_degrade_score = 0;
                core->lgm_pending_min_plus1 = 0;
            }
        }
        core->lgm_was_touching = 1;
        if (core->lgm_stroke_max_fingers < active_vis_slots) {
            core->lgm_stroke_max_fingers = active_vis_slots;
        }
        if (core->lgm_stroke_max_fingers == 1) {
            const int prev_frames = core->lgm_stroke_frames++;
            if (matched_vis == 1 && single_c >= 0 && prev_frames >= 5) {
                const struct contact_meta *m = &meta[single_c];
                const int area = found[single_c].area;
                const int col_span = m->max_col - m->min_col;
                const int row_span = m->max_row - m->min_row;
                if (area >= 10 && area <= 34 &&
                    m->peak_col >= 4 && m->peak_col < NVT_COLUMNS - 4 &&
                    m->peak_row >= 2 && m->peak_row < NVT_ROWS - 2 &&
                    col_span >= 2 && col_span <= 6 &&
                    row_span >= 2 && row_span <= 6) {
                    ++core->lgm_valid_frames;
                    if (found[single_c].peak > core->lgm_stroke_max_peak) {
                        core->lgm_stroke_max_peak = found[single_c].peak;
                    }
                }
            }
        } else {
            core->lgm_stroke_frames = 0;
            core->lgm_valid_frames = 0;
            core->lgm_stroke_max_peak = 0;
        }
    } else if (core->lgm_was_touching) {
        const int frames = core->lgm_stroke_frames;
        const int valid  = core->lgm_valid_frames;
        const int max_pk = core->lgm_stroke_max_peak;
        lgm_reset_stroke(core);
        if (frames >= 6 && valid > (2 * frames - 10) / 3) {
            const int lvl = lgm_level_for_peak(max_pk);
            int pend = core->lgm_pending_min_plus1 ? (core->lgm_pending_min_plus1 - 1) : lvl;
            if (lvl < pend) pend = lvl;
            core->lgm_pending_min_plus1 = pend + 1;
            if (pend > core->lgm_level) {
                core->lgm_degrade_score += (core->lgm_degrade_score > 0 && !core->lgm_has_updated) ? 5 : 1;
            }
            core->lgm_has_updated = 1;
            if (core->lgm_degrade_score >= NVT_LGM_DEGRADE_SCORE_THD || pend <= core->lgm_level) {
                lgm_apply_level(core, pend);
                core->lgm_pending_min_plus1 = 0;
                core->lgm_degrade_score = 0;
            }
        }
    }

    int count=0;
    for (int c=0;c<nfound && count<max;++c) {
        if (found[c].slot<0 || contact_suppressed[c]) continue;
        out[count++]=found[c];
    }
    for (int s=0;s<NVT_SLOTS && count<max;++s) {   // held fingers, where they were last reported
        const struct nvt_slot *slot=&core->slots[s];
        if (!slot->active || !slot->missed || slot->age<2) continue;
        if (slot->edge_suppressed && is_in_edge_zone(slot->rx, slot->ry)) continue;
        out[count].slot=s;out[count].tracking_id=slot->tracking_id;out[count].x=slot->rx;out[count].y=slot->ry;
        out[count].peak=out[count].area=out[count].weight=0;++count;
    }
    return count;
}
