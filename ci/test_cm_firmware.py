"""Isolated firmware cache tests. No network, native build or real checkout."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

if __package__:
    from . import cm_firmware as fw
else:
    import cm_firmware as fw


class FirmwareTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name).resolve()
        self.device, self.cache = root / 'device', root / 'cache'
        self.device.mkdir()
        (self.device / 'scripts').mkdir()
        (self.device / 'scripts/extract-sheng-firmware.py').touch()
        self.live = self.device / '.cache/firmware/sheng'
        self.image = dict(url='https://invalid.example/a.tgz', md5='b'*32, sha256='a'*64, bytes=777)
        calls = patch.object(fw.subprocess, 'run', side_effect=self.extract)
        self.run = calls.start()
        self.addCleanup(calls.stop)

    def extract(self, cmd, *, cwd, env, check):
        self.assertEqual((cmd[0], cwd, env['UNIXNU_DEVICE'], check),
                         (sys.executable, self.device, str(self.device), True))
        if cmd[1].name.startswith('download'):
            self.assertEqual(cmd[2:], ['--connections', '16'])
            self.assertFalse((self.live / fw.MANIFEST).exists())
            return
        self.assertEqual(cmd[2:], ['--delete-archive'])
        folder = self.live / fw.FILES
        folder.mkdir(parents=True)
        (self.live / 'archive.tgz.ranges.json').touch()
        selected, inventory = [], []
        for name in ('uefi.elf', 'xbl.img'):
            data = name.encode()
            (folder / name).write_bytes(data)
            inventory.append(dict(path='images/'+name, bytes=len(data)))
            selected.append(dict(file=name, tar_path='images/'+name, bytes=len(data),
                                 sha256=hashlib.sha256(data).hexdigest()))
        record = dict(archive_deleted=True, gzip_integrity_verified=True, source_url=self.image['url'],
                      archive_bytes=self.image['bytes'], archive_sha256=self.image['sha256'],
                      archive_md5=self.image['md5'], selected=selected, inventory=inventory,
                      retained_bytes=sum(row['bytes'] for row in selected))
        (self.live / fw.MANIFEST).write_text(json.dumps(record))

    def prepare(self):
        (self.device / 'board.toml').write_text('[firmware.image]\n' + '\n'.join(
            f'{key} = {json.dumps(value)}' for key, value in self.image.items()))
        return fw.prepare(self.device, self.cache)

    def test_round_trip(self):
        self.assertEqual(self.prepare(), 'miss')
        self.assertEqual({p.name for p in self.cache.iterdir()}, {fw.FILES, fw.MANIFEST, fw.RECIPE})
        shutil.rmtree(self.live)
        self.assertEqual(self.prepare(), 'hit')
        self.assertEqual(self.run.call_count, 2)
        self.assertEqual((self.live / fw.FILES / 'uefi.elf').read_bytes(), b'uefi.elf')
        self.assertEqual((self.live / fw.MANIFEST).read_bytes(), (self.cache / fw.MANIFEST).read_bytes())

    def test_changed_extractor(self):
        self.assertEqual(self.prepare(), 'miss')
        (self.device / 'scripts/extract-sheng-firmware.py').write_text('changed')
        self.assertEqual(self.prepare(), 'miss')
        self.assertEqual(self.prepare(), 'hit')

    def test_changed_and_corrupt_inputs(self):
        self.prepare()
        self.image['sha256'] = 'c'*64
        self.assertEqual(self.prepare(), 'miss')
        (self.cache / fw.FILES / 'uefi.elf').write_bytes(b'badbytes')
        self.assertEqual(self.prepare(), 'miss')
        (self.cache / fw.FILES / 'xbl.img').unlink()
        self.assertEqual(self.prepare(), 'miss')
        (self.cache / fw.MANIFEST).write_text('{')
        self.assertEqual(self.prepare(), 'miss')
        self.assertEqual(self.prepare(), 'hit')

    def test_reject_paths(self):
        self.prepare()
        marker = self.cache / fw.MANIFEST
        for name in ('../escape', r'..\escape', '/escape', 'D:escape', 'uefi.elf'):
            record = json.loads(marker.read_bytes())
            record['selected'][1]['file'] = name
            marker.write_text(json.dumps(record))
            self.assertEqual(self.prepare(), 'miss')
        self.assertFalse((self.cache / 'escape').exists())

    def test_bad_cache_write_fails_open(self):
        self.prepare()
        (self.cache / fw.MANIFEST).write_text('{')
        with patch.object(fw.shutil, 'copyfile', side_effect=OSError('No space left')):
            self.assertEqual(self.prepare(), 'uncached')
        self.assertEqual(self.run.call_count, 4)
        self.assertEqual((self.live / fw.FILES / 'uefi.elf').read_bytes(), b'uefi.elf')
        self.assertEqual((self.cache / fw.MANIFEST).read_text(), '{')
        self.assertEqual(self.prepare(), 'miss')
        self.assertEqual(self.prepare(), 'hit')

    def test_failure_is_not_a_hit(self):
        self.run.side_effect = subprocess.CalledProcessError(1, ['download'])
        with self.assertRaises(subprocess.CalledProcessError):
            self.prepare()
        self.run.side_effect = lambda *a, **k: None
        with self.assertRaises(ValueError):
            self.prepare()
        self.assertFalse((self.cache / fw.MANIFEST).exists())


if __name__ == '__main__':
    unittest.main()
