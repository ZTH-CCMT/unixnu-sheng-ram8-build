#!/usr/bin/env python3
"""Exercise the real upstream command builder and account parser without mounting a volume."""
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import tomllib
import unittest
from types import SimpleNamespace as NS
from unittest.mock import patch, Mock

import native_setup as ns
import assets
import plistlib


class EndOfCapture(Exception):
    pass


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class SetupTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.profile = ns.runtime(tomllib.loads(ns.configure(BOARD)))
        self.path = self.work / 'runtime'
        self.path.mkdir()
        self.board = self.work / 'board.toml'
        self.board.write_text(ns.configure(BOARD), encoding='utf-8')

    def capture(self, profile):
        # Stop before running sudo, disk image tools or the seed subprocess.
        args = NS(data_ramdisk=None, init_data=True)
        ctx = NS(board={'payload': {'runtime': profile}}, work=self.work, args=args, tree=SCRIPTS.parent)
        fake = {'probe.config': NS(active_page_size=None), 'probe.ipsw': NS(Ipsw=lambda c: NS(disk_image=lambda n: self.work)),
                'probe.util': NS(Error=ValueError, log=None, run=None, sha256_file=None)}
        with patch.dict(sys.modules, fake), patch.dict(os.environ, {'UNIXNU_LAB_USER':'fixture',
                'UNIXNU_LAB_PASSWORD':'fixture-only', 'UNIXNU_DATA_GIB':''}):
            runtime = load_module('probe.runtime', SCRIPTS/'unixnu'/'runtime.py')
            with patch.object(os, 'geteuid', return_value=0, create=True), \
                 patch.object(runtime.subprocess, 'run', side_effect=EndOfCapture) as call:
                with self.assertRaises(EndOfCapture):
                    runtime.prepare(ctx, kernel_build=True)
        return call.call_args.args[0], call.call_args.kwargs['input']

    def test_85_control(self):
        cmd, stream = self.capture(ns.runtime(tomllib.loads(BOARD)))
        self.assertIn('--skip-setup', cmd)
        self.assertIn('--auto-login', cmd)
        self.assertIn('--user-stdin', cmd)
        self.assertEqual(json.loads(stream)['name'], 'fixture')

    def test_system_creates_user(self):
        cmd, stream = self.capture(self.profile)
        self.assertIsNone(stream)
        self.assertEqual(cmd[4:], ['--gib', str(self.profile['data_gib'])])
        self.assertEqual(cmd[1], SCRIPTS/'make-macos-data-seed.py')
        account = load_module('macos_account', SCRIPTS/'macos_account.py')
        with patch.dict(sys.modules, {'macos_account': account, 'packed_ramdisk': NS()}), \
             patch.object(sys, 'path', list(sys.path)), patch.object(sys, 'argv', list(map(str, cmd[1:]))), \
             patch.object(sys, 'stdin', io.StringIO('')), patch.object(os,'geteuid',return_value=0,create=True):
            maker = load_module('probe_seed', cmd[1])
            maker.build = Mock()
            maker.main()
            maker.build.assert_called_once()
            opts = maker.build.call_args.args[1]
            self.assertFalse(opts.skip_setup)
            self.assertFalse(opts.user)
            self.assertFalse(opts.auto_login)
            self.assertIsNone(opts.volume_uuid)

    def test_reject_profile_drift(self):
        with self.assertRaises(ValueError):
            ns.configure(BOARD.replace(ns.SEED_TOOL, 'wrong.py'))
        with self.assertRaises(ValueError):
            ns.configure(ns.configure(BOARD))

    def test_reject_preexisting_seed(self):
        old = self.path/'data.dbr'
        old.write_bytes(b'previous')
        with self.assertRaises(ValueError):
            ns.check_workdir(self.work)
        self.assertEqual(old.read_bytes(), b'previous')

    def test_effective_request(self):
        seed = self.path/'data.dbr'
        seed.write_bytes(b'fixture')
        request = dict(self.profile, init_data=True, data_ramdisk=str(seed))
        f = self.path/'request.json'
        f.write_text(json.dumps(request))
        ns.check_result(self.board,self.work)
        for key, val in [('skip_setup',True),('init_data',False),('data_ramdisk',str(self.work/'other')),
                         ('build','wrong'),('data_seed_tool','wrong')]:
            with self.subTest(key=key):
                f.write_text(json.dumps({**request, key: val}))
                with self.assertRaises(ValueError):
                    ns.check_result(self.board, self.work)

    def test_launch_job_absent_after_integration(self):
        src = (SCRIPTS/'build-boot-runtime.py').read_text(encoding='utf-8')
        self.assertNotIn("plistlib.dumps(securetoken_disable_job()", src)
        self.assertIn(repr(assets.receipt()),src)
        self.assertIn(repr(assets.desktop_command()),src)
        self.assertIn(repr(assets.trace_command()),src)
        self.assertIn(assets.TRACE,src)

    def test_upgrade_replaces_older_job(self):
        # Model the board writer on Data: entries absent from the addon survive.
        old = self.work / assets.JOB
        old.write_bytes(plistlib.dumps({'Label':assets.LABEL,'RunAtLoad':True}))
        self.assertTrue(plistlib.loads(old.read_bytes())['RunAtLoad'])
        assets.build(self.work)
        self.assertEqual(plistlib.loads(old.read_bytes()), {
            'Label':assets.LABEL,'Disabled':True,'RunAtLoad':False,
            'ProgramArguments':['/usr/bin/true']})
        first = old.read_bytes()
        assets.build(self.work)
        self.assertEqual(first,old.read_bytes())



if __name__ == '__main__':
    BOARD = Path(sys.argv[1]).read_text(encoding='utf-8')
    SCRIPTS = Path(sys.argv[2]).resolve()
    unittest.main(argv=[sys.argv[0]], verbosity=2)
