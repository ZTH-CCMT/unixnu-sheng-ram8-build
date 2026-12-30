"""Extract the two legacy fallback sites for a side-by-side host test. No checkout is edited."""
from pathlib import Path
import difflib
base=Path(__file__).resolve().parent
s=(base/'upstream/DirectDisk.h').read_text(encoding='utf8')
out=base/'candidate'
out.mkdir(exist_ok=True)
def edit(before,after):
    global s
    if s.count(before)!=1: raise ValueError(before)
    s=s.replace(before,after)
orig=s
edit('struct DirectRun {', '''// Legacy sparse images retain zero-fill semantics. Paired disks have a fallible base.
template<class Seed>
inline const uint8_t *directOriginal(const Seed &s, uint64_t index, uint8_t *, const uint8_t *zero) {
  const uint8_t *p = s.find(index);
  return p ? p : zero;
}
template<class Seed,class Overlay>
inline const uint8_t *directOriginalRead(const Seed &s,const Overlay &,uint64_t index,uint64_t,
    uint8_t *stage,uint32_t,const uint8_t *zero,uint32_t &pages) {
  pages=1;
  return directOriginal(s,index,stage,zero);
}

struct DirectRun {''')
edit('''      uint64_t n = 4096 - skip;
      if (n > length - done) n = length - done;
      const uint8_t *page = seed.find(index);
      uint64_t got = buf.copy(done, (page ? page : zero) + skip, n);''','''      uint32_t pages=0;
      const uint8_t *page = directOriginalRead(seed,ov,index,lastIndex,stage,stagePages,zero,pages);
      if (!page) { *storeError = true; break; }
      uint64_t n = (uint64_t)pages * 4096 - skip;
      if (n > length - done) n = length - done;
      uint64_t got = buf.copy(done, page + skip, n);''')
edit('''      const uint8_t *page = seed.find(index);
      memcpy(stage, page ? page : zero, 4096);''','''      const uint8_t *page = directOriginal(seed,index,stage,zero);
      if (!page) { *storeError = true; break; }
      if (stage != page) memcpy(stage, page, 4096);''')
(out/'DirectDisk.h').write_text(s,encoding='utf8',newline='\n')
(base/'direct-fallback-lab.patch').write_text(''.join(difflib.unified_diff(orig.splitlines(True),s.splitlines(True),fromfile='a/DirectDisk.h',tofile='b/DirectDisk.h')),encoding='utf8',newline='\n')
