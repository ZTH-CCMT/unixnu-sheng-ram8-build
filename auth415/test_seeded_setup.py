"""V89 seed tests. Never accesses a host user database or a physical disk."""
from pathlib import Path
from types import SimpleNamespace as NS
from unittest.mock import patch, Mock
import contextlib
import io
import json
import os
import plistlib
import shutil
import sys
import tempfile
import unittest

import seeded_setup as plan
from test_native_setup import load_module
import volume_view


class EndOfCapture(Exception):
    pass


class Tests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        self.root = self.home/'UniXNU'
        self.work = self.home/'work'
        self.board = self.home/'board.toml'
        shutil.copyfile(BOARD, self.board)
        self.scripts = self.root/'scripts'
        (self.scripts/'unixnu').mkdir(parents=True)
        for f in ['unixnu/runtime.py', 'macos_account.py', 'make-macos-data-seed.py']:
            shutil.copyfile(SCRIPTS/f, self.scripts/f)
        self.cfg = plan.profile(self.board)
        self.mnt = self.home/'model-volume'
        self.db = self.mnt/'private/var/db/dslocal/nodes/Default'
        (self.db/'groups').mkdir(parents=True)
        for g in ('admin', 'staff'):
            (self.db/'groups'/f'{g}.plist').write_bytes(plistlib.dumps(dict(name=[g],gid=['80' if g=='admin' else '20'],users=['root'], groupmembers=[])))

    def prepare(self):
        plan.prepare(self.board, self.root, self.work)
        src = (self.root/plan.MAKER).read_text(encoding='utf-8')
        compile(volume_view.make_script(src), 'post-volume-role', 'exec')

    def maker(self):
        acct = load_module('model_account',self.scripts/'macos_account.py')
        with patch.dict(sys.modules,{'macos_account': acct, 'packed_ramdisk': NS()}), patch.object(sys,'path', list(sys.path)):
            return load_module('model_maker', self.root/plan.MAKER)

    def account(self):
        maker = self.maker()
        with patch.object(os,'chown',create=True):
            maker.add_user(self.db,'macadmin','unit-test-only')
        for p in ('private/var/db/.AppleSetupDone',maker.SETUP_SKIP,'Users/macadmin/.skipbuddy'):
            path = self.mnt/p
            path.parent.mkdir(exist_ok=True,parents=True)
            path.touch()
        return maker

    def test_original_seed_reproduces_disabled_enrollment(self):
        self.account()
        user = plistlib.loads((self.db/'users/macadmin.plist').read_bytes())
        self.assertIn(';DisabledTags;SecureToken',user['authentication_authority'])

    def test_fresh_admin_no_disabled_enrollment_no_grant_fabricated(self):
        self.prepare()
        maker = self.account()
        maker.verify_seed_account(self.mnt,'macadmin')
        user = plistlib.loads((self.db/'users/macadmin.plist').read_bytes())
        self.assertFalse(any('SecureToken' in v for v in user['authentication_authority']))

    def test_reject_wrong_or_conflicting_identities(self):
        self.prepare()
        maker = self.account()
        maker.verify_seed_account(self.mnt, 'macadmin')
        user = self.db/'users/macadmin.plist'
        admin = self.db/'groups/admin.plist'
        other = self.db/'users/other.plist'
        guid = plistlib.loads(user.read_bytes())['generateduid'][0]
        for path, key, value in [(user, 'gid', '80'), (user, 'generateduid', 'invalid'),
                                 (admin, 'name', 'staff'), (admin, 'gid', '20'),
                                 (other, 'uid', '501'), (other, 'generateduid', guid.lower()),
                                 (other, 'name', 'MacAdmin')]:
            with self.subTest(key=key, path=path.name):
                saved = path.read_bytes() if path.exists() else None
                record = plistlib.loads(saved) if saved else {}
                record[key] = [value]
                path.write_bytes(plistlib.dumps(record))
                with self.assertRaises(ValueError):
                    maker.verify_seed_account(self.mnt, 'macadmin')
                if saved:
                    path.write_bytes(saved)
                else:
                    path.unlink()
        maker.verify_seed_account(self.mnt, 'macadmin')

    def test_detect_regressions(self):
        self.prepare()
        maker = self.account()
        path = self.db/'users/macadmin.plist'
        old = path.read_bytes()
        user = plistlib.loads(old)
        user['authentication_authority'].append(';DisabledTags;SecureToken')
        path.write_bytes(plistlib.dumps(user))
        with self.assertRaisesRegex(ValueError, 'template'):
            maker.verify_seed_account(self.mnt,'macadmin')
        path.write_bytes(old)
        for group in ('admin','staff'):
            item = self.db/'groups'/f'{group}.plist'
            good = item.read_bytes()
            bad = plistlib.loads(good)
            bad['groupmembers'] = []
            item.write_bytes(plistlib.dumps(bad))
            with self.assertRaisesRegex(ValueError, 'membership'):
                maker.verify_seed_account(self.mnt,'macadmin')
            item.write_bytes(good)
        for auto in (maker.KCPASSWORD,maker.LOGINWINDOW_PREFS,'private/var/db/dslocal/nodes/Default/users/unixnu.plist'):
            item = self.mnt/auto
            item.parent.mkdir(exist_ok=True, parents=True)
            item.write_bytes(plistlib.dumps(dict(autoLoginUser='macadmin')))
            with self.assertRaisesRegex(ValueError, 'automatic login'):
                maker.verify_seed_account(self.mnt,'macadmin')
            item.unlink()
        (self.mnt/'private/var/db/.AppleSetupDone').unlink()
        with self.assertRaisesRegex(ValueError, 'first-login state'):
            maker.verify_seed_account(self.mnt,'macadmin')

    def test_runtime_to_real_account_parser(self):
        self.prepare()
        fake = {'model.config': NS(active_page_size=None),'model.ipsw': NS(Ipsw=lambda c:NS(disk_image=lambda key:self.home)),
                'model.util':NS(Error=ValueError,log=None,run=None,sha256_file=None)}
        ctx = NS(board={'payload':{'runtime':self.cfg}},args=NS(init_data=True,data_ramdisk=None),tree=self.root,work=self.work)
        calls = []
        def intercept(cmd, **kw):
            calls.append((cmd,kw['input']))
            if len(calls)==1:
                self.assertEqual(Path(cmd[0]).name,'age')
                Path(cmd[-1]).write_bytes(b'age-encryption.org/v1\n'+b'.'*140)
                return
            raise EndOfCapture
        with patch.dict(sys.modules,fake), patch.dict(os.environ, {'GITHUB_WORKSPACE':str(self.home),'UNIXNU_DATA_GIB':'',
                       'UNIXNU_LAB_USER':'legacy','UNIXNU_LAB_PASSWORD':'fixture-unused'}):
            rt = load_module('model.runtime',self.root/plan.RUNTIME)
            with patch.object(os,'geteuid',return_value=0,create=True),patch.object(rt.subprocess,'run',side_effect=intercept):
                with self.assertRaises(EndOfCapture):
                    rt.prepare(ctx,kernel_build=True)
        (encrypt,delivery),(cmd,stream) = calls
        password = json.loads(stream)['password']
        self.assertTrue(len(password)>=16 and password==delivery.strip() and password not in ('fixture-unused','password'))
        self.assertFalse(password in str(encrypt) or password in str(cmd))
        self.assertIn('--skip-setup',cmd)
        self.assertIn('--user-stdin',cmd)
        self.assertNotIn('--auto-login',cmd)
        maker = self.maker()
        with patch.object(sys,'argv',list(map(str,cmd[1:]))),patch.object(sys,'stdin',io.StringIO(stream)), \
             patch.object(os,'geteuid',return_value=0,create=True),patch.object(maker,'build') as build:
            maker.main()
            build.assert_called_once()
            args = build.call_args.args[1]
            self.assertTrue(args.user=='macadmin:'+password)
            self.assertTrue(args.skip_setup and not args.auto_login)

    def test_preserve_old_inputs(self):
        cache = self.work/'runtime/data.dbr'
        cache.parent.mkdir(parents=True)
        cache.write_bytes(b'prior')
        with self.assertRaisesRegex(ValueError,'clean first-install'):
            self.prepare()
        self.assertEqual(cache.read_bytes(),b'prior')

    def test_reject_profile_changes(self):
        self.board.write_text(self.board.read_text(encoding='utf-8').replace('"skip_setup" = true','"skip_setup" = false'),encoding='utf-8')
        with self.assertRaisesRegex(ValueError,'stock sheng'):
            self.prepare()

    def test_no_plaintext_delivery(self):
        self.prepare()
        rt = self.work/'runtime'
        rt.mkdir(parents=True)
        (rt/'data.dbr').write_bytes(b'fixture')
        (rt/'request.json').write_text(json.dumps(dict(self.cfg,init_data=True,data_ramdisk=str(rt/'data.dbr'))))
        (rt/'first-login.age').write_bytes(b'unencrypted text\n')
        with self.assertRaisesRegex(ValueError,'unencrypted'):
            plan.verify(self.board,self.work)
        (rt/'first-login.age').write_bytes(b'age-encryption.org/v1\n'+b'.'*140)
        plan.verify(self.board,self.work)


if __name__=='__main__':
    BOARD = Path(sys.argv[1]).resolve()
    SCRIPTS = Path(sys.argv[2]).resolve()
    unittest.main(argv=[sys.argv[0]],verbosity=2)
