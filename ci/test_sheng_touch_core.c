// SPDX-License-Identifier: Apache-2.0
// Host replay against the actual sheng tracker. Run with and without -DNDEBUG.
#include "NvtTouchCore.h"
#include <stdio.h>
#include <stdlib.h>

static struct nvt_touch_core core;
static int16_t matrix[NVT_NODES];
static struct nvt_contact out[NVT_SLOTS];
static int failures;
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #expr); ++failures; return; \
} } while (0)

static void blank(void) {
    for (int i=0;i<NVT_NODES;++i) matrix[i]=10000;
}
static void reset(void) {
    nvt_touch_reset(&core);
    blank();
    CHECK(nvt_touch_process(&core,matrix,2,out,NVT_SLOTS)==-1);
}
static void point(int row,int col,int strength) {
    matrix[row*NVT_COLUMNS+col]=(int16_t)(10000+strength);
}
static void finger(int row,int col) {
    point(row,col,1200);
    point(row,col-1,450);point(row,col+1,450);
    point(row-1,col,400);point(row+1,col,400);
}
static int scan(void) {
    return nvt_touch_process(&core,matrix,4,out,NVT_SLOTS);
}
static void swipe(void) {
    reset();
    for (int r=32;r>=26;--r) {
        blank();finger(r,30);
        CHECK(scan()==1 && out[0].tracking_id==1);
    }
}
static void residual(int strength,int fade_after) {
    swipe();
    CHECK(scan()==1);
    const struct nvt_contact previous=out[0];
    for (int f=0;f<240;++f) {
        blank();point(26,30,f<fade_after ? strength : 219);
        const int n=scan();
        if (f<NVT_HOLD_FRAMES) {
            CHECK(n==1 && out[0].tracking_id==previous.tracking_id);
            CHECK(out[0].x==previous.x && out[0].y==previous.y);
        } else {
            CHECK(n==0);
        }
    }
    CHECK(core.ends[NVT_MISS_WEAK]==1 && core.reference_frames>0);
}
static void quiet(void) {
    swipe();blank();CHECK(scan()==0);
    swipe();blank();point(12,12,250);CHECK(scan()==0);
    reset();point(26,30,600);CHECK(scan()==0);
}
static void recovery(int resume_row) {
    swipe();
    const int old=out[0].tracking_id;
    for (int f=0;f<NVT_HOLD_FRAMES;++f) {
        blank();point(26,30,250);
        CHECK(scan()==1);
    }
    blank();finger(resume_row,30);
    CHECK(scan()==1 && out[0].tracking_id==old && core.holds_bridged==1);
}
static void narrow_contact(int row) {
    reset();
    point(row,30,350);point(row,31,125);
    CHECK(scan()==1);
    const int old=out[0].tracking_id;
    for (int i=0;i<300;++i) {
        point(row,30,230+i%60);point(row,31,118+i%10);
        CHECK(scan()==1 && out[0].tracking_id==old && out[0].area==2);
    }
    blank();CHECK(scan()==0);
}
static void drag(void) {
    reset();
    int old=0;
    for (int f=0;f<=120;++f) {
        int progress=f<=60?f:120-f;
        blank();point(17,17,1000-10*progress);point(17,18,200+10*progress);
        CHECK(scan()==1);
        if (!f) old=out[0].tracking_id;
        CHECK(old==out[0].tracking_id);
    }
    CHECK(!core.holds_bridged && !core.ends[NVT_MISS_WEAK]);
}
static void replacement(void) {
    reset();
    for (int i=0;i<7;++i) {
        blank();finger(10,12);finger(26,30);CHECK(scan()==2);
    }
    blank();finger(26,30);
    for (int i=0;i<5;++i) scan();
    CHECK(scan()==1 && out[0].tracking_id==2);
    for (int i=0;i<NVT_HOLD_FRAMES;++i) {
        blank();point(26,30,180);CHECK(scan()==1);
    }
    blank();finger(15,48);
    CHECK(scan()==1 && out[0].tracking_id!=2);
}
static void all_ids_busy(void) {
    reset();
    for (int i=0;i<NVT_SLOTS;++i) finger(4+8*(i/4),5+14*(i%4));
    CHECK(scan()==NVT_SLOTS && scan()==NVT_SLOTS);
    blank();
    for (int i=1;i<NVT_SLOTS;++i) finger(4+8*(i/4),5+14*(i%4));
    for (int f=0;f<NVT_HOLD_FRAMES;++f) CHECK(scan()==NVT_SLOTS);
    finger(35,54);
    CHECK(scan()==NVT_SLOTS-1);
    for (int i=0;i<NVT_SLOTS-1;++i) CHECK(out[i].tracking_id!=1);
    CHECK(scan()==NVT_SLOTS);
    unsigned seen=0;
    for (int i=0;i<NVT_SLOTS;++i) {
        const int id=out[i].tracking_id;
        CHECK(id>=1 && id<=NVT_SLOTS && !(seen & (1u<<id)));
        seen|=1u<<id;
        if (id==1) CHECK(out[i].x>25000 && out[i].y>17000);
    }
}
static void interrupted(void) {
    swipe();const uint64_t frames=core.frames_by_type[1];
    nvt_touch_cancel_all(&core);
    CHECK(core.have_reference && core.frames_by_type[1]==frames);
    CHECK(!core.lgm_was_touching && core.reference[26*NVT_COLUMNS+30]==10000);
    blank();point(26,30,250);CHECK(scan()==0);
    finger(10,12);CHECK(scan()==1);
    nvt_touch_reset(&core);blank();CHECK(scan()==-1);
    nvt_touch_cancel_all(&core);
    CHECK(!core.have_reference && !core.startup_count);
}
int main(void) {
    residual(219,240);residual(220,240);residual(250,240);residual(300,240);
    residual(250,1);residual(250,4);residual(250,12);residual(250,24);
    quiet();recovery(26);recovery(22);
    narrow_contact(0);narrow_contact(18);drag();replacement();all_ids_busy();interrupted();
    if (failures) return EXIT_FAILURE;
    puts("PASS: residual lifetime, quiet lift, gap recovery, light edge and centre, reversal, ID turnover, exhaustion, cancellation");
    return EXIT_SUCCESS;
}
