"""Build-only sheng boot trial. All APFS edits are to a fresh isolated clone."""
from pathlib import Path
import hashlib, importlib.util, json, os, runpy, sys, tempfile, uuid, struct
from system_data_lab import (require, clone, read_nx, attached, mounted, query,
                             verify_system, SOURCE_BYTES, TEMPLATE_BYTES, TARGET, ROLES)

def layout_tool(community):
    path = community/'image/apfs-tools/scripts/apfs-add-volumes.py'
    spec=importlib.util.spec_from_file_location('layout91',path)
    t=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(t)
    return t

def writable(t, original):
    # Only space known to be free in the immutable System, the new allocation
    # region and the container's existing transaction rings may accept persistent changes.
    class Raw:
        def read(self, ids):
            result={}
            for i in ids:
                if not 0 <= i < SOURCE_BYTES//4096:
                    raise ValueError('out of range original page')
                original.seek(i*4096)
                b=original.read(4096)
                require(len(b)==4096,'short read')
                result[i]=b
            return result
    tx=t.Transaction(Raw())
    (_,_,_,sb),=tx.volumes()
    system=uuid.UUID(bytes=bytes(sb[t.APSB_UUID:t.APSB_UUID+16]))
    require(struct.unpack_from('<H',sb,t.APSB_ROLE)[0]==1 and system.int and
            not any(sb[t.APSB_GROUP:t.APSB_GROUP+16]),'not stock System')
    pages=SOURCE_BYTES//4096
    spans=[(0,1),(tx.desc_base,tx.desc_blocks),(tx.data_base,tx.data_blocks),
           (tx.ip_bm_base,struct.unpack_from('<I',tx.sm,t.SM_IP_BM_SIZE+4)[0]),(tx.ip_base,tx.ip_count)]
    frontier=0
    for i,bitmap in enumerate(tx.bitmaps):
        _,addr,count,free,_=tx.chunk(i)
        require(addr==frontier and count<=32768 and count>0,'chunk geometry')
        holes=list(t.zero_runs(bitmap,count))
        require(sum(n for _,n in holes)==free,'bad free map')
        spans.extend((addr+first,n) for first,n in holes)
        frontier+=count
    require(frontier==pages,'source capacity mismatch')
    output=[]
    for start,n in sorted(spans):
        require(0<=start<start+n<=pages,'unsafe writable extent')
        if output and start<=output[-1][1]:
            output[-1][1]=max(output[-1][1],start+n)
        else:
            output.append([start,start+n])
    require(output and sum(b-a for a,b in output)<pages//3,'unexpected map')
    bits=bytearray((pages+7)//8)
    for start,end in output:
        for page in range(start,end):
            bits[page//8]|=1<<(page%8)
    return system,bits

def make_header(path,packet,source,community,identity,expected_system):
    t=layout_tool(community)
    with source.open('rb') as f:
        system,ranges=writable(t,f)
    require(system==uuid.UUID(str(expected_system)) and uuid.UUID(str(identity)).int and
            system!=uuid.UUID(str(identity)), 'wrong identities')
    magic,ver,page,size,count=struct.unpack_from('<8sIIQQ',packet)
    require((magic,ver,page,size)==(b'DBRDISK1',1,4096,TARGET) and 0<count<=65536,
            'wrong packet header')
    require(32+16*count<len(packet)<=64*1024*1024,'packet too large')
    # Bind the exact new metadata and Data contents into this test kernel.
    # This is separate from verification of the unmodified signed UFS window.
    arr=','.join(str(b) for b in hashlib.sha256(packet).digest())
    writes=',\n'.join(','.join(map(str,ranges[i:i+64])) for i in range(0,len(ranges),64))
    content=f'''#pragma once
static constexpr uint64_t kPairBaseBytes={SOURCE_BYTES}ULL;
static constexpr uint64_t kPairTotalBytes={TARGET}ULL;
static constexpr uint64_t kPairSeedBytes={len(packet)}ULL;
static constexpr uint64_t kPairRunCount={count}ULL;
static const uint8_t kPairDigest[32]={{{arr}}};
static const char kPairData[]="{str(identity).upper()}";
static const char kPairSystem[]="{str(system).upper()}";
static const uint8_t kPairChanges[]={{
{writes}
}};
'''
    path.write_text(content,encoding='ascii')
    print('Pair91 bound fresh packet, regions',count,'bitmap bytes',len(ranges),flush=True)

def build(core,device,source,seed,identity,out,community):
    import community_lab
    from paired_delta import pack_delta
    from lab_growth import expand
    helper=runpy.run_path(str(core/'scripts/seed-data-grow.py'))
    codec=helper['packed_ramdisk']
    require(source.is_file() and source.stat().st_size==SOURCE_BYTES,'wrong system')
    new=out/'pair91.dbr'
    require(seed.resolve()==(out/'data.dbr').resolve() and not new.exists() and
            not new.is_symlink() and not seed.is_symlink(),'only fresh builds')
    with tempfile.TemporaryDirectory(dir=out,prefix='pair91-') as d:
        tmp=Path(d)
        nx=read_nx(source)
        with attached(source,nx,helper,True) as (_,inspect):
            dev,sid=inspect()['System']
            with mounted(tmp,dev,True) as v:
                verify_system(v)
        standalone=tmp/'standalone.raw'
        expand(codec,seed,standalone,TEMPLATE_BYTES)
        copy=tmp/'clone.raw'
        clone(source,copy)
        ids=community_lab.add_group(community,core,tmp,standalone,copy,sid)
        require(set(ids)==ROLES and ids['Data']==uuid.UUID(identity),'wrong Data selected')
        packet=pack_delta(source,copy,codec)
        size,extents=codec.regions(packet)
        require(size==TARGET and extents,'no extents')
        # Verify what ships, not just the community tool's source.
        recovered=tmp/'replay.raw'
        clone(source,recovered)
        with recovered.open('r+b') as f:
            for at,body in extents:
                f.seek(at)
                require(f.write(body)==len(body),'short replay write')
        with attached(recovered,nx,helper,True) as (ref,inspect):
            rows=inspect()
            require({k:v[1] for k,v in rows.items()}==ids,'unexpected replay identities')
            import subprocess
            groups=subprocess.check_output(['diskutil','apfs','listVolumeGroups',ref],text=True,timeout=40)
            require(str(ids['Data']) in groups.lower() and
                    all(rows[r][0] in groups for r in ('Data','System')),'native group failed')
            with mounted(tmp,rows['System'][0],True) as v:
                verify_system(v)
        make_header(device/'drivers/ShengUfs/PairBuild.h',packet,source,community,identity,sid)
        new.write_bytes(packet)
        (out/'paired.json').write_text(json.dumps(dict(roles=sorted(ids),base_bytes=SOURCE_BYTES,
            data_uuid=identity,system_uuid=str(sid).upper(),logical_bytes=TARGET,
            original_read_only=True,volatile=False,store_offset_bytes=24<<30,overlay_bytes=len(packet)),indent=2))
        print('PASS Pair91 real macOS remount before kernel build. Persistent paired UFS profile.',flush=True)
        return new

if __name__=='__main__':
    core,device,source,seed,identity,out,community=sys.argv[1:]
    sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'auth415'))
    build(Path(core),Path(device),Path(source),Path(seed),identity,Path(out),Path(community))
