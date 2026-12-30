"""Use a disposable clone of the pinned IPSW OS. No attached devices, credentials or exports."""
from contextlib import contextmanager
from pathlib import Path
import os
import plistlib
import re
import runpy
import subprocess
import sys
import tempfile
import tomllib
import uuid
from types import SimpleNamespace

BUILD = '26C5035r'
PROFILE = 'profiles/os/macos-27.3-26C5035r/profile.toml'
SOURCE_BYTES = 14493417472
TARGET = 210 << 30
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


def main(core,work,separate):
    sys.path.insert(0,str(core/'scripts'))
    from unixnu.ipsw import Ipsw
    board=tomllib.loads((core/PROFILE).read_text())
    require(board['ipsw']['build']==BUILD and board['ipsw']['url'].startswith('https://updates.cdn-apple.com/'),
            'unexpected restore source')
    helper=runpy.run_path(str(core/'scripts/seed-data-grow.py'))
    ipsw=Ipsw(SimpleNamespace(board=board,out_root=work),board['ipsw']['url'])
    path=ipsw.disk_image('OS').resolve()
    require(path.is_relative_to(work) and path.stat().st_size==SOURCE_BYTES,'unexpected OS image')
    nx=read_nx(path)
    with attached(path,nx,helper,True) as (_,inspect):
        original=inspect()
        require(set(original)=={'System'},'not a single System')
        dev,sid=original['System']
        with mounted(work,dev,True) as system:
            verify_system(system)
    scratch=work/'clone.raw'
    clone(path,scratch)
    with attached(scratch,nx,helper) as (container,inspect):
        before=inspect()
        require(before['System'][1]==sid and len(before)==1,'changed System identity')
        print('Growing the disposable APFS clone')
        call('diskutil','apfs','resizeContainer',container,'0',timeout=240)
        roles=inspect()
        require(roles['System'][1]==sid,'lost System after growth')
        if separate:
            print('CONTROL: independent Data role on the same container. No volume group requested.')
            call('diskutil','apfs','addVolume',container,'APFS','Data','-role','D','-nomount')
        else:
            print('Adding Data to the existing System, with groupWith')
            call('diskutil','apfs','addVolume',container,'APFS','Data','-role','D',
                 '-groupWith',roles['System'][0],'-nomount')
        pair=inspect()
        require(pair['System'][1]==sid and pair['Data'][1]!=sid,'group identity')
        for name,flag in (('Preboot','B'),('Recovery','R'),('VM','V')):
            if name not in inspect():
                call('diskutil','apfs','addVolume',container,'APFS',name,'-role',flag,'-nomount')
        rows=inspect()
        require(set(rows)==ROLES and rows['System'][1]==sid and rows['Data'][1]==pair['Data'][1],
                'incomplete APFS role set')
        identities={k:v[1] for k,v in rows.items()}
        print('PASS five volumes with original System and a new Data')
        with mounted(work,rows['System'][0],True) as system:
            verify_system(system)
            with mounted(work,rows['Data'][0],False) as data:
                call('sudo','-n',sys.executable,'-B',Path(__file__).resolve(),'--populate',
                     core,system,data,timeout=280)
                print('PASS created fresh Data template; no accounts or setup-skip flags added')
    from paired_delta import pack_delta, restore, compare
    codec=helper['packed_ramdisk']
    print('Packing changes relative to the unchanged Apple image')
    delta=pack_delta(path,scratch,codec)
    recovered=work/'replay.raw'
    clone(path,recovered)
    restore(delta,recovered,TARGET,codec)
    compare(scratch,recovered,SOURCE_BYTES)
    print('PASS delta replayed against the pinned read-only base; explicitly stored zero pages kept')
    with attached(recovered,nx,helper,True) as (container,inspect):
        rows=inspect()
        require({k:v[1] for k,v in rows.items()}==identities,'volumes changed on reattach')
        groups=subprocess.check_output(['diskutil','apfs','listVolumeGroups',container],text=True,timeout=40)
        members=[bool(re.search(r'\b'+rows[k][0]+r'\b',groups)) for k in ('System','Data')]
        print('Volume group listing contains System/Data:',members)
        if not separate:
            require(all(members),'missing volume group')

        with mounted(work,rows['System'][0],True) as system:
            verify_system(system)
            with mounted(work,rows['Data'][0],True) as data:
                check_template(data)
                print('PASS original System identity and fresh Data survived read-only reattachment')
    if separate:
        print('CONTROL complete: block reconstruction only; this does not demonstrate pairing')
    print('PASS original image kept separate; this experiment does not boot a device')


def check_template(data):
    for rel in ('private/var/db','Library','Users'):
        require((data/rel).is_dir() and not (data/rel).is_symlink(),'missing Data directory '+rel)
    require(not (data/'private/var/db/.AppleSetupDone').exists(),'unexpected setup flag')


def populate(core,system,data):
    require(os.geteuid()==0 and os.path.ismount(system) and os.path.ismount(data)
            and system!=data and system.parent==data.parent
            and system.parent.name.startswith('os-data-lab-')
            and system.name.startswith('mount-') and data.name.startswith('mount-')
            and os.statvfs(system).f_flag & os.ST_RDONLY
            and not (os.statvfs(data).f_flag & os.ST_RDONLY)
            and not (data/'private').exists(),'mount safety check')
    sys.path.insert(0,str(core/'scripts'))
    seed=runpy.run_path(str(core/'scripts/make-macos-data-seed.py'))
    # The sheng builder compacts the clean template on an independent scratch disk,
    # then copies it across so deleted staging blocks never enter the final delta.
    with tempfile.TemporaryDirectory(prefix='os-data-prep-') as private:
        with seed['new_volume'](Path(private)/'stage.cdr','2g') as stage:
            seed['copy_template'](system/seed['TEMPLATE'],stage)
            seed['link_template_directories'](stage)
            seed['link_template_files'](stage)
            seed['remove_volume_logs'](stage)
            call('ditto',stage,data,timeout=140)
    check_template(data)


if __name__=='__main__':
    require(sys.platform=='darwin','macOS only')
    if sys.argv[1:2]==['--populate']:
        populate(*(Path(v).resolve() for v in sys.argv[2:]))
    else:
        require(os.environ.get('GITHUB_ACTIONS')=='true' and os.geteuid()!=0,'CI only')
        with tempfile.TemporaryDirectory(prefix='os-data-lab-') as tmp:
            require(sys.argv[2:] in ([],['--separate-control']),'unknown mode')
            main(Path(sys.argv[1]).resolve(),Path(tmp).resolve(),len(sys.argv)==3)
