"""Exercise the sheng fresh-Data growth path using an empty disposable image."""
import os
import re
import subprocess
import sys
import uuid
from pathlib import Path

from volume_view import grow_script


def expand(codec, packed, raw, size):
    logical, regions = codec.regions(packed.read_bytes())
    if logical != size:
        raise ValueError('incorrect size after packing')
    end = 0
    with raw.open('xb') as handle:
        handle.truncate(logical)
        for offset, data in regions:
            if offset < end or offset % 4096 or not data or len(data) % 4096 or offset + len(data) > logical:
                raise ValueError('bad image extent')
            handle.seek(offset)
            handle.write(data)
            end = offset + len(data)
        if not end:
            raise ValueError('no APFS extents')


def grow(core, codec, base):
    if sys.platform != 'darwin' or os.environ.get('GITHUB_ACTIONS') != 'true':
        raise RuntimeError('disposable macOS builder only')
    source = core / 'scripts/seed-data-grow.py'
    temp_script = source.with_name('lab-grow-disposable.py')
    work = base.parent
    with base.open('rb') as f:
        header = f.read(4096)
    if header[32:36] != b'NXSB' or int.from_bytes(header[180:184], 'little') != 1:
        raise ValueError('expected one slot before growth')
    codec.pack(base, work / 'base.dbr')
    with temp_script.open('x', encoding='utf8') as out:
        out.write(grow_script(source.read_text(encoding='utf8')))
    try:
        subprocess.run([sys.executable, '-B', temp_script, '--new-macos-data', '--gib', '4',
                        work / 'base.dbr', work / 'grown.dbr'], check=True, timeout=220)
    finally:
        temp_script.unlink()
    raw = work / 'grown.raw'
    expand(codec, work / 'grown.dbr', raw, 4 << 30)
    return raw


def check_config(core, runtime, packed, inventory):
    # Use the real bind_seed with a file confined to the scratch directory.
    class Context:
        tree = core
        config_path = packed.parent / 'sample.config'

        def need_config(self):
            text = self.config_path.read_text(encoding='ascii')
            match = re.fullmatch(r'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="([A-F0-9-]{36})"\n', text)
            if not match:
                raise ValueError('missing or ambiguous config key')
            return {'XNU_OWNER_DATA_VOLUME_UUID': match[1]}
    ctx = Context()
    initial = 'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="' + inventory['System'].upper() + '"\n'
    ctx.config_path.write_text(initial, encoding='ascii')
    try:
        runtime.bind_seed(ctx, packed, lab_pair=inventory)
    except runtime.Error as exc:
        if 'differs from the compiled configuration' not in str(exc):
            raise
    else:
        raise ValueError('stale System binding accepted without rebuilding')
    if ctx.config_path.read_text(encoding='ascii') != initial:
        raise ValueError('read-only validation changed config')
    runtime.bind_seed(ctx, packed, kernel_build=True, lab_pair=inventory)
    selected = runtime.bind_seed(ctx, packed, lab_pair=inventory)
    if uuid.UUID(selected) != uuid.UUID(inventory['Data']):
        raise ValueError('Data identity did not survive config round trip')
    print('PASS stale config rejected; scratch kernel config now binds Data and revalidates')
