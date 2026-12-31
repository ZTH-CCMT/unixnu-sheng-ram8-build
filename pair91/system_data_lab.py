"""Helpers for detached private images on the macOS runner."""
from contextlib import contextmanager
from pathlib import Path
import os, plistlib, re, subprocess, tempfile, uuid

BUILD = '26C5035r'
SOURCE_BYTES = 14493417472
TEMPLATE_BYTES = 210 << 30  # pinned stock account template, never written to the tablet
TARGET = 80 << 30  # final grouped container, matches PairWindow.h
ROLES = {'System','Data','Preboot','VM','Recovery'}


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def call(*args, timeout=120):
    subprocess.run(args, check=True, timeout=timeout)


def query(*args):
    return plistlib.loads(subprocess.check_output(args,timeout=45))


def read_nx(path):
    with path.open('rb') as f:
        b=f.read(4096)
    require(len(b)==4096 and b[32:36]==b'NXSB' and int.from_bytes(b[36:40],'little')==4096,
            'expected a raw APFS image')
    return uuid.UUID(bytes=b[72:88])


def read_roles(entry, store, container, nx):
    require(re.fullmatch(r'disk[0-9]+',store) and re.fullmatch(r'disk[0-9]+',container)
            and store!=container and entry['ContainerReference']==container
            and uuid.UUID(entry['APFSContainerUUID'])==nx and nx.int
            and [s['DeviceIdentifier'] for s in entry['PhysicalStores']]==[store],
            'not the attached clone')
    result={}
    for v in entry['Volumes']:
        role,=v['Roles']
        require(role in ROLES and role not in result and
                re.fullmatch(container+r's[0-9]+',v['DeviceIdentifier']) and not v.get('MountPoint'),
                'unexpected volume on the lab clone')
        result[role]=(v['DeviceIdentifier'],uuid.UUID(v['APFSVolumeUUID']))
    require(len(set(d for d,k in result.values()))==len(result) and
            len(set(k for d,k in result.values()))==len(result) and
            all(k.int for d,k in result.values()),'invalid volume identity')
    return result


@contextmanager
def attached(path, nx, helper, readonly=False):
    require(read_nx(path)==nx and path.is_file() and not path.is_symlink(),'bad clone identity')
    spec=query('hdiutil','attach','-imagekey','diskimage-class=CRawDiskImage',
               '-nomount','-nobrowse','-owners','on','-plist',
               *(['-readonly'] if readonly else []),str(path))
    store,ref=helper['attached_devices'](spec)
    try:
        container=helper['wait_for_container'](store,str(nx),reference=ref)
        def inspect():
            entry,=query('diskutil','apfs','list','-plist',container)['Containers']
            return read_roles(entry,store,container,nx)
        inspect()
        yield container,inspect
    finally:
        call('hdiutil','detach',store)


@contextmanager
def mounted(work, device, readonly):
    with tempfile.TemporaryDirectory(dir=work,prefix='mount-') as d:
        mount=Path(d)
        call('diskutil','mount',*(['readOnly'] if readonly else []),'-mountPoint',mount,device)
        try:
            info=query('diskutil','info','-plist',device)
            require(Path(info['MountPoint']).resolve()==mount.resolve() and
                    info['DeviceIdentifier']==device and os.path.ismount(mount),'wrong mount')
            require(bool(os.statvfs(mount).f_flag & os.ST_RDONLY)==readonly,'wrong mount mode')
            yield mount
        finally:
            call('diskutil','unmount',device)


def clone(src,dst):
    require(not dst.exists() and src.is_file() and not src.is_symlink(),'clone paths')
    call('cp','-c',src,dst)
    require(not src.samefile(dst),'clone aliases source')
    with dst.open('r+b') as f:
        f.truncate(TARGET)


def verify_system(sysvol):
    info=plistlib.loads((sysvol/'System/Library/CoreServices/SystemVersion.plist').read_bytes())
    require(info['ProductBuildVersion']==BUILD and (sysvol/'sbin/launchd').is_file()
            and (sysvol/'System/Library/Templates/Data').is_dir(), 'missing real system content')
    print('PASS real System is mounted read-only with expected build, launchd and Data template')
