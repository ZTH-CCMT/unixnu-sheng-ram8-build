// SPDX-License-Identifier: BSD-2-Clause-Patent
// Replay the real tracker, then exercise visible-order compaction independently.
#include "TouchContactExpiry.h"
#include <stdio.h>
#include <stdlib.h>

static_assert(sizeof(TouchContactExpiry) <= 192, "frame reader stack budget");
static nvt_touch_core core;
static int16_t matrix[NVT_NODES];
static nvt_contact out[NVT_SLOTS], kept[NVT_SLOTS];
static TouchContactExpiry contacts;
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #expr); exit(1); \
} } while (0)

static void blank() {
    for (auto &v : matrix) v = 10000;
}
static void finger(int r, int c) {
    const int i = r*NVT_COLUMNS + c;
    matrix[i] = 11200;
    matrix[i-1] = matrix[i+1] = 10450;
    matrix[i-NVT_COLUMNS] = matrix[i+NVT_COLUMNS] = 10400;
}
static void residual() {
    blank();
    matrix[26*NVT_COLUMNS+30] = 10250;
}
static int scan(uint64_t now) {
    CHECK(contacts.expire(core, now, kept) == -1);
    const int n = nvt_touch_process(&core, matrix, 4, out, NVT_SLOTS);
    contacts.observe(core, out, n, now, 100);
    return n;
}
static void begin(bool two = false) {
    contacts.reset();
    nvt_touch_reset(&core);
    blank();
    CHECK(nvt_touch_process(&core, matrix, 2, out, NVT_SLOTS) == -1);
    finger(26, 30);
    if (two) finger(10, 12);
    CHECK(scan(200) == (two ? 2 : 1));
    CHECK(scan(220) == (two ? 2 : 1));
    CHECK(contacts.deadline() == 320);
}
static void sparse() {
    begin();
    int k = out[0].slot;
    residual();
    CHECK(scan(310) == 1 && core.slots[k].missed == 1);
    CHECK(contacts.deadline() == 320);
    CHECK(contacts.expire(core, 319, kept) == -1);
    CHECK(contacts.expire(core, 320, kept) == 0);
    CHECK(!contacts.deadline() && !core.slots[k].active && core.have_reference);
    CHECK(scan(400) == 0 && scan(490) == 0);
}
static void fast_and_recovery() {
    begin();
    residual();
    for (int f=1; f<=NVT_HOLD_FRAMES; ++f) {
        CHECK(scan(220+8*f) == 1 && contacts.deadline() == 320);
    }
    CHECK(scan(220+8*(NVT_HOLD_FRAMES+1)) == 0 && !contacts.deadline());
    begin();
    const int id = out[0].tracking_id;
    residual();
    CHECK(scan(310) == 1);
    matrix[26*NVT_COLUMNS+31] = 10130; // real, narrow matched finger
    CHECK(scan(319) == 1 && out[0].tracking_id == id && core.holds_bridged == 1);
    CHECK(contacts.deadline() == 419);
    CHECK(contacts.expire(core, 320, kept) == -1);
    CHECK(contacts.expire(core, 419, kept) == 0);
}
static bool same(const nvt_contact &a, const nvt_contact &b) {
    return a.slot == b.slot && a.tracking_id == b.tracking_id && a.x == b.x && a.y == b.y;
}
static void pair() {
    begin(true);
    residual();
    finger(10, 12);
    CHECK(scan(290) == 2);
    const nvt_contact live = out[0], held = out[1];
    CHECK(!core.slots[live.slot].missed && core.slots[held.slot].missed == 1);
    CHECK(contacts.deadline() == 320);
    CHECK(contacts.expire(core, 320, kept) == 1 && same(kept[0], live));
    CHECK(!core.slots[held.slot].active && core.slots[live.slot].active);
    CHECK(contacts.deadline() == 390);
    CHECK(contacts.expire(core, 389, kept) == -1);
    CHECK(contacts.expire(core, 390, kept) == 0 && !contacts.deadline());
}
static void ordering() {
    contacts.reset();
    nvt_touch_reset(&core);
    for (int i=0; i<NVT_SLOTS; ++i) {
        const int k = NVT_SLOTS-1-i;
        core.slots[k].active = 1;
        core.slots[k].tracking_id = i+1;
        out[i] = {k, i+1, NVT_LONG_AXIS_MAX-1-i, NVT_SHORT_AXIS_MAX-1-i, 0, 0, 0};
    }
    contacts.observe(core, out, NVT_SLOTS, 10, 100);
    for (int i=0; i<NVT_SLOTS; i+=2) core.slots[out[i].slot].missed = 1;
    contacts.observe(core, out, NVT_SLOTS, 30, 100);
    core.slots[out[1].slot].missed = 1;
    core.slots[out[3].slot].edge_suppressed = 1;
    const nvt_contact hidden = out[3];
    out[3] = out[NVT_SLOTS-1];
    contacts.observe(core, out, NVT_SLOTS-1, 60, 100);
    const int n = contacts.expire(core, 110, kept);
    CHECK(n == NVT_SLOTS/2-1 && contacts.deadline() == 130);
    for (int i=0; i<n; ++i) CHECK(same(kept[i], out[2*i+1]));
    CHECK(contacts.expire(core, 130, kept) == n-1 && contacts.deadline() == 160);
    for (int i=0; i<n-1; ++i) CHECK(same(kept[i], out[2*i+3]));
    CHECK(core.slots[hidden.slot].active && core.slots[hidden.slot].edge_suppressed);
    CHECK(contacts.expire(core, 160, kept) == 0 && !contacts.deadline());
    CHECK(!core.slots[hidden.slot].active);
}
static void edge(int width, bool center) {
    blank();
    for (int j=-width/2; j<=width/2; ++j) matrix[30+j] = 11200 - 200*abs(j);
    if (center) finger(23, 30);
}
static int grip(bool center) {
    contacts.reset();
    nvt_touch_reset(&core);
    blank();
    CHECK(nvt_touch_process(&core, matrix, 2, out, NVT_SLOTS) == -1);
    edge(9, center);
    CHECK(scan(200) == int(center) && scan(210) == int(center));
    for (int k=0; k<NVT_SLOTS; ++k)
        if (core.slots[k].active && core.slots[k].edge_suppressed) return k;
    CHECK(false);
    return -1;
}
static void hidden_expiry() {
    // A wide grip, a silent bus, then a new narrow tap on the same edge.
    int k = grip(false);
    edge(3, false);
    CHECK(scan(2000) == 1 && !core.slots[out[0].slot].edge_suppressed);
    // Continuous real samples must keep a grip suppressed, even when narrow.
    k = grip(false);
    edge(3, false);
    for (uint64_t now=290; now<=1010; now+=80) {
        CHECK(scan(now) == 0 && contacts.deadline() == now+100);
        CHECK(core.slots[k].active && core.slots[k].edge_suppressed);
    }
    CHECK(contacts.expire(core, 1110, kept) == -1 && !contacts.deadline());
    CHECK(!core.slots[k].active);
    // The hidden grip disappears while a visible finger keeps moving.
    k = grip(true);
    blank();
    finger(23, 30);
    CHECK(scan(290) == 1 && core.slots[k].missed == 1);
    CHECK(contacts.deadline() == 310);
    CHECK(contacts.expire(core, 310, kept) == -1); // no replay of the live finger
    CHECK(!core.slots[k].active && core.slots[out[0].slot].active);
    CHECK(contacts.deadline() == 390 && contacts.expire(core, 390, kept) == 0);
    // Conversely the visible finger can expire before the hidden grip.
    k = grip(true);
    edge(9, false);
    CHECK(scan(290) == 1);
    CHECK(contacts.expire(core, 310, kept) == 0 && core.slots[k].active);
    CHECK(contacts.deadline() == 390 && contacts.expire(core, 390, kept) == -1);
    CHECK(!contacts.deadline() && !core.slots[k].active);
}
static void lifecycle() {
    begin();
    contacts.observe(core, nullptr, -1, 300, 100);
    CHECK(contacts.deadline() == 320);
    contacts.observe(core, nullptr, 0, 310, 100);
    CHECK(!contacts.deadline() && contacts.expire(core, 320, kept) == -1);
    begin();
    nvt_slot &slot = core.slots[out[0].slot];
    ++slot.tracking_id; // never retire a different occupant of a stale slot
    CHECK(contacts.expire(core, 320, kept) == 0 && slot.active);
    begin();
    contacts.reset();
    CHECK(!contacts.deadline() && contacts.expire(core, 320, kept) == -1);
    contacts.observe(core, out, 1, UINT64_MAX-20, 100);
    CHECK(contacts.deadline() == UINT64_MAX);
    CHECK(contacts.expire(core, UINT64_MAX, kept) == 0);
}
int main() {
    sparse();
    fast_and_recovery();
    pair();
    hidden_expiry();
    ordering();
    lifecycle();
    puts("PASS per-finger expiry, 3-scan limit, recovery, staggered release, order, hidden grip timeout and reset");
    return 0;
}
