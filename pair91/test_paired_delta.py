import sys,random,tempfile
from pathlib import Path
from paired_delta import PAGE, compare, pack_delta, restore

def compare_bad(func,*args):
    try:
        func(*args)
    except ValueError:
        return
    raise RuntimeError('bad restore accepted')

def test(codec):
    with tempfile.TemporaryDirectory() as t:
        path=Path(t)
        origin=path/'OS'
        clone=path/'changed'
        restored=path/'replayed'
        rand=random.Random(391)
        initial=rand.randbytes(277*PAGE)
        origin.write_bytes(initial)
        raw=initial.ljust(PAGE*800,b'\0')
        final=bytearray(raw)
        for i in (0,1,14,258,275,276,277,281,798,799):
            final[i*PAGE:(i+1)*PAGE]=rand.randbytes(PAGE)
        final[3*PAGE:5*PAGE]=bytes(2*PAGE)
        clone.write_bytes(final)
        blob=pack_delta(origin,clone,codec)
        restored.write_bytes(raw)
        compare_bad(restore,blob[:-1],restored,len(raw),codec)
        compare_bad(restore,blob,restored,len(raw)-1,codec)
        restore(blob,restored,len(raw),codec)
        compare(clone,restored,len(initial))
        if restored.read_bytes()!=final or origin.read_bytes()!=initial:
            raise RuntimeError('failed restoration')
        with restored.open('r+b') as fp:
            fp.seek(3*PAGE)
            fp.write(b'z')
        compare_bad(compare,clone,restored,len(initial))
        print('PASS explicit zeros, unchanged gaps, both sides of original EOF and damaged replay rejection')

if __name__=='__main__':
    sys.path.insert(0,str(Path(sys.argv[1])/'drivers/DarwinBoot/Test'))
    import packed_ramdisk
    test(packed_ramdisk)
