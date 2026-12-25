// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SHENG_TOUCH_SCAN_SYNC_H
#define SHENG_TOUCH_SCAN_SYNC_H

extern "C" {
#include "NvtProtocol.h"
}

// Owned exclusively by the frame reader. The controller exposes one host
// command byte. Never submit another command until this one has completed.
struct TouchScanSync {
    enum Stage {Idle, Finger, Rate, Boost, Doze};
    Stage stage = Idle;
    nvt_custom_cmd command = {};
    uint64_t due = 0, nextAux = 0;
    unsigned auxRun = 0;
    int appliedCharger = -1, appliedResponse = -1;
    bool requested = false, needFinger = true;
    bool invalidated = false;
    bool uncertain = false;
    unsigned idleChecks = 0;

    void wake() {
        appliedCharger = appliedResponse = -1;
        invalidated = stage != Idle;
        requested = true;
    }
    void auxiliary(uint64_t now, uint64_t cooldown) {
        if (auxRun < 4) ++auxRun;
        if (auxRun < 4 || now < nextAux || stage == Finger || (needFinger && requested)) return;
        auxRun = 0;
        nextAux = now + cooldown;
        needFinger = requested = true;
    }
    // Fire the timer only for an active contact or an outstanding command.
    uint64_t deadline(uint64_t contact) const {
        return !contact || (due && due < contact) ? due : contact;
    }
    bool inFlight() const {return stage != Idle && command.attempts != 0;}
    bool busy() const {return stage != Idle || requested;}

    template<class After>
    void begin(Stage next, uint8_t cmd, int value, After after) {
        stage = next;
        due = after(static_cast<unsigned>(nvt_custom_cmd_begin(&command, cmd, static_cast<uint16_t>(value))));
    }

    // Sample the clock *after* each SPI operation. An interrupt during either
    // delay may read a frame but cannot consume an ACK before its deadline.
    template<class After>
    int service(nvt_chip *chip, uint64_t now, bool resting, int online, bool highResponse,
                bool touching, bool draining, After after) {
        const int response = highResponse && !resting;
        // A timeout or failed SPI transfer does not prove that the mailbox
        // is free. Drain a late ACK separately before issuing any new command.
        if (uncertain && !draining) {
            if (now < due) return 0;
            uint8_t pending = 0xff;
            const int rc = nvt_read(chip, chip->map->event_buf + NVT_EVENT_HOST_CMD, &pending, 1);
            if (rc || pending) {
                if (++idleChecks < 5) {
                    due = after(20);
                    return 0;
                }
                // Stop the timer. A new policy request or a fresh AUX run
                // can try again. Never write through a stuck mailbox.
                idleChecks = 0;
                stage = Idle;
                invalidated = requested = false;
                due = 0;
                return rc ? rc : NVT_ERR_TIMEOUT;
            }
            idleChecks = 0;
            uncertain = false;
            due = 0;
        }
        if (stage != Idle) {
            const bool stale = invalidated || (stage != Finger && needFinger) || (stage == Doze && touching) ||
                (stage == Rate && command.value != (response ? 1 : 2)) ||
                (stage == Boost && command.value != response);
            if (!inFlight() && (stale || draining)) {
                stage = Idle;
                due = 0;
                invalidated = false;
            } else {
                // Latch invalidation even for a tap that ends before the next
                // ACK poll. Never resend the stale mode after a busy response.
                invalidated = stale || draining;
                if (now < due) return 0;
                const int rc = invalidated ? nvt_custom_cmd_drain(chip, &command) :
                                             nvt_custom_cmd_step(chip, &command);
                if (rc > 0) {
                    due = after(static_cast<unsigned>(rc));
                    return 0;
                }
                const Stage done = stage;
                stage = Idle;
                due = 0;
                invalidated = false;
                if (rc < 0) {
                    uncertain = true;
                    if (requested && !draining) due = after(20);
                    return rc;
                }
                if (draining) return 0;
                if (done == Finger && !stale) {
                    needFinger = false;
                    appliedCharger = appliedResponse = -1;
                    requested = true;
                } else if (done == Rate && !stale && !needFinger) {
                    begin(Boost, 0x0f, response, after);
                    return 0;
                } else if (done == Boost && !stale) {
                    appliedResponse = response;
                } else if (done != Doze) {
                    appliedResponse = -1;
                    requested = true;
                }
            }
        }
        if (draining || !requested) return 0;
        requested = false;
        if (needFinger) {
            begin(Finger, 0x04, 0, after);
            return 0;
        }
        if (!resting && online >= 0 && online != appliedCharger) {
            const int rc = nvt_set_charger_mode(chip, online);
            if (rc) {
                uncertain = true;
                return rc;
            }
            appliedCharger = online;
        }
        if (appliedResponse != response) {
            appliedResponse = -1;
            begin(Rate, 0x01, response ? 1 : 2, after);
        }
        return 0;
    }
};

#endif
