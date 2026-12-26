// SPDX-License-Identifier: BSD-2-Clause-Patent
// Power and volume buttons of the sheng board (boot argument buttons=1), sent as the Consumer Power, Volume Increment and Volume
// Decrement bits of the HID input device's report 2 (drivers/ShengHidInput).
// The devicetree facts: power is the PMK8550 PON (SPMI SID 0, peripheral 0x13, interrupt 7 "pwrkey"), volume down its RESIN (interrupt 6),
// volume up the PM8550 GPIO 6 (SID 1, peripheral 0x8d, active low with a pull-up, gpio-keys). All three are PMIC peripheral interrupts the
// SPMI arbiter (spmi@c400000, EE 0) gathers into its "periph_irq", PDC pin 1, which the PDC forwards as SPI 481 (qcom,pdc-ranges 0 -> 480).
// Register layout as the mainline spmi-pmic-arb (version 7) and qcom-pdc (version 3.2: the enable bit sits in IRQ_i_CFG) drivers use it:
// per APID in the "chnls" window +0x100 ACC_ENABLE, +0x104 IRQ_STATUS, +0x108 IRQ_CLEAR; the owner's accumulated status words at "intr" +
// 0x1000 * EE + 4 * word; in the peripheral 0x10 RT_STS, 0x11 SET_TYPE, 0x12 POLARITY_HIGH, 0x13 POLARITY_LOW, 0x14 LATCHED_CLR, 0x15 EN_SET.
// The interrupt handler wakes one thread. Timers are only needed for recovery and macOS power-key timing.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#endif
extern "C" {
#include "BootResetCore.h"
#include "ShengSleep.h"
}

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
// [0] stage (1 mapped, 2 configured, 3 armed, -9 masked after an interrupt storm, other negatives: the step that failed), [1] interrupts, [2] accepted HID reports, [3] last accepted physical mask,
// [4] power APID, [5] GPIO APID, [6] other APIDs cleared, [7] PDC version, [8] last error (0x100 GPIO offline, 0x200 recovered), [9] spurious interrupts
extern "C" {volatile int32_t native_buttons_stats[10];}

namespace {
constexpr uint64_t kCore = 0xc400000, kObsrvr = 0xc440000, kChnls = 0xc500000, kIntr = 0xc4c0000, kCnfg = 0xc42d000, kPdc = 0xb220000;
constexpr uint32_t kPonPpid = 0x013, kGpioPpid = 0x18d;
constexpr uint8_t kPowerBit = 1u << 7, kResinBit = 1u << 6, kGpioBit = 1u << 0;
constexpr uint32_t kAccEnable = 0x100, kIrqStatus = 0x104, kIrqClear = 0x108;
constexpr uint8_t kRtSts = 0x10, kSetType = 0x11, kPolHigh = 0x12, kPolLow = 0x13, kLatchedClr = 0x14, kEnSet = 0x15;
constexpr uint32_t kPdcPin = 1, kSpi = 481, kPdcVersion = 0x1000, kPdcCfg = 0x110, kPdcEnableBank = 0x10;
// Report 2 bits (NativeHidInput): 1 Power, 2 Volume Increment, 3 Volume Decrement.
constexpr uint32_t kReportPower = 1u << 1, kReportVolumeUp = 1u << 2, kReportVolumeDown = 1u << 3;

struct Window {IOMemoryMap *map; volatile uint32_t *va;};
Window gCore, gCnfg, gObs, gChn, gIntr, gPdc;
br_arbiter gArb;
int gPon = -1, gGpio = -1;
uint32_t gApids;
volatile uint32_t gEvents;
// Preserve an unambiguous volume tap if both PMIC interrupts precede
// the worker's next sample. No queue, extra bus reads or timer in the IRQ.
// Low nibble: 4/8 per volume key, bit 1 for a pair, 1 for an invalid batch.
constexpr uint64_t kBadBatch = 1, kPair = 2, kBits = 15;
uint64_t gVolumeBatch, gVolumeMin, gVolumeMax;
void noteVolumeEdge(uint32_t key) {
    uint64_t prior = __atomic_load_n(&gVolumeBatch, __ATOMIC_ACQUIRE);
    uint64_t next = kBadBatch;
    if (key == kReportVolumeUp || key == kReportVolumeDown) {
        const uint64_t now = mach_absolute_time();
        const uint64_t dt = now - (prior >> 4);
        if (!prior) next = (now << 4) | key;
        else if ((prior & kBits) == key && dt >= gVolumeMin && dt <= gVolumeMax)
            next = (now << 4) | key | kPair;
    }
    // An overlapping sample, receiver change or interrupt breaks the pair.
    if (!__atomic_compare_exchange_n(&gVolumeBatch, &prior, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        __atomic_store_n(&gVolumeBatch, kBadBatch, __ATOMIC_RELEASE);
}
bool gGpioArmed; // Worker only. The IRQ handler always acknowledges the physical APID it owns.
using ReportSink = bool (*)(OSObject *, uint32_t);
// Set by sheng_buttons_sleep_check when the power key woke the system: the thread then reports neither that press nor its release.
int gSwallowPower;
// Set with it: the thread asks the power manager for user activity once, which makes the wake a full one (the press itself is not reported).
int gWakeUserActive;
struct ButtonSink {
    OSObject *owner;
    ReportSink send;
    uint64_t registration;
};
IOLock *gButtonLock;
ButtonSink gCombined, gDedicated;
uint64_t gNextRegistration;

// Under the binding lock. Prefer the dedicated consumer service, but
// deliver UP to the service which accepted DOWN while it is still active.
ButtonSink *buttonTarget(uint64_t registration) {
    if (gDedicated.owner && (!registration || gDedicated.registration == registration)) return &gDedicated;
    if (gCombined.owner && (!registration || gCombined.registration == registration)) return &gCombined;
    return nullptr;
}
bool buttonTargetGone(uint64_t registration) {
    if (!registration) return false;
    IOLock *lock = __atomic_load_n(&gButtonLock, __ATOMIC_ACQUIRE);
    if (!lock) return true;
    IOLockLock(lock);
    const bool gone = !buttonTarget(registration);
    IOLockUnlock(lock);
    return gone;
}
bool sendButtons(uint32_t mask, uint64_t &registration, bool paired = false) {
    IOLock *lock = __atomic_load_n(&gButtonLock, __ATOMIC_ACQUIRE);
    if (!lock) return false;
    IOLockLock(lock);
    // Never replay a completed tap across a receiver switch or a newer IRQ.
    const ButtonSink *selected = paired && __atomic_load_n(&gVolumeBatch, __ATOMIC_ACQUIRE)
                               ? nullptr : buttonTarget(registration);
    const ButtonSink target = selected ? *selected : ButtonSink{};
    if (target.owner) target.owner->retain();
    IOLockUnlock(lock);
    if (!target.owner) return false;
    // Never hold the binding lock over runAction, stop or final release.
    const bool ok = target.send(target.owner, mask);
    if (ok) registration = mask ? target.registration : 0;
    target.owner->release();
    return ok;
}

bool mapWindow(Window &w, uint64_t base, uint64_t size) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
volatile uint32_t *apidReg(int apid, uint32_t reg) {return gChn.va + (BR_CHNL_APID_STRIDE * (uint32_t)apid + reg) / 4;}
void fail(int step, int error) {native_buttons_stats[8] = error; native_buttons_stats[0] = -step;}

// The APID that serves ppid with its interrupts owned by this EE, as the mainline driver chooses it; -1 when there is none.
int findApid(uint32_t ppid) {
    int found = -1;
    for (uint32_t i = 0; i < gApids; ++i) {
        uint32_t map = gCore.va[(BR_APID_MAP + 4 * i) / 4];
        if (!map || ((map >> 8) & 0xfff) != ppid) continue;
        const bool irqOwner = (map >> 24) & 1;
        if (irqOwner && (gCnfg.va[(BR_CNFG_OWNER + 4 * i) / 4] & 7u) == gArb.ee) found = (int)i;
    }
    return found;
}
// Both edges of the given interrupt bits, latched state cleared, then enabled in the peripheral. A command that ends with an error is
// retried with the whole sequence: the peripheral answers NACK while its power state settles (kbd2: the PON reads failed this way once
// at boot, kbd1 the same code succeeded). Returns 0, or (step << 2) | rc of the last failure, step 1..8 within the sequence.
int armPeripheral(int apid, uint8_t bits, unsigned retries = 3) {
    for (unsigned attempt = 0; ; ++attempt) {
        uint8_t type = 0, high = 0, low = 0;
        int rc = br_read8(gObs.va, &gArb, apid, kSetType, &type);
        unsigned step = 1;
        if (!rc) {step = 2; rc = br_read8(gObs.va, &gArb, apid, kPolHigh, &high);}
        if (!rc) {step = 3; rc = br_read8(gObs.va, &gArb, apid, kPolLow, &low);}
        if (!rc) {step = 4; rc = br_write8(gChn.va, apid, kSetType, type | bits);}
        if (!rc) {step = 5; rc = br_write8(gChn.va, apid, kPolHigh, high | bits);}
        if (!rc) {step = 6; rc = br_write8(gChn.va, apid, kPolLow, low | bits);}
        if (!rc) {step = 7; rc = br_write8(gChn.va, apid, kLatchedClr, bits);}
        if (!rc) {step = 8; rc = br_write8(gChn.va, apid, kEnSet, bits);}
        if (!rc) {*apidReg(apid, kAccEnable) = 1; return 0;}
        if (attempt == retries) return (int)((step << 2) | (unsigned)rc);
        IOSleep(25);
    }
}

// Primary interrupt context: acknowledge in the arbiter and the peripheral, then wake the thread. An APID that is not ours but raised
// the line only gets its arbiter status cleared (mainline cleanup_irq): reading another APID's registers can end in a synchronous
// external abort (int-227 panicked reading ACC_ENABLE of APIDs it did not own).
void buttonsIrq(void *) {
    bool ours = false;
    uint32_t volume = 0;
    for (uint32_t word = 0; word * 32 < gApids; ++word) {
        uint32_t pending = gIntr.va[word];
        while (pending) {
            const int apid = (int)(word * 32 + __builtin_ctz(pending));
            pending &= pending - 1;
            if ((uint32_t)apid >= gApids) break;
            if (apid != gPon && apid != gGpio) {
                *apidReg(apid, kIrqClear) = 0xff;
                native_buttons_stats[6] = native_buttons_stats[6] + 1;
                continue;
            }
            const uint32_t status = *apidReg(apid, kIrqStatus);
            *apidReg(apid, kIrqClear) = status;
            const bool cleared = status && !br_write8(gChn.va, apid, kLatchedClr, (uint8_t)status);
            if (!cleared || ours) volume = 0;
            else if (apid == gGpio && status == kGpioBit) volume = kReportVolumeUp;
            else if (apid == gPon && status == kResinBit) volume = kReportVolumeDown;
            ours = true;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    // A line that keeps firing without one of our peripherals behind it would hold this core in the handler: after 1000 such interrupts
    // in a row the PDC pin is masked, which drops the line, and stage -9 records it.
    static uint32_t idle;
    if (!ours) {
        native_buttons_stats[9] = native_buttons_stats[9] + 1;
        if (++idle >= 1000) {
            gPdc.va[(kPdcCfg + 4 * kPdcPin) / 4] = 4u;
            __asm__ volatile("dsb sy" ::: "memory");
            native_buttons_stats[0] = -9;
        }
        return;
    }
    idle = 0;
    noteVolumeEdge(volume);
    native_buttons_stats[1] = native_buttons_stats[1] + 1;
    __atomic_fetch_add(&gEvents, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gEvents);
}

// Keep the last sound sample per peripheral. A failed read is not an UP.
uint32_t pressed(uint32_t &levels) {
    uint8_t pon = 0, gpio = 0xff;
    uint32_t unavailable = 0;
    if (!br_read8(gObs.va, &gArb, gPon, kRtSts, &pon)) {
        levels &= ~(kReportPower | kReportVolumeDown);
        if (pon & kPowerBit) levels |= kReportPower;
        if (pon & kResinBit) levels |= kReportVolumeDown;
    } else unavailable |= kReportPower | kReportVolumeDown;
    if (gGpioArmed) {
        if (br_read8(gObs.va, &gArb, gGpio, kRtSts, &gpio)) unavailable |= kReportVolumeUp;
        else if (!(gpio & kGpioBit)) levels |= kReportVolumeUp;
        else levels &= ~kReportVolumeUp;
    }
    return unavailable;
}

// A NACK on the independent volume-up peripheral must not disable PON.
// Never sleep inside a retry while power or volume-down is in flight.
void armVolumeUp() {
    const int rc = armPeripheral(gGpio, kGpioBit, 0);
    gGpioArmed = !rc;
    if (rc) native_buttons_stats[8] = 0x100 | rc;
    else if (((uint32_t)native_buttons_stats[8] >> 8) == 1)
        native_buttons_stats[8] = 0x200 | (native_buttons_stats[8] & 0xff);
}

bool setup() {
    gArb.ee = 0;
    if (!mapWindow(gCore, kCore, 0x3000) || !mapWindow(gCnfg, kCnfg, 0x4000) || !mapWindow(gIntr, kIntr, 0x1000) || !mapWindow(gPdc, kPdc, 0x2000)) {
        fail(1, -12); return false;
    }
    gArb.core = gCore.va; gArb.cnfg = gCnfg.va;
    const uint32_t version = gCore.va[0];
    gApids = gCore.va[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
    if (version < BR_VERSION_V7_MIN || version >= (uint32_t)BR_VERSION_V8_MIN || !gApids || gApids > 1024) {fail(2, (int)version); return false;}
    if (!mapWindow(gObs, kObsrvr, ((uint64_t)BR_OBS_APID_STRIDE * gApids + 0xfff) & ~0xfffull) ||
        !mapWindow(gChn, kChnls, (uint64_t)BR_CHNL_APID_STRIDE * gApids)) {fail(3, -12); return false;}
    native_buttons_stats[0] = 1;
    gPon = findApid(kPonPpid); gGpio = findApid(kGpioPpid);
    native_buttons_stats[4] = gPon; native_buttons_stats[5] = gGpio;
    if (gPon < 0) {fail(4, -2); return false;}
    // These bounds only filter fully missed taps, never delay normal keys.
    nanoseconds_to_absolutetime(16ull * NSEC_PER_MSEC, &gVolumeMin);
    nanoseconds_to_absolutetime(250ull * NSEC_PER_MSEC, &gVolumeMax);
    int rc = armPeripheral(gPon, kPowerBit | kResinBit);
    if (rc) {fail(5, rc); return false;}   // stats[8]: (step << 2) | rc, the peripheral's first failing command
    if (gGpio >= 0) armVolumeUp();
    // PDC pin 1: level high, enabled.
    const uint32_t pdcVersion = gPdc.va[kPdcVersion / 4];
    native_buttons_stats[7] = (int32_t)pdcVersion;
    if (pdcVersion >= 0x30200) {
        gPdc.va[(kPdcCfg + 4 * kPdcPin) / 4] = (1u << 3) | 4u;
    } else {
        gPdc.va[(kPdcCfg + 4 * kPdcPin) / 4] = 4u;
        gPdc.va[(kPdcEnableBank + 4 * (kPdcPin / 32)) / 4] |= 1u << (kPdcPin % 32);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    native_buttons_stats[0] = 2;
    if (!armcpu_spi_attach) {fail(6, -78); return false;}
    // The probe runs before the interrupt controller driver has started (int-228: kIOReturnNotReady at 4 s), so wait for it, up to a minute.
    for (unsigned tries = 0;; ++tries) {
        rc = armcpu_spi_attach(32 + kSpi, false, buttonsIrq, nullptr, nullptr, nullptr);
        if (rc != kIOReturnNotReady || tries == 240) break;
        IOSleep(250);
    }
    if (rc) {fail(6, rc); return false;}
    native_buttons_stats[0] = 3;
    return true;
}

void buttonsThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "buttons");
    if (!setup()) return;
    uint32_t seen = __atomic_load_n(&gEvents, __ATOMIC_ACQUIRE), last = 0, levels = 0;
    uint64_t registration = 0;
    uint32_t retired = 0;
    bool pending = false;
    bool idleSample = false;
    unsigned retries = 0;
    unsigned gpioRetries = 0;
    uint64_t gpioDeadline = 0;
    unsigned logSys = 0;
    unsigned logBudget = PE_parse_boot_argn("log-sys", &logSys, sizeof logSys) && logSys == 1 ? 16u : 0u;
    uint32_t lastDiag = 0;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    // macOS loginwindow ignores a power button press shorter than its 350 ms debounce; hold a brief tap to 420 ms so a short press sleeps.
    uint64_t powerHoldUntil = 0, powerHoldDelta = 0;
    nanoseconds_to_absolutetime(420ull * NSEC_PER_MSEC, &powerHoldDelta);
#endif
    for (;;) {
        if (gGpio >= 0 && !gGpioArmed) {
            if (gpioDeadline && mach_absolute_time() >= gpioDeadline) {
                gpioDeadline = 0;
                armVolumeUp();
            }
            if (!gGpioArmed && !gpioDeadline && gpioRetries < 3) {
                uint64_t delta = 0;
                const unsigned ms = 250u << (2 * gpioRetries++);
                nanoseconds_to_absolutetime(uint64_t(ms) * NSEC_PER_MSEC, &delta);
                gpioDeadline = mach_absolute_time() + delta;
            }
        }
        const uint64_t batch = __atomic_exchange_n(&gVolumeBatch, 0, __ATOMIC_ACQ_REL);
        const uint32_t unavailable = pressed(levels);
        if (buttonTargetGone(registration)) {
            // The retired service owns its own cancellation. Do not turn a
            // held power key into a second DOWN on the replacement service.
            retired |= last;
            registration = 0;
            last = 0;
            pending = false;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
            powerHoldUntil = 0;
#endif
        }
        retired &= levels | unavailable;
        uint32_t mask = ((levels & ~unavailable) | (last & unavailable)) & ~retired;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        const bool physicalPower = (mask & kReportPower) != 0;
        if (__atomic_exchange_n(&gWakeUserActive, 0, __ATOMIC_ACQ_REL)) {
            if (IOPMrootDomain *root = IOService::getPMRootDomain()) root->requestUserActive(root, "sheng power key");
        }
#endif
        int swallow = __atomic_load_n(&gSwallowPower, __ATOMIC_ACQUIRE);
        if (swallow && !(unavailable & kReportPower)) {
            if (!sheng_sleep_swallow(&swallow, (mask & kReportPower) != 0)) mask &= ~kReportPower;
            __atomic_store_n(&gSwallowPower, swallow, __ATOMIC_RELEASE);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
            powerHoldUntil = 0;
#endif
        }
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        const uint64_t nowAbs = mach_absolute_time();
        if (!swallow) {
            if ((mask & kReportPower) && !(last & kReportPower)) {
                powerHoldUntil = nowAbs + powerHoldDelta;
            } else if (!(mask & kReportPower) && (last & kReportPower) && powerHoldUntil && nowAbs < powerHoldUntil) {
                mask |= kReportPower;
            } else if (!(mask & kReportPower) || nowAbs >= powerHoldUntil) {
                if (!(mask & kReportPower)) powerHoldUntil = 0;
            }
        }
#endif
        // Only a clean idle -> same-key pair -> clean idle is recoverable.
        // A failed DOWN is discarded. An accepted DOWN uses the normal UP
        // and retry path on the same HID service, including failed UP.
        const uint32_t tap = uint32_t(batch & (kReportVolumeUp | kReportVolumeDown));
        const bool idle = !mask && !levels && !unavailable && !retired && !swallow;
        const bool paired = idleSample && idle && !last && !pending && (batch & kPair) &&
            (tap != kReportVolumeUp || gGpioArmed) && mach_absolute_time() - (batch >> 4) <= gVolumeMax &&
            __atomic_load_n(&gEvents, __ATOMIC_ACQUIRE) == seen;
        const bool accepted = paired && sendButtons(tap, registration, true);
        if (accepted) {
            last = tap;
            native_buttons_stats[3] = (int32_t)last;
            __atomic_fetch_add(&native_buttons_stats[2], 1, __ATOMIC_RELAXED);
        }
        // Re-sample on every attempt. Even if a rejected DOWN is followed
        // by a physical UP, submit the neutral report, never a stale DOWN.
        if (mask != last || (pending && !(unavailable & (levels ^ last)))) {
            pending = !sendButtons(mask, registration);
            if (!pending) {
                last = mask;
                native_buttons_stats[3] = (int32_t)mask;
                __atomic_fetch_add(&native_buttons_stats[2], 1, __ATOMIC_RELAXED);
            }
        }
        // A successful release establishes idle for the next tap.
        idleSample = idle && !last && !pending;
        // Retain the outcome of short volume taps between BootLog samples.
        // No keyboard content, no per-retry spam, no logging in IRQ context.
        if (logBudget) {
            const uint32_t diag = levels | (unavailable << 4) | (mask << 8) | (last << 12) |
                                  ((uint32_t)pending << 16) | ((uint32_t)gGpioArmed << 17);
            if (diag != lastDiag || paired) {
                --logBudget;
                lastDiag = diag;
                IOLog("sheng-keys: irq=%d gpio=%u raw=%x no_read=%x send=%x ack=%x retry=%u err=%d pair=%x ok=%u\n",
                      native_buttons_stats[1], gGpioArmed ? 1u : 0u, levels, unavailable, mask, last,
                      pending ? 1u : 0u, native_buttons_stats[8], paired ? tap : 0u, accepted ? 1u : 0u);
            }
        }
        uint64_t deadline = 0;
        if (pending || unavailable) {
            // A bus fault and a rejected HID report can consume the same
            // burst. Still recheck a held key at low rate, never idle input.
            if (retries < 4 || last || (pending && mask)) {
                const unsigned ms = retries < 4 ? (2u << (2 * retries)) : 250u;
                if (retries < 4) ++retries;
                uint64_t delta = 0;
                nanoseconds_to_absolutetime(uint64_t(ms) * NSEC_PER_MSEC, &delta);
                deadline = mach_absolute_time() + delta;
            }
        } else retries = 0;
        if (gpioDeadline && (!deadline || gpioDeadline < deadline)) deadline = gpioDeadline;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        if (powerHoldUntil && (last & kReportPower) && !physicalPower &&
            (!deadline || powerHoldUntil < deadline)) deadline = powerHoldUntil;
#endif
        if (deadline) assert_wait_deadline((event_t)&gEvents, THREAD_UNINT, deadline);
        else assert_wait((event_t)&gEvents, THREAD_UNINT);
        if (__atomic_load_n(&gEvents, __ATOMIC_ACQUIRE) != seen) clear_wait(current_thread(), THREAD_AWAKENED);
        else thread_block(THREAD_CONTINUE_NULL);
        const uint32_t current = __atomic_load_n(&gEvents, __ATOMIC_ACQUIRE);
        if (current != seen) retries = 0;
        seen = current;
    }
}
}  // namespace

// Platform sleep (ShengSleep.cpp), on the boot core alone with interrupts masked: whether the power key was pressed, by its arbiter
// status (latched, so a short press already over counts) or its real-time status. That press stays latched for buttonsIrq after the
// wake, and the thread does not report it or its release. Every other status behind the line, the volume keys' included, is cleared
// as buttonsIrq does, so that the line drops while the system sleeps on.
extern "C" int sheng_buttons_sleep_check(void) {
    if (native_buttons_stats[0] != 3 || gPon < 0) return 0;
    int wake = 0;
    for (uint32_t word = 0; word * 32 < gApids; ++word) {
        uint32_t pending = gIntr.va[word];
        while (pending) {
            const int apid = (int)(word * 32 + __builtin_ctz(pending));
            pending &= pending - 1;
            if ((uint32_t)apid >= gApids) break;
            if (apid != gPon && apid != gGpio) {
                *apidReg(apid, kIrqClear) = 0xff;
                native_buttons_stats[6] = native_buttons_stats[6] + 1;
                continue;
            }
            const uint32_t status = *apidReg(apid, kIrqStatus);
            uint8_t rt = 0;
            if (apid == gPon && (br_read8(gObs.va, &gArb, gPon, kRtSts, &rt), sheng_sleep_power_wakes(rt, status))) {wake = 1; continue;}
            *apidReg(apid, kIrqClear) = status;
            if (status) br_write8(gChn.va, apid, kLatchedClr, (uint8_t)status);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (wake) {
        __atomic_store_n(&gVolumeBatch, kBadBatch, __ATOMIC_RELEASE);
        __atomic_store_n(&gSwallowPower, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&gWakeUserActive, 1, __ATOMIC_RELEASE);
    }
    return wake;
}

extern "C" void native_buttons_set_report_sink(ReportSink sink, OSObject *owner, bool dedicated) {
    if (!owner) return;
    IOLock *lock = __atomic_load_n(&gButtonLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        if (!sink) return;
        IOLock *candidate = IOLockAlloc();
        if (!candidate) {native_buttons_stats[8] = -12; return;}
        if (__atomic_compare_exchange_n(&gButtonLock, &lock, candidate, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            lock = candidate;
        else IOLockFree(candidate);
    }
    IOLockLock(lock);
    ButtonSink &slot = dedicated ? gDedicated : gCombined;
    if ((!sink && slot.owner != owner) || (slot.owner == owner && slot.send == sink)) {
        IOLockUnlock(lock);
        return;
    }
    // IOService keeps the registration owner alive through stop().
    // An in-flight callback retains it independently under the same lock.
    slot = sink ? ButtonSink{owner, sink, ++gNextRegistration} : ButtonSink{};
    __atomic_store_n(&gVolumeBatch, kBadBatch, __ATOMIC_RELEASE);
    IOLockUnlock(lock);
    __atomic_fetch_add(&gEvents, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gEvents);
}

// A synthetic press for unattended tests: the mask (report 2 bits) is held for `ms` milliseconds, then released. Returns false without a sink.
extern "C" bool sheng_buttons_press(uint32_t mask, uint32_t ms) {
    uint64_t registration = 0;
    if (!mask || (mask & ~(kReportPower | kReportVolumeUp | kReportVolumeDown)) ||
        !sendButtons(mask, registration)) return false;
    __atomic_fetch_add(&native_buttons_stats[2], 1, __ATOMIC_RELAXED);
    IOSleep(ms);
    if (!sendButtons(0, registration)) return false;
    __atomic_fetch_add(&native_buttons_stats[2], 1, __ATOMIC_RELAXED);
    return true;
}

extern "C" void sheng_buttons_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("buttons", &enabled, sizeof enabled) || enabled != 1 || native_buttons_stats[0]) return;
    native_buttons_stats[0] = 1;
    thread_t thread = nullptr;
    if (kernel_thread_start(buttonsThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else fail(7, -12);
}
