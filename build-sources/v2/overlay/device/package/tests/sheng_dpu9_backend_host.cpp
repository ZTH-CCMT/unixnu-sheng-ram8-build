// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for package/ShengDpu9Backend.cpp (ABI v2 multi-layer) against
// GopFramebuffer NativeDpuBackend.h and UniXNU-sm8550-common Sm8550Dpu9*.h.
#define SHENG_DPU9_HOST_TEST 1
#ifdef NDEBUG
#error Host checks must not discard assertions
#endif
static unsigned gReleaseEvents;
#define SHENG_DPU9_HOST_NOTIFY() (++gReleaseEvents)
static void (*gMidScan)();
#define SHENG_DPU9_HOST_SCAN(i) do { if ((i) == 1u && gMidScan) { auto fn = gMidScan; gMidScan = nullptr; fn(); } } while (0)
#include "../ShengDpu9Backend.cpp"

static bool gHostDpActive = false;
extern "C" bool sheng_dp_dpu_is_active(void) { return gHostDpActive; }

#include <cassert>
#include <cstdio>
#include <unordered_map>

namespace {

struct MockRegs {
    std::unordered_map<uint32_t, uint32_t> mdss;
    std::unordered_map<uint32_t, uint32_t> mdp;
    std::unordered_map<uint32_t, uint32_t> dsi[2];
    uint64_t ticks = 1000u;
    uint32_t hbb = 15u;
    uint32_t barriers = 0u;
    unsigned startupProbes = 0u, prematureModes = 0u;
    unsigned flushReads = 0u, clearAfter = 0u;
    unsigned fpWrites = 0;
    bool advanceFrameOnFlush = false;
    unsigned flushAdvances = 0;
};

uint32_t mRdMdss(void *c, uint32_t o) { auto *m = static_cast<MockRegs *>(c); return m->mdss[o]; }
void     mWrMdss(void *c, uint32_t o, uint32_t v) { static_cast<MockRegs *>(c)->mdss[o] = v; }
uint32_t mRdMdp(void *c, uint32_t o) {
    auto *m = static_cast<MockRegs *>(c);
    if (m->startupProbes) {
        ++m->startupProbes;
        m->prematureModes += native_adreno_dpu_ubwc_mode() != 0u;
    }
    if (o == 0x15018u) {
        ++m->flushReads;
        if (m->clearAfter && !--m->clearAfter) m->mdp[o] = 0u;
    }
    return m->mdp[o];
}
void     mWrMdp(void *c, uint32_t o, uint32_t v) {
    auto *m = static_cast<MockRegs *>(c);
    if (m->advanceFrameOnFlush && o == sm8550_dpu9::ctlBase(0u) + sm8550_dpu9::kCtlFlush) {
        ++m->mdp[0x350ac];
        ++m->flushAdvances;
    }
    if ((o & 0xfffu) == 0x200u) {
        for (unsigned p=0; p<sm8550_dpu9::kPipeCount; ++p)
            if (o == sm8550_dpu9::ssppBase(p)+0x200u) ++m->fpWrites;
    }
    m->mdp[o] = v;
}
uint32_t mRdDsi(void *c, unsigned i, uint32_t o) { return static_cast<MockRegs *>(c)->dsi[i][o]; }
void     mWrDsi(void *c, unsigned i, uint32_t o, uint32_t v) { static_cast<MockRegs *>(c)->dsi[i][o] = v; }
uint64_t mNow(void *c) { return ++static_cast<MockRegs *>(c)->ticks; }
uint32_t mHbb(void *c) { return static_cast<MockRegs *>(c)->hbb; }
void     mBar(void *c) { ++static_cast<MockRegs *>(c)->barriers; }

} // namespace

int main() {
    MockRegs mock;
    unsigned errors = 0;
    const auto check = [&](bool ok, const char *name) {
        if (!ok) { std::fprintf(stderr, "FAIL %s\n", name); ++errors; }
    };
    // Live bootloader MDSS_UBWC_DEC_HW_VERSION = UBWC 4.3 (0x40030001), FDT overrides HBB to 15.
    mock.mdss[kMdssUbwcDecHwVer] = 0x40030001u;
    mock.mdss[kMdssUbwcStaticReg] = 0u;
    mock.mdss[kMdssUbwcCtrl2Reg] = 0u;
    mock.mdss[kMdssUbwcPredModeReg] = 0u;
    // Live bootloader dual-LM DPU_MIXER_SOURCESPLIT state on VIG0/VIG1 & LM1 + VIG0 QoS snapshot.
    const uint32_t v0 = sm8550_dpu9::vigBase(0u);
    const uint32_t v1 = sm8550_dpu9::vigBase(1u);
    mock.mdp[v0 + sm8550_dpu9::kSsppSrcFormat] = 0x237ffu;
    mock.mdp[v0 + sm8550_dpu9::kSsppSrcUnpackPat] = 0x03020001u;
    mock.mdp[v0 + sm8550_dpu9::kSsppFetchConfig] = 0x87u;
    mock.mdp[v0 + kSsppDangerLut] = 0x000fffffu;
    mock.mdp[v0 + kSsppSafeLut] = 0x0000fff0u;
    mock.mdp[v0 + kSsppQosCtrl] = 0x00000003u;
    mock.mdp[v0 + kSsppCreqLut0] = 0x11223344u;
    mock.mdp[v0 + kSsppCreqLut1] = 0x55667788u;
    mock.mdp[v0 + sm8550_dpu9::kSsppCdpCntl] = 0x0000001du;
    mock.mdp[v0 + kSsppClkCtrl] = 0x00000001u;
    mock.mdp[v1 + sm8550_dpu9::kSsppOutXy] = 1524u;
    mock.mdp[sm8550_dpu9::lmBase(1u) + sm8550_dpu9::kLmOpMode] = 1u << 31;
    // Independent MDP-relative fixture, deliberately not using the driver's offsets.
    mock.mdp[0x35000] = 1u;
    mock.mdp[0x350a8] = 3u;
    mock.mdp[0x3526c] = 1u;
    mock.mdp[0x350ac] = 42u;
    mock.mdp[0x3506c] = 0u;

    gDpu9.io = {&mock, mRdMdss, mWrMdss, mRdMdp, mWrMdp, mRdDsi, mWrDsi, mNow, mHbb, mBar};
    const NativeDpuBackendOps *ops = sheng_dpu9_backend_ops();
    assert(nativeDpuBackendOpsValid(ops));
    assert(nativeDpuBackendHasV2(ops));
    assert(nativeDpuBackendDefaultLayers(ops) == 4u);
    assert(nativeDpuBackendSlotMask(ops, true) == native_dpu::kDefaultSlotMaskMultiDpSafe);
    assert(ops->internalSlotMask == 0x0f0fu);
    assert((ops->capabilities & native_dpu::kCapDefaultMultiLayer) != 0u);
    assert((ops->capabilities & native_dpu::kCapUbwcCompanion) != 0u);

    native_dpu9_ubwc_mode = 2;
    assert(native_adreno_dpu_ubwc_mode() == 0u);
    mock.startupProbes = 1u;
    assert(ops->start(ops->context, 3048u, 2032u, 120u));
    assert(mock.startupProbes > 1u && mock.prematureModes == 0u);
    mock.startupProbes = 0u;
    assert(native_adreno_dpu_ubwc_mode() == 2u);
    assert(gDpu9.topo.mixers == 2u && gDpu9.topo.sliceWidth() == 1524u);
    assert(gDpu9.srcSplit);
    assert(gDpu9.ubwc.highestBankBit == 15u);
    assert(native_dpu_ubwc_ready() && native_adreno_dpu_ubwc_ready());
    assert(native_dpu_ubwc_hbb() == 15u);
    const auto counter = [&]() { return ops->frameCounter(ops->context); };
    check(counter() == 42u, "INTF1 at +0, not +0x6c");
    mock.mdp[0x3506c] = 1u;
    for (unsigned reg : {0x35000u, 0x350a8u, 0x3526cu}) {
        uint32_t prev = mock.mdp[reg];
        mock.mdp[reg] = 0u;
        check(counter() == 0u, "disabled timing, counting or scanout");
        mock.mdp[reg] = prev;
    }
    mock.mdp[0x350ac] = UINT32_MAX;
    uint32_t beforeWrap = counter();
    mock.mdp[0x350ac] = 0u;
    uint32_t atWrap = counter();
    mock.mdp[0x350ac] = 1u;
    check(beforeWrap && atWrap && atWrap != beforeWrap && atWrap != counter(), "wrap is a valid frame");
    mock.mdp[0x350ac] = 42u;
    // Mainline msm_mdss_6x_setup_ubwc(): swizzle=6 | bank_spread=1<<3 | (hbb-13)=2<<4 | macrotile=1<<12
    assert(mock.mdss[kMdssUbwcStaticReg] == (6u | (1u << 3) | (2u << 4) | (1u << 12)));
    assert(mock.mdss[kMdssUbwcCtrl2Reg] == 2u);
    assert(mock.mdss[kMdssUbwcPredModeReg] == 1u);

    // 1. 3-stage preparing -> armed -> shown scanout-busy + dual-LM src_split + LM0/LM1 blend init + QoS copy.
    native_dpu::LayerDesc layers[2]{};
    layers[0].active = true;
    layers[0].mrEligible = true;
    layers[0].format = native_dpu::kFmtBgra8;
    layers[0].stride = 3048u * 4u;
    layers[0].iova = 0x10000000u;
    layers[0].geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    layers[0].surface = {0x900000000ull, 0x900800000ull, 0x901000000ull, 0x10000000u, 6048u, 1u, 0x990000000ull};

    layers[1].active = true;
    layers[1].mrEligible = true;
    layers[1].format = native_dpu::kFmtL10r;
    layers[1].stride = 400u * 4u;
    layers[1].iova = 0x12000000u;
    layers[1].geom = {0, 0, 400, 200, 100, 100, 400, 200};
    layers[1].surface = {0x902000000ull, 0x902040000ull, 0x902080000ull, 0x12000000u, 80u, 2u, 0x902000000ull};

    // Reserve preparing before present()
    ops->reserveScanout(ops->context, &layers[0].surface, 1u);
    assert(ops->scanoutBusy(ops->context, layers[0].surface.first));
    assert(ops->scanoutBusy(ops->context, layers[0].surface.anchorPa));
    const unsigned prior = gReleaseEvents;
    ops->reserveScanout(ops->context, nullptr, 0u);
    check(!ops->scanoutBusy(ops->context, layers[0].surface.first) &&
          !ops->scanoutBusy(ops->context, layers[0].surface.anchorPa) &&
          gReleaseEvents == prior + 1u, "cancelled preparation wakes GPU");
    const unsigned afterCancel = gReleaseEvents;
    ops->reserveScanout(ops->context, nullptr, 0u);
    check(gReleaseEvents == afterCancel, "no duplicate cancellation wake");
    ops->reserveScanout(ops->context, &layers[0].surface, 1u);

    assert(ops->canScanout(ops->context, layers, 2u));
    uint64_t hint = 0u;
    assert(ops->presentWithBackground(ops->context, layers, 2u, 0xff112233u, false, &hint));
    assert(hint > 1000u && gDpu9.fullPrograms == 1u && gDpu9.fastFlips == 0u);
    assert(ops->scanoutBusy(ops->context, layers[0].surface.first));
    assert(ops->scanoutBusy(ops->context, layers[0].surface.anchorPa));
    assert(ops->scanoutBusy(ops->context, layers[1].surface.first));

    // Verify LM0 and LM1 blend stages 3..10 were initialized and border color written.
    for (unsigned lm = 0; lm < 2u; ++lm) {
        const uint32_t lb = sm8550_dpu9::lmBase(lm);
        assert(mock.mdp[lb + kLmBlendBase + 3u * kLmBlendStride + kLmBlendConstAlphaOff] == kLmBlendConstPremul);
        assert(mock.mdp[lb + kLmBlendBase + 3u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpPremul);
        assert(mock.mdp[lb + kLmBlendBase + 10u * kLmBlendStride + kLmBlendOpOffset] == kLmBlendOpPremul);
        assert(mock.mdp[lb + sm8550_dpu9::kLmBorderColor0] != 0u);
        assert(mock.mdp[lb + sm8550_dpu9::kLmBorderColor1] != 0u);
    }
    // Verify src_split: VIG1 OUT_XY.x == 1524 (pair-relative), BOTH LM0 and LM1 carry identical stages + BORDER_EN.
    assert((mock.mdp[v1 + sm8550_dpu9::kSsppOutXy] & 0xffffu) == 1524u);
    const uint32_t ctl0 = sm8550_dpu9::ctlBase(0u);
    assert((mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] & kCtlBorderEn) != 0u);
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] == mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0 + 4u]);
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt0] == mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt0 + 4u]);
    // Verify DMA0 inherited VIG0 QoS snapshot.
    const uint32_t d0 = sm8550_dpu9::dmaBase(0u);
    assert(mock.mdp[d0 + kSsppDangerLut] == 0x000fffffu);
    assert(mock.mdp[d0 + kSsppSafeLut] == 0x0000fff0u);
    assert(mock.mdp[d0 + kSsppQosCtrl] == 0x00000003u);
    assert(mock.mdp[d0 + kSsppCreqLut0] == 0x11223344u);
    assert(mock.mdp[d0 + kSsppClkCtrl] == 0x00000001u);

    // Pending flush prevents early latch; clearing CTL_FLUSH latches and promotes armed -> shown.
    uint64_t confirm = 0u;
    assert(!ops->pollLatched(ops->context, &confirm));
    mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
    assert(ops->pollLatched(ops->context, &confirm));
    assert(confirm > hint && gDpu9.latches == 1u);
    native_dpu::SurfaceKey live[4]{};
    assert(ops->activeScanoutKeys(ops->context, live, 4u) == 2u);
    const unsigned afterLatch = gReleaseEvents;
    check(ops->pollLatched(ops->context, &confirm) &&
          ops->activeScanoutKeys(ops->context, live, 4u) == 2u &&
          ops->scanoutBusy(ops->context, layers[0].surface.first) &&
          ops->scanoutBusy(ops->context, layers[0].surface.anchorPa) &&
          gReleaseEvents == afterLatch, "a second poll must not retire the displayed page");

    // 2. Same-layout fast flip updates addresses without full program.
    layers[0].iova = 0x14000000u;
    assert(ops->presentWithBackground(ops->context, layers, 2u, 0xff112233u, true, &hint));
    assert(gDpu9.fastFlips == 1u && gDpu9.fullPrograms == 1u);
    mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
    assert(ops->pollLatched(ops->context, &confirm));

    // 3. Scaled NV12 video layer spanning LM0+LM1 seam (x=1524): verify full CSC10 + split QSEED4 + SW_PIX_EXT.
    native_dpu::LayerDesc vid{};
    vid.active = true;
    vid.format = native_dpu::kFmtNv12Video;
    vid.iova = 0x20000000u;
    vid.geom = {0, 0, 1920, 1080, 0, 0, 3048, 2032};
    vid.video = {0u, 1920u * 1088u, 1920u, 1920u, 1920u * 1088u * 3u / 2u, 709u, false, false, 0u};
    vid.surface = {0x910000000ull, 0x910100000ull, 0x910200000ull, 0x20000000u, 768u, 3u, 0x910000000ull};
    assert(ops->canScanout(ops->context, &vid, 1u));
    assert(ops->present(ops->context, &vid, 1u, false, &hint));
    assert(gDpu9.fullPrograms == 2u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppCsc10Offset] == 3u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcUnpackPat] == kSsppVideoUnpackPat);
    assert(mock.mdp[v0 + kSsppCsc10PreClamp] != 0u);
    assert(mock.mdp[v0 + kSsppCsc10PostClamp] != 0u);
    assert((mock.mdp[v0 + sm8550_dpu9::kSsppQseed4OpMode] & 1u) == 1u);
    assert(mock.mdp[v0 + kQseed4OutSize] == ((2032u << 16) | 1524u));
    assert(mock.mdp[v1 + kQseed4OutSize] == ((2032u << 16) | 1524u));
    assert(mock.mdp[v0 + kQseed4PhaseStepX] != 0u && mock.mdp[v0 + kQseed4PhaseStepUVX] == mock.mdp[v0 + kQseed4PhaseStepX] / 2u);
    // Seam overfetch: VIG0 right_ftch > 0 and VIG1 left_ftch > 0 across x=1524.
    assert(((mock.mdp[v0 + kSsppSwPixExtC0Lr] >> 24) & 0xffu) > 0u);
    assert(((mock.mdp[v1 + kSsppSwPixExtC0Lr] >> 8) & 0xffu) > 0u);

    // 4. SmartDMA v2.5 REC1 (0x160..0x17c) + CTL_LAYER_EXT4 (0x00b8) + sheng_dpu9_release_dma45().
    //    Build a 4-layer frame with 2 scaled fullscreen layers (claims all 4 VIG0..3) and
    //    2 fullscreen overlays (claims DMA0..3), plus test DMA4/5 via 4 fullscreen unscaled layers + release.
    native_dpu::LayerDesc four[4]{};
    // Layer 0: scaled fullscreen (takes VIG0+VIG1)
    four[0].active = true; four[0].format = native_dpu::kFmtBgra8;
    four[0].stride = 1920u * 4u; four[0].iova = 0x10000000u;
    four[0].geom = {0, 0, 1920, 1080, 0, 0, 3048, 2032};
    // Layer 1: scaled fullscreen (takes VIG2+VIG3)
    four[1].active = true; four[1].format = native_dpu::kFmtBgra8;
    four[1].stride = 1920u * 4u; four[1].iova = 0x11000000u;
    four[1].geom = {0, 0, 1920, 1080, 0, 0, 3048, 2032};
    // Layer 2: fullscreen unscaled (takes DMA0+DMA1)
    four[2].active = true; four[2].mrEligible = true; four[2].format = native_dpu::kFmtBgra8;
    four[2].stride = 3048u * 4u; four[2].iova = 0x12000000u;
    four[2].geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    // Layer 3: fullscreen unscaled (takes DMA2+DMA3)
    four[3].active = true; four[3].mrEligible = true; four[3].format = native_dpu::kFmtBgra8;
    four[3].stride = 3048u * 4u; four[3].iova = 0x13000000u;
    four[3].geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    assert(ops->canScanout(ops->context, four, 4u));
    assert(ops->present(ops->context, four, 4u, false, &hint));
    // Verify CSC10 was cleared on VIG0/VIG1 when switching back to RGB.
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppCsc10Offset] == 0u);
    assert(mock.mdp[v1 + sm8550_dpu9::kSsppCsc10Offset] == 0u);

    // Exercise SmartDMA REC1 directly on DMA0 and DMA4 on CTL_LAYER_EXT4 (0x00b8) + sheng_dpu9_release_dma45.
    {
        sm8550_dpu9::rm::Plan mrPlan{};
        mrPlan.count = 3u;
        mrPlan.pipeMask = (1u << 4) | (1u << 8); // DMA0 + DMA4
        mrPlan.mrPipeMask = (1u << 4);
        mrPlan.mrMode[4] = sm8550_dpu9::rm::kTimeMx;
        mrPlan.usesDma45 = true;
        mrPlan.usesMr = true;
        mrPlan.items[0] = {4, 0, 0, 0, 5, sm8550_dpu9::rm::kTimeMx, 0, 400, 0, 100};
        mrPlan.items[1] = {4, 1, 1, 0, 6, sm8550_dpu9::rm::kTimeMx, 0, 300, 200, 300};
        mrPlan.items[2] = {8, 0, 2, 0, 7, sm8550_dpu9::rm::kSolo,   0, 200, 0, 100};
        native_dpu::LayerDesc mrL[3]{};
        mrL[0].active = true; mrL[0].mrEligible = true; mrL[0].format = native_dpu::kFmtBgra8;
        mrL[0].stride = 1600u; mrL[0].iova = 0x21000000u; mrL[0].geom = {0, 0, 400, 100, 0, 0, 400, 100};
        mrL[1].active = true; mrL[1].mrEligible = true; mrL[1].format = native_dpu::kFmtBgra8;
        mrL[1].stride = 1200u; mrL[1].iova = 0x22000000u; mrL[1].geom = {0, 0, 300, 100, 0, 200, 300, 100};
        mrL[2].active = true; mrL[2].mrEligible = true; mrL[2].format = native_dpu::kFmtBgra8;
        mrL[2].stride = 800u;  mrL[2].iova = 0x23000000u; mrL[2].geom = {0, 0, 200, 100, 0, 0, 200, 100};

        programPipeRec0(gDpu9, mrPlan.items[0], mrL[0], true);
        programPipeRec0(gDpu9, mrPlan.items[2], mrL[2], false);
        programPipeRec1(gDpu9, mrPlan.items[1], mrL[1]);
        programCtl0Mixers(gDpu9, mrPlan, false, 0u, 0u);
        gDpu9.usedPipeMask = mrPlan.pipeMask;
        gDpu9.usedMrMask = mrPlan.mrPipeMask;

        assert(mock.mdp[d0 + kSsppRec1OutSize] == ((100u << 16) | 300u));
        assert(mock.mdp[d0 + kSsppRec1OutXy] == ((200u << 16) | 0u));
        assert(mock.mdp[d0 + kSsppRec1SrcSize] == ((100u << 16) | 300u));
        assert(mock.mdp[d0 + kSsppRec1SrcXy] == 0u);
        assert(mock.mdp[d0 + kSsppMultirectOp] == kMultirectTimeMx);
        assert(mock.mdp[d0 + kSsppRec1SrcFormat] == gDpu9.defaultBgraFmt);
        assert(mock.mdp[d0 + kSsppRec1UnpackPat] == gDpu9.defaultBgraPat);
        assert(mock.mdp[d0 + kSsppRec1SrcOpMode] == kMdpOpPeOverride);
        assert(mock.mdp[d0 + sm8550_dpu9::kSsppSrcYstride0] == ((1200u << 16) | 1600u));
        assert(mock.mdp[d0 + sm8550_dpu9::kSsppSrc1Addr] == 0x22000000u);
        // DMA4 staged at CTL_LAYER_EXT4 (0x00b8 / 0x00bc for LM0/LM1 under src_split).
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4] == 7u);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4 + 4u] == 7u);

        // External DP claims DMA4/5 -> sheng_dpu9_release_dma45 detaches from CTL_0 cleanly.
        gHostDpActive = true;
        mock.mdp[ctl0 + sm8550_dpu9::kCtlFlush] = 0u;
        mock.clearAfter = 2u;
        sheng_dpu9_release_dma45();
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4] == 0u);
        assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayerExt4 + 4u] == 0u);
        assert((gDpu9.usedPipeMask & ((1u << 8) | (1u << 9))) == 0u);
        assert(gDpu9.dma45Releases == 1u);
        gHostDpActive = false;
    }

    // 5. Zero active layers border fill via presentWithBackground.
    assert(ops->canScanout(ops->context, nullptr, 0u));
    assert(ops->presentWithBackground(ops->context, nullptr, 0u, 0xff445566u, false, &hint));
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlFetchPipeActive] == 0u);
    assert(mock.mdp[ctl0 + sm8550_dpu9::kCtlLayer0] == kCtlBorderEn);
    assert(mock.mdp[d0 + kSsppMultirectOp] == 0u); // cleaned up by cleanupRemovedPipes!

    // 6. Refresh rate, VFP-scheduled DCS, and querySurfaceFences delegation.
    assert(ops->querySurfaceFences == nullptr);
    assert(ops->setRefreshRate(ops->context, 144u) && ops->getRefreshRate(ops->context) == 144u);
    assert(!ops->setRefreshRate(ops->context, 75u));
    const uint8_t dcs[2] = {0x51u, 0xffu};
    assert(ops->scheduleVfpDcs(ops->context, dcs, sizeof(dcs), 0u));
    const uint32_t wantSched = (1u << 28) | (kNt36532eVpw + kNt36532eVbp + 2032u + 1u);
    assert(mock.dsi[0][kDsiDmaSchedCtrl] == wantSched && mock.dsi[1][kDsiDmaSchedCtrl] == wantSched);

    // 7. Mainline UBWC 4.0 fullscreen BGRA scanout (3048x2032) + data/meta error W1C + return to linear.
    native_dpu::LayerDesc ubwcLayer{};
    ubwcLayer.active = true;
    ubwcLayer.mrEligible = false;
    ubwcLayer.format = native_dpu::kFmtBgra8;
    ubwcLayer.stride = 12288u;
    ubwcLayer.iova = 0x30000000u;
    ubwcLayer.geom = {0, 0, 3048, 2032, 0, 0, 3048, 2032};
    ubwcLayer.ubwc = {true, 98304u, 12288u, 192u, 25067520u};
    ubwcLayer.surface = {0x920000000ull, 0x920800000ull, 0x921000000ull, 0x30000000u, 6120u, 4u, 0x920000000ull};
    assert(ops->canScanout(ops->context, &ubwcLayer, 1u));
    assert(ops->present(ops->context, &ubwcLayer, 1u, false, &hint));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc0Addr] == 0x30000000u + 98304u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc1Addr] == 0u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc2Addr] == 0x30000000u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc3Addr] == 0u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcYstride0] == 12288u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcYstride1] == 192u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcFormat] == 0x800237ffu);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcUnpackPat] == 0x03010002u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppUbwcStaticCtrl] == (1u << 30));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppFetchConfig] == (0x87u | (2u << 18)));
    assert((mock.mdp[v0 + sm8550_dpu9::kSsppSrcOpMode] & (kMdpOpBwcEn | kMdpOpPeOverride)) == (kMdpOpBwcEn | kMdpOpPeOverride));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcSize] == ((2032u << 16) | 1524u));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcImgSize] == ((2032u << 16) | 3048u));
    assert(mock.mdp[v0 + kSsppSwPixExtC0Req] == ((2032u << 16) | 1524u));
    assert(native_dpu9_ubwc_diag[5] == 1u);

    // Inject UBWC data + meta errors and confirm fast-flip observes and W1C-clears both.
    mock.mdp[v0 + sm8550_dpu9::kSsppUbwcErrorStatus] = 0x1u;
    mock.mdp[v0 + kSsppUbwcMetaErr] = 0x2u;
    ubwcLayer.iova = 0x32000000u;
    assert(ops->present(ops->context, &ubwcLayer, 1u, true, &hint));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc0Addr] == 0x32000000u + 98304u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrc2Addr] == 0x32000000u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppUbwcErrorStatus] == kUbwcErrClearBit);
    assert(mock.mdp[v0 + kSsppUbwcMetaErr] == kUbwcErrClearBit);
    assert(gDpu9.ubwcMetaErrors == 1u && gDpu9.ubwcErrors.totalEvents == 2u);
    assert(native_dpu9_ubwc_diag[5] == 2u);

    // Switching back to linear clears UBWC pipe state.
    assert(ops->present(ops->context, &layers[0], 1u, false, &hint));
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppUbwcStaticCtrl] == 0u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppFetchConfig] == 0x87u);
    assert(mock.mdp[v0 + sm8550_dpu9::kSsppSrcYstride1] == 0u);
    assert((mock.mdp[v0 + sm8550_dpu9::kSsppSrcOpMode] & kMdpOpBwcEn) == 0u);

    // 8. 16-slot DPUQ registry (including slots 8..11!) + 128-entry UBWC table + native_dpu_query_ubwc_surface.
    native_dpu_set_scanout_slot(0u, 0x930000000ull);
    native_dpu_set_scanout_slot(4u, 0x950000000ull);
    native_dpu_set_scanout_slot(11u, 0x970000000ull);
    assert(native_adreno_is_dpu_scanout_surface(0x930000000ull));
    assert(native_adreno_is_dpu_scanout_surface(0x950000000ull));
    assert(native_adreno_is_dpu_scanout_surface(0x970000000ull));
    assert(!native_adreno_is_dpu_scanout_surface(0x940000000ull));

    assert(native_adreno_note_ubwc_surface(0x930000000ull, 25067520u, 98304u, 12288u, 192u));
    void *compOut = nullptr;
    uint32_t uTotal = 0, uOff = 0, uPitch = 0, uFlag = 0;
    assert(native_dpu_query_ubwc_surface(0x930000000ull, &uTotal, &uOff, &uPitch, &uFlag));
    assert(uTotal == 25067520u && uOff == 98304u && uPitch == 12288u && uFlag == 192u);
    assert(native_dpu_retain_ubwc_companion(0x930000000ull, &compOut, &uTotal, &uOff, &uPitch, &uFlag));
    assert(compOut == nullptr && uTotal == 25067520u && uOff == 98304u && uPitch == 12288u && uFlag == 192u);
    assert(native_dpu_ubwc_companion_matches(0x930000000ull, nullptr, true));
    native_adreno_clear_ubwc_surface(0x930000000ull);
    assert(!native_dpu_query_ubwc_surface(0x930000000ull, nullptr, nullptr, nullptr, nullptr));
    assert(native_dpu_ubwc_companion_matches(0x930000000ull, nullptr, false));

    int dummyComp = 0;
    assert(native_adreno_note_ubwc_companion(0x931000000ull, &dummyComp, 25067520u, 98304u, 12288u, 192u));
    assert(native_dpu_retain_ubwc_companion(0x931000000ull, &compOut, &uTotal, &uOff, &uPitch, &uFlag));
    assert(compOut == &dummyComp);
    assert(native_dpu_ubwc_companion_matches(0x931000000ull, &dummyComp, true));
    assert(!native_dpu_ubwc_companion_matches(0x931000000ull, nullptr, true));
    native_adreno_clear_ubwc_by_companion(&dummyComp);
    assert(native_dpu_ubwc_companion_matches(0x931000000ull, &dummyComp, false));
    // A recycled PA can still point at the exact same companion descriptor.
    // Exercise each metadata field independently, with and without a companion.
    for (bool paired : {false, true}) {
        constexpr uint64_t anchor = 0x932000000ull;
        void *desc = paired ? &dummyComp : nullptr;
        const native_dpu::UbwcInfo linear{};
        const native_dpu::UbwcInfo old{true, 98304u, 12288u, 192u, 25133056u};
        auto add = [&](const native_dpu::UbwcInfo &u) {
            if (paired) return native_adreno_note_ubwc_companion(anchor, desc, u.totalBytes,
                u.pixelOffset, u.pixelPitch, u.flagPitch);
            return native_adreno_note_ubwc_surface(anchor, u.totalBytes, u.pixelOffset,
                u.pixelPitch, u.flagPitch);
        };
        auto remove = [&]() {
            if (paired) native_adreno_clear_ubwc_by_companion(desc);
            else native_adreno_clear_ubwc_surface(anchor);
        };
        assert(native_dpu_ubwc_layout_matches(anchor, nullptr, &linear));
        assert(add(old));
        assert(native_dpu_ubwc_layout_matches(anchor, desc, &old));
        assert(!native_dpu_ubwc_layout_matches(anchor, nullptr, &linear));
        remove();
        for (unsigned field = 0; field < 4; ++field) {
            auto changed = old;
            if (field == 0) changed.pixelOffset += 4096;
            if (field == 1) changed.pixelPitch -= 256;
            if (field == 2) changed.flagPitch += 64;
            if (field == 3) changed.totalBytes += 4096;
            assert(add(changed));
            assert(native_dpu_ubwc_companion_matches(anchor, desc, true));
            assert(!native_dpu_ubwc_layout_matches(anchor, desc, &old));
            assert(native_dpu_ubwc_layout_matches(anchor, desc, &changed));
            remove();
            assert(!native_dpu_ubwc_layout_matches(anchor, desc, &changed));
        }
    }
    std::puts("PASS UBWC same-anchor offset, pitch, flag pitch and size changes");
    native_dpu_set_scanout_slot(0u, 0u);
    native_dpu_set_scanout_slot(4u, 0u);
    native_dpu_set_scanout_slot(11u, 0u);
    assert(!native_adreno_is_dpu_scanout_surface(0x930000000ull));
    assert(!native_adreno_is_dpu_scanout_surface(0x950000000ull));
    assert(!native_adreno_is_dpu_scanout_surface(0x970000000ull));

    // A real displayed page and an unpolled cursor must stay pinned until
    // the zero-layer commit reaches the panel. Check both entry points.
    for (bool standalone : {true, false}) {
        const uint32_t reg = ctl0 + sm8550_dpu9::kCtlFlush;
        mock.mdp[0x350ac] = standalone ? 41u : UINT32_MAX - 1u;
        assert(ops->present(ops->context, layers, 2u, false, nullptr));
        mock.mdp[reg] = 0u;
        ++mock.mdp[0x350ac]; // prior unpolled test frames may still be scanning
        assert(ops->pollLatched(ops->context, nullptr));
        const auto old = layers[0].surface.first;
        const auto other = layers[1].surface.first;
        assert(ops->scanoutBusy(ops->context, old));
        layers[1].surface.first ^= 0x20000000ull;
        const auto cursor = layers[1].surface.first;
        assert(ops->present(ops->context, layers, 2u, true, nullptr));
        const unsigned before = gReleaseEvents;
        if (standalone) assert(ops->blank(ops->context, true));
        else assert(ops->presentWithBackground(ops->context, layers, 0u, 0xff000000u, false, nullptr));
        assert(mock.mdp[reg] && !ops->pollLatched(ops->context, nullptr));
        assert(ops->scanoutBusy(ops->context, old) && ops->scanoutBusy(ops->context, other));
        assert(ops->scanoutBusy(ops->context, cursor) && gReleaseEvents == before);
        mock.mdp[reg] = 0u;
        assert(!ops->pollLatched(ops->context, nullptr)); // same frame
        mock.mdp[0x3526c] = 0u;
        assert(!ops->pollLatched(ops->context, nullptr)); // temporary loss
        assert(ops->scanoutBusy(ops->context, old) && gReleaseEvents == before);
        mock.mdp[0x3526c] = 1u;
        native_dpu::SurfaceKey next{};
        next.first = 0x9d0000000ull;
        ops->reserveScanout(ops->context, &next, 1u);
        ++mock.mdp[0x350ac];
        assert(ops->pollLatched(ops->context, nullptr));
        assert(!ops->scanoutBusy(ops->context, old) && !ops->scanoutBusy(ops->context, other));
        assert(!ops->scanoutBusy(ops->context, cursor) && ops->scanoutBusy(ops->context, next.first));
        assert(ops->frameCounter(ops->context) == 0u);
        if (ops->scanoutReleased) ops->scanoutReleased(ops->context);
        assert(ops->pollLatched(ops->context, nullptr) && gReleaseEvents == before + 1u);
        ops->reserveScanout(ops->context, nullptr, 0u);
        assert(ops->blank(ops->context, false));
    }
    std::puts("PASS black frame handoff: shown + armed, FLUSH, frame advance, wake once, preserve prep");

    const uint32_t flush = ctl0 + sm8550_dpu9::kCtlFlush;
    const auto page = [&](unsigned index) {
        auto layer = layers[0];
        const uint64_t pa = 0xa00000000ull + index * 0x1000000ull;
        layer.iova = 0x20000000u + index * 0x02000000u;
        layer.surface = {pa, pa + 4096u, pa + 8192u, layer.iova, 6048u, index + 1u, pa + 12288u};
        return layer;
    };
    const auto submit = [&](unsigned index) {
        auto layer = page(index);
        return ops->present(ops->context, &layer, 1u, true, nullptr);
    };
    const auto expectBusy = [&](unsigned index, bool expected) {
        const auto k = page(index).surface;
        for (uint64_t address : {k.first, k.middle, k.last, k.anchorPa}) {
            assert(ops->scanoutBusy(ops->context, address) == expected);
        }
    };
    // Black was confirmed, then two successive bright submissions were
    // cancelled before poll. Neither page can be returned at the third submit.
    const unsigned beforeRecovery = gReleaseEvents;
    assert(submit(0));
    expectBusy(0, true);
    assert(!gDpu9.busy.hasRetained());
    ++mock.mdp[0x350ac];
    mock.mdp[flush] = 0u;
    assert(submit(1));
    expectBusy(0, true);
    expectBusy(1, true);
    assert(submit(2));
    for (unsigned i = 0; i <= 2; ++i) expectBusy(i, true);
    assert(!ops->pollLatched(ops->context, nullptr));
    mock.mdp[flush] = 0u;
    assert(!ops->pollLatched(ops->context, nullptr));
    const auto prep = page(3).surface;
    ops->reserveScanout(ops->context, &prep, 1u);
    for (unsigned i = 0; i <= 3; ++i) expectBusy(i, true);
    assert(gReleaseEvents == beforeRecovery);
    ++mock.mdp[0x350ac];
    assert(ops->pollLatched(ops->context, nullptr));
    assert(ops->pollLatched(ops->context, nullptr));
    assert(gReleaseEvents == beforeRecovery + 1 && !gDpu9.busy.hasRetained());
    expectBusy(0, false);
    expectBusy(1, false);
    expectBusy(2, true);
    expectBusy(3, true);
    assert(ops->activeScanoutKeys(ops->context, live, 4u) == 1u && live[0].first == page(2).surface.first);
    ops->reserveScanout(ops->context, nullptr, 0u);
    expectBusy(3, false);

    // Repeated unpolled updates of the same page have bounded space cost.
    const unsigned beforeCursor = gReleaseEvents;
    for (unsigned i = 0; i < 512; ++i) assert(submit(4));
    assert(gDpu9.busy.retainedCount == 4u);
    expectBusy(2, true);
    expectBusy(4, true);
    assert(ops->blank(ops->context, true));
    // Cancel and resubmit black while the counter is unavailable. FLUSH
    // alone must not retire the prior scanout or the superseded cursor.
    mock.mdp[0x3526c] = 0u;
    assert(ops->blank(ops->context, true));
    mock.mdp[flush] = 0u;
    assert(!ops->pollLatched(ops->context, nullptr));
    ++mock.mdp[0x350ac];
    mock.mdp[0x3526c] = 1u;
    assert(!ops->pollLatched(ops->context, nullptr));
    assert(gReleaseEvents == beforeCursor);
    expectBusy(2, true);
    expectBusy(4, true);
    ++mock.mdp[0x350ac];
    assert(ops->pollLatched(ops->context, nullptr));
    assert(ops->pollLatched(ops->context, nullptr));
    assert(gReleaseEvents == beforeCursor + 1u);
    expectBusy(2, false);
    expectBusy(4, false);

    // The framebuffer samples 43 as its baseline and first calls poll at 44.
    // The backend must not require an extra boundary at 45.
    assert(submit(0));
    mock.mdp[0x3526c] = 0u;
    assert(ops->blank(ops->context, true));
    mock.mdp[flush] = 0u;
    assert(counter() == 0u);
    mock.mdp[0x3526c] = 1u;
    mock.mdp[0x350ac] = 43u;
    assert(counter() == 43u);
    expectBusy(0, true);
    mock.mdp[0x350ac] = 44u;
    assert(counter() == 44u && ops->pollLatched(ops->context, nullptr));
    expectBusy(0, false);

    const auto ack = [&] {
        mock.mdp[flush] = 0u;
        ++mock.mdp[0x350ac];
        assert(ops->pollLatched(ops->context, nullptr));
    };
    // Two layers -> unconfirmed black -> bright / solid / black / fast flip.
    // Isolate the dropped DMA0 bit even after the frame counter advances.
    for (unsigned next = 0; next < 4; ++next) {
        assert(ops->present(ops->context, layers, 2u, false, nullptr));
        ack();
        const unsigned before = gReleaseEvents;
        assert(ops->blank(ops->context, true));
        assert(mock.mdp[flush] & 0x800u);
        if (next == 1 || next == 2) {
            const uint32_t bg = next == 1 ? 0xff112233u : 0u;
            assert(ops->presentWithBackground(ops->context, nullptr, 0u, bg, false, nullptr));
        } else {
            assert(submit(0));
            if (next == 3) {
                const auto fast = gDpu9.fastFlips;
                assert(submit(1) && gDpu9.fastFlips == fast + 1);
            }
        }
        assert(!(mock.mdp[flush] & 0x800u));
        mock.mdp[flush] = 0x800u;
        ++mock.mdp[0x350ac];
        assert(!ops->pollLatched(ops->context, nullptr) && gReleaseEvents == before);
        for (const auto &layer : layers) assert(ops->scanoutBusy(ops->context, layer.surface.first));
        mock.mdp[flush] = 0u;
        assert(ops->pollLatched(ops->context, nullptr));
        assert(ops->pollLatched(ops->context, nullptr) && gReleaseEvents == before + 1u);
        for (const auto &layer : layers) assert(!ops->scanoutBusy(ops->context, layer.surface.first));
    }

    // Switch A B C -> B C exactly between a reader checking shown[0]
    // and shown[1]. B stays live, although the original pass misses it.
    static native_dpu::LayerDesc abc[] = {page(0), page(1), page(2)};
    for (auto &l : abc) l.surface.anchorPa = l.surface.middle = l.surface.last = 0;
    assert(ops->present(ops->context, abc, 3u, false, nullptr));
    ack();
    gMidScan = [] {
        const auto *api = sheng_dpu9_backend_ops();
        auto &regs = *static_cast<MockRegs *>(gDpu9.io.cookie);
        assert(api->present(api->context, abc + 1, 2u, false, nullptr));
        regs.mdp[0x15018u] = 0u;
        ++regs.mdp[0x350ac];
        assert(api->pollLatched(api->context, nullptr));
    };
    assert(ops->scanoutBusy(ops->context, abc[1].surface.first) && !gMidScan);
    assert(!ops->scanoutBusy(ops->context, abc[0].surface.first));
    assert(ops->scanoutBusy(ops->context, abc[1].surface.first));
    {
        ScanoutBusyTracker::Update interrupted(gDpu9.busy.generation);
        assert(ops->scanoutBusy(ops->context, abc[0].surface.first));
        assert(!ops->scanoutBusy(ops->context, 0u));
    }
    assert(!ops->scanoutBusy(ops->context, abc[0].surface.first));

    // A claimed pipe may still be active, pending removal after black,
    // or racing with internal cleanup between the claim and hwLock().
    const native_dpu::LayerDesc dpLayers[] = {page(0), page(1), page(2), page(3)};
    for (unsigned when = 0; when < 3; ++when) {
        assert(ops->present(ops->context, dpLayers, 4u, false, nullptr));
        ack();
        assert((gDpu9.usedPipeMask & 0x300u) == 0x300u);
        if (when) {
            for (unsigned p : {8u,9u})
                assert(mock.mdp[sm8550_dpu9::ssppBase(p)+0x200u]==0u);
        }
        const unsigned before = gReleaseEvents;
        const auto released = gDpu9.dma45Releases;
        if (when == 2) gHostDpActive = true;
        if (when != 0) assert(ops->blank(ops->context, true));
        gHostDpActive = true;
        const auto reads = mock.flushReads;
        assert(!sheng_dpu9_try_release_dma45());
        assert(mock.flushReads == reads + 35u && gDpu9.dma45Releases == released);
        assert((gDpu9.pendingFlushMask & 0x6000u) == 0x6000u);
        ++mock.mdp[0x350ac];
        for (uint32_t pending : {0x2000u, 0x4000u, 0x20000u, 0x40u}) {
            mock.mdp[flush] = pending;
            assert(!sheng_dpu9_try_release_dma45());
            assert(!ops->pollLatched(ops->context, nullptr));
            assert(gDpu9.dma45Releases == released && gReleaseEvents == before);
            for (unsigned i = 0; i < 4u; ++i) expectBusy(i, true);
        }
        mock.mdp[flush] = when ? 0x800u : 0u;
        assert(sheng_dpu9_try_release_dma45());
        assert(!(gDpu9.pendingFlushMask & 0x6000u));
        assert(sheng_dpu9_try_release_dma45() && gDpu9.dma45Releases == released + 1u);
        for (unsigned p : {8u,9u})
            mock.mdp[sm8550_dpu9::ssppBase(p)+0x200u]=0x10u;
        if (when) assert(!ops->pollLatched(ops->context, nullptr));
        else assert(ops->blank(ops->context, true));
        assert(gReleaseEvents == before);
        ack();
        assert(gReleaseEvents == before + 1u);
        for (unsigned p : {8u,9u})
            assert(mock.mdp[sm8550_dpu9::ssppBase(p)+0x200u]==0x10u);
        gHostDpActive = false;
    }
    std::puts("PASS outstanding FLUSH union, interrupted busy reader and DMA4/5 handoff");

    // Exhaust the retained array with synthetic, disjoint slot signatures.
    // The next present must not touch CTL, invalidate armed, or consume prep.
    constexpr unsigned slots = native_dpu::kMaxDirectSlots;
    const auto overflowPrep = page(slots + 2u).surface;
    const unsigned beforeOverflow = gReleaseEvents;
    for (unsigned i = 0; i <= slots; ++i) assert(submit(i));
    assert(gDpu9.busy.retainedCount == ScanoutBusyTracker::kRetainedCap);
    ops->reserveScanout(ops->context, &overflowPrep, 1u);
    const auto barriers = mock.barriers;
    const auto registers = mock.mdp;
    const auto commits = gDpu9.presents;
    assert(!submit(slots + 1u));
    assert(mock.mdp == registers && mock.barriers == barriers && gDpu9.presents == commits);
    for (unsigned i = 0; i <= slots; ++i) expectBusy(i, true);
    expectBusy(slots + 1u, false);
    expectBusy(slots + 2u, true);
    assert(gReleaseEvents == beforeOverflow);
    mock.mdp[flush] = 0u;
    ++mock.mdp[0x350ac];
    assert(ops->pollLatched(ops->context, nullptr));
    assert(gReleaseEvents == beforeOverflow + 1u && !gDpu9.busy.hasRetained());
    for (unsigned i = 0; i < slots; ++i) expectBusy(i, false);
    expectBusy(slots, true);
    expectBusy(slots + 2u, true);
    ops->reserveScanout(ops->context, nullptr, 0u);
    assert(submit(0) && submit(1));
    const unsigned beforeStop = gReleaseEvents;
    ops->stop(ops->context);
    ops->stop(ops->context);
    expectBusy(0, false);
    expectBusy(1, false);
    expectBusy(slots, false);
    assert(gReleaseEvents == beforeStop + 1u && !gDpu9.busy.hasRetained());
    assert(!gDpu9.started && !native_dpu_ubwc_ready());
    assert(native_adreno_dpu_ubwc_mode() == 0u);
    std::puts("PASS cancelled scanout retention, repeated updates, counted blank, capacity guard and stop");

    // 9. Verify UBWC 4.0 (0x40000000) maps ctrl2=2 (not 3).
    mock.mdss[kMdssUbwcDecHwVer] = 0x40000000u;
    mock.hbb = 16u;
    assert(ops->start(ops->context, 3048u, 2032u, 120u));
    assert(native_dpu_ubwc_ready());
    assert(native_dpu_ubwc_hbb() == 16u);
    assert(native_adreno_dpu_ubwc_mode() == 2u);
    assert(mock.mdss[kMdssUbwcStaticReg] == 0x103eu);
    assert(mock.mdss[kMdssUbwcCtrl2Reg] == 2u);
    assert(mock.mdss[kMdssUbwcPredModeReg] == 1u);
    // New backend lifetime without a usable counter still supports FLUSH-only.
    mock.mdp[0x3526c] = 0u;
    assert(submit(1) && ops->blank(ops->context, true));
    assert(!ops->pollLatched(ops->context, nullptr));
    mock.mdp[flush] = 0u;
    assert(ops->pollLatched(ops->context, nullptr));
    expectBusy(1, false);
    ops->stop(ops->context);
    check(counter() == 0u, "stopped panel");

    // 10. A confirmed black frame detaches the pipes but leaves SRC_FORMAT
    // and UNPACK_PAT intact. Never use those registers as a BGRA template.
    mock.mdp[0x3526c] = 1u;
    const auto presentFormat = [&](uint32_t fmt, uint8_t transfer, uint32_t stride,
                                   uint32_t expectedFmt, uint32_t expectedPat, uint32_t expectedFp) {
        native_dpu::LayerDesc surface{};
        surface.active = true;
        surface.iova = 0x10000000u;
        surface.geom = {0,0,3048,2032,0,0,3048,2032};
        surface.format = fmt;
        surface.transfer = transfer;
        surface.stride = stride;
        uint64_t hint = 0;
        assert(ops->canScanout(ops->context, &surface, 1));
        assert(ops->presentWithBackground(ops->context, &surface, 1, 0xff000000u, true, &hint));
        assert(gDpu9.lastPlan.count == 2);
        for (unsigned j = 0; j < gDpu9.lastPlan.count; ++j) {
            const auto pipe = sm8550_dpu9::ssppBase(gDpu9.lastPlan.items[j].pipe);
            check(mock.mdp[pipe + 0x30u] == expectedFmt, "restart pixel size");
            check(mock.mdp[pipe + 0x34u] == expectedPat, "restart channel order");
            check((mock.mdp[pipe + 0x24u] & 0xffffu) == stride, "restart pitch");
            check(mock.mdp[pipe + 0x200u] == expectedFp, "restart FP16 conversion");
        }
        mock.mdp[flush] = 0;
        ++mock.mdp[0x350ac];
        assert(ops->pollLatched(ops->context, nullptr));
    };
    for (bool drain : {true, false}) {
        assert(ops->start(ops->context, 3048, 2032, 120));
        presentFormat(native_dpu::kFmtRgba16f, 1, 24576, 0x337ff, 0x03010002, 0x10);
        if (drain) {
            assert(ops->blank(ops->context, true));
            mock.mdp[flush] = 0;
            ++mock.mdp[0x350ac];
            assert(ops->pollLatched(ops->context, nullptr));
        }
        ops->stop(ops->context);
        assert(ops->start(ops->context, 3048, 2032, 120));
        if (drain) {
            mock.mdp[v0 + 0x200u] = 0x10;
            mock.mdp[v1 + 0x200u] = 0x10;
            presentFormat(native_dpu::kFmtRgba16f, 0, 24576, 0x337ff, 0x03010002, 0);
        }
        presentFormat(native_dpu::kFmtBgra8, 0, 12288, 0x237ff, 0x03020001, 0);
        ops->stop(ops->context);
    }
    if (!errors) std::puts("PASS FP16 to BGRA restart with and without a drained black frame");

    // A second handoff with only VIG1.X indicating source split. The right
    // layer changes X and a drained border fill does not restore it.
    MockRegs bank;
    bank.mdss[kMdssUbwcDecHwVer] = 0x40030001u;
    bank.mdp[v0 + sm8550_dpu9::kSsppFetchConfig] = 0x87u;
    bank.mdp[v1 + sm8550_dpu9::kSsppOutXy] = 1524u;
    bank.mdp[v0 + 0x200u] = bank.mdp[v1 + 0x200u] = 0x10u;
    bank.mdp[0x35000] = 1u;
    bank.mdp[0x350a8] = 3u;
    bank.mdp[0x3526c] = 1u;
    bank.mdp[0x350ac] = 42u;
    Dpu9State state{};
    state.io = gDpu9.io;
    state.io.cookie = &bank;
    const auto complete = [&]() {
        bank.mdp[flush] = 0u;
        ++bank.mdp[0x350ac];
        assert(ops->pollLatched(&state, nullptr));
    };
    const auto show = [&](const native_dpu::LayerDesc &layer) {
        assert(ops->canScanout(&state, &layer, 1u));
        assert(ops->present(&state, &layer, 1u, true, nullptr));
        complete();
    };
    const auto restart = [&](bool drain) {
        if (drain) {
            assert(ops->blank(&state, true));
            complete();
        }
        ops->stop(&state);
        assert(ops->start(&state, 3048, 2032, 120));
    };
    // A firmware YUV/scaled handoff is not the RGB bypass configuration.
    // Seed unrelated bits too, so zeroing the entire register cannot pass.
    for (unsigned first : {0u, 1u, 2u}) {
        MockRegs regs = bank;
        Dpu9State cold{};
        cold.io = state.io;
        cold.io.cookie = &regs;
        for (auto v : {v0, v1}) {
            regs.mdp[v + 0x1a00u] = 0x83u;
            regs.mdp[v + 0xa04u] = 0x20034401u;
        }
        assert(ops->start(&cold, 3048, 2032, 120));
        for (auto v : {v0, v1}) {
            assert(regs.mdp[v + 0x1a00u] == 0x83u && regs.mdp[v + 0xa04u] == 0x20034401u);
        }
        auto rgb = layers[0];
        if (first == 1u) {
            rgb.format = native_dpu::kFmtRgba16f;
            rgb.stride = 24576;
            rgb.mrEligible = false;
        }
        for (unsigned step = 0; step < 3; ++step) {
            if (first == 2u && !step) assert(ops->blank(&cold, true));
            else assert(ops->present(&cold, &rgb, 1u, true, nullptr));
            regs.mdp[flush] = 0;
            ++regs.mdp[0x350ac];
            assert(ops->pollLatched(&cold, nullptr));
            for (auto v : {v0, v1}) {
                check(regs.mdp[v + 0x1a00u] == 0x80u, "RGB/blank clears inherited CSC10 mode bits");
                check(regs.mdp[v + 0xa04u] == 0x20034400u, "RGB/blank clears inherited QSEED enable");
            }
            rgb.iova += 0x04000000u;
        }
        assert(cold.fastFlips == (first == 2u ? 1u : 2u));
        ops->stop(&cold);
    }
    if (!errors) std::puts("PASS cold VIG CSC10/QSEED handoff on BGRA, RGhA, blank and fast flips");

    // Inject stale FP16 state into every source. Do not touch an idle or
    // external pipe. Only the first use of a BGRA pipe requires a reset.
    for (unsigned n = 2; n <= 4; ++n) {
        MockRegs regs = bank;
        Dpu9State cold{};
        cold.io = state.io;
        cold.io.cookie = &regs;
        native_dpu::LayerDesc rgb[4];
        for (unsigned i=0; i<n; ++i) {
            rgb[i] = layers[0];
            rgb[i].iova += i * 0x04000000u;
        }
        for (unsigned p=0; p<sm8550_dpu9::kPipeCount; ++p)
            regs.mdp[sm8550_dpu9::ssppBase(p)+0x200u] = 0x10u;
        assert(ops->start(&cold,3048,2032,120));
        check(!regs.fpWrites, "starting must preserve the live handoff");
        for (unsigned step=0; step<3; ++step) {
            assert(ops->present(&cold,rgb,n,step!=1,nullptr));
            regs.mdp[flush]=0;
            ++regs.mdp[0x350ac];
            assert(ops->pollLatched(&cold,nullptr));
            check(cold.lastPlan.pipeMask == (3u | (((1u << (2u*(n-1u))) - 1u) << 4)),
                  "fullscreen overlays cover DMA0..5 on both mixers");
            for (unsigned p=0; p<sm8550_dpu9::kPipeCount; ++p) {
                const bool used = (cold.lastPlan.pipeMask & (1u<<p)) != 0;
                check(regs.mdp[sm8550_dpu9::ssppBase(p)+0x200u] == (used ? 0u : 0x10u),
                      "only owned VIG and DMA pipes drop stale FP16");
            }
            check(regs.fpWrites==n*2u, "no extra FP16 writes on a full update or fast flip");
            for (unsigned i=0; i<n; ++i) rgb[i].iova += 0x10000000u;
        }
        check(cold.fastFlips==1u, "multi-layer address-only flip stays fast");
        ops->stop(&cold);
    }

    assert(ops->start(&state, 3048, 2032, 120));
    assert(state.srcSplit);
    // The firmware's live frame must not change until the first commit.
    assert(bank.mdp[v0 + 0x200u] == 0x10u && bank.mdp[v1 + 0x200u] == 0x10u);
    show(layers[0]);
    check(!bank.mdp[v0 + 0x200u] && !bank.mdp[v1 + 0x200u],
          "first BGRA commit clears inherited FP16 conversion on both VIGs");
    for (unsigned pipe = 2u; pipe < sm8550_dpu9::kPipeCount; ++pipe)
        check(!bank.mdp.count(sm8550_dpu9::ssppBase(pipe) + 0x200u),
              "no FP16 register access outside firmware handoff");

    auto right = layers[0];
    right.geom = {0, 0, 400, 200, 1800, 500, 400, 200};
    show(right);
    assert((bank.mdp[v1 + sm8550_dpu9::kSsppOutXy] & 0xffffu) == 1800u);
    restart(true);
    check(!state.cpPipeMask, "do not reseed FP16 on software restart");
    show(layers[0]);
    check(state.srcSplit && (bank.mdp[v1 + sm8550_dpu9::kSsppOutXy] & 0xffffu) == 1524u,
          "partial layer must not change the panel split on restart");

    auto scaled = layers[0];
    scaled.geom = {0, 0, 1524, 1016, 0, 0, 3048, 2032};
    for (bool drain : {true, false}) {
        show(scaled);
        assert(bank.mdp[v0 + sm8550_dpu9::kSsppQseed4OpMode] & 1u);
        restart(drain);
        show(layers[0]);
        check(!(bank.mdp[v0 + sm8550_dpu9::kSsppQseed4OpMode] & 1u), "restart disables scaling");
        show(ubwcLayer);
        assert(bank.mdp[v0 + sm8550_dpu9::kSsppUbwcStaticCtrl] != 0u);
        restart(drain);
        show(layers[0]);
        check(!bank.mdp[v0 + sm8550_dpu9::kSsppUbwcStaticCtrl] &&
              bank.mdp[v0 + sm8550_dpu9::kSsppFetchConfig] == 0x87u, "restart restores linear fetch");
        show(vid);
        assert(bank.mdp[v0 + sm8550_dpu9::kSsppCsc10Offset] == 3u);
        restart(drain);
        show(layers[0]);
        check(!bank.mdp[v0 + sm8550_dpu9::kSsppCsc10Offset], "restart disables video CSC");
    }

    // A valid address-only flip should stay fast. Malformed metadata must
    // not bypass validation or queue a flush, even with identical pitches.
    show(ubwcLayer);
    auto moved = ubwcLayer;
    moved.iova += 0x02000000u;
    const auto fastBefore = state.fastFlips;
    show(moved);
    assert(state.fastFlips == fastBefore + 1u);
    const auto reject = [&](const native_dpu::LayerDesc *bad, unsigned count, const char *name) {
        assert(!ops->canScanout(&state, bad, count));
        const auto before = state.presents;
        check(!ops->present(&state, bad, count, true, nullptr) && state.presents == before &&
              bank.mdp[flush] == 0u, name);
        if (state.presents != before) complete();
    };
    auto invalid = ubwcLayer;
    invalid.ubwc.totalBytes = 4096u;
    reject(&invalid, 1u, "reject short UBWC buffer on fast flip");
    invalid = ubwcLayer;
    invalid.ubwc.pixelOffset = 4096u;
    reject(&invalid, 1u, "reject short UBWC flag plane on fast flip");
    show(layers[0]);
    native_dpu::LayerDesc extra[native_dpu::kMaxLayers + 1u] = {layers[0]};
    extra[native_dpu::kMaxLayers] = layers[1];
    reject(extra, native_dpu::kMaxLayers + 1u, "reject extra layer instead of truncating");
    ops->stop(&state);
    if (!errors) std::puts("PASS firmware FP16 reset, source split, scaler, UBWC and CSC restart, fast flip bounds");
    if (errors) return 1;

    std::printf("PASS: ShengDpu9Backend v2 host test (2-LM src_split, 4-layer default, DP-safe 0x0f0f slots, LM0+1 blend, VIG0 QoS, SmartDMA REC1, CTL_LAYER_EXT4, DMA4/5 release, split QSEED4+CSC10, UBWC data+meta, 3-stage busy)\n");
    return 0;
}
