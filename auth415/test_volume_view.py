"""Run both the old and the new IOUserClient query code, plus APFS seed failure cases."""
import copy
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest
import uuid
from unittest.mock import patch

import apfs_data as data
import volume_view as view

HERE = Path(__file__).resolve().parent
CORE = Path(sys.argv.pop(1)).resolve()
CHECKS = r"""
int main(){
    const char *names[] = {"opendirectoryd","authd","sysadminctl","apfsd","diskutil","storagekitd",
                           "diskarbitrationd","APFSUserAgent","Disk Utility","kernel",nullptr,
                           "Finder","authd-helper","opendirectoryd2",""};
    const char *keys[] = {"RoleValue", "Role", "VolGroupUUID", "VolGroupMntFromName"};
    for (unsigned i = 0; i < sizeof(names)/sizeof(names[0]); ++i) {
        current_name = names[i];
        const bool raw = i<=10 && (i>=3 || FIXED);
        CHECK(native_rosv_volgroup_excluded_proc() == raw);
        for(bool paired : {true,false}) for (bool real : {true,false}) {
            havePair=paired; dataVolume.group=real; systemVolume.group=real;
            for (auto *volume : {&systemVolume, &dataVolume, &other}) {
                const bool overlay = paired && !real && !raw && volume!=&other;
                CHECK(native_rosv_needs_properties(volume) == overlay);
                for(auto key:keys) {
                    OSObject* value=native_rosv_copy_property(volume,key);
                    CHECK((value!=nullptr)==overlay);
                    if (overlay && !strcmp(key,"VolGroupUUID")) CHECK(value==&dataId);
                    if (overlay && !strcmp(key,"RoleValue")) {
                        auto n=dynamic_cast<OSNumber*>(value);
                        CHECK(n && n->v==(volume==&dataVolume?64u:1u));
                    }
                }
                CHECK(!native_rosv_copy_property(volume,"UUID"));
                CHECK(!native_rosv_copy_property(volume,"Other"));
            }
        }
    }
    puts(FIXED?"PASS native account and storage view, UI unchanged":"PASS reproduced divergent account and storage views");
}
"""


def code(text):
    patch_part = text.split('+++ b/iokit/Kernel/IOUserClient.cpp\n')[1].split('\ndiff --git')[0]
    source = '\n'.join(line[1:] for line in patch_part.splitlines() if line.startswith('+'))
    start = source.index('static bool\nnative_rosv_volgroup_excluded_proc(void)\n{')
    end = source.index('static bool\nnative_rosv_is_empty_whole_io_media', start)
    a = source.index('static bool\nnative_rosv_real_volgroup_uuid(')
    b = source.index('static void\nnative_rosv_override_properties(', a)
    return '#include <initializer_list>\n' + (HERE/'volume_mock.inc').read_text() + source[start:end] + source[a:b] + CHECKS


NX = str(uuid.UUID(int=15))
VOL = str(uuid.UUID(int=19))


def inventory(role=False):
    return dict(Containers=[dict(APFSContainerUUID=NX, ContainerReference='disk6',
        PhysicalStores=[dict(DeviceIdentifier='disk5')],
        Volumes=[dict(DeviceIdentifier='disk6s1', Name='Data', APFSVolumeUUID=VOL,
                      Roles=['Data'] if role else [])])])


def block(xid, role, identity=VOL, grouped=False):
    page = bytearray(4096)
    page[16:24] = xid.to_bytes(8, 'little')
    page[24] = 13
    page[32:36] = b'APSB'
    page[240:256] = uuid.UUID(identity).bytes
    page[704:709] = b'Data\0'
    page[964:966] = role.to_bytes(2, 'little')
    page[1008] = int(grouped)
    return page


class VolumeTests(unittest.TestCase):
    def test_compiled_registry_queries(self):
        changes = view.build(CORE, False)
        old = (CORE/view.VG).read_text()
        new = changes[0][1]
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            for fixed, src in enumerate((old,new)):
                subprocess.run(['git', 'apply', '--numstat'], input=src.encode(), stdout=subprocess.PIPE, cwd=d, check=True)
                cpp = d/'probe.cpp'
                cpp.write_text(code(src))
                exe = d/('probe.exe' if os.name=='nt' else 'probe')
                subprocess.run(['clang++', '-std=c++17', '-O2', '-DFIXED='+str(fixed), str(cpp), '-o', str(exe)], cwd=d, check=True)
                subprocess.run([str(exe)], check=True, cwd=d)
            target = d/'iokit/Kernel/IOUserClient.cpp'
            target.parent.mkdir(parents=True)
            target.write_text(code(new))
            view.verify_tree(d)
            target.write_text(code(old))
            with self.assertRaises(ValueError):
                view.verify_tree(d)

    def test_singular_integration(self):
        outputs = view.build(CORE, False)
        for (_, updated), fn in zip(outputs, [view.volume_patch, view.grow_script, view.make_script]):
            with self.assertRaises(ValueError):
                fn(updated)
        self.assertEqual(outputs[2][1].count("'--new-macos-data'"),1)
        self.assertEqual(outputs[1][1].count('seed_role(store, container, container_uuid, data_uuid)'),1)

    def test_checkpoint_selection(self):
        self.assertEqual(data.seed_info([(0,block(7,64)+block(2,0))]), (VOL,64))
        self.assertEqual(data.seed_info([(0,block(7,0))]), (VOL,0))
        for bad in (block(7,0),block(8,64,NX),block(8,1),block(8,64,grouped=True),block(8,64)[:2000]):
            with self.assertRaises(ValueError):
                data.seed_info([(0,block(7,64)+bad)])

    def test_no_operation_on_unbound_volume(self):
        bad = [
            (0,'ContainerReference','disk7'),(0,'PhysicalStores',[{'DeviceIdentifier':'disk0'}]),
            (0,'APFSContainerUUID',VOL),(0,'Volumes',[]),(1,'APFSVolumeUUID',NX),
            (1,'DeviceIdentifier','disk7s1'),(1,'Name','Other'),(1,'Roles',['System']),
            (1,'MountPoint','/System/Volumes/Data')]
        inputs=[]
        for in_vol, key, val in bad:
            obj=inventory()
            item=obj['Containers'][0]
            if in_vol:
                item=item['Volumes'][0]
            item[key]=val
            inputs.append(obj)
        for key in ('PhysicalStores','Volumes'):
            obj=inventory()
            parts=obj['Containers'][0][key]
            parts.append(copy.deepcopy(parts[0]))
            inputs.append(obj)
        for obj in inputs:
            with patch.object(data.subprocess,'check_output',return_value=plistlib.dumps(obj)), \
                 patch.object(data.subprocess,'run') as run:
                with self.assertRaises(ValueError):
                    data.seed_role('disk5','disk6',NX,VOL)
                run.assert_not_called()

    def test_change_and_recheck(self):
        for ready, fail in [(True,False),(False,False),(False,True)]:
            with patch.object(data.subprocess,'check_output',side_effect=[
                    plistlib.dumps(inventory(ready))]+[plistlib.dumps(inventory(not fail))]*15), \
                 patch.object(data.subprocess,'run') as run, patch.object(data.time,'sleep'):
                if fail:
                    with self.assertRaises(ValueError):
                        data.seed_role('disk5','disk6',NX,VOL)
                else:
                    data.seed_role('disk5','disk6',NX,VOL)
                if ready:
                    run.assert_not_called()
                else:
                    run.assert_called_once_with(['diskutil','apfs','changeVolumeRole','disk6s1','D'],check=True,timeout=45)


if __name__=='__main__':
    unittest.main(verbosity=2)
