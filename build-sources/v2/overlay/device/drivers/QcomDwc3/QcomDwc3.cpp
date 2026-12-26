// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8550 USB device controller behind Apple's own stack. The DWC3 programming model, endpoints, control transfers and everything
// above them (IOUSBDeviceFamily, AppleUSBDeviceMux, configd's USBDeviceConfiguration, lockdownd) stay the unchanged system parts:
// this class only supplies what an Apple SoC subclass of AppleUSBXDCI supplies, namely the register window, the interrupt, power
// and the PHY. Hardware facts come from mainline Linux: sm8550.dtsi, gcc-sm8550.c, dwc3-qcom.c, phy-snps-eusb2.c.
#include "OriginalUsbXdciABI.h"
#include "OriginalUsbXhciABI.h"
#include "QcomEusb2Phy.h"
#include "QcomQmpUsb3.h"
#include "GeniI2c.h"
#include "QcomUcsi.h"
#include "QcomRpmh.h"
#include "AppsSmmuLock.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <stdarg.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#if defined(QCOM_DWC3_HAS_XHCI_INTR_HOOKS)
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#endif
extern "C" {
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
bool sm8550_gcc_update32(volatile uint32_t *, uint32_t, uint32_t);
vm_offset_t phystokv(uint64_t pa);
boolean_t pmap_valid_address(uint64_t pa);
// [0] stage (negative: the step that failed), [1] GSNPSID, [2] GUID-free hardware parameter 0, [3] parameter 3, [4] parameter 7,
// [5] GDSC USB30, [6] GDSC PHY, [7] SMMU slot | bank << 16, [8] repeater status, [9] RPMh rails found, [10] VBUS override state,
// [11] interrupts, [12] powerOn calls, [13] powerOff calls, [14] controllerReset result, [15] DSTS at power on, [16] DCFG after
// reset, [17] GCTL after reset, [18] GUSB2PHYCFG after reset, [19] start result, [20] power state request result, [21] kext load result,
// with usb=2, every 2 s: [22] GSBUSCFG0, [23] GSBUSCFG1, [24] GUCTL1, [25] SMMU global fault, [26] DSTS, [27] DALEPENA,
// [28] GEVNTCOUNT, [29] DEPCMD of EP0 OUT, [30] bypass bank fault status, [31] GEVNTSIZ.
// [32] retimer: chip id | stage << 16, [33] QMP PCS status, [34] orientation GPIO, [35] VBUS changes | last value << 16,
// [44] role applied | wanted << 8 | core << 16, [45] role changes, [46] xHCI load << 16 | start, [47] USBCMD, [48] USBSTS, [49] [50] PORTSC 1 and 2,
// [51] HCSPARAMS1,
// [40] UCSI state | version << 16, [41] UCSI connector status, [42] CCI, [43] changes | errors << 16,
// [36] bit mask of the SuperSpeed link states seen (GDBGLTSSM bits 25:22), [37] GDBGLTSSM, [38] GUSB3PIPECTL, [39] cable test steps.
volatile uint32_t native_usb_stats[54];
}
static uint32_t hostQuirksMask() {
    // Default 0x0e: DSBLCLKGTNG, the GUCTL1 park-mode and packet-gap bits, and SPRSCTRLTRANSEN (bits 1 to 3). Bit 0 clear resets the core
    // together with both PHYs; bit 13 clear holds the link at 5 Gbps. The other bits are for bring-up and stay off.
    uint32_t q = 0x0eu;
    PE_parse_boot_argn("usb-host-quirks", &q, sizeof q);
    return q;
}
static bool usbHostOnlyArg() {
    uint32_t v = 0u;
    PE_parse_boot_argn("usb-host-only", &v, sizeof v);
    return v != 0u;
}
static bool usbMaxIntrs1Arg() {
    uint32_t v = 0u;
    PE_parse_boot_argn("usb-max-intrs1", &v, sizeof v);
    return v != 0u;
}
namespace {
// The DWC3 global, device and OTG registers in the window Apple's class addresses: base + 0xc000.
constexpr uint64_t kCore = 0x0a600000, kAppleWindow = kCore + 0xc000, kQscratch = kCore + 0xf8800, kGcc = 0x100000, kTcsr = 0x1fd5000,
    kPhy = 0x088e3000, kSmmu = 0x15000000, kRsc = 0x17a20000, kCmdDb = 0x81c60000;
constexpr uint32_t kCmdDbSize = 0x20000, kIrq = 133 + 32, kSid = 0x40;
constexpr unsigned kOwnedTcs = 2;   // shared with the microphone rail under the same lock
struct Region {IOMemoryMap *map; volatile uint32_t *va;};
Region gGcc, gScratch, gPhy, gTcsrMap, gRetimerSe, gQmpPhy;
IOLock *gPhyMuxLock;
GeniI2c gRetimerBus;
bool gSuperSpeed, gRetimerReady, gRetimerPowered, gDpModeActive, gDpFourLane, gDpReverse;
bool gRetimerConfiguredHost;
uint16_t gRetimerId;
uint8_t gRetimerMode = 0xffu;
void stage(int value) {native_usb_stats[0] = (uint32_t)value;}
bool mapRegion(Region &r, uint64_t pa, uint64_t bytes) {
    IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
    r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    if (!r.va) OSSafeReleaseNULL(r.map);
    return r.va != nullptr;
}
void barrier() {__asm__ volatile("dsb sy" ::: "memory");}
bool waitBits(volatile uint32_t *reg, uint32_t mask, uint32_t value, unsigned ms) {
    for (unsigned i = 0; i < ms * 10; ++i) {
        if ((*reg & mask) == value) return true;
        IODelay(100);
    }
    return (*reg & mask) == value;
}
// Rails of the eUSB2 PHY, its repeater and the QMP PHY, the reference clock and the path to memory (dwc3-qcom usb-ddr).
bool powerRails() {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return false;
    Region dbw = {}, rsc = {};
    bool ok = mapRegion(dbw, kCmdDb, kCmdDbSize) && mapRegion(rsc, kRsc, 0x10000);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4) {const uint32_t w = dbw.va[i / 4]; memcpy(db + i, &w, 4);}
        const QcomRscLayout layout = qcom_rsc_layout(rsc.va[0]);
        AppsSmmuLock guard;
        auto send = [&](uint32_t address, uint32_t value) {
            QcomRpmhWrite writes[16];
            const unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, &address, &value, 1, writes, 16);
            for (unsigned i = 0; i < n; ++i) rsc.va[(0xd00 + writes[i].offset) / 4] = writes[i].value;
            IOSleep(2);
            const unsigned m = qcom_rpmh_finish(&layout, kOwnedTcs, writes, 16);
            for (unsigned i = 0; i < m; ++i) rsc.va[(0xd00 + writes[i].offset) / 4] = writes[i].value;
        };
        static const struct {const char *name; uint32_t mv;} rails[] = {
            {"ldoe1", 880}, {"ldoe3", 1200}, {"ldob15", 1800}, {"ldob5", 3104}, {"ldof3", 912}};
        for (unsigned i = 0; i < sizeof rails / sizeof rails[0] && ok; ++i) {
            QcomRpmhResource res;
            if (qcom_cmd_db_find(db, kCmdDbSize, rails[i].name, &res)) {ok = false; break;}
            send(res.address + 8, 7);
            send(res.address, rails[i].mv);
            send(res.address + 4, 1);
            native_usb_stats[9] = native_usb_stats[9] | (1u << i);
        }
        QcomRpmhResource res;
        if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "xo.lvl", &res)) send(res.address, 3); else ok = false;
        // SN2 carries qnm_aggre1_noc: vote = ceil(ceil(kBps * width / buswidth) * 1000 / unit), buswidth 16, 2500 MB/s peak.
        if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "SN2", &res)) {
            uint32_t vote = 0x400;
            if (res.level_count >= 3 && (res.levels[0] | (uint32_t)res.levels[1] << 16) && res.levels[2]) {
                const uint64_t unit = res.levels[0] | (uint32_t)res.levels[1] << 16;
                const uint64_t x = (((2500000ull * res.levels[2] + 15) / 16) * 1000 + unit - 1) / unit;
                vote = x < 1 ? 1 : x > 0x3fff ? 0x3fff : (uint32_t)x;
            }
            send(res.address, 1u << 30 | 1u << 29 | vote << 14 | vote);
            native_usb_stats[9] = native_usb_stats[9] | 0x80000000u;
        } else ok = false;
    }
    if (dbw.map) dbw.map->release();
    if (rsc.map) rsc.map->release();
    IOFreeData(db, kCmdDbSize);
    return ok;
}
bool gdsc(uint32_t offset, unsigned statIndex) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    if (!sm8550_gcc_update32(reg, 1u, 1u << 11)) return false;   // SW_COLLAPSE off, RETAIN_FF_ENABLE on
    const bool ok = waitBits(reg, 0x80000000u, 0x80000000u, 100);
    native_usb_stats[statIndex] = *reg;
    return ok;
}
bool branch(uint32_t offset) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    if (!sm8550_gcc_update32(reg, 0, 1u)) return false;
    return waitBits(reg, 0x80000000u, 0, 100);
}
bool rcg(uint32_t cmd, uint32_t cfg) {
    volatile uint32_t *c = gGcc.va + cmd / 4;
    if ((c[1] & 0x71fu) == cfg) return true;
    c[1] = (c[1] & ~0x71fu) | cfg;
    barrier();
    c[0] = c[0] | 1u;
    barrier();
    return waitBits(c, 1u, 0, 10);
}
bool clocksAndResets() {
    // gcc-sm8550.c: USB30_PRIM_BCR 0x39000, QUSB2PHY_PRIM_BCR 0x12000; the core reset of dwc3_qcom_probe, the PHY reset of its init.
    volatile uint32_t *core = gGcc.va + 0x39000 / 4, *phy = gGcc.va + 0x12000 / 4;
    *core = *core | 1u; barrier(); IODelay(20);
    *core = *core & ~1u; barrier();
    // Master 200 MHz from GPLL0 (source 1, half divider 5), mock UTMI 19.2 MHz from XO, as the dtsi assigns them.
    if (!rcg(0x3902c, 1u << 8 | 5u) || !rcg(0x39044, 0)) return false;
    if (!branch(0x39088) || !branch(0x39018) || !branch(0x3908c) || !branch(0x39024) || !branch(0x39028)) return false;
    gTcsrMap.va[0x118 / 4] = gTcsrMap.va[0x118 / 4] | 1u;
    gTcsrMap.va[0x108 / 4] = gTcsrMap.va[0x108 / 4] | 1u;
    barrier();
    *phy = *phy | 1u; barrier(); IODelay(150);
    *phy = *phy & ~1u; barrier();
    return true;
}
// SPMI arbiter v7 of this board (spmi@c400000, EE 0): one byte through this EE's channels.
struct Spmi {
    volatile uint32_t *core, *cnfg, *obs, *chn;
    uint64_t obsBytes, chnBytes;
    int apid;
};
uint32_t spmiCmd(uint8_t op, uint8_t addr) {return (uint32_t)op << 27 | (uint32_t)addr << 4;}
bool spmiWait(volatile uint32_t *ch) {
    for (unsigned i = 0; i < 100; ++i) {
        const uint32_t status = ch[2];
        if (status) return status == 1;
        IODelay(10);
    }
    return false;
}
bool spmiRead(const Spmi &s, uint8_t addr, uint8_t *out) {
    volatile uint32_t *ch = s.obs + (0x20u * (uint32_t)s.apid) / 4;
    ch[0] = spmiCmd(1, addr);
    if (!spmiWait(ch)) return false;
    *out = (uint8_t)ch[6];
    return true;
}
bool spmiWrite(const Spmi &s, uint8_t addr, uint8_t value) {
    volatile uint32_t *ch = s.chn + (0x1000u * (uint32_t)s.apid) / 4;
    ch[4] = value;
    barrier();
    ch[0] = spmiCmd(0, addr);
    return spmiWait(ch);
}
// init powers it and tunes it; every call sets the mode: eusb2_repeater_set_mode, host forces the 19.2 MHz clock enable on.
bool repeater(bool init, bool host) {
    Region core = {}, cnfg = {}, obs = {}, chn = {};
    if (!mapRegion(core, 0xc400000, 0x3000)) return false;
    if (!mapRegion(cnfg, 0xc42d000, 0x1000 * 2)) {core.map->release(); return false;}
    Spmi s = {core.va, cnfg.va, nullptr, nullptr, 0, 0, -1};
    const uint32_t count = core.va[0x4 / 4] & 0x7ffu;
    for (uint32_t i = 0; i < count && i < 1024; ++i) {
        const uint32_t map = core.va[(0x2000 + 4 * i) / 4];
        if (((map >> 8) & 0xfffu) != 0x7fdu) continue;   // SID 7, peripheral 0xfd
        const int owner = (int)(cnfg.va[i] & 7u);
        if (s.apid < 0 || owner == 0) s.apid = (int)i;
    }
    bool ok = s.apid >= 0 && mapRegion(obs, 0xc440000, 0x20ull * (uint32_t)(s.apid + 1)) && mapRegion(chn, 0xc500000, 0x1000ull * (uint32_t)(s.apid + 1));
    if (ok) {
        s.obs = obs.va; s.chn = chn.va;
        if (init) {
            ok = spmiWrite(s, kQcomRepeaterEnable, kQcomRepeaterEnableBit);
            for (const auto &t : kQcomRepeaterTune) ok = ok && spmiWrite(s, t.offset, t.value);
        } else if (host && (hostQuirksMask() & (1u << 9))) {
            static const struct { uint8_t offset, value; } kSm8550HostTune[] = {
                {0x51, 0x07}, {0x54, 0x03}, {0x57, 0x03}, {0x53, 0x06},
            };
            for (const auto &t : kSm8550HostTune) ok = ok && spmiWrite(s, t.offset, t.value);
        }
        const uint8_t force = host ? 1u << 6 : 0;   // F_CLK_19P2M_EN, V_CLK_19P2M_EN
        ok = ok && spmiWrite(s, kQcomRepeaterForceEn5, force) && spmiWrite(s, kQcomRepeaterForceVal5, force);
        if (init) {
            IODelay(50);
            uint8_t status = 0;
            ok = ok && spmiRead(s, kQcomRepeaterStatus, &status);
            native_usb_stats[8] = status | (uint32_t)s.apid << 16;
            ok = ok && (status & kQcomRepeaterOk);
        }
    }
    Region *regions[] = {&core, &cnfg, &obs, &chn};
    for (Region *r : regions) if (r->map) r->map->release();
    return ok;
}
void phyInit() {
    for (const auto &w : kQcomEusb2Init) {
        volatile uint32_t *reg = gPhy.va + w.offset / 4;
        *reg = (*reg & ~(uint32_t)w.mask) | w.value;
        barrier();
    }
}
void resetAndInitEusb2Phy() {
    if (!gGcc.va || !gPhy.va) return;
    volatile uint32_t *phy = gGcc.va + 0x12000 / 4;
    *phy = *phy | 1u; barrier(); IODelay(150);
    *phy = *phy & ~1u; barrier(); IODelay(100);
    phyInit();
    IOSleep(2);
}
bool reinitEusb2ForRole(bool host) {
    // ShengPcie0Dxe.c ordering: set PM8550B F_CLK_19P2M_EN BEFORE pulsing GCC_QUSB2PHY_PRIM_BCR and eUSB2 PHY init.
    if (!gGcc.va || !gPhy.va || !repeater(false, host)) return false;
    resetAndInitEusb2Phy();
    return true;
}
// dwc3_qcom_select_utmi_clk: no PIPE clock until the QMP PHY runs.
void selectUtmiClock() {
    volatile uint32_t *cfg = gScratch.va + 0x8 / 4;
    *cfg = *cfg | 1u << 8; barrier(); IOSleep(1);
    *cfg = *cfg | 1u | 1u << 3; barrier(); IOSleep(1);
    *cfg = *cfg & ~(1u << 8); barrier();
}
// Select QMP PIPE clock path (ShengPcie0Dxe.c: clear QSCRATCH_GENERAL_CFG bits 0, 3, 8).
void selectPipeClock() {
    if (!gScratch.va) return;
    volatile uint32_t *cfg = gScratch.va + 0x8 / 4;
    *cfg = *cfg & ~((1u << 0) | (1u << 3) | (1u << 8));
    barrier();
}
void vbusOverride(bool on) {
    volatile uint32_t *ss = gScratch.va + 0x30 / 4, *hs = gScratch.va + 0x10 / 4;
    const uint32_t ssBits = 1u << 24, hsBits = 1u << 20 | 1u << 28;
    if (on) {*ss = *ss | ssBits; *hs = *hs | hsBits;} else {*ss = *ss & ~ssBits; *hs = *hs & ~hsBits;}
    barrier();
    native_usb_stats[10] = *hs;
}
// PS5169 retimer on i2c@a80000 (wrap 1 engine 0), address 0x28, reset GPIO 7 active low: the sequence of Linux ps5169.c for USB only.
uint32_t i2cRead(void *ctx, uint32_t reg) {return static_cast<volatile uint32_t *>(ctx)[reg / 4];}
void i2cWrite(void *ctx, uint32_t reg, uint32_t value) {static_cast<volatile uint32_t *>(ctx)[reg / 4] = value; barrier();}
bool i2cFinish(GeniI2c *bus, volatile uint32_t *se) {
    for (unsigned step = 0; step < 3; ++step) {
        for (unsigned i = 0; i < 2500; ++i) {
            const uint32_t status = se[GENI_M_IRQ_STATUS / 4];
            if (status) {
                if (status & GENI_M_TX_WATERMARK) se[GENI_TX_WATERMARK / 4] = 0;
                se[GENI_M_IRQ_CLEAR / 4] = status;
                const int result = geni_i2c_event(bus, status);
                if (result == GeniDone) return true;
                if (result == GeniFailed) return false;
            }
            IODelay(10);
        }
        const int result = geni_i2c_timeout(bus);
        if (result != GeniPending) return false;
    }
    return false;
}
bool retimerWrite(GeniI2c *bus, volatile uint32_t *se, uint8_t reg, uint8_t value) {
    return geni_i2c_start_write(bus, reg, value) == 0 && i2cFinish(bus, se);
}
bool retimerSetGpio7Locked(bool high) {
    Region tlmm = {};
    if (!mapRegion(tlmm, 0xf100000, 0x10000)) return false;
    tlmm.va[(7 * 0x1000 + 4) / 4] = high ? (1u << 1) : 0u; barrier();
    tlmm.va[(7 * 0x1000) / 4] = 1u << 9; barrier();
    tlmm.map->release();
    return true;
}
bool retimerWriteConfigTableLocked(bool hostMode) {
    volatile uint32_t *se = gRetimerSe.va;
    static const uint8_t table[][2] = {{0x8d, 1}, {0x90, 1}, {0x51, 0x87}, {0x50, 0x20}, {0x54, 0x11}, {0x5d, 0x66}, {0x52, 0x50}, {0x55, 0}, {0x56, 0},
        {0x57, 0}, {0x58, 0}, {0x59, 0}, {0x5a, 0}, {0x5b, 0}, {0x5e, 6}, {0x5f, 0}, {0x60, 0}, {0x61, 3}, {0x65, 0x40}, {0x66, 0}, {0x67, 3}, {0x75, 0x0c},
        {0x77, 0}, {0x78, 0x7c}};
    bool ok = retimerWrite(&gRetimerBus, se, 0x9d, 0x80);
    IOSleep(10);
    ok = ok && retimerWrite(&gRetimerBus, se, 0x9d, 0) && retimerWrite(&gRetimerBus, se, 0x40, 0x80);
    if (!hostMode) ok = ok && retimerWrite(&gRetimerBus, se, 0x04, 0x44); // disable U1 status Rx_Det in Device mode
    ok = ok && retimerWrite(&gRetimerBus, se, 0xa0, 2);
    for (const auto &row : table) ok = ok && retimerWrite(&gRetimerBus, se, row[0], row[1]);
    if (ok) gRetimerConfiguredHost = hostMode;
    return ok;
}
bool retimerEnsureReadyLocked(bool hostMode) {
    if (gRetimerReady && gRetimerSe.va) {
        if (!gRetimerPowered) {
            if (!retimerSetGpio7Locked(true)) return false;
            IOSleep(50);
            if (!retimerWriteConfigTableLocked(hostMode)) {
                (void)retimerSetGpio7Locked(false);
                native_usb_stats[32] = 8u << 16 | gRetimerId;
                return false;
            }
            gRetimerPowered = true;
        }
        return true;
    }
    Region tlmm = {};
    if (!mapRegion(tlmm, 0xf100000, 0x30000)) {native_usb_stats[32] = 1u << 16; return false;}
    if (!gRetimerSe.va && !mapRegion(gRetimerSe, 0xa80000, 0x4000)) {
        tlmm.map->release(); native_usb_stats[32] = 1u << 16; return false;
    }
    native_usb_stats[32] = 1u << 16;
    // Reset released, then wait out the part's start (ps5169.c: 50 ms after active pinctrl).
    tlmm.va[(7 * 0x1000 + 4) / 4] = 1u << 1; barrier();
    tlmm.va[(7 * 0x1000) / 4] = 1u << 9; barrier();
    // qup1_se0 on GPIO 28, 29 with pull up, the serial engine clock and wrap 1's bus clocks on (BRANCH_HALT_VOTED).
    tlmm.va[(28 * 0x1000) / 4] = 3u | 1u << 2; tlmm.va[(29 * 0x1000) / 4] = 3u | 1u << 2; barrier();
    tlmm.map->release();
    if (!sm8550_gcc_update32(gGcc.va + 0x52008 / 4, 0, 1u << 22 | 1u << 18 | 1u << 19 | 1u << 20 | 1u << 21)) {
        native_usb_stats[32] = 2u << 16;
        return false;
    }
    IOSleep(50);
    native_usb_stats[32] = 2u << 16;
    // Nothing brought this engine up before: geni_se_init, the clock from the DFS table's XO level, SCL at 100 kHz from a 19.2 MHz clock
    // (geni_i2c_clk_map_19p2mhz; the retimer takes up to 400 kHz, so this stays in spec if the level runs faster).
    volatile uint32_t *se = gRetimerSe.va;
    unsigned level = 8;
    for (unsigned i = 0; i < 8 && level == 8; ++i) {
        const uint32_t cfg = gGcc.va[(0x18010 + 0x1c + 4 * i) / 4];
        if (((cfg >> 8) & 7u) == 0 && (cfg & 31u) <= 1) level = i;
    }
    if (level == 8) {native_usb_stats[32] = 9u << 16; return false;}
    se[0x28 / 4] = se[0x28 / 4] | 0x7fu;                                        // CGC
    se[0xe30 / 4] = se[0xe30 / 4] | 0xfu;                                       // DMA clock gating
    se[0x24 / 4] = 0x7fu;                                                       // output control
    se[0x20 / 4] = 1u;                                                          // force default
    se[0xe18 / 4] = 0;                                                          // no GSI events
    se[0xe1c / 4] = se[0xe1c / 4] | 0xcu;                                       // M and S IRQ out of the FIFO block
    se[0x7c / 4] = level;
    se[GENI_CLK_CFG / 4] = 7u << 4 | 1u;
    se[GENI_SCL_COUNTERS / 4] = 10u << 20 | 12u << 10 | 26u;
    barrier();
    const GeniIo io = {i2cRead, i2cWrite, const_cast<uint32_t *>(se)};
    uint32_t config = 0;
    if (geni_i2c_prepare(&gRetimerBus, &io, 0x28, &config)) {native_usb_stats[32] = 3u << 16 | (config >> 24); return false;}
    uint32_t id = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (geni_i2c_start_read(&gRetimerBus, (uint8_t)(0xac + i)) || !i2cFinish(&gRetimerBus, se)) {native_usb_stats[32] = (4u + i) << 16; return false;}
        id |= (uint32_t)gRetimerBus.data << (8 * i);
    }
    gRetimerId = (uint16_t)id;
    native_usb_stats[32] = 6u << 16 | id;
    const bool ok = retimerWriteConfigTableLocked(hostMode);
    gRetimerReady = ok;
    gRetimerPowered = ok;
    if (!ok) native_usb_stats[32] = 8u << 16 | id;
    return ok;
}
bool retimerApplyModeLocked(uint8_t mode, bool reverse, bool hostMode = false) {
    if (mode == 0u) { // SAFE + GPIO 7 suspend (matching ps5169_notify_disconnect)
        if (!gRetimerReady || !gRetimerSe.va) return true;
        bool ok = true;
        if (gRetimerPowered) {
            volatile uint32_t *se = gRetimerSe.va;
            ok = retimerWrite(&gRetimerBus, se, 0x40, 0x80) &&
                 retimerWrite(&gRetimerBus, se, 0xa0, 0x02) &&
                 retimerWrite(&gRetimerBus, se, 0xa1, 0x00);
            (void)retimerSetGpio7Locked(false);
            gRetimerPowered = false;
        }
        gRetimerMode = 0u;
        native_usb_stats[32] = (ok ? 7u : 8u) << 16 | gRetimerId;
        return ok;
    }
    if (!retimerEnsureReadyLocked(hostMode)) return false;
    volatile uint32_t *se = gRetimerSe.va;
    bool ok = false;
    if (mode == 1u) { // USB3 only
        ok = retimerWrite(&gRetimerBus, se, 0x40, reverse ? 0xd0 : 0xc0) &&
             retimerWrite(&gRetimerBus, se, 0xa0, 0x02) &&
             retimerWrite(&gRetimerBus, se, 0xa1, 0x00);
    } else if (mode == 2u) { // 4-lane DP (Pin C/E)
        ok = retimerWrite(&gRetimerBus, se, 0x40, reverse ? 0xb0 : 0xa0) &&
             retimerWrite(&gRetimerBus, se, 0xa0, 0x00) &&
             retimerWrite(&gRetimerBus, se, 0xa1, 0x04);
    } else if (mode == 3u) { // USB3 + 2-lane DP (Pin D/F)
        ok = retimerWrite(&gRetimerBus, se, 0x40, reverse ? 0xf0 : 0xe0) &&
             retimerWrite(&gRetimerBus, se, 0xa0, 0x00) &&
             retimerWrite(&gRetimerBus, se, 0xa1, 0x04);
    }
    if (ok) gRetimerMode = mode;
    native_usb_stats[32] = (ok ? 7u : 8u) << 16 | gRetimerId;
    return ok;
}
bool retimerInit(bool reverse, bool hostMode = false) {
    // U1 Rx_Det suppression is device-only. Reload the table on a role
    // swap even if the cable did not move and GPIO7 stayed high.
    const bool changeRole = gRetimerReady && gRetimerPowered && gRetimerConfiguredHost != hostMode;
    if (changeRole && !retimerWriteConfigTableLocked(hostMode)) {
        native_usb_stats[32] = 8u << 16 | gRetimerId;
    } else if (retimerApplyModeLocked(1u, reverse, hostMode)) return true;
    // USB-only under the PHY mux lock. Cold init may have raised GPIO7,
    // and the final three mode writes can fail after the table was loaded.
    // Invalidate the programmed state even if the reset pin is unavailable.
    if (gRetimerSe.va && (!gRetimerReady || gRetimerPowered))
        (void)retimerSetGpio7Locked(false);
    gRetimerPowered = false;
    gRetimerMode = 0u;
    return false;
}
// QMP USB3/DP combo PHY at 0x88e8000 in USB 3 only mode: qmp_combo_com_init and qmp_combo_usb_power_on.
bool qmpInit(bool reverse) {
    if (!gQmpPhy.va && !mapRegion(gQmpPhy, 0x088e8000, 0x3000)) return false;
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(gQmpPhy.va);
    auto rd = [&](uint32_t o) {return *reinterpret_cast<volatile uint32_t *>(base + o);};
    auto wr = [&](uint32_t o, uint32_t v) {*reinterpret_cast<volatile uint32_t *>(base + o) = v; barrier();};
    volatile uint32_t *reset = gGcc.va + 0x50000 / 4, *dpReset = gGcc.va + 0x50004 / 4, *common = gGcc.va + 0x50008 / 4;
    *reset = *reset | 1u; *common = *common | 1u; barrier(); IODelay(150);
    *common = *common & ~1u; *dpReset = *dpReset & ~1u; *reset = *reset & ~1u; barrier(); IODelay(150);
    if (!rcg(0x39070, 0) || !branch(0x39060) || !branch(0x39064)) return false;
    if (!sm8550_gcc_update32(gGcc.va + 0x3906c / 4, 3u, 0) || // the pipe clock comes from the PHY
        !sm8550_gcc_update32(gGcc.va + 0x39068 / 4, 0, 1u)) return false;
    wr(kQmpComPower, rd(kQmpComPower) | 1u);
    wr(kQmpComResetOvrd, rd(kQmpComResetOvrd) | 0xfu);
    wr(kQmpComTypec, 1u << 1 | (reverse ? 1u : 0));                             // software port select
    wr(kQmpComMode, 1u);                                                        // USB3_MODE
    wr(kQmpComResetOvrd, rd(kQmpComResetOvrd) & ~0xcu);
    wr(kQmpComSwi, rd(kQmpComSwi) & ~3u);
    wr(kQmpComReset, rd(kQmpComReset) & ~1u);
    wr(kQmpPowerDown, rd(kQmpPowerDown) | 1u);
    for (const auto &w : kQmpUsb3Init) wr(w.offset, w.value);
    wr(kQmpReset, rd(kQmpReset) & ~1u);
    wr(kQmpStart, rd(kQmpStart) | 3u);
    bool ok = false;
    for (unsigned i = 0; i < 1000 && !ok; ++i) {ok = !(rd(kQmpStatus) & 1u << 6); if (!ok) IODelay(200);}
    native_usb_stats[33] = rd(kQmpStatus);
    return ok;
}
bool configureUsb3Locked(bool reverse, bool hostMode) {
    native_usb_stats[34] = reverse;
    if (!retimerInit(reverse, hostMode)) return false;
    if (qmpInit(reverse)) return true;
    // Never advertise a working retimer path while the PHY is not ready.
    (void)retimerApplyModeLocked(0u, false, hostMode);
    return false;
}
// The USB 3 path, or false for USB 2 only with the UTMI clock in place of the PIPE clock (a USB 2 cable still works on the former).
bool superSpeedInit(bool hostMode = false, bool muxHeld = false) {
    Region tlmm = {};
    if (!mapRegion(tlmm, 0xf100000, 0x10000)) return false;
    const bool reverse = tlmm.va[(11 * 0x1000 + 4) / 4] & 1u;                   // orientation-gpios, tlmm 11, active high
    tlmm.map->release();
    if (!muxHeld) IOLockLock(gPhyMuxLock);
    const bool ok = !gDpModeActive && configureUsb3Locked(reverse, hostMode);
    if (!muxHeld) IOLockUnlock(gPhyMuxLock);
    return ok;
}
Region gSmmu;
// Apple's controller driver does no cache maintenance: Apple's fabric is coherent. Here coherence comes from the SMMU's output
// attributes, as in Linux (dma-coherent, IOMMU_CACHE page tables): a stage 1 context with an identity map of DRAM in 1 GiB blocks,
// Normal write-back inner shareable. The bypass bank keeps device attributes and leaves this master non-coherent. No IOMapper:
// IODMACommand hands the physical address to the core, which the identity map turns back into the same address.
IOBufferMemoryDescriptor *gSmmuTable;
unsigned gSmmuBank, gSmmuPages;
bool gSmmuCoherentM0;
uint32_t gSmmuIdr2, gSmmuTcr2;
constexpr uint32_t kCbSctlr = 0x0, kCbTcr2 = 0x10, kCbTtbr0 = 0x20, kCbTtbr1 = 0x28, kCbTcr = 0x30, kCbMair0 = 0x38, kCbMair1 = 0x3c, kCbFsr = 0x58,
    kCbTlbiAsid = 0x610, kCbTlbSync = 0x7f0, kCbTlbStatus = 0x7f4;
bool smmuIdentity() {
    if (!mapRegion(gSmmu, kSmmu, 0xd0000)) return false;
    AppsSmmuLock guard;
    if (!guard.ready()) return false;
    const uint32_t idr0 = gSmmu.va[0x20 / 4], idr1 = gSmmu.va[0x24 / 4], idr2 = gSmmu.va[0x28 / 4];
    const uint32_t oas = (idr2 >> 4) & 7u;
    gSmmuIdr2 = idr2;
    unsigned groups = idr0 & 255;
    if (groups > 128) groups = 128;
    const unsigned banks = idr1 & 255, pages = 1u << (((idr1 >> 28) & 7) + 1);
    if ((idr1 >> 31) || !groups || banks < 2 || banks > 128 || pages > 128 || (pages + banks) * 4096u > 0xd0000u) return false;
    uint64_t used[2] = {};
    unsigned slot = 0xffffffffu;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = gSmmu.va[(0x800 + 4 * i) / 4];
        if (!(smr & 0x80000000u)) {if (slot == 0xffffffffu) slot = i; continue;}
        const uint32_t s2cr = gSmmu.va[(0xc00 + 4 * i) / 4];
        if (((smr ^ kSid) & 0xffff & ~((smr >> 16) & 0x7fff)) == 0) {IOLog("qcom-dwc3: stream already mapped %x %x\n", smr, s2cr); return false;}
        if (((s2cr >> 16) & 3) == 0) used[(s2cr & 127) / 64] |= 1ull << ((s2cr & 127) % 64);
    }
    if (slot == 0xffffffffu) return false;
    const bool useM0Coherent = (hostQuirksMask() & (1u << 15)) != 0u;
    // The last bank is the shared bypass bank. Take the highest bank no stream uses and no firmware left enabled.
    unsigned bank = 0xffffffffu;
    if (useM0Coherent) {
        for (unsigned b = banks - 1; b-- > 0;) {
            if ((used[b / 64] >> (b % 64)) & 1) continue;
            volatile uint32_t *cand = gSmmu.va + (pages + b) * 1024;
            if ((cand[0] & 0x61u) == 0u && cand[1] == 3u && cand[0x58 / 4] == 0u &&
                gSmmu.va[(0x1000 + 4 * b) / 4] == 0u && gSmmu.va[(0x1800 + 4 * b) / 4] == 0u) {
                bank = b;
                break;
            }
        }
    }
    if (bank == 0xffffffffu) {
        for (unsigned b = banks - 1; b-- > 0;) {
            if ((used[b / 64] >> (b % 64)) & 1) continue;
            if (gSmmu.va[(pages + b) * 1024] & 1u) continue;
            bank = b;
            break;
        }
    }
    if (bank == 0xffffffffu) return false;
    volatile uint32_t *cb = gSmmu.va + (pages + bank) * 1024;
    if (useM0Coherent) {
        // usb-host-quirks bit 15, off by default: translation off with coherent attributes instead of the identity table.
        cb[kCbSctlr / 4] = 0u;
        gSmmu.va[(0x1800 + 4 * bank) / 4] = 1u;                                  // CBA2R: AArch64
        gSmmu.va[(0x1000 + 4 * bank) / 4] = 0x0001f300u;                         // CBAR: S1+S2-bypass WB-RWA
        cb[kCbTcr2 / 4] = 0x60u;                                                 // TBI1|TBI0
        gSmmuTcr2 = cb[kCbTcr2 / 4];
        cb[kCbTtbr0 / 4] = 0u; cb[kCbTtbr0 / 4 + 1] = 0u;
        cb[kCbTtbr1 / 4] = 0u; cb[kCbTtbr1 / 4 + 1] = 0u;
        cb[kCbTcr / 4] = 0x80a000a0u;                                            // 4K, walks disabled
        cb[0x34 / 4] = 0u;                                                       // CONTEXTIDR
        cb[kCbMair0 / 4] = 0u; cb[kCbMair1 / 4] = 0u;
        cb[kCbFsr / 4] = cb[kCbFsr / 4];
        cb[kCbSctlr / 4] = 0x0a5f00e0u;                                          // M=0 coherent override
        barrier();
        gSmmu.va[(0xc00 + 4 * slot) / 4] = bank;
        barrier();
        gSmmu.va[(0x800 + 4 * slot) / 4] = 0x80000000u | kSid;
        barrier();
        gSmmu.va[0x70 / 4] = 0u;                                                 // TLBGSYNC
        for (unsigned i = 0; i < 10000 && (gSmmu.va[0x74 / 4] & 1u); ++i) IODelay(1);
        gSmmuCoherentM0 = true;
        native_usb_stats[7] = slot | bank << 16;
        gSmmuBank = bank; gSmmuPages = pages;
        const bool ok = (cb[kCbSctlr / 4] == 0x0a5f00e0u) && (gSmmu.va[(0xc00 + 4 * slot) / 4] & 255) == bank &&
                        gSmmu.va[(0x800 + 4 * slot) / 4] == (0x80000000u | kSid);
        if (!ok) IOLog("qcom-dwc3: SMMU M0 context readback %x %x %x\n", cb[kCbSctlr / 4], gSmmu.va[(0xc00 + 4 * slot) / 4], gSmmu.va[(0x800 + 4 * slot) / 4]);
        return ok;
    }
    gSmmuTable = IOBufferMemoryDescriptor::withOptions((IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, 4096, 4096);
    if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) return false;
    uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
    bzero(table, 4096);
    // T0SZ 28: 64 GiB, the walk starts at level 1. Blocks: AF, inner shareable, AP unprivileged read/write, attribute 0. Below 2 GiB
    // there is no DRAM, and a stray access should fault.
    for (uint64_t i = 2; i < 64; ++i) table[i] = i << 30 | 1ull << 10 | 3ull << 8 | 1ull << 6 | 1ull;
    for (uintptr_t at = reinterpret_cast<uintptr_t>(table); at < reinterpret_cast<uintptr_t>(table) + 4096; at += 64) __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    barrier();
    const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, 0);
    gSmmu.va[(0x1800 + 4 * bank) / 4] = 1;                                      // CBA2R: AArch64
    gSmmu.va[(0x1000 + 4 * bank) / 4] = 1u << 16 | 0xfu << 12 | 3u << 8;        // CBAR: stage 1 with stage 2 bypass
    cb[kCbTcr2 / 4] = oas | 7u << 15;                                           // PA matches IDR2.OAS, upstream sign extension
    gSmmuTcr2 = cb[kCbTcr2 / 4];
    cb[kCbTcr / 4] = 28u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23;            // walks cacheable inner shareable, 4 KiB, no TTBR1
    cb[kCbTtbr0 / 4] = (uint32_t)tablePa; cb[kCbTtbr0 / 4 + 1] = (uint32_t)(tablePa >> 32);
    cb[kCbTtbr1 / 4] = 0; cb[kCbTtbr1 / 4 + 1] = 0;
    cb[kCbMair0 / 4] = 0xff; cb[kCbMair1 / 4] = 0;                              // attribute 0: Normal write-back
    barrier();
    cb[kCbTlbiAsid / 4] = 0;
    cb[kCbTlbSync / 4] = 0;
    barrier();
    for (unsigned i = 0; i < 1000 && (cb[kCbTlbStatus / 4] & 1u); ++i) IODelay(10);
    cb[kCbFsr / 4] = cb[kCbFsr / 4];
    cb[kCbSctlr / 4] = 1u | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12;             // M, TRE, AFE, CFRE, ASIDPNE
    barrier();
    gSmmu.va[(0xc00 + 4 * slot) / 4] = bank;                                    // S2CR translate to the bank, then the match
    barrier();
    gSmmu.va[(0x800 + 4 * slot) / 4] = 0x80000000u | kSid;
    barrier();
    gSmmuCoherentM0 = false;
    native_usb_stats[7] = slot | bank << 16;
    gSmmuBank = bank; gSmmuPages = pages;
    const bool ok = (cb[kCbSctlr / 4] & 1u) && (gSmmu.va[(0xc00 + 4 * slot) / 4] & 255) == bank &&
                    gSmmu.va[(0x800 + 4 * slot) / 4] == (0x80000000u | kSid);
    if (!ok) IOLog("qcom-dwc3: SMMU context readback %x %x %x\n", cb[kCbSctlr / 4], gSmmu.va[(0xc00 + 4 * slot) / 4], gSmmu.va[(0x800 + 4 * slot) / 4]);
    return ok;
}
}  // namespace

// A controller's provider: a register window and the core interrupt, in the IOService terms IOFilterInterruptEventSource uses. Device and
// host have a nub each and share the one line: it goes to the nub of the role the core is in.
class QcomDwc3Nub;
constexpr uint32_t kXdciWindowBytes = 0x1000;
static QcomDwc3Nub *gActiveNub;
static bool gLineAttached, gLineInstalling;
static uint32_t gUsbMaskedEntries;
static IOSimpleLock *gUsbIrqLock;
struct UsbIrqGuard {
    IOInterruptState state;
    UsbIrqGuard() : state(IOSimpleLockLockDisableInterrupt(gUsbIrqLock)) {}
    ~UsbIrqGuard() { IOSimpleLockUnlockEnableInterrupt(gUsbIrqLock, state); }
    UsbIrqGuard(const UsbIrqGuard &) = delete;
    UsbIrqGuard &operator=(const UsbIrqGuard &) = delete;
};
class QcomDwc3Nub : public IOService {
    OSDeclareDefaultStructors(QcomDwc3Nub)
    IOInterruptAction action = nullptr;
    OSObject *target = nullptr;
    void *refcon = nullptr;
    bool enabled = false, retiring = false;
    unsigned inFlight = 0;
    // Called with no IRQ lock held. An interrupt handler may itself mask its
    // level source. Only a thread can wait for a captured callback to return.
    void drain() {
        while (__atomic_load_n(&inFlight, __ATOMIC_ACQUIRE)) IODelay(1);
    }
    static void primary(void *) {
        QcomDwc3Nub *self;
        IOInterruptAction callback;
        OSObject *owner;
        void *context;
        {
            UsbIrqGuard guard;
            self = gActiveNub;
            native_usb_stats[11] = native_usb_stats[11] + 1;
            // armcpu_spi_attach enables the GIC line before returning.
            if (!self || !self->enabled || !self->action) {
                ++gUsbMaskedEntries;
                armcpu_spi_mask(kIrq, true);
                return;
            }
            callback = self->action; owner = self->target; context = self->refcon;
            __atomic_add_fetch(&self->inFlight, 1u, __ATOMIC_RELAXED);
        }
        callback(owner, context, self, 0);
        __atomic_sub_fetch(&self->inFlight, 1u, __ATOMIC_RELEASE);
    }
    void updateLineLocked() {
        if (gActiveNub == this && gLineAttached) armcpu_spi_mask(kIrq, !enabled || !action);
    }
public:
    void reportStartup(bool started) {
        uint32_t seen, masked;
        bool armed;
        {
            UsbIrqGuard guard;
            seen = native_usb_stats[11];
            masked = gUsbMaskedEntries;
            armed = gActiveNub == this && enabled && action;
        }
        IOLog("qcom-dwc3: start=%u armed=%u irq=%u delivered=%u masked=%u\n",
              started ? 1u : 0u, armed ? 1u : 0u, seen, seen - masked, masked);
    }
    static void route(QcomDwc3Nub *nub) {
        // Only initial publish and then the role worker own the two nubs.
        QcomDwc3Nub *old;
        {
            UsbIrqGuard guard;
            old = gActiveNub;
            if (gLineAttached) armcpu_spi_mask(kIrq, true);
            gActiveNub = nub;
            if (nub) nub->updateLineLocked();
        }
        if (old && old != nub) old->drain();
    }
    IOReturn getInterruptType(int source, int *type) override {
        if (source != 0 || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source != 0 || !handler) return kIOReturnNoInterrupt;
        {
            UsbIrqGuard guard;
            if (action || retiring || gLineInstalling) return kIOReturnNoResources;
            if (gLineAttached) {
                target = owner; refcon = context; action = handler; enabled = false;
                updateLineLocked();
                return kIOReturnSuccess;
            }
            gLineInstalling = true;
        }
        // Installation takes the ArmCpu registration mutex and can raise an
        // interrupt synchronously. Neither path may run under gUsbIrqLock.
        const int rc = armcpu_spi_attach(kIrq, false, primary, nullptr, nullptr, nullptr);
        UsbIrqGuard guard;
        gLineInstalling = false;
        if (rc != kIOReturnSuccess) return kIOReturnNoResources;
        gLineAttached = true;
        armcpu_spi_mask(kIrq, true);
        target = owner; refcon = context; action = handler; enabled = false;
        return kIOReturnSuccess;
    }
    IOReturn unregisterInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        if (getPlatform()->atInterruptLevel()) return kIOReturnBusy;
        {
            UsbIrqGuard guard;
            if (retiring || gLineInstalling) return kIOReturnBusy;
            retiring = true;
            enabled = false;
            updateLineLocked();
        }
        drain();
        UsbIrqGuard guard;
        action = nullptr; target = nullptr; refcon = nullptr;
        retiring = false;
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        UsbIrqGuard guard;
        if (!action || retiring) return kIOReturnNotReady;
        enabled = true;
        updateLineLocked();
        return kIOReturnSuccess;
    }
    IOReturn disableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        {
            UsbIrqGuard guard;
            enabled = false;
            updateLineLocked();
        }
        if (!getPlatform()->atInterruptLevel()) drain();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Nub, IOService)

// The PM queue accepts requests before XDCI actually changes VBUS. Serialize
// just the device ownership and QSCRATCH writes, never a family or PHY call.
static IOLock *gRoleLock;
static bool gDeviceStackAllowed = true;
static bool gDeviceBusOn, gRoleDirty, gWakeOnDeviceIdle;
static unsigned gDeviceResets;
static int gRoleWanted;
static bool deviceIdleLocked() {return !gDeviceBusOn && !gDeviceResets;}
static void signalDeviceIdleLocked() {
    if (!deviceIdleLocked()) return;
    if (gWakeOnDeviceIdle) {
        gWakeOnDeviceIdle = false;
        gRoleDirty = true;
    }
    IOLockWakeup(gRoleLock, &gRoleWanted, false);
}
static IOReturn deviceBusPower(bool on) {
    IOLockLock(gRoleLock);
    if (on && !__atomic_load_n(&gDeviceStackAllowed, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gRoleLock);
        return kIOReturnNotReady;
    }
    // A duplicate OFF after the handoff must not touch the host's registers.
    if (on || gDeviceBusOn) vbusOverride(on);
    gDeviceBusOn = on;
    const unsigned slot = on ? 12u : 13u;
    native_usb_stats[slot] = native_usb_stats[slot] + 1;
    if (!on) signalDeviceIdleLocked();
    IOLockUnlock(gRoleLock);
    return kIOReturnSuccess;
}
static bool beginDeviceReset() {
    IOLockLock(gRoleLock);
    // stopDeviceController may need a reset before it can turn VBUS off.
    const bool allowed = gDeviceBusOn || __atomic_load_n(&gDeviceStackAllowed, __ATOMIC_ACQUIRE);
    if (allowed) ++gDeviceResets;
    IOLockUnlock(gRoleLock);
    return allowed;
}
static void endDeviceReset() {
    IOLockLock(gRoleLock);
    --gDeviceResets;
    signalDeviceIdleLocked();
    IOLockUnlock(gRoleLock);
}
class QcomDwc3Xdci : public AppleUSBXDCI {
    OSDeclareDefaultStructors(QcomDwc3Xdci)
    uint32_t read(uint32_t offset) {return (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4];}
    void write(uint32_t offset, uint32_t value) {(*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4] = value; barrier();}
public:
    bool start(IOService *provider) override {
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!map) return false;
        const uint64_t address = map->getVirtualAddress();
        if (!address || (address & 3u) || map->getLength() < kXdciWindowBytes) {
            map->release();
            return false;
        }
        *reinterpret_cast<IOMemoryMap **>(self + 0x448) = map;
        *reinterpret_cast<uint64_t *>(self + 0x450) = address;
        return AppleUSBXDCI::start(provider);
    }
    // True keeps the family's already selected configuration list (IOUSBDeviceController builds it when this is false): Apple's SoC
    // classes answer from their IOPort transport object, and this class has none. The USB 3 descriptors follow the speed instead.
    bool XDCI_KEEP_CONFIGURATIONS() override {return false;}
    bool XDCI_TRANSPORT_ACTIVE() override {return true;}
    // The power the family asks for at each change, including when configd's description starts the stack: off while the host role has the core.
    uint32_t XDCI_DESIRED_POWER() override {return __atomic_load_n(&gDeviceStackAllowed, __ATOMIC_ACQUIRE) ? AppleUSBXDCI::XDCI_DESIRED_POWER() : 0;}
    IOReturn XDCI_POWER_ON() override {
        const IOReturn result = deviceBusPower(true);
        if (result == kIOReturnSuccess) {
            IOLockLock(gRoleLock);
            if (gDeviceBusOn && !gDeviceResets && __atomic_load_n(&gDeviceStackAllowed, __ATOMIC_ACQUIRE))
                native_usb_stats[15] = read(0x70c);
            IOLockUnlock(gRoleLock);
        }
        return result;
    }
    IOReturn XDCI_POWER_OFF() override {
        return deviceBusPower(false);
    }
    // One event buffer and interrupter; the Linux driver has one as well. The scale and the periodic count are read in the reset.
    void XDCI_PARAMETERS() override {
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        fields[0] = 1; fields[1] = 0; fields[2] = 4; fields[3] = 4;
    }
    IOReturn XDCI_CONTROLLER_RESET() override {
        if (!beginDeviceReset()) return kIOReturnNotReady;
        const IOReturn result = resetDeviceController();
        endDeviceReset();
        return result;
    }
    IOReturn resetDeviceController() {
        const IOReturn result = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
        native_usb_stats[14] = (uint32_t)result;
        if (result != kIOReturnSuccess) return result;
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        // dwc3_core_setup_global_control keeps the power down scale the hardware resets to when there is no suspend clock.
        const uint32_t gctl = read(0x110);
        fields[1] = gctl >> 19;
        write(0x110, (gctl & ~(3u << 12)) | 2u << 12);
        // dwc3_gadget_setup_nump: RAM2 bytes less 24 for the event overhead and 16 per setup, in 1 KiB packets, at most 16.
        const uint32_t hw0 = read(0x140), hw6 = read(0x158), hw7 = read(0x15c);
        const uint32_t mdwidth = ((hw0 >> 8) & 0xffu) | ((hw6 >> 8) & 3u) << 8;
        const uint32_t ram2 = hw7 >> 16;
        uint32_t nump = ram2 * mdwidth / 8 > 40 ? (ram2 * mdwidth / 8 - 40) / 1024 : 1;
        fields[2] = nump > 16 ? 16 : nump ? nump : 1;
        native_usb_stats[2] = hw0; native_usb_stats[3] = read(0x14c); native_usb_stats[4] = hw7;
        // snps,dis_u2_susphy_quirk, snps,dis_enblslpm_quirk: this board never suspends the eUSB2 PHY clock from the core.
        write(0x200, read(0x200) & ~(1u << 6 | 1u << 8));
        write(0x2c0, read(0x2c0) & ~(1u << 17));
        if (!gSuperSpeed || (__atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE) && __atomic_load_n(&gDpFourLane, __ATOMIC_ACQUIRE))) {
            write(0x700, read(0x700) & ~7u);   // High speed
        }
        native_usb_stats[16] = read(0x700); native_usb_stats[17] = read(0x110); native_usb_stats[18] = read(0x200);
        return result;
    }
    // Bandwidth accounting of Apple's fabric: nothing to vote for on this SoC, the SN2 vote covers the peak.
    // The family's power states: 4 starts the bus (the cable-connected path of Apple's SoC classes), 0 takes it off.
    IOReturn cable(bool connected) {return changePowerStateTo(connected ? 4 : 0);}
    uint32_t XDCI_PERIODIC_USAGE() override {return *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x58c) != 0;}
    void XDCI_PERIODIC_SET(uint32_t) override {}
};
OSDefineMetaClassAndStructors(QcomDwc3Xdci, AppleUSBXDCI)

Region gGlobals, gXhciRegs;
volatile bool gHostRoleActive;
volatile uint32_t gCoreTransitioning;
struct XhciDiagStats {
    volatile uint32_t secAttached, secPolls, secProgress, secSkip, secFastPolls, secDrains;
    volatile uint32_t normIman, isoIman;
    volatile uint64_t normBefore, normAfter, isoBefore, isoAfter;
    volatile uint32_t dbCmd, dbEp0, dbLastSlot, dbLastTarget;
    volatile uint32_t dbLastRc;
} gXhciDiag;
// The interrupter code below is built only when the class layout names those methods; without it these stay unused.
[[maybe_unused]] static volatile uint64_t gXhciLastDbAbs;
static inline uint64_t readReg64LoHi(const volatile uint32_t *at) {
    const uint64_t low = at[0];
    return low | (static_cast<uint64_t>(at[1]) << 32);
}
static inline bool readDmaWords(uint64_t pa, uint32_t out[4]) {
    if (!pa || (pa & 3u) || ((pa & 0xfffu) > 4096u - 16u)) return false;
    if (!pmap_valid_address(pa)) return false;
    const vm_offset_t kv = phystokv(pa);
    if (!kv) return false;
    __asm__ volatile("dmb oshld" ::: "memory");
    memcpy(out, reinterpret_cast<const void *>(kv), 16);
    return true;
}
static uint32_t gHostQuirksApplied;
static bool gXhciLoHi;
static bool gXhciMixed64;
static bool gPortU3Guard = true;
extern "C" volatile uint32_t armdt_platform_pm_tree __attribute__((weak_import));
static inline bool platformPowerTree() {return &armdt_platform_pm_tree && armdt_platform_pm_tree != 0u;}
static bool gUsbSsDisabled;
static bool gUsbHostOnly;
static bool gUsbMaxIntrs1;
static uint32_t gCnrSts = 0xffffffffu;
static uint32_t gCnrMs;
static uint32_t gHostPowerForced, gHostPortPmForced, gHostPortPmReassert, gHostPortsSeen, gHostHubsSeen, gHostDevsSeen, gHostClassPmForced;
static volatile uint32_t gPortU3Blocked, gDbU3Saw, gPortWriteCount;
struct PortWriteEntry {
    uint32_t port, oldVal, reqVal, finalVal;
};
static PortWriteEntry gPortWriteLog[6];
static uint32_t gLastIr1Event[4];
static uint32_t gLastIr1Idx;
struct XhciFailSnap {
    uint32_t count, idx, p1, p2;
    uint32_t ev[4], trb[4], trb1[4], trb2[4], slot[4], ep0[4];
    uint8_t haveTrb, haveTrb1, haveTrb2, haveSlot, haveEp0;
};
static XhciFailSnap gFirstFail, gLastFail, gPreFail, gStuckEp0;
[[maybe_unused]] static uint32_t gFailCount, gPreFailCount;
[[maybe_unused]] static uint32_t gLastEp0Db, gLastEp0Prog, gStuckPolls;
[[maybe_unused]] static uint64_t readSlotDevCtx(uint64_t dcbaaBase, uint32_t slot) {
    if (!dcbaaBase || !slot || slot > 63u) return 0;
    const uint64_t entryPa = dcbaaBase + 8ull * slot;
    uint32_t pair[4];
    if (!readDmaWords(entryPa & ~15ull, pair)) return 0;
    const unsigned base = (entryPa & 8ull) ? 2u : 0u;
    return static_cast<uint64_t>(pair[base]) | (static_cast<uint64_t>(pair[base + 1u]) << 32);
}
[[maybe_unused]] static void readTrbChain3(uint64_t pa, XhciFailSnap &snap) {
    const uint64_t aligned = pa & ~15ull;
    if (readDmaWords(aligned, snap.trb)) snap.haveTrb = 1u;
    if (readDmaWords(aligned + 16ull, snap.trb1)) snap.haveTrb1 = 1u;
    if (readDmaWords(aligned + 32ull, snap.trb2)) snap.haveTrb2 = 1u;
}
static bool readRingLastEvent(const volatile uint32_t *ir, uint32_t &outIdx, uint32_t outEv[4]) {
    if (!ir || (ir[2] & 0xffffu) < 1u) return false;
    const uint64_t erst = readReg64LoHi(ir + 4) & ~63ull;
    uint32_t seg[4];
    if (!readDmaWords(erst, seg)) return false;
    const uint64_t base = static_cast<uint64_t>(seg[0]) | (static_cast<uint64_t>(seg[1]) << 32);
    const uint32_t len = seg[2] & 0xffffu;
    const uint64_t erdp = readReg64LoHi(ir + 6) & ~15ull;
    if (!base || len < 16u || len > 4096u || erdp < base || erdp - base >= 16ull * len) return false;
    uint32_t idx = static_cast<uint32_t>((erdp - base) / 16u);
    idx = idx ? (idx - 1u) : (len - 1u);
    if (!readDmaWords(base + 16ull * idx, outEv)) return false;
    outIdx = idx;
    return true;
}

// Host mode: Apple's xHCI driver as it is on a PCI controller, with what Linux's dwc3 host glue requires of the core.
class QcomDwc3Xhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(QcomDwc3Xhci)
#if defined(QCOM_DWC3_HAS_XHCI_INTR_HOOKS)
    IOTimerEventSource *secondaryTimer = nullptr;
    IOFilterInterruptEventSource *secondaryIsoSource = nullptr;
    uint64_t lastActivityAbs = 0;
    uint64_t idleWindowAbs = 0;

    static bool secondaryIsoFilter(OSObject *owner, IOFilterInterruptEventSource *) {
        auto *host = static_cast<QcomDwc3Xhci *>(owner);
        if (!host || host->isInactive() || !gHostRoleActive || !gXhciRegs.va || host->getPowerState() != 3) return false;
        return false;
    }

    static void secondaryIsoAction(OSObject *owner, IOInterruptEventSource *source, int count) {
        auto *host = static_cast<QcomDwc3Xhci *>(owner);
        if (!host || host->isInactive() || !gHostRoleActive || !gXhciRegs.va || host->getPowerState() != 3) return;
        host->AppleUSBXHCI::isochronousInterrupt(source, count);
    }

    static void secondaryTimerAction(OSObject *owner, IOTimerEventSource *timer) {
        auto *host = static_cast<QcomDwc3Xhci *>(owner);
        if (!host || host->isInactive() || !__atomic_load_n(&gXhciDiag.secAttached, __ATOMIC_ACQUIRE)) return;
        bool progress = false;
        if (gXhciRegs.va && gHostRoleActive && host->getPowerState() == 3) progress = host->serviceSecondaryInterrupts();
        if (!host->isInactive() && __atomic_load_n(&gXhciDiag.secAttached, __ATOMIC_ACQUIRE) && timer) {
            const uint64_t now = mach_absolute_time();
            if (progress) host->lastActivityAbs = now;
            const uint64_t dbAbs = __atomic_load_n(&gXhciLastDbAbs, __ATOMIC_ACQUIRE);
            const uint64_t latest = dbAbs > host->lastActivityAbs ? dbAbs : host->lastActivityAbs;
            const bool fast = latest != 0ull && now >= latest && (now - latest) < host->idleWindowAbs;
            if (fast) {
                __atomic_fetch_add(&gXhciDiag.secFastPolls, 1u, __ATOMIC_RELAXED);
                timer->setTimeoutUS(100);
            } else {
                timer->setTimeoutMS(4);
            }
        }
    }

    bool serviceSecondaryInterrupts() {
        const auto *regs = gXhciRegs.va;
        if (!regs || !gHostRoleActive || __atomic_load_n(&gCoreTransitioning, __ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&gXhciDiag.secSkip, 1u, __ATOMIC_RELAXED);
            return false;
        }
        __atomic_fetch_add(&gXhciDiag.secPolls, 1u, __ATOMIC_RELAXED);
        const uint32_t runtimeOffset = regs[0x18 / 4] & ~31u;
        const uint32_t count = (regs[1] >> 8) & 0x7ffu;
        if (runtimeOffset < 0x20 || runtimeOffset > 0x8000 - 0x80 || count < 2) return false;
        const auto *normal = regs + (runtimeOffset + 0x40) / 4;
        const auto *iso = regs + (runtimeOffset + 0x60) / 4;
        const bool normalReady = (normal[2] & 0xffffu) != 0;
        const bool isoReady = count > 2 && (iso[2] & 0xffffu) != 0;
        const uint64_t normalBefore = normalReady ? readReg64LoHi(normal + 6) : 0;
        const uint64_t isoBefore = isoReady ? readReg64LoHi(iso + 6) : 0;
        gXhciDiag.normIman = normalReady ? normal[0] : 0;
        gXhciDiag.isoIman = isoReady ? iso[0] : 0;
        gXhciDiag.normBefore = normalBefore;
        gXhciDiag.isoBefore = isoBefore;
        // Pre-ioInterrupt peek on ir1 to capture SETUP/DATA/STATUS TRBs and Cycle bits before AppleUSBXHCI retires them.
        const uint32_t capLen = regs[0] & 0xffu;
        const uint32_t hcc1 = regs[0x10 / 4];
        const uint32_t maxSlots = regs[1] & 0xffu;
        const volatile uint32_t *op = (capLen >= 0x20u && capLen <= 0x100u && !(capLen & 3u)) ? (regs + capLen / 4) : nullptr;
        if (normalReady && (normal[2] & 0xffffu) >= 1u) {
            const uint64_t erst = readReg64LoHi(normal + 4) & ~63ull;
            uint32_t seg[4];
            if (readDmaWords(erst, seg)) {
                const uint64_t base = static_cast<uint64_t>(seg[0]) | (static_cast<uint64_t>(seg[1]) << 32);
                const uint32_t len = seg[2] & 0xffffu;
                const uint64_t erdp = normalBefore & ~15ull;
                if (base && len >= 16u && len <= 4096u && erdp >= base && erdp - base < 16ull * len) {
                    const uint32_t curIdx = static_cast<uint32_t>((erdp - base) / 16u);
                    uint32_t pev[4];
                    if (readDmaWords(erdp, pev)) {
                        const uint32_t evType = (pev[3] >> 10) & 63u;
                        const uint32_t cc = pev[2] >> 24;
                        if (evType == 32u && cc != 1u && cc != 13u && cc != 21u && !gPreFail.count) {
                            XhciFailSnap snap = {};
                            snap.idx = curIdx;
                            memcpy(snap.ev, pev, 16);
                            const uint64_t trbPa = static_cast<uint64_t>(pev[0]) | (static_cast<uint64_t>(pev[1]) << 32);
                            readTrbChain3(trbPa, snap);
                            if (op) {
                                snap.p1 = op[0x400 / 4];
                                snap.p2 = op[0x410 / 4];
                                const uint32_t slot = pev[3] >> 24;
                                const uint64_t dcbaaBase = readReg64LoHi(op + 0x30 / 4) & ~63ull;
                                if (slot >= 1u && slot <= maxSlots) {
                                    const uint64_t devCtx = readSlotDevCtx(dcbaaBase, slot);
                                    const uint32_t stride = (hcc1 & (1u << 2)) ? 64u : 32u;
                                    if (devCtx && !(devCtx & 63u)) {
                                        if (readDmaWords(devCtx, snap.slot)) snap.haveSlot = 1u;
                                        if (readDmaWords(devCtx + stride, snap.ep0)) snap.haveEp0 = 1u;
                                    }
                                }
                            }
                            snap.count = ++gPreFailCount;
                            gPreFail = snap;
                        }
                    }
                }
            }
        }
        // SM8550 routes a single SPI (kIrq) to Interrupter 0. Service the normal (1) and isochronous (2) rings on the xHCI work loop.
        if (isoReady && secondaryIsoSource) {
            secondaryIsoFilter(this, secondaryIsoSource);
            secondaryIsoAction(this, secondaryIsoSource, 0);
        }
        if (normalReady) {
            uint64_t passBefore = normalBefore;
            for (uint32_t pass = 0; pass < 16u; ++pass) {
                AppleUSBXHCI::ioInterrupt(nullptr, 0);
                const uint64_t passAfter = readReg64LoHi(normal + 6);
                if (!((passBefore ^ passAfter) & ~15ull) && !(normal[0] & 1u)) break;
                __atomic_fetch_add(&gXhciDiag.secDrains, 1u, __ATOMIC_RELAXED);
                passBefore = passAfter;
            }
        }
        const uint64_t normalAfter = normalReady ? readReg64LoHi(normal + 6) : 0;
        const uint64_t isoAfter = isoReady ? readReg64LoHi(iso + 6) : 0;
        gXhciDiag.normAfter = normalAfter;
        gXhciDiag.isoAfter = isoAfter;
        if (((normalBefore ^ normalAfter) & ~15ull) || ((isoBefore ^ isoAfter) & ~15ull)) {
            __atomic_fetch_add(&gXhciDiag.secProgress, 1u, __ATOMIC_RELAXED);
            if (((normalBefore ^ normalAfter) & ~15ull) && (normal[2] & 0xffffu) >= 1u) {
                const uint64_t erst = readReg64LoHi(normal + 4) & ~63ull;
                uint32_t seg[4];
                if (readDmaWords(erst, seg)) {
                    const uint64_t base = static_cast<uint64_t>(seg[0]) | (static_cast<uint64_t>(seg[1]) << 32);
                    const uint32_t len = seg[2] & 0xffffu;
                    const uint64_t erdp = normalAfter & ~15ull;
                    if (base && len >= 16u && len <= 4096u && erdp >= base && erdp - base < 16ull * len) {
                        const uint32_t endIdx = static_cast<uint32_t>((erdp - base) / 16u);
                        const uint64_t prev = normalBefore & ~15ull;
                        uint32_t steps = 1u;
                        uint32_t startIdx = endIdx ? (endIdx - 1u) : (len - 1u);
                        if (prev >= base && prev - base < 16ull * len) {
                            const uint32_t prevIdx = static_cast<uint32_t>((prev - base) / 16u);
                            const uint32_t delta = (endIdx + len - prevIdx) % len;
                            if (delta > 0u) {
                                steps = delta > 16u ? 16u : delta;
                                startIdx = (endIdx + len - steps) % len;
                            }
                        }
                        for (uint32_t s = 0; s < steps; ++s) {
                            const uint32_t idx = (startIdx + s) % len;
                            uint32_t ev[4];
                            if (!readDmaWords(base + 16ull * idx, ev)) continue;
                            gLastIr1Idx = idx;
                            memcpy(gLastIr1Event, ev, 16);
                            const uint32_t evType = (ev[3] >> 10) & 63u;
                            const uint32_t cc = ev[2] >> 24;
                            if (evType == 32u && cc != 1u && cc != 13u && cc != 21u) {
                                XhciFailSnap snap = {};
                                snap.idx = idx;
                                memcpy(snap.ev, ev, 16);
                                const uint64_t trbPa = static_cast<uint64_t>(ev[0]) | (static_cast<uint64_t>(ev[1]) << 32);
                                readTrbChain3(trbPa, snap);
                                if (op) {
                                    snap.p1 = op[0x400 / 4];
                                    snap.p2 = op[0x410 / 4];
                                    const uint32_t slot = ev[3] >> 24;
                                    const uint64_t dcbaaBase = readReg64LoHi(op + 0x30 / 4) & ~63ull;
                                    if (slot >= 1u && slot <= maxSlots) {
                                        const uint64_t devCtx = readSlotDevCtx(dcbaaBase, slot);
                                        const uint32_t stride = (hcc1 & (1u << 2)) ? 64u : 32u;
                                        if (devCtx && !(devCtx & 63u)) {
                                            if (readDmaWords(devCtx, snap.slot)) snap.haveSlot = 1u;
                                            if (readDmaWords(devCtx + stride, snap.ep0)) snap.haveEp0 = 1u;
                                        }
                                    }
                                }
                                snap.count = ++gFailCount;
                                gLastFail = snap;
                                if (!gFirstFail.count) gFirstFail = snap;
                            }
                        }
                    }
                }
            }
        }
        // Stuck-EP0 snapshot (captures live USB 2.0 SETUP/DATA/STATUS TRBs when ir1 never advances).
        const uint32_t curDbEp0 = gXhciDiag.dbEp0;
        const uint32_t curProg = gXhciDiag.secProgress;
        if (curDbEp0 && (curDbEp0 != gLastEp0Db || curProg != gLastEp0Prog)) {
            gLastEp0Db = curDbEp0;
            gLastEp0Prog = curProg;
            gStuckPolls = 0u;
        } else if (curDbEp0 && curProg == gLastEp0Prog && gStuckPolls < 60u) {
            if (++gStuckPolls == 50u && op) {
                XhciFailSnap snap = {};
                snap.p1 = op[0x400 / 4];
                snap.p2 = op[0x410 / 4];
                const uint64_t dcbaaBase = readReg64LoHi(op + 0x30 / 4) & ~63ull;
                const uint64_t devCtx = readSlotDevCtx(dcbaaBase, 1u);
                const uint32_t stride = (hcc1 & (1u << 2)) ? 64u : 32u;
                if (devCtx && !(devCtx & 63u)) {
                    if (readDmaWords(devCtx, snap.slot)) snap.haveSlot = 1u;
                    if (readDmaWords(devCtx + stride, snap.ep0)) {
                        snap.haveEp0 = 1u;
                        const uint64_t deq = (static_cast<uint64_t>(snap.ep0[2]) & ~15ull) | (static_cast<uint64_t>(snap.ep0[3]) << 32);
                        readTrbChain3(deq, snap);
                    }
                }
                snap.count = curDbEp0;
                snap.idx = curProg;
                gStuckEp0 = snap;
            }
        }
        return (((normalBefore ^ normalAfter) & ~15ull) != 0ull) || (((isoBefore ^ isoAfter) & ~15ull) != 0ull);
    }
#endif
public:
#if defined(QCOM_DWC3_HAS_XHCI_INTR_HOOKS)
    bool start(IOService *provider) override {
        if (!AppleUSBXHCI::start(provider)) return false;
        nanoseconds_to_absolutetime(20000000ULL, &idleWindowAbs);
        lastActivityAbs = mach_absolute_time();
        if (gUsbMaxIntrs1) {
            __atomic_store_n(&gXhciDiag.secAttached, 0u, __ATOMIC_RELEASE);
            return true;
        }
        IOWorkLoop *loop = getWorkLoop();
        secondaryIsoSource = IOFilterInterruptEventSource::filterInterruptEventSource(
            this, secondaryIsoAction, secondaryIsoFilter, nullptr, 2);
        secondaryTimer = IOTimerEventSource::timerEventSource(this, secondaryTimerAction);
        if (!loop || !secondaryIsoSource || !secondaryTimer ||
            loop->addEventSource(secondaryIsoSource) != kIOReturnSuccess ||
            loop->addEventSource(secondaryTimer) != kIOReturnSuccess) {
            if (secondaryTimer && secondaryTimer->getWorkLoop()) secondaryTimer->getWorkLoop()->removeEventSource(secondaryTimer);
            if (secondaryIsoSource && secondaryIsoSource->getWorkLoop()) secondaryIsoSource->getWorkLoop()->removeEventSource(secondaryIsoSource);
            OSSafeReleaseNULL(secondaryTimer);
            OSSafeReleaseNULL(secondaryIsoSource);
            __atomic_store_n(&gXhciDiag.secAttached, 0u, __ATOMIC_RELEASE);
            AppleUSBXHCI::stop(provider);
            return false;
        }
        __atomic_store_n(&gXhciDiag.secAttached, 1u, __ATOMIC_RELEASE);
        secondaryTimer->setTimeoutMS(4);
        return true;
    }

    void stop(IOService *provider) override {
        __atomic_store_n(&gXhciDiag.secAttached, 0u, __ATOMIC_RELEASE);
        if (secondaryTimer) {
            secondaryTimer->disable();
            secondaryTimer->cancelTimeout();
            if (IOWorkLoop *loop = secondaryTimer->getWorkLoop()) loop->removeEventSource(secondaryTimer);
            OSSafeReleaseNULL(secondaryTimer);
        }
        if (secondaryIsoSource) {
            secondaryIsoSource->disable();
            if (IOWorkLoop *loop = secondaryIsoSource->getWorkLoop()) loop->removeEventSource(secondaryIsoSource);
            OSSafeReleaseNULL(secondaryIsoSource);
        }
        AppleUSBXHCI::stop(provider);
    }

    IOReturn ringDoorbell(uint32_t slot, uint32_t target) override {
        if (slot != 0u && gXhciRegs.va) {
            const uint32_t capLen = gXhciRegs.va[0] & 0xffu;
            if (capLen >= 0x20u && capLen <= 0x100u && !(capLen & 3u)) {
                volatile uint32_t *op = gXhciRegs.va + capLen / 4;
                const uint32_t p1 = op[0x400 / 4];
                const uint32_t p2 = op[0x410 / 4];
                const bool p1U3 = ((p1 & 3u) == 3u) && (((p1 >> 5) & 0xfu) == 3u);
                const bool p2U3 = ((p2 & 3u) == 3u) && (((p2 >> 5) & 0xfu) == 3u);
                if (p1U3 || p2U3) {
                    __atomic_fetch_add(&gDbU3Saw, 1u, __ATOMIC_RELAXED);
                    if (gPortU3Guard && p2U3) {
                        op[0x410 / 4] = (p2 & 0x0e00c200u) | (1u << 16);
                        barrier();
                        IODelay(200);
                    }
                }
            }
        }
        __asm__ volatile("dmb oshst" ::: "memory");
        const IOReturn result = AppleUSBXHCI::ringDoorbell(slot, target);
        if (result == kIOReturnSuccess && gXhciRegs.va) {
            const uint32_t base = gXhciRegs.va[0x14 / 4] & ~3u;
            const uint32_t slots = gXhciRegs.va[1] & 0xffu;
            if (slot <= slots && base >= 0x20 && base <= 0x7ffc - slot * 4) {
                (void)gXhciRegs.va[base / 4 + slot];
            }
        }
        if (result == kIOReturnSuccess) __atomic_store_n(&gXhciLastDbAbs, mach_absolute_time(), __ATOMIC_RELEASE);
        if (!slot) __atomic_fetch_add(&gXhciDiag.dbCmd, 1u, __ATOMIC_RELAXED);
        else if ((target & 0xffu) == 1u) __atomic_fetch_add(&gXhciDiag.dbEp0, 1u, __ATOMIC_RELAXED);
        gXhciDiag.dbLastSlot = slot;
        gXhciDiag.dbLastTarget = target;
        gXhciDiag.dbLastRc = static_cast<uint32_t>(result);
        return result;
    }
#endif
    // Once the ports exist the family leaves the controller's power to them, and an idle port lets it fall to off: a halted controller reports
    // no attach, and what wakes it on Apple's hardware is the Type-C transport's cable report, which this class does not have. The role follows
    // the port manager, so this controller exists only with a peripheral on the cable: kPowerStateOn for as long as it exists.
    uint32_t XHCI_DESIRED_POWER() override {return 3;}
    // write-64-hi-lo-quirk: a 64-bit register is two 32-bit accesses, the high half written first.
#if defined(XHCI_READ32)
    uint32_t XHCI_READ32(void *base, uint32_t offset) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        uint32_t val = *at;
        if (gUsbMaxIntrs1) {
            const uint32_t rel = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(base)) + offset) & 0x3fffu;
            if (rel == 0x4u) val = (val & ~(0x7ffu << 8)) | (1u << 8);
        }
        return val;
    }
#endif
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint64_t low = at[0];
        return low | (uint64_t)at[1] << 32;
    }
#if defined(XHCI_WRITE32)
    void XHCI_WRITE32(void *base, uint32_t offset, uint32_t value) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint32_t rel = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(base)) + offset) & 0x3fffu;
        uint32_t finalVal = value;
        if (rel == 0x420u || rel == 0x430u) {
            const uint32_t oldVal = *at;
            const bool activeConn = (oldVal & 3u) == 3u;
            const bool reqSuspendU3 = ((value & (1u << 9)) != 0u) && ((value & (1u << 16)) != 0u) && (((value >> 5) & 0xfu) == 3u);
            if (gPortU3Guard && activeConn && reqSuspendU3) {
                finalVal = value & ~(1u << 16);
                __atomic_fetch_add(&gPortU3Blocked, 1u, __ATOMIC_RELAXED);
            }
            const uint32_t idx = __atomic_fetch_add(&gPortWriteCount, 1u, __ATOMIC_RELAXED) % 6u;
            gPortWriteLog[idx] = {(rel == 0x420u) ? 1u : 2u, oldVal, value, finalVal};
        }
        *at = finalVal;
        barrier();
    }
#endif
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        bool writeLoFirst = gXhciLoHi;
        if (gXhciMixed64) {
            const uint32_t rel = static_cast<uint32_t>(offset & 0x3fffu);
            const uint32_t rts = gXhciRegs.va ? (gXhciRegs.va[0x18 / 4] & ~0x1fu) : 0x1000u;
            const bool isErstba = (rts != 0u) && (rel >= rts + 0x20u) && (((rel - rts) & 0x1fu) == 0x10u);
            writeLoFirst = !isErstba;
        }
        if (writeLoFirst) {
            at[0] = (uint32_t)value;
            barrier();
            at[1] = (uint32_t)(value >> 32);
        } else {
            at[1] = (uint32_t)(value >> 32);
            barrier();
            at[0] = (uint32_t)value;
        }
        barrier();
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Xhci, AppleUSBXHCI)

namespace {
bool bringUp() {
    stage(1);
    if (!gPhyMuxLock) gPhyMuxLock = IOLockAlloc();
    if (!gPhyMuxLock) {stage(-1); return false;}
    if (!mapRegion(gGcc, kGcc, 0x1f0000) || !mapRegion(gTcsrMap, kTcsr, 0x1000) || !mapRegion(gPhy, kPhy, 0x1000) ||
        !mapRegion(gScratch, kQscratch & ~0xfffull, 0x1000)) {stage(-1); return false;}
    gScratch.va += (kQscratch & 0xfff) / 4;
    stage(2);
    if (!powerRails()) {stage(-2); return false;}
    stage(3);
    if (!gdsc(0x50018, 6) || !gdsc(0x39004, 5)) {stage(-3); return false;}
    stage(4);
    if (!clocksAndResets()) {stage(-4); return false;}
    stage(5);
    if (!smmuIdentity()) {stage(-5); return false;}
    stage(6);
    gUsbHostOnly = usbHostOnlyArg();
    gUsbMaxIntrs1 = usbMaxIntrs1Arg();
    if (!repeater(true, gUsbHostOnly)) {stage(-6); return false;}
    stage(7);
    resetAndInitEusb2Phy();
    uint32_t usbSs = 1u;
    PE_parse_boot_argn("usb-ss", &usbSs, sizeof usbSs);
    gUsbSsDisabled = (usbSs == 0u);
    gSuperSpeed = !gUsbSsDisabled && superSpeedInit(gUsbHostOnly);
    if (gSuperSpeed) selectPipeClock();
    else selectUtmiClock();
    stage(8);
    Region window = {};
    if (!mapRegion(window, kAppleWindow, kXdciWindowBytes)) {stage(-8); return false;}
    const uint32_t id = window.va[0x120 / 4];
    native_usb_stats[1] = id;
    window.map->release();
    if ((id & 0xffff0000u) != 0x55330000u && (id & 0xffff0000u) != 0x33310000u && (id & 0xffff0000u) != 0x33320000u) {stage(-9); return false;}
    stage(9);
    return true;
}
}  // namespace
QcomDwc3Xdci *gController;
int gVbusOn = -1, gVbusApplied = -1;
QcomUcsi gUcsi;
// One role at a time, changed on one thread: the system's start and stop paths block, and the battery work loop reports the cable.
enum Role {kRoleNone, kRoleDevice, kRoleHost};
int gRoleApplied, gCoreRole = kRoleDevice;
static bool gDeviceStopIssued; // Only the role thread submits and consumes a stop.
uint32_t gRoleGeneration; // Protected by gRoleLock. Duplicate charger reports do not rearm retries.
bool gForceHost;
QcomDwc3Nub *gDeviceNub, *gHostNub;
QcomDwc3Xhci *gHost;
void wantRole(int role) {
    if (!gRoleLock) return;
    IOLockLock(gRoleLock);
    // The initial zero is "unknown", not a report that the cable is absent.
    // Even the first NONE must revoke any power permission granted at start.
    if (!gRoleGeneration || gRoleWanted != role) {
        if (++gRoleGeneration == 0) gRoleGeneration = 1;
        gRoleWanted = role;
        // Device -> unplug -> device still needs a real disconnect.
        gRoleDirty = true;
        IOLockWakeup(gRoleLock, &gRoleWanted, false);
    }
    IOLockUnlock(gRoleLock);
}
// A successful PM request can complete asynchronously. Retry only an explicit refusal,
// never a slow enumeration. Invoke the PM and PHY operations outside gRoleLock.
bool roleCurrent(uint32_t generation, unsigned delayMs = 0) {
    IOLockLock(gRoleLock);
    if (delayMs) {
        uint64_t deadline;
        clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
        while (generation == gRoleGeneration &&
               IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {}
    }
    const bool current = generation == gRoleGeneration;
    IOLockUnlock(gRoleLock);
    return current;
}
bool requestCable(bool connected, uint32_t generation) {
    // Both objects are published before this worker starts and live for the life of the device.
    if (!gController || !gDeviceNub) {
        native_usb_stats[20] = (uint32_t)kIOReturnNotReady;
        return false;
    }
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (!roleCurrent(generation, attempt * 100u)) return false;
        const IOReturn result = gController->cable(connected);
        native_usb_stats[20] = (uint32_t)result;
        if (result == kIOReturnSuccess) return true;
    }
    return false;
}
// What is known now, by ucsi_partner_change: the port manager when it answered, which tells a USB host from a charger and a peripheral; the
// charger firmware's online value until then, or if UCSI does not come up.
void cableChanged() {
    if (gUsbHostOnly) {
        wantRole(kRoleHost);
        return;
    }
    int role = gVbusOn > 0 ? kRoleDevice : kRoleNone;
    if (gUcsi.status_valid && gUcsi.state != kUcsiFailed) {
        role = kRoleNone;
        if (gUcsi.connected && gUcsi.usb) {
            if (gUcsi.partner == kUcsiPartnerDfp) role = kRoleDevice;
            else if (gUcsi.partner == kUcsiPartnerUfp || gUcsi.partner == kUcsiPartnerCableUfp) role = kRoleHost;
        }
    }
    wantRole(gForceHost ? kRoleHost : role);
}
void forceHostThread(void *seconds, wait_result_t) {
    IOSleep((uint32_t)reinterpret_cast<uintptr_t>(seconds) * 1000);
    gForceHost = true;
    cableChanged();
    // usb-back=<seconds in the host role>: then what the cable says, for an unattended run of the way back.
    unsigned back = 0;
    if (PE_parse_boot_argn("usb-back", &back, sizeof back) && back) {
        IOSleep(back * 1000);
        gForceHost = false;
        cableChanged();
    }
}
bool leaveRole(int role, uint32_t generation) {
    if (role == kRoleDevice) {
        // Close the gate before testing for idle. A controller without a
        // configuration may never have raised VBUS and needs no OFF callback.
        IOLockLock(gRoleLock);
        __atomic_store_n(&gDeviceStackAllowed, false, __ATOMIC_RELEASE);
        const bool retryStop = gWakeOnDeviceIdle;
        IOLockUnlock(gRoleLock);
        IOService::getResourceService()->removeProperty("AppleUSBCableType");
        if ((!gDeviceStopIssued || retryStop) && !requestCable(false, generation) && !gDeviceStopIssued) {
            // The device still owns the core. Do not route it to xHCI.
            __atomic_store_n(&gDeviceStackAllowed, true, __ATOMIC_RELEASE);
            IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
            return false;
        }
        gDeviceStopIssued = true;
        uint64_t deadline;
        clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
        IOLockLock(gRoleLock);
        while (!deviceIdleLocked() &&
               IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {}
        const bool idle = deviceIdleLocked();
        gWakeOnDeviceIdle = !idle;
        // Coalesce changes that arrived during the wait. An OFF completion
        // consumes the latest target. A new physical edge after timeout may
        // resubmit a lost stop, but never authorizes an unconfirmed handoff.
        if (!idle) gRoleDirty = false;
        IOLockUnlock(gRoleLock);
        if (!idle) {
            // A late OFF/reset completion re-arms the worker without polling.
            native_usb_stats[20] = (uint32_t)kIOReturnTimeout;
            return false;
        }
        gDeviceStopIssued = false;
    } else if (role == kRoleHost && gHostNub) {
        // A removed PCI controller's path: the family stops its devices and the controller.
        __atomic_store_n(&gHostRoleActive, false, __ATOMIC_RELEASE);
        if (!gHostNub->terminate(kIOServiceSynchronous)) {
            __atomic_store_n(&gHostRoleActive, true, __ATOMIC_RELEASE);
            native_usb_stats[20] = (uint32_t)kIOReturnBusy;
            return false;
        }
        QcomDwc3Nub::route(nullptr);
        gHostNub->PMstop();
        gHostNub->release();
        gHostNub = nullptr; gHost = nullptr;
        gHostPortsSeen = 0; gHostHubsSeen = 0; gHostDevsSeen = 0;
    }
    return true;
}
bool waitXhciCnrClear() {
    gCnrSts = 0xffffffffu;
    gCnrMs = 0;
    if (!gXhciRegs.va) return false;
    const uint32_t capLen = gXhciRegs.va[0] & 0xffu;
    if (capLen < 0x20u || (capLen & 3u)) return false;
    const volatile uint32_t *op = gXhciRegs.va + capLen / 4;
    uint32_t sts = 0xffffffffu;
    uint32_t elapsed = 0u;
    for (;;) {
        sts = op[1];
        if ((sts & (1u << 11)) == 0u || sts == 0xffffffffu || elapsed == 1000u) break;
        IOSleep(5);
        elapsed += 5u;
    }
    gCnrSts = sts;
    gCnrMs = elapsed;
    return (sts & (1u << 11)) == 0u;
}
void applyDwc3HostQuirks(bool host) {
    if (!gGlobals.va) return;
    const uint32_t q = hostQuirksMask();
    gHostQuirksApplied = host ? q : 0u;
    gXhciLoHi = host && ((q & (1u << 7)) != 0u);
    gXhciMixed64 = host && ((q & (1u << 16)) != 0u);
    // With the hardware's power tree a suspend is the family's own decision. Without it, ports were suspended while in use.
    gPortU3Guard = !host || ((q & (1u << 17)) == 0u && !platformPowerTree());
    const bool dp4Lane = __atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE) &&
                         __atomic_load_n(&gDpFourLane, __ATOMIC_ACQUIRE);
    if (host) {
        if (q & (1u << 1)) gGlobals.va[0x110 / 4] |= 1u;  // GCTL.DSBLCLKGTNG
        const uint32_t ver = gGlobals.va[0x1a0 / 4];
        if (q & (1u << 2)) {
            uint32_t g1 = gGlobals.va[0x11c / 4];
            g1 |= (1u << 8) | (1u << 16) | (1u << 17);  // L1_SUSPEND_THRLD, PARKMODE_DISABLE_HS/SS
            if ((gGlobals.va[0x120 / 4] >> 16) == 0x3331u && ver >= 0x3137302au && ver != 0xffffffffu) {
                g1 = (g1 & ~(7u << 21)) | (1u << 21);   // EL_23 inter-packet gap
            }
            gGlobals.va[0x11c / 4] = g1;
        }
        if (q & (1u << 3)) gGlobals.va[0x12c / 4] |= (1u << 17);  // GUCTL.SPRSCTRLTRANSEN
        if (q & (1u << 4)) gGlobals.va[0x60c / 4] |= (1u << 16);  // GUCTL3.USB20_RETRY_DISABLE (explicit only on 1.90*)
        if ((q & (1u << 5)) && gSuperSpeed && !dp4Lane) gGlobals.va[0x2c0 / 4] |= (1u << 17);  // GUSB3PIPECTL.SUSPENDENABLE
        if (q & (1u << 6)) gGlobals.va[0x630 / 4] = (gGlobals.va[0x630 / 4] & ~0x3fu) | 0x20u | (1u << 7);  // GFLADJ_30MHZ=0x20 + SDBND_SEL
        if ((q & (1u << 8)) && gSuperSpeed && !dp4Lane) gGlobals.va[0x2c0 / 4] |= (1u << 28) | (1u << 9);  // GUSB3PIPECTL.DISRXDETINP3 | LFPSFILT
        if (q & (1u << 10)) {
            gGlobals.va[0x110 / 4] |= (1u << 16);  // GCTL.U2RSTECN
            gGlobals.va[0x11c / 4] |= (1u << 28) | (1u << 10);  // GUCTL1.TX_IPGAP_LINECHECK_DIS | RESUME_OPMODE_HS_HOST
        }
        if (q & (1u << 11)) gGlobals.va[0x100 / 4] &= 0x0000ffffu;  // GSBUSCFG0: clear REQINFO overrides
        if (q & (1u << 12)) {
            gGlobals.va[0x200 / 4] |= (1u << 31);  // GUSB2PHYCFG.PHYSOFTRST
            if (gSuperSpeed && !dp4Lane) gGlobals.va[0x2c0 / 4] |= (1u << 31);  // GUSB3PIPECTL.PHYSOFTRST
            barrier();
            IOSleep(10);
            gGlobals.va[0x200 / 4] &= ~(1u << 31);
            if (gSuperSpeed && !dp4Lane) gGlobals.va[0x2c0 / 4] &= ~(1u << 31);
        }
        // DWC3_LLUCTL (0xd024) bit 10, FORCE_GEN1: the board is specified for 5 Gbps, and an SSD that trained at 10 Gbps failed its SETUPs.
        if (!(q & (1u << 13))) gGlobals.va[0x1024 / 4] |= (1u << 10);
        else gGlobals.va[0x1024 / 4] &= ~(1u << 10);
    } else {
        gGlobals.va[0x1024 / 4] &= ~(1u << 10);
    }
    barrier();
}
// __dwc3_set_mode, with the PHYs reset in the order the board's UEFI host driver uses.
bool programCoreRoleLocked(int role, bool &clocksLost) {
    const uint32_t q = hostQuirksMask();
    const bool toHost = (role == kRoleHost);
    const bool dpActive = __atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE);
    const bool dp4Lane = dpActive && __atomic_load_n(&gDpFourLane, __ATOMIC_ACQUIRE);
    const bool reset = clocksLost || (toHost && (q & (1u << 14)) && !dpActive);
    if (toHost && !clocksLost) vbusOverride(false);
    if (reset) {
        // A failed clock sequence invalidates even the core ID registers.
        // Restore clocks before the next probe, including a return to device.
        if (dpActive || !clocksAndResets()) {clocksLost = true; return false;}
        clocksLost = false;
        gSuperSpeed = false;
    }
    if (!reinitEusb2ForRole(toHost)) return false;
    if (reset) gSuperSpeed = !gUsbSsDisabled && superSpeedInit(toHost, true);
    if (toHost || reset) {
        if (gSuperSpeed && !dp4Lane) selectPipeClock();
        else selectUtmiClock();
    }
    volatile uint32_t *gctl = gGlobals.va + 0x110 / 4;
    const uint32_t id = gGlobals.va[0x120 / 4];
    const uint32_t ver = gGlobals.va[0x1a0 / 4];
    const bool skipSoftReset = (q & 1u) && ((id & 0xffff0000u) == 0x33310000u) && ver >= 0x3139302au && ver != 0xffffffffu;
    if (!skipSoftReset) {
        *gctl = *gctl | (1u << 11);
        gGlobals.va[0x200 / 4] = gGlobals.va[0x200 / 4] | (1u << 31);
        if (gSuperSpeed && !dp4Lane) gGlobals.va[0x2c0 / 4] = gGlobals.va[0x2c0 / 4] | (1u << 31);
        barrier();
        IOSleep(50);
        gGlobals.va[0x200 / 4] = gGlobals.va[0x200 / 4] & ~(1u << 31);
        if (gSuperSpeed && !dp4Lane) gGlobals.va[0x2c0 / 4] = gGlobals.va[0x2c0 / 4] & ~(1u << 31);
        barrier();
        IOSleep(50);
        *gctl = *gctl & ~(1u << 11);
        barrier();
    }
    // snps,dis_u2_susphy_quirk, snps,dis_enblslpm_quirk, clear SUSPENDENABLE & UX_EXIT_PX before mode switch.
    gGlobals.va[0x200 / 4] = gGlobals.va[0x200 / 4] & ~(1u << 6 | 1u << 8);
    gGlobals.va[0x2c0 / 4] = gGlobals.va[0x2c0 / 4] & ~(1u << 17 | 1u << 27);
    applyDwc3HostQuirks(toHost);
    *gctl = (*gctl & ~(3u << 12)) | (toHost ? 1u : 2u) << 12;
    barrier();
    return true;
}
bool setCoreRole(int role) {
    if (gCoreRole == role) return true;
    if (!gPhyMuxLock || !gGlobals.va) return false;
    QcomDwc3Nub::route(nullptr);
    IOLockLock(gPhyMuxLock);
    // Only the role worker writes this flag. A previous failed hard reset
    // leaves the register gate closed until clock recovery succeeds.
    bool clocksLost = __atomic_load_n(&gCoreTransitioning, __ATOMIC_ACQUIRE) != 0;
    __atomic_store_n(&gCoreTransitioning, 1u, __ATOMIC_RELEASE);
    bool ok = programCoreRoleLocked(role, clocksLost);
    IOLockUnlock(gPhyMuxLock);
    if (ok && role == kRoleHost) {
        IOSleep(20);
        ok = waitXhciCnrClear();
    }
    // Only enterHost may publish an active host, after the generation check.
    gCoreRole = ok ? role : kRoleNone;
    __atomic_store_n(&gCoreTransitioning, clocksLost ? 1u : 0u, __ATOMIC_RELEASE);
    return ok;
}
// qmp_combo_typec_switch_set and ps5169: the lanes follow the plug. The GPIO means something once a cable is in.
void followOrientation(bool hostMode) {
    if (gUsbSsDisabled || __atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE)) return;
    Region tlmm = {};
    const bool mapped = mapRegion(tlmm, 0xf100000, 0x10000);
    const uint32_t reverse = mapped ? tlmm.va[(11 * 0x1000 + 4) / 4] & 1u : 0u;
    if (mapped) tlmm.map->release();
    IOLockLock(gPhyMuxLock);
    if (!__atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE)) {
        const bool wasSuperSpeed = gSuperSpeed;
        if (!mapped) {
            gSuperSpeed = false;
        } else if (!gSuperSpeed || reverse != native_usb_stats[34]) {
            // One retry on a new attachment, never from a periodic poll.
            gSuperSpeed = configureUsb3Locked(reverse != 0u, hostMode);
        } else if (!gRetimerReady || !gRetimerPowered || gRetimerMode != 1u ||
                   gRetimerConfiguredHost != hostMode) {
            gSuperSpeed = retimerInit(reverse != 0u, hostMode);
        }
        if (!gSuperSpeed) selectUtmiClock();
        else if (!wasSuperSpeed) selectPipeClock();
    }
    IOLockUnlock(gPhyMuxLock);
}
// Power for the host tree. Without it the root ports fell back to kPowerStateSuspended during enumeration, the link went to U3 and the first
// GET_DESCRIPTOR failed. Why nothing below keeps them on is not known yet; this holds the ports on while the host role lasts. The approach
// comes from PadUsbDwc3.cpp in breezeczz/UniXNU-caihong (SM8650, macOS 27.3).
static constexpr const char *kShengPmForcedKey = "sheng-usb-pm-forced";

static void attachNubPower(QcomDwc3Nub *nub) {
    static IOPMPowerState kStates[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    IOService *platform = IOService::getPlatform();
    if (!nub || !platform) return;
    nub->PMinit();
    platform->joinPMtree(nub);
    if (nub->registerPowerDriver(nub, kStates, 2) == kIOReturnSuccess) {
        nub->makeUsable();
        nub->changePowerStateTo(1);
        nub->changePowerStateToPriv(1);
    }
}

static void walkHostTreePower(IOService *parent, unsigned depth,
                              uint32_t &ports, uint32_t &hubs, uint32_t &devs, uint32_t &clsPm) {
    if (!parent || depth > 16u) return;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return;
    while (OSObject *obj = it->getNextObject()) {
        IOService *svc = OSDynamicCast(IOService, obj);
        if (!svc || svc->isInactive() || svc->metaCast("IOUserClient")) continue;
        const bool hasPm = (svc->getProperty("IOPowerManagement") != nullptr);
        if (svc->metaCast("AppleUSBHostPort")) {
            ++ports;
            if (hasPm) {
                const bool first = !svc->getProperty(kShengPmForcedKey);
                if (first || svc->getPowerState() < 3) {
                    svc->makeUsable();
                    (void)svc->changePowerStateTo(3);
                    (void)svc->changePowerStateToPriv(3);
                    if (first) {
                        if (svc->getPowerState() < 3) {
                            (void)svc->powerStateWillChangeTo(kIOPMPowerOn, 3, svc);
                            (void)svc->setPowerState(3, svc);
                            (void)svc->powerStateDidChangeTo(kIOPMPowerOn, 3, svc);
                        }
                        svc->setProperty(kShengPmForcedKey, kOSBooleanTrue);
                        ++gHostPortPmForced;
                    } else {
                        ++gHostPortPmReassert;
                    }
                }
            }
        } else if (svc->metaCast("IOUSBHostDevice")) {
            ++devs;
            if (hasPm && svc->getPowerState() < 2) {
                svc->makeUsable();
                (void)svc->changePowerStateTo(2);
                (void)svc->changePowerStateToPriv(2);
                if (!svc->getProperty(kShengPmForcedKey)) {
                    (void)svc->powerStateDidChangeTo(kIOPMPowerOn, 3, parent);
                    (void)svc->setPowerState(2, svc);
                    svc->setProperty(kShengPmForcedKey, kOSBooleanTrue);
                }
            }
        } else if (svc->metaCast("AppleUSBHub") || svc->metaCast("AppleUSBHostHub")) {
            ++hubs;
            if (hasPm) {
                unsigned long targetPs = svc->maxCapabilityForDomainState(kIOPMPowerOn);
                if (targetPs > 0 && svc->getPowerState() < targetPs) {
                    svc->makeUsable();
                    (void)svc->changePowerStateTo(targetPs);
                    (void)svc->changePowerStateToPriv(targetPs);
                    if (!svc->getProperty(kShengPmForcedKey)) {
                        (void)svc->powerStateWillChangeTo(kIOPMPowerOn, targetPs, svc);
                        (void)svc->setPowerState(targetPs, svc);
                        (void)svc->powerStateDidChangeTo(kIOPMPowerOn, targetPs, svc);
                        svc->setProperty(kShengPmForcedKey, kOSBooleanTrue);
                    }
                }
            }
        } else if (hasPm && !svc->getProperty(kShengPmForcedKey)) {
            unsigned long targetPs = svc->maxCapabilityForDomainState(kIOPMPowerOn);
            if (targetPs > 0 && svc->getPowerState() < targetPs) {
                svc->makeUsable();
                (void)svc->changePowerStateTo(targetPs);
                (void)svc->changePowerStateToPriv(targetPs);
                (void)svc->powerStateWillChangeTo(kIOPMPowerOn, targetPs, svc);
                (void)svc->setPowerState(targetPs, svc);
                (void)svc->powerStateDidChangeTo(kIOPMPowerOn, targetPs, svc);
                ++clsPm;
            }
            svc->setProperty(kShengPmForcedKey, kOSBooleanTrue);
        }
        walkHostTreePower(svc, depth + 1u, ports, hubs, devs, clsPm);
    }
    it->release();
}

static void ensureHostTreePower(QcomDwc3Xhci *host) {
    if (!host || platformPowerTree()) return;
    uint32_t ports = 0, hubs = 0, devs = 0, clsPm = 0;
    walkHostTreePower(host, 0, ports, hubs, devs, clsPm);
    gHostPortsSeen = ports;
    gHostHubsSeen = hubs;
    gHostDevsSeen = devs;
    if (clsPm) gHostClassPmForced += clsPm;
}

bool enterHost() {
    applyDwc3HostQuirks(true);
    __atomic_store_n(&gHostRoleActive, true, __ATOMIC_RELEASE);
    QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
    // DWC3_XHCI_REGS_END: the host registers below the global ones.
    IODeviceMemory *range = IODeviceMemory::withRange(kCore, 0x8000);
    OSArray *ranges = range ? OSArray::withObjects((const OSObject **)&range, 1) : nullptr;
    OSData *zero = OSData::withBytes("\0\0\0\0", 4);
    bool done = false;
    if (nub && nub->init() && ranges && zero) {
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", zero);
        nub->setProperty("kUSBWakeExtraCurrentLimit", 1000ULL, 32);
        if (nub->attach(IOService::getPlatform())) {
            attachNubPower(nub);
            nub->registerService();
            QcomDwc3Nub::route(nub);
            QcomDwc3Xhci *host = OSTypeAlloc(QcomDwc3Xhci);
            if (host && host->init() && host->attach(nub)) {
                done = host->start(nub);
                if (!done) host->detach(nub);
                else {
                    gHost = host;
                    host->makeUsable();
                    (void)host->changePowerStateTo(3);
                    (void)host->changePowerStateToPriv(3);
                    for (unsigned w = 0; w < 15 && host->getPowerState() < 3; ++w) IOSleep(10);
                    if (host->getPowerState() < 3) {
                        (void)host->powerStateWillChangeTo(kIOPMPowerOn, 3, host);
                        (void)host->setPowerState(3, host);
                        (void)host->powerStateDidChangeTo(kIOPMPowerOn, 3, host);
                        ++gHostPowerForced;
                    }
                    IOSleep(100);
                    ensureHostTreePower(host);
                }
            }
            OSSafeReleaseNULL(host);
        }
    }
    native_usb_stats[46] = (native_usb_stats[46] & 0xffff0000u) | (done ? 1u : 2u);
    OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(range); OSSafeReleaseNULL(zero);
    if (done) gHostNub = nub;
    else {
        __atomic_store_n(&gHostRoleActive, false, __ATOMIC_RELEASE);
        QcomDwc3Nub::route(nullptr);
        if (nub) {nub->terminate(kIOServiceSynchronous); nub->PMstop(); nub->release();}
    }
    return done;
}
bool enterRole(int role, uint32_t generation) {
    if (role == kRoleNone) {
        if (gRetimerReady && !__atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE)) {
            if (gPhyMuxLock) IOLockLock(gPhyMuxLock);
            if (!__atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE) && (gRetimerPowered || gRetimerMode != 0u)) {
                (void)retimerApplyModeLocked(0u, false, false);
            }
            if (gPhyMuxLock) IOLockUnlock(gPhyMuxLock);
        }
        return true;
    }
    if (!__atomic_load_n(&gCoreTransitioning, __ATOMIC_ACQUIRE)) followOrientation(role == kRoleHost);
    if (!roleCurrent(generation)) return false;
    if (!setCoreRole(role)) {
        native_usb_stats[20] = (uint32_t)kIOReturnNotReady;
        return false;
    }
    if (!roleCurrent(generation)) return false;
    if (role == kRoleHost) {
        vbusOverride(false);
        if (!enterHost()) {
            native_usb_stats[20] = (uint32_t)kIOReturnNotReady;
            return false;
        }
    } else {
        if (!gController || !gDeviceNub) {
            native_usb_stats[20] = (uint32_t)kIOReturnNotReady;
            return false;
        }
        QcomDwc3Nub::route(gDeviceNub);
        __atomic_store_n(&gDeviceStackAllowed, true, __ATOMIC_RELEASE);
        // A USB host on the cable: lockdownd's launch event, then the family goes on the bus when configd's description arrives.
        IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
        if (!requestCable(true, generation)) {
            IOService::getResourceService()->removeProperty("AppleUSBCableType");
            return false;
        }
    }
    return true;
}
void hostStats() {
    if (gCoreRole != kRoleHost) return;
    if (gHost) ensureHostTreePower(gHost);
    const uint32_t cap = gXhciRegs.va[0];
    const volatile uint32_t *op = gXhciRegs.va + (cap & 0xffu) / 4;
    native_usb_stats[47] = op[0]; native_usb_stats[48] = op[1];
    native_usb_stats[49] = op[0x400 / 4]; native_usb_stats[50] = op[0x410 / 4];
    native_usb_stats[51] = gXhciRegs.va[1];
    if (gHost) native_usb_stats[46] = (native_usb_stats[46] & 0xffff00ffu) | (uint32_t)gHost->getPowerState() << 8;
    // What the system's stack enumerated: how many devices now, the last one's vendor and product (kept after it leaves).
    OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
    OSIterator *devices = match ? IOService::getMatchingServices(match) : nullptr;
    uint32_t count = 0;
    while (OSObject *object = devices ? devices->getNextObject() : nullptr) {
        ++count;
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, object);
        OSNumber *vendor = entry ? OSDynamicCast(OSNumber, entry->getProperty("idVendor")) : nullptr;
        OSNumber *product = entry ? OSDynamicCast(OSNumber, entry->getProperty("idProduct")) : nullptr;
        if (vendor && product) native_usb_stats[53] = vendor->unsigned32BitValue() << 16 | (product->unsigned32BitValue() & 0xffffu);
    }
    native_usb_stats[52] = count;
    OSSafeReleaseNULL(devices); OSSafeReleaseNULL(match);
}
// Device registers are valid only while XDCI owns the powered core. The role
// lock excludes a concurrent OFF or reset between this check and the reads.
bool sampleDeviceLocked(bool full) {
    if (!gDeviceBusOn || gDeviceResets || !__atomic_load_n(&gDeviceStackAllowed, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gCoreTransitioning, __ATOMIC_ACQUIRE) || !gGlobals.va || !gSmmu.va) return false;
    const volatile uint32_t *window = gGlobals.va;
    const uint32_t ltssm = window[0x164 / 4];
    native_usb_stats[36] = native_usb_stats[36] | 1u << ((ltssm >> 22) & 15u);
    native_usb_stats[37] = ltssm;
    if (!full) return true;
    native_usb_stats[22] = window[0x100 / 4]; native_usb_stats[23] = window[0x104 / 4];
    native_usb_stats[24] = window[0x11c / 4]; native_usb_stats[25] = gSmmu.va[0x48 / 4];
    native_usb_stats[26] = window[0x70c / 4]; native_usb_stats[27] = window[0x720 / 4];
    native_usb_stats[28] = window[0x40c / 4]; native_usb_stats[29] = window[0x80c / 4];
    native_usb_stats[30] = gSmmu.va[(gSmmuPages + gSmmuBank) * 1024 + 0x58 / 4];
    native_usb_stats[31] = window[0x408 / 4]; native_usb_stats[38] = window[0x2c0 / 4];
    return true;
}

void sampleNewDevice(uint32_t generation) {
    // The standard boot must not run the continuous 5 ms lab sampler.
    // A cable change wakes roleCurrent immediately, even in the last interval.
    static const unsigned delays[] = {250, 750, 2000};
    unsigned elapsed = 0;
    for (unsigned delay : delays) {
        if (!roleCurrent(generation, delay)) return;
        elapsed += delay;
        IOLockLock(gRoleLock);
        if (generation != gRoleGeneration || gRoleDirty || gDeviceStopIssued) {
            IOLockUnlock(gRoleLock);
            return;
        }
        const bool valid = sampleDeviceLocked(true);
        const uint32_t irq = native_usb_stats[11], dsts = native_usb_stats[26];
        const uint32_t ep = native_usb_stats[27], ev = native_usb_stats[28], ctl = native_usb_stats[29];
        const bool powered = gDeviceBusOn;
        const unsigned resets = gDeviceResets;
        IOLockUnlock(gRoleLock);
        if (valid) IOLog("qcom-dwc3: device gen=%u +%ums irq=%u dsts=%x ep=%x ev=%x ep0=%x\n",
                         generation, elapsed, irq, dsts, ep, ev, ctl);
        else IOLog("qcom-dwc3: device gen=%u +%ums no sample power=%u resets=%u\n",
                   generation, elapsed, powered ? 1u : 0u, resets);
    }
}

void roleThread(void *, wait_result_t) {
    uint32_t failedStart = 0;
    for (;;) {
        IOLockLock(gRoleLock);
        while (!gRoleDirty) {
            if (gRoleApplied != kRoleHost) IOLockSleep(gRoleLock, &gRoleWanted, THREAD_UNINT);
            else {
                uint64_t deadline;
                clock_interval_to_deadline(250, kMillisecondScale, &deadline);
                IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT);
                IOLockUnlock(gRoleLock);
                hostStats();
                IOLockLock(gRoleLock);
            }
        }
        int role = gRoleWanted;
        uint32_t generation = gRoleGeneration;
        // A late OFF after a rejected ON only finishes cleanup. It isn't
        // another cable event or permission to start a new retry budget.
        if (generation == failedStart) role = kRoleNone;
        failedStart = 0;
        gRoleDirty = false;
        // The family can power up during start(), before the first cable report.
        if (gRoleApplied == kRoleNone && gController && gCoreRole == kRoleDevice && role != kRoleDevice) {
            __atomic_store_n(&gDeviceStackAllowed, false, __ATOMIC_RELEASE);
            if (!deviceIdleLocked() || gDeviceStopIssued) gRoleApplied = kRoleDevice;
        }
        IOLockUnlock(gRoleLock);
        if (leaveRole(gRoleApplied, generation)) {
            gRoleApplied = kRoleNone;
            // Re-evaluate ownership before consuming a different target. The
            // initial DEVICE request may have skipped the startup drain above.
            IOLockLock(gRoleLock);
            if (generation != gRoleGeneration) {
                gRoleDirty = true;
                IOLockUnlock(gRoleLock);
                continue;
            }
            gRoleDirty = false;
            IOLockUnlock(gRoleLock);
            if (enterRole(role, generation)) gRoleApplied = role;
            else {
                // Entering DEVICE opens the power gate before requesting ON.
                // Reject delayed ON/reset callbacks after a refused request.
                // If the family got there first, drain it before powering
                // down the retimer, just as for a normal device disconnect.
                const uint32_t failure = native_usb_stats[20];
                IOLockLock(gRoleLock);
                __atomic_store_n(&gDeviceStackAllowed, false, __ATOMIC_RELEASE);
                const bool busy = !deviceIdleLocked();
                IOLockUnlock(gRoleLock);
                if (busy) gRoleApplied = kRoleDevice;
                if (!busy || leaveRole(kRoleDevice, generation)) {
                    gRoleApplied = kRoleNone;
                    native_usb_stats[20] = failure;
                    enterRole(kRoleNone, generation);
                } else if (role == kRoleDevice && gDeviceStopIssued) {
                    failedStart = generation;
                }
            }
        }
        IOLockLock(gRoleLock);
        native_usb_stats[44] = (uint32_t)gRoleApplied | (uint32_t)gRoleWanted << 8 | (uint32_t)gCoreRole << 16;
        IOLockUnlock(gRoleLock);
        native_usb_stats[45] = native_usb_stats[45] + 1;
        native_usb_stats[35] = ((native_usb_stats[35] & 0xffffu) + 1) | (uint32_t)(gRoleApplied == kRoleDevice) << 16;
        if (role == kRoleDevice && gRoleApplied == kRoleDevice && !gDeviceStopIssued) sampleNewDevice(generation);
    }
}
extern "C" void qcom_dwc3_vbus(int online) {
    gVbusOn = online != 0;
    cableChanged();
}
// Board DisplayPort Alt-Mode coordination: shares PS5169 retimer and QMP COM PHY safely with USB3.
extern "C" int qcom_ps5169_set_mode(uint8_t mode, bool reverse, uint16_t *outId) {
    if (!gGcc.va || mode > 3u) return -19;
    if (gPhyMuxLock) IOLockLock(gPhyMuxLock);
    const bool ok = retimerApplyModeLocked(mode, reverse);
    if (outId) *outId = gRetimerId;
    if (gPhyMuxLock) IOLockUnlock(gPhyMuxLock);
    return ok ? 0 : -5;
}
extern "C" int qcom_qmp_set_dp_mode(bool dpActive, bool fourLane, bool reverse) {
    if (!gGcc.va) return -19;
    if (gPhyMuxLock) IOLockLock(gPhyMuxLock);
    if (dpActive && __atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE) &&
        gDpFourLane == fourLane && gDpReverse == reverse) {
        if (gPhyMuxLock) IOLockUnlock(gPhyMuxLock);
        return 0;
    }
    bool ok = gQmpPhy.va != nullptr || mapRegion(gQmpPhy, 0x088e8000, 0x3000);
    if (ok && (gGcc.va[0x39060 / 4] & (1u << 31))) {
        ok = rcg(0x39070, 0) && branch(0x39060) && branch(0x39064);
    }
    if (ok) {
        __atomic_store_n(&gDpFourLane, dpActive ? fourLane : false, __ATOMIC_RELEASE);
        __atomic_store_n(&gDpReverse, dpActive ? reverse : false, __ATOMIC_RELEASE);
        __atomic_store_n(&gDpModeActive, dpActive, __ATOMIC_RELEASE);
        volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(gQmpPhy.va);
        auto rd = [&](uint32_t o) {return *reinterpret_cast<volatile uint32_t *>(base + o);};
        auto wr = [&](uint32_t o, uint32_t v) {*reinterpret_cast<volatile uint32_t *>(base + o) = v; barrier();};
        wr(kQmpComPower, rd(kQmpComPower) | 1u);
        wr(kQmpComTypec, (1u << 1) | (reverse ? 1u : 0u));
        if (dpActive) {
            wr(kQmpComMode, fourLane ? 2u : 3u); // 2=DP_ONLY, 3=USB3+DP combo
            wr(kQmpComResetOvrd, rd(kQmpComResetOvrd) & (fourLane ? ~0x3u : ~0xfu));
            wr(kQmpComSwi, rd(kQmpComSwi) & ~3u);
            wr(kQmpComReset, rd(kQmpComReset) & ~1u);
            if (fourLane && gScratch.va) selectUtmiClock();
        } else {
            wr(kQmpComMode, 1u); // USB3_MODE
            wr(kQmpComResetOvrd, rd(kQmpComResetOvrd) & ~0xcu);
            wr(kQmpComSwi, rd(kQmpComSwi) & ~3u);
            wr(kQmpComReset, rd(kQmpComReset) & ~1u);
        }
    }
    if (gPhyMuxLock) IOLockUnlock(gPhyMuxLock);
    return ok ? 0 : -5;
}
extern "C" void qcom_dwc3_host_load(int result) {native_usb_stats[46] = (uint32_t)result << 16;}
// The USB-C owner on the PMIC channel; the board's battery service owns the channel and its work loop, and calls these there.
extern "C" uint32_t qcom_ucsi_start(uint8_t *out) {return ucsi_start(&gUcsi, out);}
static void ucsiStats() {
    native_usb_stats[40] = (uint32_t)gUcsi.state | gUcsi.version << 16;
    native_usb_stats[41] = gUcsi.status;
    native_usb_stats[42] = gUcsi.cci;
    native_usb_stats[43] = gUcsi.changes | gUcsi.errors << 16;
}
extern "C" uint32_t qcom_ucsi_receive(const uint8_t *data, uint32_t length, uint8_t *out) {
    const uint32_t n = ucsi_receive(&gUcsi, data, length, out);
    ucsiStats();
    if (gUcsi.state == kUcsiReady && !n) cableChanged();
    return n;
}
extern "C" uint32_t qcom_ucsi_tick(uint8_t *out) {
    const uint32_t n = ucsi_tick(&gUcsi, out);
    ucsiStats();
    return n;
}
extern "C" bool qcom_ucsi_polling(void) {return gUcsi.polling != 0;}
extern "C" uint32_t qcom_ucsi_request_data_host(uint8_t *out) {
    const uint32_t bytes = ucsi_request_data_host(&gUcsi, out);
    ucsiStats();
    return bytes;
}
extern "C" int qcom_ucsi_data_host(void) {return ucsi_data_host(&gUcsi);}
extern "C" bool qcom_ucsi_connection(uint32_t *generation, uint32_t *status) {
    if (!gUcsi.status_valid || !gUcsi.ready || gUcsi.state == kUcsiFailed) return false;
    *generation = gUcsi.connection_generation;
    *status = gUcsi.status;
    return true;
}
// The hardware, before the classes exist: a failure leaves the system running with USB off.
extern "C" bool qcom_dwc3_bring_up(void) {return bringUp();}
// After the module's metaclasses are registered: publish the provider and start the controller.
// For bring-up (usb=2): what the core and the SMMU see while the system stack runs, sampled about every 5 ms for the link state.
// cycle (usb=3) also takes the controller off the bus and back once, the path a cable removal runs, for an unattended host check.
extern "C" void qcom_dwc3_diag(bool cycle) {
    if (!gRoleLock || !gGlobals.va || !gSmmu.va) return;
    for (uint32_t tick = 0;; ++tick) {
        IOLockLock(gRoleLock);
        sampleDeviceLocked(!(tick % 400));
        IOLockUnlock(gRoleLock);
        if (cycle && tick == 16000) {wantRole(kRoleNone); native_usb_stats[39] = 1;}
        if (cycle && tick == 18000) {wantRole(kRoleDevice); native_usb_stats[39] = 2;}
        IOSleep(5);
    }
}
extern "C" void qcom_dwc3_publish(void) {
    do {
        if (!mapRegion(gGlobals, kAppleWindow, 0x2000) || !mapRegion(gXhciRegs, kCore, 0x8000)) {stage(-17); break;}
        gRoleLock = IOLockAlloc();
        gUsbIrqLock = IOSimpleLockAlloc();
        if (!gRoleLock || !gUsbIrqLock) {stage(-17); break;}
        if (gUsbHostOnly) {
            // usb-host-only=1, for bring-up: the host role from boot, without the device controller.
            stage(10);
            __atomic_store_n(&gDeviceStackAllowed, false, __ATOMIC_RELEASE);
            gCoreRole = kRoleNone;
            gRoleApplied = kRoleNone;
            gForceHost = true;
            thread_t thread = nullptr;
            if (kernel_thread_start(roleThread, nullptr, &thread) != KERN_SUCCESS) {stage(-17); break;}
            thread_deallocate(thread);
            stage(11);
            __atomic_thread_fence(__ATOMIC_RELEASE);
            wantRole(kRoleHost);
            stage(12);
            break;
        }
        OSData *zero = OSData::withBytes("\0\0\0\0", 1);
        QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
        IOService *platform = IOService::getPlatform();
        IODeviceMemory *range = IODeviceMemory::withRange(kAppleWindow, kXdciWindowBytes);
        OSArray *ranges = range ? OSArray::withObjects((const OSObject **)&range, 1) : nullptr;
        if (!nub || !nub->init() || !ranges || !zero) {stage(-12); break;}
        nub->setDeviceMemory(ranges);
        nub->setName("usb-drd0");
        nub->setProperty("bus-number", zero);
        nub->setProperty("configuration-string", (void *)"standardMuxOnly", 16);
        // snps,dis-u1-entry-quirk, snps,dis-u2-entry-quirk.
        nub->setProperty("u1-init-disable", true);
        nub->setProperty("u2-init-disable", true);
        if (!nub->attach(platform)) {stage(-13); break;}
        nub->registerService();
        OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(range); OSSafeReleaseNULL(zero);
        stage(10);
        QcomDwc3Xdci *controller = OSTypeAlloc(QcomDwc3Xdci);
        if (!controller || !controller->init()) {stage(-14); break;}
        if (!controller->attach(nub)) {stage(-15); break;}
        QcomDwc3Nub::route(nub);
        const bool started = controller->start(nub);
        native_usb_stats[19] = started;
        nub->reportStartup(started);
        if (!started) {QcomDwc3Nub::route(nullptr); stage(-16); break;}
        stage(11);
        gController = controller;
        gDeviceNub = nub;
        // The core stays in the device role until a role asks otherwise: the controller's reset set it.
        thread_t thread = nullptr;
        // usb-host=<seconds>: the host role that long after this point, whatever is on the cable, to bring the controller up with nothing
        // plugged in and to run the change of role.
        unsigned forced = 0;
        PE_parse_boot_argn("usb-host", &forced, sizeof forced);
        if (kernel_thread_start(roleThread, nullptr, &thread) != KERN_SUCCESS) {stage(-17); break;}
        thread_deallocate(thread);
        if (forced && kernel_thread_start(forceHostThread, reinterpret_cast<void *>((uintptr_t)forced), &thread) == KERN_SUCCESS) thread_deallocate(thread);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        // The cable as the charger firmware reports it; it may have answered before the controller existed. With neither yet, the device
        // role: a host needs no action from this end to be seen.
        if (gVbusOn < 0 && !gUcsi.status_valid) gVbusOn = 1;
        cableChanged();
        stage(12);
    } while (false);
}

extern "C" size_t qcom_dwc3_format_diag(char *out, size_t cap) {
    if (!out || !cap) return 0;
    size_t pos = 0;
    auto append = [&](const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (pos >= cap) return;
        va_list ap;
        va_start(ap, fmt);
        const int n = vsnprintf(out + pos, cap - pos, fmt, ap);
        va_end(ap);
        if (n > 0) pos = (static_cast<size_t>(n) < cap - pos) ? pos + static_cast<size_t>(n) : cap - 1;
    };
    const bool transitioning = __atomic_load_n(&gCoreTransitioning, __ATOMIC_ACQUIRE) != 0;
    const bool hostActive = __atomic_load_n(&gHostRoleActive, __ATOMIC_ACQUIRE);
#if defined(QCOM_DWC3_HAS_XHCI_INTR_HOOKS)
    const unsigned hookOn = 1u;
#else
    const unsigned hookOn = 0u;
#endif
    append("usb: stage=%d id=%x hw=%x/%x/%x gdsc=%x/%x smmu=%x rep=%x rails=%x vbus_ovr=%x irqs=%u pwr=%u/%u\n",
           (int)native_usb_stats[0], native_usb_stats[1], native_usb_stats[2], native_usb_stats[3], native_usb_stats[4],
           native_usb_stats[5], native_usb_stats[6], native_usb_stats[7], native_usb_stats[8], native_usb_stats[9],
           native_usb_stats[10], native_usb_stats[11], native_usb_stats[12], native_usb_stats[13]);
    append("core: rst=%x dsts=%x dcfg=%x gctl=%x phy=%x start=%u power=%x load=%x ss_en=%u rev=%u retimer=%x rm=%u pcs=%x ucsi=%x/%x/%x/%x cam=%x\n",
           native_usb_stats[14], native_usb_stats[15], native_usb_stats[16], native_usb_stats[17], native_usb_stats[18],
           native_usb_stats[19], native_usb_stats[20], native_usb_stats[21], gSuperSpeed ? 1u : 0u,
           native_usb_stats[34], native_usb_stats[32], (unsigned)gRetimerMode, native_usb_stats[33],
           native_usb_stats[40], native_usb_stats[41], native_usb_stats[42], native_usb_stats[43],
           (unsigned)gUcsi.cam_supported);
    append("role: r=%x n=%u xhci=%x trans=%u host_act=%u quirks=%x ss_arg=%u ho=%u smmu_m0=%u cnr=%x/%ums tree=%u pm=%u/%u/%u/%u/%u/%u/%u u3=%u/%u/%u lohi=%u/%u dp=%u/%u/%u\n",
           native_usb_stats[44], native_usb_stats[45], native_usb_stats[46],
           transitioning ? 1u : 0u, hostActive ? 1u : 0u, gHostQuirksApplied,
           gUsbSsDisabled ? 0u : 1u, gUsbHostOnly ? 1u : 0u, gSmmuCoherentM0 ? 1u : 0u,
           gCnrSts, gCnrMs, platformPowerTree() ? 1u : 0u,
           gHostPowerForced, gHostPortPmForced, gHostPortPmReassert, gHostPortsSeen, gHostHubsSeen, gHostDevsSeen, gHostClassPmForced,
           gPortU3Guard ? 1u : 0u, gPortU3Blocked, gDbU3Saw,
           gXhciLoHi ? 1u : 0u, gXhciMixed64 ? 1u : 0u,
           __atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE) ? 1u : 0u,
           __atomic_load_n(&gDpFourLane, __ATOMIC_ACQUIRE) ? 1u : 0u,
           __atomic_load_n(&gDpReverse, __ATOMIC_ACQUIRE) ? 1u : 0u);
    // Skip live MMIO if a PHY transition owns the bus. A status bit read
    // before formatting cannot protect subsequent reads against a clock reset.
    if (!gPhyMuxLock || !IOLockTryLock(gPhyMuxLock)) return pos;
    if (__atomic_load_n(&gCoreTransitioning, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gPhyMuxLock);
        return pos;
    }
    if (gGlobals.va && !transitioning) {
        append("dwc3: ver=%x type=%x gsbus=%x/%x gctl=%x gsts=%x guctl1=%x guctl=%x guctl2=%x guctl3=%x u2phy=%x u3pipe=%x lluctl=%x gfladj=%x ltssm=%x\n",
               gGlobals.va[0x1a0 / 4], gGlobals.va[0x1a4 / 4],
               gGlobals.va[0x100 / 4], gGlobals.va[0x104 / 4],
               gGlobals.va[0x110 / 4], gGlobals.va[0x118 / 4],
               gGlobals.va[0x11c / 4], gGlobals.va[0x12c / 4],
               gGlobals.va[0x19c / 4], gGlobals.va[0x60c / 4],
               gGlobals.va[0x200 / 4], gGlobals.va[0x2c0 / 4],
               gGlobals.va[0x1024 / 4], gGlobals.va[0x630 / 4], gGlobals.va[0x164 / 4]);
    }
    if (gScratch.va && !transitioning) {
        append("qscr: cfg=%x hs=%x hsc=%x ss=%x\n",
               gScratch.va[0x08 / 4], gScratch.va[0x10 / 4],
               gScratch.va[0x14 / 4], gScratch.va[0x30 / 4]);
    }
    if (gSmmu.va) {
        const volatile uint32_t *cb = gSmmu.va + (gSmmuPages + gSmmuBank) * 1024;
        const uint64_t far = readReg64LoHi(cb + 0x60 / 4);
        append("smmu: gfsr=%x cb_fsr=%x cb_far=%llx cb_fsynr0=%x idr2=%x tcr2=%x\n",
               gSmmu.va[0x48 / 4], cb[0x58 / 4], (unsigned long long)far, cb[0x68 / 4],
               gSmmuIdr2, gSmmuTcr2);
    }
    append("sec: hook=%u att=%u mi1=%u polls=%u fast=%u drain=%u prog=%u skip=%u n_iman=%x n_erdp=%llx->%llx i_iman=%x i_erdp=%llx->%llx db=%u/%u last=%u/%x rc=%x\n",
           hookOn, gXhciDiag.secAttached, gUsbMaxIntrs1 ? 1u : 0u, gXhciDiag.secPolls, gXhciDiag.secFastPolls, gXhciDiag.secDrains, gXhciDiag.secProgress, gXhciDiag.secSkip,
           gXhciDiag.normIman, (unsigned long long)gXhciDiag.normBefore, (unsigned long long)gXhciDiag.normAfter,
           gXhciDiag.isoIman, (unsigned long long)gXhciDiag.isoBefore, (unsigned long long)gXhciDiag.isoAfter,
           gXhciDiag.dbCmd, gXhciDiag.dbEp0, gXhciDiag.dbLastSlot, gXhciDiag.dbLastTarget, gXhciDiag.dbLastRc);
    if (hostActive && !transitioning && gXhciRegs.va && __atomic_load_n(&gHostRoleActive, __ATOMIC_ACQUIRE)) {
        const uint32_t capLen = gXhciRegs.va[0] & 0xffu;
        const uint32_t hcs1 = gXhciRegs.va[1];
        const uint32_t hcc1 = gXhciRegs.va[0x10 / 4];
        const uint32_t dboff = gXhciRegs.va[0x14 / 4] & ~3u;
        const uint32_t rtsoff = gXhciRegs.va[0x18 / 4] & ~0x1fu;
        const uint32_t maxIntrs = (hcs1 >> 8) & 0x7ffu;
        append("xhci: cap=%x hcs1=%x(slots=%u,intrs=%u,ports=%u) hcc1=%x db=%x rts=%x dev=%u last=%x\n",
               gXhciRegs.va[0], hcs1, hcs1 & 0xffu, maxIntrs, (hcs1 >> 24) & 0xffu,
               hcc1, dboff, rtsoff, native_usb_stats[52], native_usb_stats[53]);
        if (capLen >= 0x20 && capLen <= 0x100 && !(capLen & 3u)) {
            const volatile uint32_t *op = gXhciRegs.va + capLen / 4;
            const uint64_t crcr = readReg64LoHi(op + 0x18 / 4);
            const uint64_t dcbaap = readReg64LoHi(op + 0x30 / 4);
            append("op: cmd=%x sts=%x pg=%x crcr=%llx dcbaap=%llx p1=%x p2=%x\n",
                   op[0], op[1], op[2], (unsigned long long)crcr, (unsigned long long)dcbaap,
                   op[0x400 / 4], op[0x410 / 4]);
            const uint32_t pwTotal = __atomic_load_n(&gPortWriteCount, __ATOMIC_RELAXED);
            if (pwTotal) {
                const uint32_t show = pwTotal < 6u ? pwTotal : 6u;
                const uint32_t start = pwTotal - show;
                append("pw(%u):", pwTotal);
                for (uint32_t k = 0; k < show; ++k) {
                    const PortWriteEntry &e = gPortWriteLog[(start + k) % 6u];
                    append(" p%u:%x->%x(%x)", e.port, e.oldVal, e.reqVal, e.finalVal);
                }
                append("\n");
            }
            const uint64_t dcbaaBase = dcbaap & ~63ull;
            uint32_t ptrWords[4];
            if (dcbaaBase && readDmaWords(dcbaaBase + 8u, ptrWords)) {
                const uint64_t devCtx = static_cast<uint64_t>(ptrWords[0]) | (static_cast<uint64_t>(ptrWords[1]) << 32);
                const uint32_t stride = (hcc1 & (1u << 2)) ? 64u : 32u;
                uint32_t ep0[4];
                if (devCtx && !(devCtx & 63u) && readDmaWords(devCtx + stride, ep0)) {
                    const uint64_t deq = (static_cast<uint64_t>(ep0[2]) & ~15ull) | (static_cast<uint64_t>(ep0[3]) << 32);
                    append("ep0: st=%u type=%u mps=%u cerr=%u deq=%llx\n",
                           ep0[0] & 7u, (ep0[1] >> 3) & 7u, ep0[1] >> 16, (ep0[1] >> 1) & 3u, (unsigned long long)deq);
                }
            }
        }
        append("ev1: idx=%u type=%u slot=%u ep=%u cc=%u len=%u w=%x/%x/%x/%x\n",
               gLastIr1Idx, (gLastIr1Event[3] >> 10) & 63u, gLastIr1Event[3] >> 24,
               (gLastIr1Event[3] >> 16) & 31u, gLastIr1Event[2] >> 24, gLastIr1Event[2] & 0xffffffu,
               gLastIr1Event[0], gLastIr1Event[1], gLastIr1Event[2], gLastIr1Event[3]);
        auto appendFail = [&](const char *tag, const XhciFailSnap &f) {
            if (!f.count) return;
            append("%s: c=%u i=%u cc=%u l=%u p=%x/%x ev=%x/%x/%x/%x t0=%u:%x/%x/%x/%x t1=%u:%x/%x/%x/%x t2=%u:%x/%x/%x/%x sl=%u:%x/%x/%x/%x e0=%u:%x/%x/%x/%x\n",
                   tag, f.count, f.idx, f.ev[2] >> 24, f.ev[2] & 0xffffffu, f.p1, f.p2,
                   f.ev[0], f.ev[1], f.ev[2], f.ev[3],
                   f.haveTrb, f.trb[0], f.trb[1], f.trb[2], f.trb[3],
                   f.haveTrb1, f.trb1[0], f.trb1[1], f.trb1[2], f.trb1[3],
                   f.haveTrb2, f.trb2[0], f.trb2[1], f.trb2[2], f.trb2[3],
                   f.haveSlot, f.slot[0], f.slot[1], f.slot[2], f.slot[3],
                   f.haveEp0, f.ep0[0], f.ep0[1], f.ep0[2], f.ep0[3]);
        };
        appendFail("pf1", gPreFail);
        appendFail("ff1", gFirstFail);
        if (gLastFail.count > 1u) appendFail("lf1", gLastFail);
        appendFail("st1", gStuckEp0);
        if (rtsoff >= 0x20 && rtsoff + 0x80u <= 0x8000u) {
            const volatile uint32_t *ir0 = gXhciRegs.va + (rtsoff + 0x20u) / 4;
            uint32_t ev0Idx = 0, ev0[4] = {};
            if (readRingLastEvent(ir0, ev0Idx, ev0)) {
                append("ev0: idx=%u type=%u slot=%u cc=%u w=%x/%x/%x/%x\n",
                       ev0Idx, (ev0[3] >> 10) & 63u, ev0[3] >> 24, ev0[2] >> 24,
                       ev0[0], ev0[1], ev0[2], ev0[3]);
            }
            if ((ir0[2] & 0xffffu) >= 1u) {
                uint32_t seg[4];
                if (readDmaWords(readReg64LoHi(ir0 + 4) & ~63ull, seg)) {
                    const uint64_t base = static_cast<uint64_t>(seg[0]) | (static_cast<uint64_t>(seg[1]) << 32);
                    const uint32_t len = seg[2] & 0xffffu;
                    const uint64_t erdp = readReg64LoHi(ir0 + 6) & ~15ull;
                    if (base && len >= 16u && len <= 4096u && erdp >= base && erdp - base < 16ull * len) {
                        const uint32_t endIdx = static_cast<uint32_t>((erdp - base) / 16u);
                        uint32_t foundIdx[4] = {};
                        uint32_t foundEv[4][4] = {};
                        uint32_t foundCount = 0u;
                        const uint32_t scanMax = len < 64u ? len : 64u;
                        for (uint32_t step = 1u; step <= scanMax && foundCount < 4u; ++step) {
                            const uint32_t idx = (endIdx + len - step) % len;
                            uint32_t ev[4];
                            if (!readDmaWords(base + 16ull * idx, ev)) continue;
                            const uint32_t t = (ev[3] >> 10) & 63u;
                            if (t == 0u || t == 39u) continue;  // skip empty slots & MFINDEX Wrap events
                            foundIdx[foundCount] = idx;
                            memcpy(foundEv[foundCount], ev, 16);
                            ++foundCount;
                        }
                        for (uint32_t k = 0; k < foundCount; ++k) {
                            const uint32_t rev = foundCount - 1u - k;
                            const uint32_t idx = foundIdx[rev];
                            const uint32_t *ev = foundEv[rev];
                            uint32_t ctrb[4] = {};
                            const uint32_t t = (ev[3] >> 10) & 63u;
                            uint8_t haveC = 0u;
                            if (t == 33u) {
                                const uint64_t cpa = static_cast<uint64_t>(ev[0]) | (static_cast<uint64_t>(ev[1]) << 32);
                                if (readDmaWords(cpa, ctrb)) haveC = 1u;
                            }
                            append("c%u: i=%u t=%u s=%u cc=%u ev=%x/%x/%x/%x cmd=%u:%x/%x/%x/%x\n",
                                   k, idx, t, ev[3] >> 24, ev[2] >> 24,
                                   ev[0], ev[1], ev[2], ev[3],
                                   haveC, ctrb[0], ctrb[1], ctrb[2], ctrb[3]);
                        }
                    }
                }
            }
            for (unsigned i = 0; i < 3 && i < maxIntrs; ++i) {
                const uint64_t off = (uint64_t)rtsoff + 0x20u + i * 0x20u;
                if (off + 0x20u > 0x8000u) break;
                const volatile uint32_t *ir = gXhciRegs.va + off / 4;
                append("ir%u: iman=%x imod=%x erstsz=%x erstba=%llx erdp=%llx\n",
                       i, ir[0], ir[1], ir[2],
                       (unsigned long long)readReg64LoHi(ir + 4),
                       (unsigned long long)readReg64LoHi(ir + 6));
            }
        }
    }
    IOLockUnlock(gPhyMuxLock);
    return pos;
}
