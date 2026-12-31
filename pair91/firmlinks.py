"""Adapt the pinned macOS Data mount patch before UniXNU assembles XNU."""
from pathlib import Path

DIR = Path('profiles/os/macos-27.3-26C5035r/patches/xnu-12377')
OWNER = DIR / 'macos-owner-data-firmlinks.patch'
RO = DIR / 'macos-read-only-system-volume.patch'


def replace_one(text, before, after):
    if text.count(before) != 1:
        raise ValueError('unexpected firmlink patch context: ' + before[:70])
    return text.replace(before, after)


def pass_mount(text):
    # Also used by the context of the later read-only system volume patch.
    return replace_one(text, 'native_owner_data_firmlinks(vfs_context_current());',
                       'native_owner_data_firmlinks(vfs_context_current(), data_mount);')


def adapt(text):
    original_lines = text.count('\n')
    helper = Path(__file__).with_name('owner_link.inc').read_text(encoding='utf8')
    added = ''.join('+' + line + '\n' for line in helper.splitlines())
    signature = '+static int\n+native_owner_data_firmlinks(vfs_context_t ctx)\n'
    text = replace_one(text, signature, added + '+\n' +
                       signature.replace('ctx)', 'ctx, mount_t data_mount)'))
    text = replace_one(text, 'This Data volume is on another device, so the kernel sets each one.',
                       'Accept verified APFS links before creating missing ones.')
    text = replace_one(text, 'skipped = 0, has_private = 0;',
                       'skipped = 0, existing = 0, private_error = ENOENT;\n'
                       '+\tint first_error = 0;\n'
                       '+\tunsigned required_seen = 0;')
    start = text.index('+\t\tvnode_t source = NULLVP, target = NULLVP;')
    end = text.index('+\t\tif (result) {', start)
    if text[start:end].count('vnode_setasfirmlink(source, target)') != 1:
        raise ValueError('unexpected original link code')
    text = text[:start] + (
        '+\t\tunsigned key = !strcmp(line, "/private") ? 1u : !strcmp(line, "/Users") ? 2u :\n'
        '+\t\t    !strcmp(line, "/Library") ? 4u : !strcmp(line, "/Applications") ? 8u : 0u;\n'
        '+\t\tint result = key && ((required_seen & key) || strcmp(relative, line + 1)) ? EINVAL :\n'
        '+\t\t    native_owner_link_one(ctx, data_mount, line, target_path, &existing);\n'
        '+\t\trequired_seen |= key;\n'
        '+\t\tif (key && result && !first_error) first_error = result;\n'
        '+\t\tif (!strcmp(line, "/private")) private_error = result;\n'
    ) + text[end:]
    text = replace_one(text, '+\t\tif (!strcmp(line, "/private")) has_private = 1;\n', '')
    text = replace_one(text, 'if (!has_private) error = ENOENT;', 'error = first_error ? first_error : (required_seen == 15u ? 0 : ENOENT);')
    text = replace_one(text, '+\tnative_owner_firmlink_count = linked;',
        '+\tif (error) printf("Pair91 required links missing=0x%x firstErr=%d\\n", 15u & ~required_seen, first_error);\n'
        '+\tprintf("Pair91 links existing=%d created=%d skipped=%d privateErr=%d status=%d\\n",\n'
        '+\t    existing, linked - existing, skipped, private_error, error);\n'
        '+\tnative_owner_firmlink_count = linked;')
    text = pass_mount(text)
    delta = text.count('\n') - original_lines
    text = replace_one(text, '@@ -8975,6 +8975,210 @@', f'@@ -8975,6 +8975,{210+delta} @@')
    return replace_one(text, '@@ -9126,7 +9330,12 @@', f'@@ -9126,7 +{9330+delta},12 @@')
