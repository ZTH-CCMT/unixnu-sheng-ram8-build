"""Standalone reconstruction test. A delta is not a boot image. All scratch files stay on the builder."""
import errno
import os
import struct

PAGE=4096
STRIDE=1<<20


def get(f,start,n):
    f.seek(start)
    b=f.read(n)
    if len(b)!=n:
        raise IOError('short image read')
    return b


def bases(handle,base_size,total):
    # Include even holes in the old OS region: a page may have become all zero.
    yield from range(0,base_size,STRIDE)
    at=last=((base_size+STRIDE-1)//STRIDE)*STRIDE
    if at>=total:
        return
    if not hasattr(os,'SEEK_DATA') or not hasattr(os,'SEEK_HOLE'):
        yield from range(at,total,STRIDE)
        return
    while at<total:
        try:
            pos=os.lseek(handle.fileno(),at,os.SEEK_DATA)
        except OSError as e:
            if e.errno==errno.ENXIO:
                return
            if e.errno in (errno.ENOTSUP,errno.EINVAL):
                yield from range(last,total,STRIDE)
                return
            raise
        end=min(os.lseek(handle.fileno(),pos,os.SEEK_HOLE),total)
        if not at<=pos<end:
            raise IOError('invalid sparse range')
        for offset in range(max(last,pos//STRIDE*STRIDE),end,STRIDE):
            yield offset
            last=offset+STRIDE
        at=end


def pack_delta(src,clone,codec):
    old=src.stat().st_size
    total=clone.stat().st_size
    if not (0<old<=total<=codec.MAX_LOGICAL and old%PAGE==total%PAGE==0):
        raise ValueError('invalid sizes')
    body=bytearray()
    pairs=[]
    zero=bytes(STRIDE)
    old_pages=cleared=0
    with src.open('rb') as a,clone.open('rb',buffering=0) as b:
        for off in bases(b,old,total):
            n=min(STRIDE,total-off)
            x=get(a,off,min(n,old-off)).ljust(n,b'\0') if off<old else zero[:n]
            y=get(b,off,n)
            if x==y:
                continue
            for i in range(0,n,PAGE):
                part=y[i:i+PAGE]
                if part==x[i:i+PAGE]:
                    continue
                if off+i<old:
                    old_pages+=1
                    cleared+=part==zero[:PAGE]
                if pairs and pairs[-1][0]+pairs[-1][1]==off+i:
                    pairs[-1][1]+=PAGE
                else:
                    pairs.append([off+i,PAGE])
                if 32+16*len(pairs)+len(body)+PAGE>codec.MAX_INPUT or len(pairs)>65536:
                    raise ValueError('exceeds existing DBR limit')
                body.extend(part)
    print(f'Delta bytes={len(body)} runs={len(pairs)} OS-range changes={old_pages} explicit zero={cleared}')
    return (struct.pack('<8sIIQQ',b'DBRDISK1',1,PAGE,total,len(pairs))
            +b''.join(struct.pack('<QQ',*v) for v in pairs)+body)


def restore(blob,clone,expected_size,codec):
    # The caller must first create a verified clone, extended with holes to the target size.
    logical,extents=codec.regions(blob)
    if logical!=expected_size or clone.stat().st_size!=logical or clone.is_symlink():
        raise ValueError('wrong restore target')
    with clone.open('r+b') as f:
        for start,data in extents:
            f.seek(start)
            if f.write(data)!=len(data):
                raise IOError('short write')


def compare(a,b,old):
    size=a.stat().st_size
    if b.stat().st_size!=size:
        raise ValueError('size mismatch')
    with a.open('rb',buffering=0) as left,b.open('rb',buffering=0) as right:
        offsets=set(bases(left,old,size))|set(bases(right,old,size))
        for off in sorted(offsets):
            n=min(STRIDE,size-off)
            if get(left,off,n)!=get(right,off,n):
                raise ValueError(f'contents differ at chunk {off}')
    print(f'PASS replay compared original region and all allocated tail ranges ({len(offsets)} chunks)')
