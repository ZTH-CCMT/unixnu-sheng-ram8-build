#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the upstream copy and scaling scenarios on the sheng 24A446 ABI."""
import argparse
import ast
import json
import os
from pathlib import Path
import subprocess
import tempfile

from test_sheng_display_blank import extract


def build_sample(top, gop):
    program = ast.parse((gop / 'Test/check-scaled-swap.py').read_text(encoding='utf8'))
    harness, = [ast.literal_eval(n.value) for n in program.body if isinstance(n, ast.Assign)
                and getattr(n.targets[0], 'id', '') == 'harness']
    code = (gop / 'NativeLegacyDisplay.cpp').read_text(encoding='utf8')
    abi = json.loads((top / 'device/scripts/legacy-display-24A446.json').read_bytes())['request']
    offsets = ''.join(f'static constexpr unsigned kRequest{k.title()}={abi[k]};\n'
                      for k in ('rect0', 'rect1', 'masks', 'options', 'dims', 'surfaces'))
    stride = extract(code, 'static inline uint64_t nativeSurfaceStride(', 'static inline uint8_t nativeReadSurfaceTransfer(')
    half = extract(code, 'static uint32_t nativeHalfOfferFormat()', '#if defined(NATIVE_LEGACY_MACOS)')
    methods = '\n'.join(extract(code, begin, end) for begin, end in [
        ('    void tryStageNext() {', '    void armLatchTimer('),
        ('    void kickOnce() {', '    // The GPU client reported'),
        ('    bool retirementEnabled(', '    bool retireSwap('),
        ('    void finishTransfer(', '#if defined(NATIVE_LEGACY_CANCEL_SWAPS)'),
        ('    bool validateSwap(', '    // The original slot-188 caller')])
    methods = methods.replace(' override', '').replace('__asm__ volatile("dsb sy" ::: "memory");', '')
    for var, time in (('copyStart', 1), ('copyEnd', 2)):
        methods = methods.replace('__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(' + var + '));',
                                  f'{var}={time};')
    # Replace the macOS offsets, dummy LUT and never-failing conversion.
    for old, new in [
        ('#define NATIVE_LEGACY_MACOS 1', '#include "NativeHalfCodes.h"'),
        (extract(harness, 'static constexpr unsigned kRequestRect0', 'struct OriginalLegacySwapRequest'), offsets),
        ('void *ml = nullptr;', 'struct Layers { bool retiring; } *ml = nullptr;'),
        ('unsigned v = 0;', 'unsigned v = !std::strcmp(arg,"fb-half") ? 2u : 0u;'),
        (extract(harness, 'static uint8_t gHalfLut[', 'static void *IOMallocAligned'),
         stride + '\n#define IOMalloc malloc\n#define IOFree(p,n) free(p)\n' + half +
         '\n#undef IOMalloc\n#undef IOFree\n'),
        (extract(harness, 'static bool convertHalfRows(', '\n'), ''),
        (extract(harness, '    /* Initialize half LUT', '    const uint32_t dispW'), ''),
        ('static uint32_t halfOfferFormat() { return NGP_RGBA16F_LINEAR; }',
         'static uint32_t halfOfferFormat() { return nativeHalfOfferFormat(); }'),
        ('#include "methods.inc"', methods)]:
        if harness.count(old) != 1:
            raise ValueError('Unexpected scaled swap fixture near ' + old[:48])
        harness = harness.replace(old, new)
    # Keep the padded linear case. Repeat its every-pixel and margin
    # checks with the renderer's 16-row pitch, including the busy fence.
    scaled = extract(harness, '    /* === 2.', '    /* === 3.')
    block = scaled.replace('uint64_t(sw) * 4 + 128', 'uint64_t(sw) * 4')
    block = block.replace('sw, sh, st, srcBuf.size()', 'sw, sh, st * 16, srcBuf.size()')
    if 'st * 16' not in block:
        raise ValueError('Missing block pitch case')
    return harness.replace(scaled, scaled + block)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', type=Path, required=True)
    top = parser.parse_args().top
    gop = top / 'UniXNU/drivers/GopFramebuffer'
    with tempfile.TemporaryDirectory(prefix='sheng-scaled-') as folder:
        cpp = Path(folder) / 'scale.cpp'
        exe = cpp.with_suffix('.exe' if os.name == 'nt' else '')
        cpp.write_text(build_sample(top, gop), encoding='utf8')
        extra = [] if os.name == 'nt' else ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
        subprocess.run(['clang++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-UNDEBUG', *extra, '-I', gop, cpp, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=40)
