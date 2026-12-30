"""Establish which role order diskutil accepts. Each case uses a new empty CI disk."""
import os,sys,subprocess,plistlib,tempfile,runpy,uuid,re
from pathlib import Path
from system_data_lab import read_nx,call,query

def case(root, helpers, tag, first, second, *, sudo=False, rotate=False):
    raw=root/(tag+'.cdr')
    call('hdiutil','create','-size','4g','-layout','NONE','-fs','APFS','-volname',
         'ProbeA','-type','UDTO',raw)
    nx=read_nx(raw)
    media=query('hdiutil','attach','-imagekey','diskimage-class=CRawDiskImage',
                '-nomount','-nobrowse','-plist',str(raw))
    store,ref=helpers['attached_devices'](media)
    try:
        ctr=helpers['wait_for_container'](store,str(nx),reference=ref)
        def rows():
            e,=query('diskutil','apfs','list','-plist',ctr)['Containers']
            if not (e['ContainerReference']==ctr and uuid.UUID(e['APFSContainerUUID'])==nx
                    and [s['DeviceIdentifier'] for s in e['PhysicalStores']]==[store]
                    and all(re.fullmatch(ctr+r's\d+',v['DeviceIdentifier']) and not v.get('MountPoint')
                            and v['Name'] in ('ProbeA','ProbeB') for v in e['Volumes'])):
                raise ValueError('unexpected target')
            return {v['Name']:v for v in e['Volumes']}
        def op(*args, privileged=False):
            rows()
            cmd=(['sudo','-n'] if privileged else [])+['diskutil','apfs',*args]
            p=subprocess.run(cmd,capture_output=True,text=True,timeout=55)
            if p.returncode:
                lines=(p.stdout+p.stderr).splitlines()
                print('REJECT',tag,*args,lines[-1] if lines else p.returncode)
                return False
            return True
        def role(name,mode):
            return op('changeVolumeRole',rows()[name]['DeviceIdentifier'],mode)
        a=rows()['ProbeA']
        initial=a['APFSVolumeUUID']
        if first and not role('ProbeA',first):
            return False
        args=['addVolume',ctr,'APFS','ProbeB']
        if second:
            args+=['-role',second]
        if not op(*args,'-groupWith',a['DeviceIdentifier'],'-nomount',privileged=sudo):
            return False
        if not first and not role('ProbeA','S'):
            return False
        if not second and not role('ProbeB','D'):
            return False
        if rotate:
            for name,flags in rotate:
                if not role(name,flags):
                    return False
        out=rows()
        group=subprocess.check_output(['diskutil','apfs','listVolumeGroups',ctr],text=True,timeout=35)
        roles=[out[n]['Roles'] for n in ('ProbeA','ProbeB')]
        expected=[['System'],['Data']] if first!='D' or rotate else [['Data'],['System']]
        passed=(roles==expected and out['ProbeA']['APFSVolumeUUID']==initial and
                all(v['DeviceIdentifier'] in group for v in out.values()))
        print('PASS' if passed else 'FAIL',tag,'roles',roles,'group membership verified',passed)
        return passed
    finally:
        call('hdiutil','detach',store)

def run(core):
    if sys.platform!='darwin' or os.environ.get('GITHUB_ACTIONS')!='true':
        raise RuntimeError('CI only')
    helpers=runpy.run_path(str(core/'scripts/seed-data-grow.py'))
    with tempfile.TemporaryDirectory(prefix='blank-groups-') as name:
        root=Path(name)
        results={}
        def run_case(tag,*args,**opts):
            results[tag]=case(root,helpers,tag,*args,**opts)
        run_case('data-first','D','S')
        run_case('system-first','S','D')
        run_case('system-first-admin','S','D',sudo=True)
        run_case('unassigned-first','','D')
        run_case('unassigned-second','S','')
        run_case('swap-empty-pair','D','S',rotate=[
            ('ProbeB','clear'),('ProbeA','clear'),('ProbeA','S'),('ProbeB','D')])
        run_case('change-empty-pair','D','S',rotate=[
            ('ProbeB','sD'),('ProbeA','dS')])
        print('RESULT',results)
        if not results['data-first']:
            raise ValueError('baseline failed')
if __name__=='__main__':
    run(Path(sys.argv[1]).resolve())
