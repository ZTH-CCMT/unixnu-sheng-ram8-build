#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the staged BO implementation with the pinned Adreno host fixture."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--top', required=True, type=Path)
    args = parser.parse_args()
    ad = (args.top / 'UniXNU/drivers/Adreno740').resolve()
    tests = ad / 'tests'
    fixture = (tests / 'XnuMemoryFixture.h').read_text()
    hooks = (tests / 'HostKernelHooks.cpp').read_text()
    if os.name == 'nt':
        fixture = fixture.replace('#include <cstdlib>', '''#include <cstdlib>
#include <malloc.h>
inline int posix_memalign(void **p, size_t a, size_t n) {
    *p = _aligned_malloc(n, a);
    return *p ? 0 : 1;
}
#define bzero(p,n) std::memset((p),0,(n))''').replace('std::free(raw);', '_aligned_free(raw);')
        # Windows COFF has no Mach-O weak-import fallback. The system test supplies it.
        hooks = ''.join(line for line in hooks.splitlines(True) if 'native_pmap_user_mappings' not in line)
    with tempfile.TemporaryDirectory(prefix='sheng-bo-') as folder:
        work = Path(folder)
        (work / 'XnuMemoryFixture.h').write_text(fixture)
        (work / 'hooks.cpp').write_text(hooks)
        (work / 'doubles.cpp').write_text('#define main upstream_system_test\n' +
                                           (tests / 'test_system_memory.cpp').read_text())
        for header in ('IOKit/IOTypes.h', 'IOKit/IOBufferMemoryDescriptor.h', 'IOKit/IOLib.h', 'kern/task.h'):
            (work / header).parent.mkdir(exist_ok=True)
            (work / header).write_text('#include "XnuMemoryFixture.h"\n')
        exe = work / 'bo.exe'
        subprocess.run(['clang++', '-std=c++17', '-O2', '-UNDEBUG', '-Wno-ignored-attributes',
                        '-I', work, '-I', ad, work / 'hooks.cpp', work / 'doubles.cpp',
                        Path(__file__).with_suffix('.cpp').resolve(), '-o', exe],
                       cwd=work, check=True, timeout=80)
        subprocess.run([exe], cwd=work, check=True, timeout=20)


if __name__ == '__main__':
    main()
