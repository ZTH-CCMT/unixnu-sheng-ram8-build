from pathlib import Path
import sys,json,uuid
w=Path(sys.argv[1]).resolve()
def need(ok,reason):
    if not ok: raise ValueError(reason)
xnu=(w/'tree/.cache/xnu-work/iokit/Kernel/IOUserClient.cpp').read_text()
func=xnu.split('native_rosv_volgroup_excluded_proc(void)\n{',1)[1].split('\n}',1)[0]
need('Pair91 already has a real volume group' in func and 'return true;' in func and 'strcmp' not in func,'synthetic alias still active')
pair=json.loads((w/'runtime/paired.json').read_text())
inputs=json.loads((w/'runtime/inputs.json').read_text())
target=(w/'runtime/pair91.dbr').resolve()
need(Path(inputs['inputs']['data_ramdisk']['path']).resolve()==target,'wrong RAM disk')
need(inputs['data_volume_uuid'].upper()==pair['data_uuid'].upper(),'wrong Data identity')
need(pair['logical_bytes']==80<<30 and pair['store_offset_bytes']==24<<30 and
     pair['volatile'] is False and pair['original_read_only'] and pair['overlay_bytes']==target.stat().st_size,'bad backing policy')
need(uuid.UUID(pair['data_uuid'])!=uuid.UUID(pair['system_uuid']),'volume collision')
image=(w/'payload/payload.img')
import subprocess,tempfile
with tempfile.TemporaryDirectory() as td:
    payload=Path(td)/'actual.dbr'
    subprocess.run(['mcopy','-i',str(image),'::/EFI/UniXNU/Payloads/scratch-data.img',str(payload)],check=True)
    need(payload.read_bytes()==target.read_bytes(),'kernel and payload do not match')
kernel=(w/'kernel/kernel.macho').read_bytes()
for marker in [b'Pair102 ready:', b'Pair102 attach failed:', b'Pair102 request failed:', b'Pair91 matched fresh Data',
               b'Pair91 link path=', b'Pair91 links existing=']:
    need(marker in kernel,'storage code missing from kernel')
print('PASS paired boot payload, matching Data, exclusive runtime disk and native volume view')
