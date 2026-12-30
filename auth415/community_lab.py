"""Disposable APFS integration build. No partition, host account, keys or device images exported."""
import io, importlib.util, os, sys, subprocess, runpy, tempfile, contextlib, uuid, tomllib, struct
from pathlib import Path
from system_data_lab import (verify_system,check_template,require,call,attached,mounted,clone,read_nx,
                             SOURCE_BYTES,TARGET,BUILD,PROFILE,ROLES)
from paired_delta import pack_delta,restore,compare
from lab_growth import expand

def add_group(root,core,work,data_image,scratch,sid):
    sys.path.insert(0,str(core/'drivers/DarwinBoot/Test'))
    spec=importlib.util.spec_from_file_location('layout',root/'image/apfs-tools/scripts/apfs-add-volumes.py')
    t=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(t)
    # Feed newly created, detached Apple file systems rather than invoking Linux mkapfs.
    data={}
    files=[]
    def source(path):
        obj=t.Image(path)
        files.append(obj)
        return obj
    try:
        for name,flag in [('Data','D'),('Preboot','B'),('VM','V'),('Recovery','R')]:
            if flag=='D':
                src=data_image
            else:
                src=work/(name+'.cdr')
                call('hdiutil','create','-size','512m','-layout','NONE','-fs','APFS',
                     '-volname',name,'-type','UDTO',src)
            srcobj=source(src)
            b=t.Blocks(srcobj)
            (_,_,sector,sb),=t.Transaction(b).volumes()
            which=str(uuid.UUID(bytes=bytes(sb[t.APSB_UUID:t.APSB_UUID+16])))
            require(not any(sb[t.APSB_GROUP:t.APSB_GROUP+16]),'unexpected fixture group')
            data[name]=(t.ROLES[flag],which,t.Volume(b,sector,sb,files=True))
        def prepared(_,name,sensitive,uid):
            require(not sensitive and data[name][1]==uid,'volume mismatch')
            return data[name][2]
        t.empty_volume=prepared
        view=source(scratch)
        (idx,oid,_,sb),=t.Container(view).volumes()
        require(uuid.UUID(bytes=bytes(sb[t.APSB_UUID:t.APSB_UUID+16]))==sid and
                struct.unpack_from('<H',sb,t.APSB_ROLE)[0]==1 and not any(sb[t.APSB_GROUP:t.APSB_GROUP+16]),
                'unexpected System')
        # Create the new checkpoint only on the detached private clone.
        with contextlib.redirect_stdout(io.StringIO()):
            t.add_volumes(view,[(name,role,False,uid) for name,(role,uid,v) in data.items()],
                          grow_to=TARGET,group_with=idx)
        view.map.flush()
        result=t.Container(view).volumes()
        require(len(result)==5,'missing volume')
        group=uuid.UUID(data['Data'][1])
        require(group.int,'empty group')
        for index,volume_oid,_,v in result:
            role=struct.unpack_from('<H',v,t.APSB_ROLE)[0]
            if role in (1,64):
                require(uuid.UUID(bytes=bytes(v[t.APSB_GROUP:t.APSB_GROUP+16]))==group,'wrong group')
            if role==1:
                require(index==idx and volume_oid==oid,'changed System OID')
        print('PASS original OS and independently created Data share a group on the detached copy')
        return dict(System=sid,**{n:uuid.UUID(d[1]) for n,d in data.items()})
    finally:
        for f in files:
            f.map.close()
            f.handle.close()

def run(core,community,work):
    sys.path.insert(0,str(core/'scripts'))
    from unixnu.ipsw import Ipsw
    from types import SimpleNamespace
    board=tomllib.loads((core/PROFILE).read_text())
    require(board['ipsw']['build']==BUILD and board['ipsw']['url'].startswith('https://updates.cdn-apple.com/'),'profile')
    helper=runpy.run_path(str(core/'scripts/seed-data-grow.py'))
    codec=helper['packed_ramdisk']
    ipsw=Ipsw(SimpleNamespace(board=board,out_root=work),board['ipsw']['url'])
    path=ipsw.disk_image('OS').resolve()
    require(path.is_relative_to(work) and path.stat().st_size==SOURCE_BYTES,'wrong input')
    nx=read_nx(path)
    rdir=Path(__file__).resolve().parents[1]/'pair'
    call(rdir/'trial',path)
    seed=work/'fresh.dbr'
    with attached(path,nx,helper,True) as (_,inspect):
        (dev,sid)=inspect()['System']
        with mounted(work,dev,True) as system:
            verify_system(system)
            call('sudo','-n',sys.executable,'-B',core/'scripts/make-macos-data-seed.py',
                 system,seed,'--gib','4',timeout=480)
    raw=work/'standalone.raw'
    expand(codec,seed,raw,4<<30)
    scratch=work/'clone.raw'
    clone(path,scratch)
    identities=add_group(community,core,work,raw,scratch,sid)
    require(set(identities)==ROLES,'missing roles')
    delta=pack_delta(path,scratch,codec)
    packet=work/'change.bin'
    packet.write_bytes(delta)
    call(rdir/'paired-reader',path,packet,scratch,timeout=300)
    recovered=work/'replayed.raw'
    clone(path,recovered)
    restore(delta,recovered,TARGET,codec)
    compare(scratch,recovered,SOURCE_BYTES)
    # Reopen with Apple's own driver. Test a nonprivileged file in /Users/Shared.
    nonce=uuid.uuid4().bytes
    for readonly in (False,True):
        with attached(recovered,nx,helper,readonly) as (ref,inspect):
            rows=inspect()
            require({k:v[1] for k,v in rows.items()}==identities,'unexpected volume UUID')
            groups=subprocess.check_output(['diskutil','apfs','listVolumeGroups',ref],text=True,timeout=40)
            require(str(identities['Data']) in groups.lower() and
                    all(rows[name][0] in groups for name in ('System','Data')),'native grouping failed')
            print('PASS diskutil recognizes original System and fresh Data group. Readonly:',readonly)
            with mounted(work,rows['System'][0],True) as system:
                verify_system(system)
            with mounted(work,rows['Data'][0],readonly) as data:
                check_template(data)
                shared=data/'Users/Shared'
                require(shared.is_dir() and not shared.is_symlink() and shared.resolve().is_relative_to(data.resolve()),
                        'no local shared directory')
                sample=shared/'unixnu-pair-ci.dat'
                if not readonly:
                    with sample.open('xb') as f:
                        f.write(nonce)
                        f.flush()
                        os.fsync(f.fileno())
                else:
                    require(sample.read_bytes()==nonce,'write not persisted')
    print('PASS Data write, detach, native readonly reattachment, System files and marker')
    print('Scope: compiled disk path and native scratch mounts only. No device or account test.')

if __name__=='__main__':
    require(sys.platform=='darwin' and os.environ.get('GITHUB_ACTIONS')=='true' and os.geteuid()!=0,'CI only')
    with tempfile.TemporaryDirectory(prefix='os-data-lab-') as tmp:
        run(Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve(),Path(tmp).resolve())
