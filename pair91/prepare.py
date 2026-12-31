"""Build-only sheng boot trial. All APFS edits are to a fresh isolated clone."""
from pathlib import Path
import hashlib, importlib.util, json, os, runpy, sys, tempfile, uuid, struct
from main_free_queue import include_deferred
from system_data_lab import (require, clone, read_nx, attached, mounted, query,
                             verify_system, SOURCE_BYTES, TEMPLATE_BYTES, TARGET, ROLES)

def layout_tool(community):
    path = community/'image/apfs-tools/scripts/apfs-add-volumes.py'
    spec=importlib.util.spec_from_file_location('layout91',path)
    t=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(t)
    return t

class Blocks:
    def __init__(self, f, limit):
        self.f, self.limit = f, limit

    def read(self, ids):
        result = {}
        for i in ids:
            require(0 <= i < self.limit // 4096, 'invalid image page')
            self.f.seek(i * 4096)
            page = self.f.read(4096)
            require(len(page) == 4096, 'short image read')
            result[i] = page
        return result


def reconcile(t, old, replay, bits, pages):
    # The paired transaction relocates these metadata objects. Only enable
    # a COW page if the replay no longer references it AND marks it free.
    (_, _, old_page, src), = old.volumes()
    roles = {struct.unpack_from('<H', sb, t.APSB_ROLE)[0]: (pg, sb)
             for _, _, pg, sb in replay.volumes()}
    require(len(replay.volumes()) == 5 and set(roles) == {1, 4, 8, 16, 64}, 'wrong replay roles')
    def field(sb, offset):
        return bytes(sb[offset:offset + 16])
    group = field(roles[1][1], t.APSB_GROUP)
    require(field(src, t.APSB_UUID) == field(roles[1][1], t.APSB_UUID)
            and any(group) and group == field(roles[64][1], t.APSB_GROUP), 'wrong paired System')
    live = {pg for pg, _ in roles.values()} | {replay.omap_block, replay.leaf.block}
    retired = {old_page, old.omap_block, old.leaf.block} - live
    frontier, reclaimed = 0, []
    for i, bitmap in enumerate(replay.bitmaps):
        _, addr, count, free, _ = replay.chunk(i)
        require(addr == frontier and addr % 8 == 0 and 0 < count <= 32768, 'invalid replay chunk')
        frontier += count
        empty = (~int.from_bytes(bitmap, 'little')) & ((1 << count) - 1)
        require(bin(empty).count('1') == free, 'invalid replay allocation count')
        if addr >= pages:
            continue
        end = min(frontier, pages)
        allowed = int.from_bytes(bits[addr // 8:(end + 7) // 8], 'little')
        extra = empty & ((1 << (end - addr)) - 1) & ~allowed
        while extra:
            pg = addr + (extra & -extra).bit_length() - 1
            require(pg in retired, 'unexpected free page in protected System')
            reclaimed.append(pg)
            extra &= extra - 1
    require(frontier == TARGET // 4096, 'replay capacity mismatch')
    for pg in reclaimed:
        bits[pg // 8] |= 1 << (pg % 8)
    print('Pair91 retired metadata available through COW:', len(reclaimed), flush=True)


def writable(t, original, final):
    tx=t.Transaction(Blocks(original, SOURCE_BYTES))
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
    replay = t.Transaction(final)
    reconcile(t, tx, replay, bits, pages)
    include_deferred(t, tx, replay, bits, pages)
    return system,bits

def make_header(path,packet,source,community,identity,expected_system,recovered):
    t=layout_tool(community)
    with source.open('rb') as f, recovered.open('rb') as paired:
        system,ranges=writable(t,f,Blocks(paired,TARGET))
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
        make_header(device/'drivers/ShengUfs/PairBuild.h',packet,source,community,identity,sid,recovered)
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
