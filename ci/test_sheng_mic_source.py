#!/usr/bin/env python3
"""Run the staged IOAudio2 property builders and setter against host IOKit doubles."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def section(source, start, stop):
    a = source.index(start)
    return source[a:source.index(stop, a)]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--top', required=True, type=Path)
    args = parser.parse_args()
    top = args.top.resolve()
    driver = top / 'UniXNU/drivers/NativeIOA2Audio'
    package = top / 'device/package'
    src = (driver / 'src/NativeIOA2Audio.cpp').read_text(encoding='utf-8')
    # Exercise the published dictionary and the real setter together. Don't
    # replace them with a second implementation of the expected behavior.
    constants = section(src, 'enum class EndpointKind', 'NativeIOA2SharedState gDefaultState')
    builders = section(src, 'bool setU32(', '} // namespace')
    state = section(src, '    uint32_t channels =', '    volatile uint32_t running')
    publish = section(src, '    void publishProperties(', '    IOReturn handleStartIO(')
    setter = section(src, '    IOReturn setControlValue(', '    IOReturn setStreamActive(')
    with tempfile.TemporaryDirectory(prefix='sheng-mic-') as folder:
        host = Path(folder)
        (host / 'properties.inc').write_text(constants + builders, encoding='utf-8')
        (host / 'endpoint.inc').write_text(state + publish + setter, encoding='utf-8')
        exe = host / 'mic.exe'
        subprocess.run(['clang++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-O2', '-UNDEBUG', '-I', host, '-I', driver / 'include',
                        '-I', package, Path(__file__).with_suffix('.cpp'), '-o', exe],
                       check=True, timeout=60)
        subprocess.run([exe], check=True, timeout=15)


if __name__ == '__main__':
    main()
