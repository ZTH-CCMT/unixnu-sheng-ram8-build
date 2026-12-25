// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SHENG_TOUCH_CONTACT_EXPIRY_H
#define SHENG_TOUCH_CONTACT_EXPIRY_H

extern "C" {
#include "NvtTouchCore.h"
}

// Owned by the frame reader. Expire before processing a new matrix so even a
// late matching sample cannot extend a contact past its observation deadline.
class TouchContactExpiry {
    static_assert(NVT_SLOTS <= 16, "slot bitmap width");
    static_assert(NVT_LONG_AXIS_MAX <= 65536 && NVT_SHORT_AXIS_MAX <= 65536,
                  "stored panel coordinates must fit in 16 bits");
    uint64_t next_ = 0;
    uint64_t due_[NVT_SLOTS] = {};
    struct Point {
        uint16_t x, y;
        uint8_t id;
    };
    Point point_[NVT_SLOTS] = {};
    uint8_t order_[NVT_SLOTS] = {};
    uint16_t tracked_ = 0; // visible plus edge-suppressed slots, only visible slots enter order_
    uint8_t count_ = 0;

    void include(uint64_t due) {
        if (!next_ || due < next_) next_ = due;
    }
    void track(const nvt_slot &slot, unsigned k, unsigned previous,
               uint64_t now, uint64_t until) {
        // A held contact consumes its original time budget. Only a real
        // match can extend a visible finger or a suppressed edge grip.
        if (!slot.missed) {
            due_[k] = until ? until : 1;
        } else if (!(previous & (1u << k)) || point_[k].id != slot.tracking_id) {
            due_[k] = now ? now : 1;
        }
        point_[k].id = static_cast<uint8_t>(slot.tracking_id);
        tracked_ |= 1u << k;
        include(due_[k]);
    }
public:
    void reset() {
        next_ = 0;
        tracked_ = 0;
        count_ = 0;
    }
    uint64_t deadline() const { return next_; }

    void observe(const nvt_touch_core &core, const nvt_contact *out, int n,
                 uint64_t now, uint64_t timeout) {
        if (n < 0) return; // no report during baseline acquisition
        const unsigned previous = tracked_;
        reset();
        const uint64_t until = timeout > UINT64_MAX - now ? UINT64_MAX : now + timeout;
        for (int i=0; i<n && i<NVT_SLOTS; ++i) {
            const nvt_contact &c = out[i];
            const unsigned k = static_cast<unsigned>(c.slot);
            if (k >= NVT_SLOTS || (tracked_ & (1u << k))) continue;
            const nvt_slot &slot = core.slots[k];
            if (!slot.active || slot.tracking_id != c.tracking_id) continue;
            track(slot, k, previous, now, until);
            point_[k].x = static_cast<uint16_t>(c.x);
            point_[k].y = static_cast<uint16_t>(c.y);
            order_[count_++] = static_cast<uint8_t>(k);
        }
        // A gap with no empty scan must not carry sticky grip suppression
        // into the next tap. 'now' must be this scan's time even when n == 0.
        for (unsigned k=0; k<NVT_SLOTS; ++k) {
            const nvt_slot &slot = core.slots[k];
            if (slot.active && slot.edge_suppressed && !(tracked_ & (1u << k)))
                track(slot, k, previous, now, until);
        }
    }

    // The only output on expiry is the remaining visible report, in its
    // original order. Hidden tracker slots must never appear in this replay.
    int expire(nvt_touch_core &core, uint64_t now, nvt_contact *survivors) {
        if (!next_ || now < next_) return -1;
        next_ = 0;
        for (unsigned k=0; k<NVT_SLOTS; ++k) {
            if (!(tracked_ & (1u << k))) continue;
            nvt_slot &slot = core.slots[k];
            if (slot.active && slot.tracking_id == point_[k].id) {
                if (due_[k] > now) {
                    include(due_[k]);
                    continue;
                }
                slot.active = 0;
                slot.missed = 0;
                slot.edge_suppressed = 0;
            }
            tracked_ &= ~(1u << k);
        }
        unsigned retained = 0;
        for (unsigned i=0; i<count_; ++i) {
            const unsigned k = order_[i];
            if (tracked_ & (1u << k)) order_[retained++] = static_cast<uint8_t>(k);
        }
        if (retained == count_) return -1; // hidden expiry is silent, including for live peers
        count_ = static_cast<uint8_t>(retained);
        for (unsigned i=0; i<count_; ++i) {
            const unsigned k = order_[i];
            const Point &p = point_[k];
            survivors[i] = {static_cast<int>(k), p.id, p.x, p.y, 0, 0, 0};
        }
        if (!count_) {
            // Keep an active suppressed grip suppressed. Do not reset an
            // unrelated replacement that has already taken an old slot.
            for (const auto &slot : core.slots) if (slot.active) return 0;
            nvt_touch_cancel_all(&core);
        }
        return count_;
    }
};
#endif
