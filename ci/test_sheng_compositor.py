"""Test the board's iPad-only request against the previous build's launchd jobs."""
import argparse
from pathlib import Path
import plistlib
import runpy
import struct
import sys
import tempfile
import tomllib
import unittest
import zlib

from sheng_v2 import check_compositor, PROFILE


def run(top, addon):
    case = unittest.TestCase()
    scripts = top / 'UniXNU/scripts'
    sys.path.insert(0, str(scripts))
    from unixnu.profiles import merge
    builder = runpy.run_path(str(scripts / 'build-boot-runtime.py'))
    add = runpy.run_path(str(scripts / 'addon-add-dir.py'))
    label = 'com.apple.backboardd'
    board = tomllib.loads((top / 'device/board.toml').read_text())
    profile = merge(board, board['os_overrides'][PROFILE])
    updates = profile['payload']['runtime']['launchd_job_environment']
    case.assertNotIn(label, board['payload']['runtime']['launchd_job_environment'])
    case.assertEqual(updates[label], {'CA_DISPLAY_EDR_HEADROOM': '1', 'CA_FP16_MIN_HEADROOM': '1e30',
                                      'CA_ALLOW_EDR_MIRRORING': '0', 'CA_DISABLE_FRAMEBUFFER_COMPRESSION': '1'})
    with case.assertRaisesRegex(SystemExit, 'missing its display settings'):
        check_compositor(addon, updates[label])
    raw, = [body for name, _, body in add['read'](addon) if name == 'xpc/launchd.plist']
    prior = plistlib.loads(raw)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = root / 'prior.plist'
        source.write_bytes(raw)
        out = root / 'merged.plist'
        # Windows has no Apple plutil. Only substitute the final serialization.
        def binary(*argv):
            case.assertEqual(argv, ('plutil', '-convert', 'binary1', out))
            out.write_bytes(plistlib.dumps(plistlib.loads(out.read_bytes()), fmt=plistlib.FMT_BINARY))
        combine = builder['merge_launchd_cache']
        if sys.platform != 'darwin':
            combine.__globals__['run'] = binary
        combine(source, root / 'empty', out, updates)
        expected = plistlib.loads(raw)
        jobs = expected['LaunchDaemons']
        target, = [j for j in jobs.values() if j['Label'] == label]
        target.setdefault('EnvironmentVariables', {}).update(updates[label])
        case.assertEqual(plistlib.loads(out.read_bytes()), expected)
        case.assertNotEqual(expected, prior)
        body = out.read_bytes()
        compressed = zlib.compress(body)
        key = b'xpc/launchd.plist\0'
        entry = struct.pack('<IIQQ', len(key), 0o644, len(body), len(compressed))
        entry += add['pad'](key) + add['pad'](compressed)
        new = root / 'cache-only.bin'
        new.write_bytes(struct.pack('<8sIIQ', b'NGPUADD2', 1, 0, len(entry) + 24) + entry)
        check_compositor(new, updates[label])
        print(f'PASS old cache rejected, merged compositor verified, {len(jobs)-1} other jobs unchanged')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', required=True, type=Path)
    parser.add_argument('--addon', required=True, type=Path, help='unmodified #66 GPU addon')
    args = parser.parse_args()
    run(args.top.resolve(), args.addon.resolve())
