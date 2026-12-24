"""Reuse sheng's extracted fastboot inputs. Never cache the archive or UEFI output."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib

MANIFEST = 'porting-inputs.json'
FILES = 'porting-inputs'
RECIPE = 'extractor-version'


def require(condition, message):
    if not condition:
        raise ValueError(message)


def copy_inputs(src, dst, image):
    marker, folder = src / MANIFEST, src / FILES
    require(not marker.is_symlink() and marker.is_file() and marker.stat().st_size <= 8 << 20
            and not folder.is_symlink() and folder.is_dir(), 'Missing or unsafe firmware cache')
    raw = marker.read_bytes()
    record = json.loads(raw)
    require(record['archive_deleted'] is True and record['gzip_integrity_verified'] is True
            and record['source_url'] == image['url']
            and all(record['archive_' + k] == image[k] for k in ('sha256', 'md5', 'bytes')),
            'Firmware source changed')
    inventory = {item['path']: item['bytes'] for item in record['inventory']}
    selected = record['selected']
    require(isinstance(selected, list) and 0 < len(selected) <= 1024, 'Invalid selection')
    names, total = set(), 0
    (dst / FILES).mkdir(parents=True)
    for item in selected:
        name, size, original = item['file'], item['bytes'], item['tar_path']
        require(re.fullmatch(r'[a-zA-Z0-9_-][a-zA-Z0-9._-]*', name) and not name.endswith('.')
                and name.lower() not in names and original.split('/')[-1] == name
                and not original.startswith('/') and '..' not in original.split('/') and '\\' not in original
                and type(size) is int and 0 <= size <= 512 << 20 and inventory[original] == size,
                'Unsafe or inconsistent firmware entry')
        names.add(name.lower())
        total += size
        source = folder / name
        require(total <= 2 << 30 and not source.is_symlink() and source.is_file()
                and source.stat().st_size == size, 'Missing or incomplete firmware input')
        target = dst / FILES / name
        shutil.copyfile(source, target)
        with target.open('rb') as stream:
            require(hashlib.file_digest(stream, 'sha256').hexdigest() == item['sha256'],
                    'Corrupt extracted firmware input')
    require((folder / 'uefi.elf').is_file() and 'uefi.elf' in names and any(n.startswith('xbl') for n in names)
            and total == record['retained_bytes']
            and {p.name for p in folder.iterdir()} == {item['file'] for item in selected},
            'Incomplete firmware selection')
    (dst / MANIFEST).write_bytes(raw)


def prepare(device: Path, cache: Path) -> str:
    """Populate the preflight directory using an exclusive Codemagic cache."""
    device = device.resolve()
    cache = cache.expanduser().absolute()
    firmware = device / '.cache/firmware'
    live = firmware / 'sheng'
    require(not any(p.is_symlink() for p in (device / '.cache', firmware, live, cache))
            and not cache.resolve().is_relative_to(device) and not device.is_relative_to(cache.resolve()),
            'Unsafe firmware directory')
    with (device / 'board.toml').open('rb') as stream:
        image = tomllib.load(stream)['firmware']['image']
    recipe = hashlib.sha256((device / 'scripts/extract-sheng-firmware.py').read_bytes()).hexdigest()
    firmware.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=firmware) as tmp:
        # The upstream scripts skip even incomplete extractions if the marker survives.
        # Isolate old markers and range state before launching the pinned scripts.
        if live.exists():
            live.rename(Path(tmp) / 'previous')
        staged = Path(tmp) / 'restore'
        try:
            if ((cache / MANIFEST).is_file() and not (cache / RECIPE).is_symlink()
                    and (cache / RECIPE).read_text(encoding='ascii') == recipe):
                copy_inputs(cache, staged, image)
                staged.rename(live)
                return 'hit'
        except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
            print(f'Ignoring stale sheng firmware cache: {error}', flush=True)

    env = dict(os.environ, UNIXNU_DEVICE=str(device))
    for action, args in [('download', ['--connections', '16']), ('extract', ['--delete-archive'])]:
        subprocess.run([sys.executable, device / 'scripts' / f'{action}-sheng-firmware.py', *args],
                       cwd=device, env=env, check=True)
    require((live / MANIFEST).is_file() and (live / FILES / 'uefi.elf').is_file(),
            'Upstream extraction did not produce the required inputs')
    try:
        cache.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            staged = Path(tmp) / 'new'
            copy_inputs(live, staged, image)
            (staged / RECIPE).write_text(recipe, encoding='ascii')
            # The receipt is the commit marker and is always published last.
            for name in (MANIFEST, FILES, RECIPE):
                if (cache / name).exists() or (cache / name).is_symlink():
                    (cache / name).rename(Path(tmp) / name)
            for name in (FILES, RECIPE, MANIFEST):
                (staged / name).rename(cache / name)
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
        print(f'Using freshly extracted sheng inputs without cache: {error}', flush=True)
        return 'uncached'
    return 'miss'
