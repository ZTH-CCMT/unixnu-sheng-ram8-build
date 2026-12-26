"""Offline regression with the failed #66 kernel, no boot image or device access."""
import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import json
import unittest
from unittest.mock import patch


def object_thunks(data):
    # MH_OBJECT's single segment starts after the load commands. The fileset
    # reader expects a mapped header and can't load these relocatable files.
    if struct.unpack_from('<I', data, 12)[0] != 1:
        raise ValueError('not a Mach-O object')
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == 0x19:
            va, _, start, _ = struct.unpack_from('<4Q', data, at + 24)
        if cmd == 2:
            symbols, count, strings, _ = struct.unpack_from('<4I', data, at + 8)
        at += size
    result = {}
    for j in range(count):
        i, kind, section, _, addr = struct.unpack_from('<IBBHQ', data, symbols + 16 * j)
        if section == 1 and kind == 0xf:
            name = data[strings+i:data.index(b'\0', strings+i)].decode()
            result[name] = data[start+addr-va:start+addr-va+36]
    return result


def run_fixture(top, old_kernel, clang):
    sys.path.insert(0, str(top / 'UniXNU/kits/XnuPrelink'))
    from kc_image import Image
    from fileset_emit import rebase_collection
    import sheng_audio as audio
    case = unittest.TestCase()
    old = Image(old_kernel.read_bytes())
    source = top / 'UniXNU/drivers/NativeIOA2Audio'
    abi = json.loads((top / 'device/scripts/legacy-display-24A446.json').read_bytes())
    slide = int(abi['collection_slide'], 16)
    # Reconstruct the stock *address space* for the unmodified kext. This is
    # a test fixture, not a replacement for the IPSW used by release builds.
    fixture, _, _ = rebase_collection(old, old.base - slide)
    vt, _ = audio.resolve(fixture)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        stock = root / 'test-fileset'
        stock.write_bytes(fixture.data)
        generated = audio.prepare(source, root / 'driver', stock, slide)
        case.assertEqual(generated[audio.CTOR], 0xfffffff00a084f70)
        case.assertEqual(generated[audio.DTOR], 0xfffffff00a084fe0)
        case.assertEqual(generated['_native_ioa2_super_start'], 0xfffffff00a08531c)
        with case.assertRaisesRegex(ValueError, '46 wrong or missing'):
            audio.verify(old_kernel, generated)
        print('PASS #66 rejected with 46 wrong bindings')

        # Exercise the actual checker invoked by the board builder, with
        # control for one bad vtable slot. Slot labels are synthetic only.
        checker = root / 'driver/scripts/patch_ioa2_asm.py'
        import runpy
        tools = runpy.run_path(str(source / 'scripts/patch_ioa2_asm.py'))
        placeholders = tools['PLACEHOLDER_DISCRIMINATORS_24A446']
        slots = audio.words(fixture, vt)
        raw = root / 'input.s'
        def write_input(fault):
            lines = ['.section __DATA,__mod_init_func', '.quad __GLOBAL__sub_I_NativeIOA2Audio.cpp',
                     '.text', '__GLOBAL__sub_I_NativeIOA2Audio.cpp:', audio.NATIVE + ':']
            names = {disc: name for name, disc in placeholders.items()}
            for j, slot in enumerate(slots):
                disc = (slot >> 32 & 65535) ^ int(fault and j == 4)
                lines.append(f'.quad {names.get(disc, "_fixture")}@AUTH(ia,{disc},addr)')
            raw.write_text('\n'.join(lines) + '\n')
        command = [sys.executable, checker, '--in', raw, '--out', root / 'patched.s', '--kernelcache', stock]
        write_input(False)
        subprocess.run(command, check=True)
        write_input(True)
        failed = subprocess.run(command, capture_output=True, text=True)
        case.assertNotEqual(failed.returncode, 0)
        case.assertIn('vtable PAC discriminator mismatches', failed.stderr)
        print('PASS stock vtable check accepts all 197 slots and rejects a changed slot')

        asm = root / 'driver' / audio.BINDINGS
        obj = root / 'new.o'
        subprocess.run([clang, '-target', 'arm64e-apple-ios27.0', '-c', asm, '-o', obj], check=True)
        code = object_thunks(obj.read_bytes())
        case.assertEqual(set(code), set(generated))
        for name, address in generated.items():
            case.assertEqual(audio.thunk_target(code[name]), address, name)
        print('PASS clang arm64e assembled 46 new bindings, all targets match')
        # Link-independent verification: substitute only the assembled thunk
        # reads. All other symbols and class slots still come from the original.
        addresses = {n: va for va, names in Image(old.data, old.entries['com.apple.kernel'][1]).symbols().items()
                     for n in names if n in generated}
        lookup = {va: name for name, va in addresses.items()}
        read = Image.read
        def fixture_read(self, address, length):
            if address in lookup and length == 36:
                return code[lookup[address]]
            return read(self, address, length)
        with patch.object(Image, 'read', fixture_read):
            audio.verify(old_kernel, generated)
            code[audio.CTOR] = code[audio.DTOR]
            with case.assertRaisesRegex(ValueError, '1 wrong or missing'):
                audio.verify(old_kernel, generated)
        print('PASS substitution test rejects construction redirected to another valid family method')
        with case.assertRaisesRegex(ValueError, 'unreviewed'):
            with patch.object(audio, 'FAMILY_UUID', 'unknown'):
                audio.resolve(old)
        with case.assertRaisesRegex(ValueError, 'driver binding list changed'):
            audio.render(asm.read_text().replace(audio.CTOR, audio.DTOR), generated)
        print('PASS wrong extension UUID and duplicate method rejected')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', required=True, type=Path)
    parser.add_argument('--kernel', required=True, type=Path, help='original #66 kernel.macho')
    parser.add_argument('--clang', default=shutil.which('clang') or 'clang')
    args = parser.parse_args()
    run_fixture(args.top.resolve(), args.kernel.resolve(), args.clang)
