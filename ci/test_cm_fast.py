"""Offline regression tests for the Codemagic sheng V2 fast path."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

import cm_fast as fast
import cm_metal as metal


class FastTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.top = Path(tmp.name)
        self.device = self.top / 'device'
        self.core = self.top / 'UniXNU'
        self.cache = self.top / 'cache'
        for base in (self.device, self.core):
            (base / 'scripts').mkdir(parents=True)
        self.runtime = 'scripts/build-boot-runtime.py'
        (self.core / self.runtime).write_text(
            'def build_native_plugin(target, pagesize):\n    out_dir = ROOT\n' + metal.CALL + '\n')
        self.enterContext(patch.multiple(fast, TOP=self.top, DEVICE=self.device,
                                         CORE=self.core, CACHE=self.cache))

    def test_parallel_groups_and_barriers(self):
        checkouts = set()
        overlap = threading.Barrier(2, timeout=5)
        events = []
        wifi = self.device / 'drivers/Ath12kWifi/tools/fetch-sources.py'
        wifi.parent.mkdir(parents=True)
        wifi.touch()
        (self.device / 'scripts/extract-files.py').touch()

        def run(*args, **env):
            if 'checkout' in args:
                checkouts.add(args[-2])
            if fast.ROOT / 'ci/materialize.py' in args:
                self.assertEqual(checkouts, set(fast.REPOS))
                events.append('materialize')
            if '--check' in args:
                events.append('plan')
            if 'OS' in args:
                self.assertIn('tests', events)
                overlap.wait()
            if wifi in args or '--device' in args:
                events.append('download')

        def firmware(*args):
            overlap.wait()
            return 'hit'

        with patch.object(fast, 'run', run), patch.object(fast, 'regressions', lambda: events.append('tests')), \
                patch.object(fast.cm_firmware, 'prepare', firmware):
            fast.prepare()
        self.assertEqual(events, ['materialize', 'plan', 'tests', 'download', 'download'])
        rows = [json.loads(line) for line in (self.top / 'timings.jsonl').read_text().splitlines()]
        self.assertEqual(len(rows), 14)
        self.assertIn(('firmware', 'hit'), [(r['step'], r['result']) for r in rows])

    def test_checkout_failure_stops_staging(self):
        def fail(*args):
            if 'checkout' in args and 'device' in args:
                raise subprocess.CalledProcessError(7, args)
        with patch.object(fast, 'run', side_effect=fail) as run, self.assertRaises(subprocess.CalledProcessError):
            fast.prepare()
        self.assertFalse(any('--sources' in args.args for args in run.call_args_list))

    def test_regression_failure_stops_downloads(self):
        with patch.object(fast, 'run', return_value=None), \
                patch.object(fast, 'regressions', side_effect=subprocess.CalledProcessError(8, 'test')), \
                patch.object(fast.cm_firmware, 'prepare') as download, self.assertRaises(subprocess.CalledProcessError):
            fast.prepare()
        download.assert_not_called()

    def test_failed_release_never_zips_and_removes_overlay(self):
        def fail(*args, **env):
            self.assertIn(metal.HOOK, (self.device / self.runtime).read_text())
            raise subprocess.CalledProcessError(31, args)
        with patch.object(fast, 'run', side_effect=fail) as run, self.assertRaises(subprocess.CalledProcessError):
            fast.build()
        self.assertEqual(run.call_count, 1)
        self.assertFalse((self.device / self.runtime).exists())

    def test_only_ios27_16k_intercepted(self):
        env = dict(os=os, sys=sys, ROOT=self.top)
        with metal.runtime_overlay(self.top), patch.dict(os.environ, SHENG_CM_METAL='helper'):
            exec((self.device / self.runtime).read_text(), env)
            with patch.dict(env, run=lambda *a: calls.append(a), script=lambda *a: calls.append(a)):
                calls = []
                for target, pages in [('ios27', 16384), ('macos27', 16384), ('ios27', 4096)]:
                    env['build_native_plugin'](target, pages)
                self.assertEqual(calls[0], (sys.executable, 'helper', 'metal', self.top))
                self.assertEqual([a[0] for a in calls[1:]], ['build-native-metal-plugin.py'] * 2)
        (self.device / self.runtime).write_text('device override')
        with metal.runtime_overlay(self.top):
            self.assertEqual((self.device / self.runtime).read_text(), 'device override')
        self.assertTrue((self.device / self.runtime).is_file())


class MetalTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tree = Path(tmp.name)
        self.cache = self.tree / 'cache'
        self.out = self.tree / 'build/native-metal-plugin-ios27'
        self.key = {'pins': {'NativeMetal': 'rev1'}, 'sdk': 'x1'}
        self.count = 0
        self.enterContext(patch.object(metal, 'identity', return_value=self.key))
        self.enterContext(patch.object(subprocess, 'run', side_effect=self.command))

    def command(self, args, **kwargs):
        self.assertTrue(kwargs['check'])
        if args[0] == 'codesign':
            return subprocess.CompletedProcess(args, 0, stderr='Page size=16384\nCDHash=abcd\n')
        self.assertEqual(args, [sys.executable, self.tree / 'scripts/build-native-metal-plugin.py',
                                '--target', 'ios27', '--out', self.out / metal.BUNDLE, '--pagesize', '16384'])
        self.count += 1
        bundle = self.out / metal.BUNDLE
        bundle.mkdir(parents=True, exist_ok=True)
        (bundle / 'NativeAdrenoMetal').write_bytes(b'plugin')
        (self.out / 'do-not-cache').touch()
        meta = dict(backend='native_adreno740', driver='NativeAdrenoMetalV2',
                    driver_rev=self.key['pins']['NativeMetal'], target='ios27', build_mode='release',
                    page_size=16384, m2v_runtime=False, turnip_runtime=False)
        (bundle / 'gpu-build.json').write_text(json.dumps(meta))
        receipt = dict(meta, signed_executable_sha256=metal.hashlib.sha256(b'plugin').hexdigest(), cdhash='abcd')
        (self.out / metal.RECEIPT).write_text(json.dumps(receipt))

    def test_reuse_and_invalidation(self):
        def run():
            if self.out.exists():
                shutil.rmtree(self.out)
            return metal.prepare(self.tree, self.cache)
        self.assertEqual(run(), 'miss')
        self.assertEqual(run(), 'hit')
        self.assertFalse((self.out / 'do-not-cache').exists())
        self.assertEqual(self.count, 1)
        self.key['sdk'] = 'x2'
        self.assertEqual(run(), 'miss')
        self.key['pins']['NativeMetal'] = 'rev2'
        self.assertEqual(run(), 'miss')
        (self.cache / metal.BUNDLE / 'NativeAdrenoMetal').write_bytes(b'changed')
        self.assertEqual(run(), 'miss')
        (self.cache / metal.RECEIPT).unlink()
        self.assertEqual(run(), 'miss')
        self.assertEqual(run(), 'hit')
        self.assertEqual(self.count, 5)

    def test_build_error_propagates(self):
        with patch.object(subprocess, 'run', side_effect=subprocess.CalledProcessError(13, 'build')), \
                self.assertRaises(subprocess.CalledProcessError):
            metal.prepare(self.tree, self.cache)
        self.assertFalse(self.cache.exists())

    def test_invalid_cached_signature_rebuilds(self):
        self.assertEqual(metal.prepare(self.tree, self.cache), 'miss')
        shutil.rmtree(self.out)
        def reject_cached(args, **kwargs):
            if args[0] == 'codesign' and args[-1] == self.cache / metal.BUNDLE:
                raise subprocess.CalledProcessError(1, args)
            return self.command(args, **kwargs)
        with patch.object(subprocess, 'run', side_effect=reject_cached):
            self.assertEqual(metal.prepare(self.tree, self.cache), 'miss')
        self.assertEqual(self.count, 2)

    def test_unknown_toolchain_does_not_reuse_or_update_plugin(self):
        with patch.object(metal, 'identity', side_effect=OSError('tool not installed')):
            self.assertEqual(metal.prepare(self.tree, self.cache), 'uncached')
        self.assertEqual(self.count, 1)
        self.assertFalse(self.cache.exists())


if __name__ == '__main__':
    unittest.main()
