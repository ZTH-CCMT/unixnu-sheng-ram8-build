"""Native macOS APFS integration test on a temporary image. Never used for packaging."""
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tempfile
import uuid
import runpy

from apfs_data import seed_info, seed_role


def query(*args):
    return plistlib.loads(subprocess.check_output(args, timeout=60))


def lab(core, grouped):
    if sys.platform != 'darwin' or os.environ.get('GITHUB_ACTIONS') != 'true':
        raise RuntimeError('run on the disposable macOS builder only')
    helpers = runpy.run_path(str(core / 'scripts/seed-data-grow.py'))
    with tempfile.TemporaryDirectory(prefix='apfs-lab-') as folder:
        raw = Path(folder) / 'private.cdr'
        subprocess.run(['hdiutil','create','-size','512m','-layout','NONE','-fs','APFS',
                        '-volname','Data','-type','UDTO',raw], check=True, timeout=90)
        def identity():
            with raw.open('rb') as f:
                header = f.read(4096)
                if header[32:36] != b'NXSB':
                    raise ValueError('not an APFS disk image')
                f.seek(0)
                pages = iter(lambda: f.read(2**20), b'')
                return str(uuid.UUID(bytes=header[72:88])), seed_info(enumerate(pages))
        nx, (vol, _) = identity()
        attached = query('hdiutil','attach','-imagekey','diskimage-class=CRawDiskImage',
                         '-nomount','-nobrowse','-plist',str(raw))
        store, ref = helpers['attached_devices'](attached)
        try:
            container = helpers['wait_for_container'](store,nx,reference=ref)
            seed_role(store,container,nx,vol)
        finally:
            subprocess.run(['hdiutil','detach',store], check=True, timeout=60)
        if identity() != (nx,(vol,64)):
            raise ValueError('Data role not persisted on the detached image')
        print('PASS disposable Data role and identity readback',flush=True)

        if not grouped:
            return

        # Check a second, independent layout. No volume from the lab can enter the release.
        attached = query('hdiutil','attach','-imagekey','diskimage-class=CRawDiskImage',
                         '-nomount','-nobrowse','-plist',str(raw))
        store, ref = helpers['attached_devices'](attached)
        try:
            container = helpers['wait_for_container'](store,nx,reference=ref)
            def volumes():
                (entry,) = query('diskutil','apfs','list','-plist',container)['Containers']
                if (entry['ContainerReference']!=container or
                        uuid.UUID(entry['APFSContainerUUID'])!=uuid.UUID(nx) or
                        [p['DeviceIdentifier'] for p in entry['PhysicalStores']]!=[store]):
                    raise ValueError('unrecognized scratch container')
                return entry['Volumes']
            (data,) = volumes()
            dev = data['DeviceIdentifier']
            if not (re.fullmatch(r'disk[0-9]+s[0-9]+',dev) and dev.startswith(container+'s') and
                    data['Roles']==['Data'] and not data.get('MountPoint') and
                    uuid.UUID(data['APFSVolumeUUID'])==uuid.UUID(vol)):
                raise ValueError('unrecognized scratch volume')
            for name,role in [('System','S'),('Preboot','B'),('VM','V')]:
                if any(name in row['Roles'] for row in volumes()):
                    continue
                args = ['-groupWith',dev] if role=='S' else []
                subprocess.run(['diskutil','apfs','addVolume',container,'APFS',name,
                                '-role',role,*args,'-nomount'],check=True,timeout=60)
            result = volumes()
            roles = {role for v in result for role in v['Roles']}
            if not {'System','Data','Preboot','VM'}.issubset(roles):
                raise ValueError('scratch layout incomplete')
            groups = query('diskutil','apfs','listVolumeGroups','-plist',container)
            def strings(obj):
                if isinstance(obj,dict):
                    for value in obj.values():
                        yield from strings(value)
                elif isinstance(obj,list):
                    for value in obj:
                        yield from strings(value)
                elif isinstance(obj,str):
                    yield obj.lower()
            seen = set(strings(groups))
            for row in result:
                if set(row['Roles']) & {'Data','System'}:
                    if not {row['DeviceIdentifier'],row['APFSVolumeUUID'].lower()} & seen:
                        raise ValueError('missing lab volume in group listing')
            print('PASS isolated APFS group layout only. This is not a boot or account test.')
        finally:
            subprocess.run(['hdiutil','detach',store], check=True, timeout=60)


if __name__ == '__main__':
    lab(Path(sys.argv[1]).resolve(), '--grouped' in sys.argv[2:])
