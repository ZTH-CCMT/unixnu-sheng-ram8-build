"""V88. Keep system services on the real storage topology. Give fresh macOS Data its native role."""
from pathlib import Path
import argparse
import re

VG = 'profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-owner-volume-group.patch'
GROW = 'scripts/seed-data-grow.py'
MAKE = 'scripts/make-macos-data-seed.py'
SERVICES = ('opendirectoryd', 'authd', 'sysadminctl')


def once(text, before, after):
    if text.count(before) != 1 or after in text:
        raise ValueError('unrecognized or already modified input: ' + before[:48])
    return text.replace(before, after)


def volume_patch(text):
    # This predicate already selects the native view for APFS and Disk Arbitration.
    # Keep the alias lookup, child iterator and both property paths in sync.
    target = '+\t       strcmp(name, "apfsd") == 0 ||\n'
    extra = ''.join('+\t       strcmp(name, "' + svc + '") == 0 ||\n' for svc in SERVICES)
    text = once(text, target, target + extra)
    start = text.index('+++ b/iokit/Kernel/IOUserClient.cpp\n')
    end = text.index('\ndiff --git ', start)
    piece = text[start:end]
    if piece.count('native_rosv_volgroup_excluded_proc()') != 6:
        raise ValueError('unexpected IOUserClient query paths')
    at = piece.index(extra)
    hunk = piece.rindex('\n@@ -', 0, at)
    def adjust(m):
        delta = len(SERVICES)
        first = m.start() == hunk
        return (m[1] + str(int(m[2]) + (0 if first else delta)) + ',' +
                str(int(m[3]) + (delta if first else 0)) + ' @@')
    fixed = re.sub(r'(\n@@ -\d+,\d+ \+)(\d+),(\d+) @@',
                   lambda m: adjust(m) if m.start() >= hunk else m[0], piece)
    if fixed == piece:
        raise ValueError('missing IOUserClient patch hunk')
    return text[:start] + fixed + text[end:]


def grow_script(text):
    # Embed the helpers so the source-tree staging code need not discover a new dependency.
    helper = Path(__file__).with_name('apfs_data.py').read_text(encoding='utf-8')
    marker = 'def main():\n'
    text = once(text, marker, helper[helper.index('def data_entry('):] + '\n\n' + marker)
    arg = "    parser.add_argument('base', type=Path)\n"
    text = once(text, arg, "    parser.add_argument('--new-macos-data', action='store_true')\n" + arg)
    location = '    logical, extents = packed_ramdisk.regions(blob)\n'
    text = once(text, location, location + """    if args.new_macos_data:
        if args.auto or args.base.name != 'base.dbr' or not args.base.parent.name.startswith('new-macos-data-'):
            sys.exit('Native Data roles require an isolated, newly built macOS seed')
        extents = list(extents)
        data_uuid, _ = seed_info(extents)
""")
    op = "            run('diskutil', 'apfs', 'resizeContainer', container, '0')\n"
    text = once(text, op, op + """            if args.new_macos_data:
                seed_role(store, container, container_uuid, data_uuid)
""")
    packed = '        metadata = packed_ramdisk.pack(raw, args.output)\n'
    return once(text, packed, packed + """        if args.new_macos_data:
            _, pages = packed_ramdisk.regions(args.output.read_bytes())
            if seed_info(pages) != (data_uuid, 64):
                sys.exit('Packed Data lost its role or identity')
            print('Packed Data checkpoint role verified')
""")


def make_script(text):
    return once(text, "'scripts/seed-data-grow.py', '--gib'", "'scripts/seed-data-grow.py', '--new-macos-data', '--gib'")


def build(root, write):
    edits = [(root / path, func) for path, func in
             ((VG, volume_patch), (GROW, grow_script), (MAKE, make_script))]
    outputs = [(path, func(path.read_text(encoding='utf-8'))) for path, func in edits]
    for path, content in outputs[1:]:
        compile(content, str(path), 'exec')
    if write:
        for path, content in outputs:
            path.write_text(content, encoding='utf-8', newline='\n')
    return outputs


def verify_tree(tree):
    target = tree / 'iokit/Kernel/IOUserClient.cpp'
    if not target.is_file():
        target = tree / '.cache/xnu-work/iokit/Kernel/IOUserClient.cpp'
    src = target.read_text(encoding='utf-8')
    body = src.split('native_rosv_volgroup_excluded_proc(void)\n{', 1)[1].split('\n}', 1)[0]
    for svc in SERVICES:
        if body.count('strcmp(name, "' + svc + '") == 0') != 1:
            raise ValueError('staged kernel missing the native view for ' + svc)
    print('Staged kernel verified: native view for ' + ', '.join(SERVICES))


if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('operation', choices=['apply', 'verify'])
    p.add_argument('root', type=Path)
    args = p.parse_args()
    if args.operation == 'apply':
        build(args.root, True)
    else:
        verify_tree(args.root)
