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
    uint16_t visible_ = 0;
    uint8_t count_ = 0;

    void include(uint64_t due) {
        if (!next_ || due < next_) next_ = due;
    }
public:
    void reset() {
        next_ = 0;
        visible_ = 0;
        count_ = 0;
    }
    uint64_t deadline() const { return next_; }

    void observe(const nvt_touch_core &core, const nvt_contact *out, int n,
                 uint64_t now, uint64_t timeout) {
        if (n < 0) return; // no report during baseline acquisition
        const unsigned previous = visible_;
        reset();
        const uint64_t until = timeout > UINT64_MAX - now ? UINT64_MAX : now + timeout;
        for (int i=0; i<n && i<NVT_SLOTS; ++i) {
            const nvt_contact &c = out[i];
            const unsigned k = static_cast<unsigned>(c.slot);
            if (k >= NVT_SLOTS || (visible_ & (1u << k))) continue;
            const nvt_slot &slot = core.slots[k];
            if (!slot.active || slot.tracking_id != c.tracking_id) continue;
            // The tracker reports held contacts at their old coordinates.
            // They consume the original time budget, never a new one.
            if (!slot.missed) {
                due_[k] = until ? until : 1;
            } else if (!(previous & (1u << k)) || point_[k].id != c.tracking_id) {
                // No earlier visible observation of this identity.
                due_[k] = now ? now : 1;
            }
            point_[k] = {static_cast<uint16_t>(c.x), static_cast<uint16_t>(c.y),
                         static_cast<uint8_t>(c.tracking_id)};
            visible_ |= 1u << k;
            order_[count_++] = static_cast<uint8_t>(k);
            include(due_[k]);
        }
    }

    // The only output on expiry is the remaining visible report, in its
    // original order. Hidden tracker slots must never appear in this replay.
    int expire(nvt_touch_core &core, uint64_t now, nvt_contact *survivors) {
        if (!next_ || now < next_) return -1;
        const unsigned count = count_;
        reset();
        for (unsigned i=0; i<count; ++i) {
            const unsigned k = order_[i];
            nvt_slot &slot = core.slots[k];
            const Point &p = point_[k];
            if (!slot.active || slot.tracking_id != p.id) continue;
            if (due_[k] <= now) {
                slot.active = 0;
                slot.missed = 0;
                slot.edge_suppressed = 0;
                continue;
            }
            survivors[count_] = {static_cast<int>(k), p.id, p.x, p.y, 0, 0, 0};
            visible_ |= 1u << k;
            order_[count_++] = static_cast<uint8_t>(k);
            include(due_[k]);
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
