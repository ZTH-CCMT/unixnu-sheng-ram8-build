"""Single-boot sheng trial only. Pair routing must be ready before the first IOMedia."""
from pathlib import Path
import argparse, shutil
import firmlinks
HERE=Path(__file__).resolve().parent

def once(s,a,b):
    if s.count(a)!=1:
        raise ValueError('unexpected source for '+a[:65]+' hits='+str(s.count(a)))
    return s.replace(a,b)

import re
VOLUME='profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-owner-volume-group.patch'
def native_view(s):
    begin=s.index('+++ b/iokit/Kernel/IOUserClient.cpp\n')
    end=s.index('\ndiff --git ',begin)
    part=s[begin:end]
    header='+native_rosv_volgroup_excluded_proc(void)\n+{\n'
    first=part.index(header)+len(header)
    last=part.index('\n+}',first)
    old=part[first:last]
    if 'strcmp(name, "diskutil")' not in old or 'strcmp(name, "authd")' not in old or part.count('native_rosv_volgroup_excluded_proc()')!=6:
        raise ValueError('unknown alias patch')
    new='+\t// Pair91 already has a real volume group. Never synthesize another view.\n+\treturn true;'
    diff=new.count('\n')-old.count('\n')
    pos=part.rindex('\n@@ -',0,first)
    part=part[:first]+new+part[last:]
    def fix(m):
        shift=diff if m.start()>pos else 0
        extra=diff if m.start()==pos else 0
        return m[1]+str(int(m[2])+shift)+','+str(int(m[3])+extra)+' @@'
    part=re.sub(r'(\n@@ -\d+,\d+ \+)(\d+),(\d+) @@',fix,part)
    return s[:begin]+part+s[end:]

def ufs(s):
    # Keep the transport checks and the relative store APIs. Only this
    # dedicated profile selects a different, bounded window.
    loc=s.index('// ---- Persistent Data store window')
    a=s.index('namespace {',loc)
    s=s[:loc]+'#include "PairWindow.h"\n// Dedicated unixnu store. PairWindow.h defines the separate legacy reservation.\n'+s[a:]
    i=s.index('  if (!storeMode ()) reason = "off";')
    j=s.index('  if (why) *why = reason;',i)
    s=s[:i]+'''  uint64_t first = 0;
  if (storeMode () != 2) reason = "pair requires data-persist=2";
  else if (!gStoreGeometry.valid || !gHost.ready || gStoreRegionBlocks) reason = "no exclusive window";
  else if (!pair102::window(gStoreGeometry.first,gStoreGeometry.last,gStoreGeometry.imageBytes,
                            reserveBlocks(),blocks,first)) reason = "incompatible unixnu layout";
  else if (!hostStoreOpen(first,blocks)) reason = "host window refused";
  else {
    gStoreRegionFirst=first;
    gStoreRegionBlocks=blocks;
    if (firstLba) *firstLba=first;
    ok=1;
  }
'''+s[j:]
    s=once(s,'const_cast<char *> ("UFS LUN 0 userdata window, read-only")',
           'const_cast<char *>(pair.active ? "unixnu persistent paired volume" : "unixnu read-only system")')
    s=once(s,'class NativeUfsBlock : public IOBlockStorageDevice {',
           '#include "Session.h"\nclass NativeUfsBlock : public IOBlockStorageDevice {\n'
           '  PairSession pair;\n'
           '  uint64_t visibleBytes () const { return pair.active ? kPairTotalBytes : bytes; }')
    s=once(s,'  const char *windowLabel () const { return label; }',
           '  bool pairedOnline () const { return online && pair.active; }\n'
           '  const char *windowLabel () const { return label; }')
    s=once(s,'*value = bytes / 512 - 1;', '*value = visibleBytes () / 512 - 1;')
    s=once(s,'reportWriteProtection (bool *value) override { *value = true;',
           'reportWriteProtection (bool *value) override { *value = !pair.active;')
    s=once(s,'doSynchronizeCache () override { return online ? kIOReturnSuccess : kIOReturnNotReady; }',
           '''doSynchronizeCache () override {
    if (!online) return kIOReturnNotReady;
    if (pair.active && !pair.flush()) return kIOReturnIOError;
    return kIOReturnSuccess;
  }''')
    s=once(s,'  return configureVerification ();','''  if (!configureVerification ()) return false;
  if (strcmp (name,"OS")) return true;
  char sid[37]={};
  return signedVolumeUuid(sid) && pair.prepare(bytes,sid);''')
    s=once(s,'  return true;\n#endif\n}\n\n// Data objects of the root image',
           '  return false;\n#endif\n}\n\n// Data objects of the root image')
    s=once(s,'block >= bytes / 512 ||\n      count > bytes / 512 - block',
           'block >= visibleBytes () / 512 ||\n      count > visibleBytes () / 512 - block')
    s=once(s,'''  if (buffer->getDirection () != kIODirectionIn) {
    return kIOReturnNotWritable;
  }''','''  const bool writing=buffer->getDirection()==kIODirectionOut;
  if (buffer->getDirection () != kIODirectionIn && !(pair.active && writing))
    return kIOReturnNotWritable;''')
    s=once(s,'    uint64_t copy (uint64_t offset, const void *data, uint64_t length) {',
           '''    uint64_t read (uint64_t offset, void *data, uint64_t length) {
      return buffer->readBytes(offset,data,length);
    }
    uint64_t copy (uint64_t offset, const void *data, uint64_t length) {''')
    s=once(s,'UfsWindowResult outcome = ufsReadWindow (operations, absolute, bytes, block, count, bounce);',
           '''UfsWindowResult outcome = pair.active
      ? pair.io(operations,absolute,writing,block,count,bounce)
      : ufsReadWindow (operations, absolute, bytes, block, count, bounce);''')
    s=once(s,'void NativeUfsBlock::free ()\n{','void NativeUfsBlock::free ()\n{\n  pair.release();')
    s=once(s,'bool NativeUfsBlock::start (IOService *provider)', '''extern "C" int sheng_pair91_seed(IOService *,const char *,uint64_t *,uint64_t *,uint8_t *);
extern "C" int sheng_pair91_seed(IOService *provider,const char *uuid,uint64_t *base,uint64_t *size,uint8_t *digest)
{
  NativeUfsBlock *disk=OSDynamicCast(NativeUfsBlock,provider);
  if (!disk || !disk->pairedOnline() || !uuid || strcmp(uuid,kPairData)) return 0;
  *base=0;
  *size=kPairTotalBytes;
  memcpy(digest,kPairDigest,32);
  IOLog("Pair91 matched fresh Data under the paired OS provider\\n");
  return 1;
}

bool NativeUfsBlock::start (IOService *provider)''')
    return s

def ram(s):
    s=once(s,'static int selectVolumeSeed(','''extern "C" int sheng_pair91_seed(IOService *,const char *,uint64_t *,uint64_t *,uint8_t *);
static int selectVolumeSeed(''')
    return once(s,'''      NativeRamBlock *ram = OSDynamicCast(NativeRamBlock, provider);
      if (!ram) continue;
      ram->attachStore();
      if (!ram->seedInfo(&base,&bytes,hash)) continue;''',
       '''      if (!sheng_pair91_seed(provider,uuid,&base,&bytes,hash)) continue;''')

def storage(s):
    start=s.index('// The Data seed the loader placed in /chosen/memory-map')
    end=s.index('extern "C" void native_source_storage_start(void)',start)
    if s[start:end].count('allocClassWithName("NativeRamBlock")')!=1:
        raise ValueError('unexpected Data publisher')
    return once(s[:start]+s[end:],'    start_data_disk(provider);',
                '    // Pair91 publishes Data with OS. Never publish a second seed disk.')

def runtime(s):
    return once(s,'    identity = bind_seed(ctx, seed, kernel_build)\n',
                '''    identity = bind_seed(ctx, seed, kernel_build)
    if not init or not kernel_build or spec.get('build')!='26C5035r':
        raise Error('Pair91 only supports fresh sheng macOS test builds')
    workspace = Path(os.environ['GITHUB_WORKSPACE'])
    subprocess.run([sys.executable, '-B', workspace/'auth-workflow/pair91/prepare.py',
        ctx.tree,ctx.device,Ipsw(ctx).disk_image('OS'),seed,identity,out,workspace/'community'],check=True)
    seed = out/'pair91.dbr'
''')

def apply(core,dev,local=False):
    u=dev/'drivers/ShengUfs'
    r=core/'drivers/RamBlock'
    if 'static const char wanted[] = "unixnu";' not in (u/'RootLayout.h').read_text():
        raise RuntimeError('wrong board target')
    files=[(u/'NativeUfs.cpp',ufs),(r/'NativeRamBlock.cpp',ram),
           (dev/'package/SourceStorage.cpp',storage),(core/VOLUME,native_view),
           (core/firmlinks.OWNER,firmlinks.adapt),(core/firmlinks.RO,firmlinks.pass_mount)]
    if not local:
        files.append((core/'scripts/unixnu/runtime.py',runtime))
    edits=[(path,edit(path.read_text())) for path,edit in files]
    for path,s in edits:
        if path.suffix=='.py':compile(s,str(path),'exec')
    for path,s in edits:
        path.write_text(s,encoding='utf8',newline='\n')
    for path in [r/'SparseDisk.h',HERE/'Session.h',HERE/'PairedSeed.h',HERE/'PairPolicy.h',
                 r/'PersistOverlay.h',HERE/'PairWindow.h',HERE/'PairPersistent.h']:
        shutil.copyfile(path,u/path.name)
    print('Installed sheng paired provider, single publication, bounded persistent Data on unixnu.')

if __name__=='__main__':
    arg=argparse.ArgumentParser()
    arg.add_argument('core',type=Path)
    arg.add_argument('device',type=Path)
    arg.add_argument('--local',action='store_true')
    ns=arg.parse_args()
    apply(ns.core,ns.device,ns.local)
