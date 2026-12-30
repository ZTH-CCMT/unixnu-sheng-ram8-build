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



def check_capacity(header):
    if len(header)!=4096 or header[32:36]!=b'NXSB':
        raise ValueError('container header unavailable')
    maximum=int.from_bytes(header[180:184],'little')
    print(f'Container volume slots: {maximum}')
    if not 5<=maximum<=100:
        raise ValueError(f'need at least five APFS slots, actual={maximum}')


def check_pair(chunks,pair):
    # Detached disposable image only. Check the latest observed APSB for each
    # diskutil-listed identity, not just the existence of two IDs somewhere.
    if set(pair)!={'System','Data'} or pair['System']==pair['Data']:
        raise ValueError('ambiguous pair')
    expected={pair['System']:1,pair['Data']:64}
    newest={}
    for blob in chunks:
        if len(blob)%4096: raise ValueError('short image')
        i=blob.find(b'APSB')
        while i>=0:
            o=i-32
            if o>=0 and o%4096==0 and blob[o+24:o+26]==b'\r\0':
                key=blob[o+240:o+256]
                if key in expected:
                    xid=int.from_bytes(blob[o+16:o+24],'little')
                    stamp=(int.from_bytes(blob[o+964:o+966],'little'),blob[o+1008:o+1024])
                    if key not in newest or newest[key][0]<xid:
                        newest[key]=(xid,set())
                    if newest[key][0]==xid:
                        newest[key][1].add(stamp)
            i=blob.find(b'APSB',i+4)
    groups=set()
    for key,role in expected.items():
        xid,stamps=newest.get(key,(0,set()))
        if xid<=0 or len(stamps)!=1: raise ValueError('incomplete or conflicting volume metadata')
        actual,group=next(iter(stamps))
        if actual!=role or len(group)!=16 or not any(group):raise ValueError('invalid volume role or group')
        groups.add(group)
    if len(groups)!=1: raise ValueError('volumes in different APFS groups')
    return groups.pop()


def query(*args):
    return plistlib.loads(subprocess.check_output(args, timeout=60))


def lab(core, grouped, from_base=False):
    if sys.platform != 'darwin' or os.environ.get('GITHUB_ACTIONS') != 'true':
        raise RuntimeError('run on the disposable macOS builder only')
    helpers = runpy.run_path(str(core / 'scripts/seed-data-grow.py'))
    with tempfile.TemporaryDirectory(prefix='new-macos-data-lab-') as folder:
        raw = Path(folder) / 'private.cdr'
        subprocess.run(['hdiutil','create','-size',('4g' if grouped and not from_base else '512m'),'-layout','NONE','-fs','APFS',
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
        if from_base:
            from lab_growth import grow, expand, check_config
            raw = grow(core, helpers['packed_ramdisk'], raw)
            if identity() != (nx,(vol,64)):
                raise ValueError('growth changed identities or did not assign Data')
            print('PASS original #90 growth code: 512 MiB -> 4 GiB; Data and container retained')
        if grouped:
            with raw.open('rb') as hdr:
                check_capacity(hdr.read(4096))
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
            for name,role in [('System','S'),('Preboot','B'),('Recovery','R'),('VM','V')]:
                if any(name in row['Roles'] for row in volumes()):
                    continue
                args = ['-groupWith',dev] if role=='S' else []
                subprocess.run(['diskutil','apfs','addVolume',container,'APFS',name,
                                '-role',role,*args,'-nomount'],check=True,timeout=60)
            result = volumes()
            roles = {role for v in result for role in v['Roles']}
            if not {'System','Data','Preboot','VM','Recovery'}.issubset(roles):
                raise ValueError('scratch layout incomplete')
            print('Roles observed:', ', '.join(sorted(roles)), flush=True)
            pair = {}
            for role in ('System','Data'):
                (row,) = [v for v in result if v['Roles']==[role]]
                pair[role] = uuid.UUID(row['APFSVolumeUUID']).bytes
            if pair['Data'] != uuid.UUID(vol).bytes:
                raise ValueError('unexpected replacement of the Data volume')
        finally:
            subprocess.run(['hdiutil','detach',store], check=True, timeout=60)

        with raw.open('rb') as image:
            group = check_pair(iter(lambda: image.read(2**20),b''),pair)
        print('PASS detached scratch disk only: same nonempty APFS group on System and Data. No boot/login test.')

        packed = Path(folder) / 'lab.dbr'
        helpers['packed_ramdisk'].pack(raw,packed)
        sys.path.insert(0,str(core/'scripts'))
        from unixnu.runtime import seed_uuid, Error
        try:
            seed_uuid(core, packed)
        except Error as err:
            if 'exactly one volume UUID' not in str(err):
                raise
        else:
            raise ValueError('single-volume mode unexpectedly accepted the group')
        ids = {name:str(uuid.UUID(bytes=key)) for name,key in pair.items()}
        answer = seed_uuid(core, packed, lab_pair=ids)
        if uuid.UUID(answer) != uuid.UUID(vol):
            raise ValueError('the packed lab image selected the wrong volume')
        print('PASS packed group resolves to the original Data identity only in explicit grouped mode')

        if not from_base:
            return

        from unixnu import runtime
        check_config(core, runtime, packed, ids)
        restored = Path(folder) / 'restored.raw'
        expand(helpers['packed_ramdisk'], packed, restored, raw.stat().st_size)
        attached = query('hdiutil','attach','-imagekey','diskimage-class=CRawDiskImage',
                         '-readonly','-nomount','-nobrowse','-plist',str(restored))
        store, ref = helpers['attached_devices'](attached)
        try:
            container = helpers['wait_for_container'](store,nx,reference=ref)
            def inventory(rows):
                if len(rows)!=5 or any(len(row['Roles']) != 1 for row in rows):
                    raise ValueError('expected five distinct volumes')
                return {(row['Roles'][0], uuid.UUID(row['APFSVolumeUUID'])) for row in rows}
            if inventory(volumes()) != inventory(result):
                raise ValueError('restored volume identities differ')
            listing = subprocess.check_output(['diskutil','apfs','listVolumeGroups',container],
                                               text=True,timeout=45)
            if str(uuid.UUID(bytes=group)) not in listing.lower():
                raise ValueError('diskutil did not publish the recorded group on the restored disk')
            print('PASS macOS recognized all five identities and the original group after read-only restore')
        finally:
            subprocess.run(['hdiutil','detach',store], check=True, timeout=60)


if __name__ == '__main__':
    lab(Path(sys.argv[1]).resolve(), '--grouped' in sys.argv[2:], '--from-base' in sys.argv[2:])
