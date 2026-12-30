"""Pair a new Data seed with a clone, using the pinned community writer."""
import io, importlib.util, contextlib, uuid, struct, sys
from system_data_lab import require, call, TARGET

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
