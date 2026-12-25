"""Replay the actual sheng reader loop against a virtual IRQ clock and SPI bus."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--top', type=Path, required=True)
    cli.add_argument('--baseline', action='store_true', help='demonstrate defects on the unpatched #64 reader')
    args = cli.parse_args()
    dev = args.top.resolve() / 'device'
    package = dev / 'package'
    nvt = dev / 'drivers/ShengNovatekTouch'
    source = (package / 'TouchProbe.cpp').read_text(encoding='utf8')
    anchor = 'if (!armTouchIrq(*s)) {fail(11, -6); break;}'
    begin = source.index(anchor) + len(anchor)
    end = source.index('\n    } while (0);\n    rows(*s);', begin)
    # Only this ARM barrier for the simulated interrupt pin is not portable.
    reader = source[begin:end].replace('__asm__ volatile("dsb sy" ::: "memory");', '(void)0;')
    with tempfile.TemporaryDirectory() as name:
        out = Path(name)
        (out / 'reader.inc').write_text(reader, encoding='utf8')
        flags = ['-O2', '-Wall', '-Wextra', '-Werror', '-I', str(nvt), '-I', str(package), '-I', str(out)]
        objects = []
        for stem in ('NvtTouchCore', 'NvtProtocol'):
            obj = out / (stem + '.o')
            subprocess.run(['clang', '-std=c11', *flags, '-c', str(nvt / (stem + '.c')), '-o', str(obj)], check=True)
            objects.append(str(obj))
        exe = out / 'board.exe'
        subprocess.run(['clang++', '-std=c++17', '-Wno-pointer-bool-conversion', *flags,
                        '-DBASELINE=' + str(int(args.baseline)), str(Path(__file__).with_suffix('.cpp')),
                        *objects, '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
        if not args.baseline:
            expiry = Path(__file__).with_name('test_sheng_touch_expiry.cpp')
            subprocess.run(['clang++', '-std=c++17', *flags, str(expiry),
                            *objects, '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True, timeout=30)


if __name__ == '__main__':
    main()
