"""Cache only the signed iPadOS frontend, never a boot image or GPU addon."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

from sheng_v2 import LOCK, check_plugin

BUNDLE = 'NativeAdrenoMetal.bundle'
RECEIPT = 'bundle-receipt.json'
CALL = """    script('build-native-metal-plugin.py', '--target', target,
           '--out', out_dir / 'NativeAdrenoMetal.bundle', '--pagesize', str(pagesize))
    return out_dir"""
HOOK = """    if target == 'ios27' and pagesize == 16384 and os.environ.get('SHENG_CM_METAL'):
        run(sys.executable, os.environ['SHENG_CM_METAL'], 'metal', ROOT)
        return out_dir
"""


@contextmanager
def runtime_overlay(top):
    # UniXNU assembles scripts in core, SoC, device order. Keep each checkout's
    # tracked files pristine, and fall back to upstream if its interface changes.
    name = 'scripts/build-boot-runtime.py'
    dest = top / 'device' / name
    source = (top / 'UniXNU' / name).read_text(encoding='utf-8')
    if (source.count(CALL) != 1 or os.path.lexists(dest)
            or (top / 'UniXNU-sm8550-common' / name).exists()):
        print('NativeMetal: upstream runtime changed, leaving cache off', flush=True)
        yield
        return
    with dest.open('x', encoding='utf-8') as stream:
        stream.write(source.replace(CALL, HOOK + CALL))
    try:
        yield
    finally:
        dest.unlink()


def identity():
    def output(*args):
        return subprocess.check_output(args, text=True, stderr=subprocess.STDOUT).strip()

    lock = json.loads(LOCK.read_bytes())
    # The standalone frontend does not compile the board's HID implementation.
    inputs = {k: v['sha256'] for k, v in lock['files'].items()
              if not k.startswith('device/drivers/ShengHidInput/')}
    return dict(schema=1, target='ios27', page_size=16384, mode='release',
                pins=lock['base_pins'], overlay=inputs, host=platform.machine(),
                xcode=output('xcodebuild', '-version'),
                sdk=output('xcrun', '--sdk', 'iphoneos', '--show-sdk-build-version'),
                rust=output('rustc', '+' + os.environ['UNIXNU_RUST_TOOLCHAIN'], '-Vv'),
                llvm=output('brew', 'list', '--versions', 'llvm'))


def verify(directory, key):
    bundle = directory / BUNDLE
    if any(path.is_symlink() for path in directory.rglob('*')):
        raise ValueError('unexpected link')
    meta = json.loads((bundle / 'gpu-build.json').read_bytes())
    receipt = json.loads((directory / RECEIPT).read_bytes())
    if not isinstance(meta, dict) or not isinstance(receipt, dict) or meta.get('build_mode') != 'release':
        raise ValueError('missing release metadata')
    try:
        check_plugin(meta, key['pins'])
    except SystemExit as exc:
        raise ValueError(str(exc)) from exc
    exe = bundle / 'NativeAdrenoMetal'
    signed = hashlib.sha256(exe.read_bytes()).hexdigest()
    cdhash = receipt.get('cdhash')
    if not cdhash or receipt != dict(meta, signed_executable_sha256=signed, cdhash=cdhash):
        raise ValueError('mismatched plugin receipt')
    subprocess.run(['codesign', '--verify', '--strict', bundle], check=True)
    sig = subprocess.run(['codesign', '--display', '--verbose=4', bundle],
                         capture_output=True, text=True, check=True).stderr.splitlines()
    if 'Page size=16384' not in sig or f'CDHash={cdhash}' not in sig:
        raise ValueError('unexpected plugin signature')


def publish(src, dest, key=None):
    # This directory can also contain large intermediate objects. Copy just two outputs.
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as td:
        stage = Path(td) / 'entry'
        shutil.copytree(src / BUNDLE, stage / BUNDLE, symlinks=True)
        shutil.copy2(src / RECEIPT, stage / RECEIPT)
        if key is not None:
            (stage / 'inputs.json').write_text(json.dumps(key, sort_keys=True), encoding='utf-8')
        if dest.exists():
            dest.rename(Path(td) / 'old')
        stage.rename(dest)


def prepare(tree, cache):
    out = tree / 'build/native-metal-plugin-ios27'
    key = None
    errors = (OSError, ValueError, KeyError, subprocess.CalledProcessError)
    try:
        key = identity()
        if cache.is_symlink() or not (cache / 'inputs.json').is_file():
            raise ValueError('no entry')
        if json.loads((cache / 'inputs.json').read_bytes()) != key:
            raise ValueError('changed inputs')
        verify(cache, key)
        publish(cache, out)
        return 'hit'
    except errors as exc:
        print(f'NativeMetal: rebuilding ({exc})', flush=True)

    subprocess.run([sys.executable, tree / 'scripts/build-native-metal-plugin.py',
                    '--target', 'ios27', '--out', out / BUNDLE, '--pagesize', '16384'], check=True)
    if key is not None:
        try:
            verify(out, key)
            publish(out, cache, key)
        except errors as exc:
            print(f'NativeMetal: could not save cache ({exc})', flush=True)
            return 'uncached'
    return 'miss' if key is not None else 'uncached'
