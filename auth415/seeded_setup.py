"""Fresh sheng Data only. Use a seeded local administrator, no automatic login.
Matches the account policy of onepluspad-2pro-macos v0.15.0.
No operations on a live account or an existing Data image.
"""
import argparse
import json
from pathlib import Path
import tomllib

PROFILE = 'macos-27.3-26C5035r'
MAKER = 'scripts/make-macos-data-seed.py'
RUNTIME = 'scripts/unixnu/runtime.py'


def once(src, old, new):
    if src.count(old) != 1:
        raise ValueError('unexpected seed builder source')
    return src.replace(old, new)


def profile(path):
    section = tomllib.loads(path.read_text(encoding='utf-8'))['os_overrides'][PROFILE]['payload']['runtime']
    if (section['target'], section['build'], section['data_seed_tool'], section['data_gib']) != (
            'macos27', '26C5035r', MAKER, 210) or section['skip_setup'] is not True:
        raise ValueError('expected stock sheng 27.3 first-install profile')
    return section


# Runs inside the upstream image builder, on the final scratch copy before unmount.
# Check metadata only. The password is never passed to this function.
VERIFY = '''
def verify_seed_account(mount, name):
    db = mount / DSLOCAL
    account = db / 'users' / (name + '.plist')
    if name != 'macadmin' or account.is_symlink() or not account.is_file():
        raise ValueError('missing new local administrator')
    info = plistlib.loads(account.read_bytes())
    if (info.get('name') != [name] or info.get('uid') != ['501']
            or info.get('home') != ['/Users/' + name]
            or info.get('authentication_authority') != [';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>']
            or not info.get('ShadowHashData') or len(info.get('generateduid', [])) != 1):
        raise ValueError('incorrect administrator template')
    import uuid
    guid = uuid.UUID(info['generateduid'][0])
    if not guid.int or info.get('gid') != ['20']:
        raise ValueError('wrong administrator identity')
    for other in (db / 'users').glob('*.plist'):
        if other == account:
            continue
        if other.is_symlink():
            raise ValueError('unexpected account alias')
        u = plistlib.loads(other.read_bytes())
        if (any(str(v) == '501' for v in u.get('uid', []))
                or any(v.casefold() == name.casefold() for v in u.get('name', []))
                or any(str(v).casefold() == str(guid) for v in u.get('generateduid', []))):
            raise ValueError('conflicting local identity')
    for group, gid in (('staff', '20'), ('admin', '80')):
        g = plistlib.loads((db / 'groups' / (group + '.plist')).read_bytes())
        if (not g.get('name') or g['name'][0] != group or g.get('gid') != [gid]
                or g.get('users', []).count(name) != 1
                or g.get('groupmembers', []).count(info['generateduid'][0]) != 1):
            raise ValueError('incorrect membership: ' + group)
    for marker in ('private/var/db/.AppleSetupDone', SETUP_SKIP, 'Users/' + name + '/.skipbuddy'):
        if not (mount / marker).is_file():
            raise ValueError('missing first-login state: ' + marker)
    login = mount / LOGINWINDOW_PREFS
    if ((mount / KCPASSWORD).exists() or (db / 'users/unixnu.plist').exists()
            or (login.exists() and plistlib.loads(login.read_bytes()).get('autoLoginUser'))):
        raise ValueError('unexpected automatic login or legacy administrator')
    print('Fresh Data contains the local administrator and home. Manual login required.')


'''


def maker_code(src):
    start = src.index("        # UniXNU's software AKS")
    stop = src.index("        'ShadowHashData':", start)
    legacy = src[start:stop]
    if legacy.count("';DisabledTags;SecureToken'") != 1 or legacy.count("'authentication_authority'") != 1:
        raise ValueError('unexpected account policy')
    # Keep the project's normal password enrollment code. Do not mark the
    # account as ineligible for the OS's first-login token enrollment.
    src = once(src, legacy, "        'authentication_authority': [';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>'],\n")
    signature = 'def build(parser, args, os_mount):\n'
    src = once(src, signature, VERIFY + signature + """    if not args.user or not args.skip_setup or args.auto_login:
        parser.error('manual login and seeded administrator required')
""")
    return once(src, "                remove_volume_logs(mount)\n",
                "                verify_seed_account(mount, args.user.partition(':')[0])\n"
                "                remove_volume_logs(mount)\n")


# First-login password generated in the isolated builder. It goes to age and
# the image builder over stdin only. No command-line, environment or plaintext file.
PROVISION = '''
def first_login_input(out):
    import secrets
    workspace = Path(os.environ['GITHUB_WORKSPACE']).resolve(strict=True)
    dest = out / 'first-login.age'
    if dest.exists() or dest.is_symlink():
        raise Error('first-login delivery already exists')
    # A fresh, easy-to-type password. Do not use auto-login or a default password.
    alphabet = 'abcdefghijkmnpqrstuvwxyz23456789'
    secret = ''.join(secrets.choice(alphabet) for _ in range(20))
    subprocess.run([str(workspace/'age/age'), '-R', str(workspace/'recipient.txt'),
                    '-o', str(dest)], input=secret + '\\n', text=True, check=True)
    if not dest.is_file() or dest.stat().st_size < 100:
        raise Error('missing encrypted delivery')
    return json.dumps(dict(name='macadmin', password=secret)) + '\\n'


'''


def runtime_code(src):
    start = src.index("        lab_password = os.environ.get('UNIXNU_LAB_PASSWORD'")
    stop = src.index('        if init and os.geteuid() == 0:', start)
    if src[start:stop].count('--auto-login') != 1:
        raise ValueError('unexpected login settings')
    src = once(src, src[start:stop], """        seed_input = None
        if init:
            if not spec.get('skip_setup') or seed_tool != 'scripts/make-macos-data-seed.py' or data_gib != 210:
                raise Error('unexpected first-install configuration')
            seed_cmd.append('--user-stdin')
            seed_input = first_login_input(out)
""")
    src = once(src, ' [--user-stdin --auto-login with UNIXNU_LAB_PASSWORD]', ' --user-stdin')
    signature = 'def prepare(ctx, kernel_build=False):\n'
    return once(src, signature, PROVISION + signature)


def prepare(board, root, work):
    profile(board)
    for name in ('data.dbr', 'first-login.age', 'request.json'):
        dst = work / 'runtime' / name
        if dst.exists() or dst.is_symlink():
            raise ValueError('only a clean first-install build directory is supported')
    staged = []
    for path, convert in ((root/MAKER, maker_code), (root/RUNTIME, runtime_code)):
        result = convert(path.read_text(encoding='utf-8'))
        compile(result, str(path), 'exec')
        staged.append((path, result))
    for path, result in staged:
        path.write_text(result, encoding='utf-8', newline='\n')


def verify(board, work):
    section = profile(board)
    runtime = work / 'runtime'
    request = json.loads((runtime / 'request.json').read_bytes())
    if (request.get('skip_setup') is not True or request.get('init_data') is not True
            or any(request.get(k) != section[k] for k in ('target', 'build', 'data_seed_tool', 'data_gib'))
            or Path(request['data_ramdisk']).resolve() != (runtime/'data.dbr').resolve()
            or not (runtime/'data.dbr').stat().st_size):
        raise ValueError('effective macOS seed request does not match')
    with (runtime/'first-login.age').open('rb') as inp:
        if inp.readline() != b'age-encryption.org/v1\n':
            raise ValueError('unencrypted account delivery')


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('mode', choices=['prepare', 'verify'])
    ap.add_argument('board', type=Path)
    ap.add_argument('root', type=Path)
    ap.add_argument('work', type=Path)
    opt = ap.parse_args()
    if opt.mode == 'prepare':
        prepare(opt.board, opt.root, opt.work)
    else:
        verify(opt.board, opt.work)
    print('V89 fresh seeded administrator:', opt.mode, 'OK')
