"""Replay board button IRQs through the real sampling loop and HID callback."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--top', type=Path, required=True)
    cli.add_argument('--overlay', type=Path)
    args = cli.parse_args()
    root = args.top / 'device'

    def read(rel):
        local = args.overlay and args.overlay / 'device' / rel
        return (local if local and local.exists() else root / rel).read_text(encoding='utf-8')

    board = read('package/ButtonProbe.cpp')
    hid = read('drivers/ShengHidInput/NativeHidInput.cpp')
    states = board[board.index('constexpr uint64_t kCore'):board.index('bool mapWindow(')]
    sample = board[board.index('volatile uint32_t *apidReg('):board.index('void buttonsThread(')]
    sample += board[board.index('extern "C" int sheng_buttons_sleep_check('):
                    board.index('extern "C" void native_buttons_set_')]
    sample = sample.replace('__asm__ volatile("dsb sy" ::: "memory");', '((void)0);')
    worker = board[board.index('void buttonsThread('):board.index('}  // namespace')]
    handler = hid[hid.index("    // The button driver's thread"):hid.index('    bool hasEventDriverCached()')]
    setter = ('native_buttons_set_report_sink' if 'native_buttons_set_report_sink' in board
              else 'native_buttons_set_sink')
    if setter not in hid:
        raise ValueError('Button provider and HID client do not agree on the sink ABI')
    binding = board[board.index('extern "C" void ' + setter):board.index('extern "C" void sheng_buttons_probe')]
    binding += '\n#define INSTALL_SINK ' + setter + '\n'
    with tempfile.TemporaryDirectory(prefix='sheng-keys-') as tmp:
        path = Path(tmp)
        for name, data in [('state', states), ('sample', sample), ('worker', worker),
                           ('handler', handler), ('binding', binding)]:
            (path / (name + '.inc')).write_text(data, encoding='utf-8')
        exe = path / ('keys.exe' if os.name == 'nt' else 'keys')
        for mac in (0, 1):
            subprocess.run(['clang++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', '-UNDEBUG',
                            '-DXNU_TARGET_OS_OSX=' + str(mac), '-I', path, '-I', root / 'package',
                            Path(__file__).with_suffix('.cpp'), '-o', exe], check=True)
            subprocess.run([exe], check=True, timeout=10)


if __name__ == '__main__':
    main()
