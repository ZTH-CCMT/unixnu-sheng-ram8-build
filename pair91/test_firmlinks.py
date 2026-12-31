"""Exercise the generated code, checking both the decision and the printed probe."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent


def extract(path):
    text = path.read_text(encoding='utf8')
    if path.suffix == '.patch':
        text = '\n'.join(line[1:] for line in text.splitlines() if line.startswith('+'))
    start = text.index('#define NATIVE_OWNER_DATA_MOUNT_POINT ')
    end = text.index('\n}', text.index('native_owner_data_firmlinks(vfs_context_t ctx, mount_t data_mount)', start))
    return text[start:end + 2] + '\n'


def check(code, work, negative):
    if negative:
        old = '} else if (same) {'
        if code.count(old) != 1:
            raise RuntimeError('missing code for negative control')
        code = code.replace(old, '} else if (src_data) {')
    (work / 'assembled_firmlinks.inc').write_text(code, encoding='utf8')
    exe = work / ('run.exe' if os.name == 'nt' else 'run')
    source = str(HERE / 'test_firmlinks.c')
    if os.name == 'nt':
        cmd = ['clang-cl', '/nologo', '/TC', '/W4', '/WX', '/O2', '/D_CRT_SECURE_NO_WARNINGS',
               '/I' + str(work), source, '/Fe:' + str(exe)]
    else:
        cmd = ['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2', '-I', str(work),
               source, '-o', str(exe)]
    subprocess.run(cmd, cwd=work, check=True)
    result = subprocess.run([str(exe)], cwd=work, capture_output=True, text=True)
    if negative:
        if result.returncode != 1 or 'FAIL wrong-directory' not in result.stderr:
            raise RuntimeError('test did not reject the same-mount mutation')
        print('PASS rejected deliberately incorrect same-mount acceptance')
        return
    if result.returncode:
        raise RuntimeError(result.stderr + result.stdout)
    cases = {}
    for section in result.stdout.split('CASE ')[1:]:
        name, _, trace = section.partition('\n')
        cases[name] = trace
    aliases = {'foreign-alias': 'target-volume', 'writable': 'source-volume',
               'unverified': 'source-volume', 'missing': 'lookup-source', 'mixed': 'existing'}
    if len(cases) != 18 or 'Pair91 links existing=1 created=3 skipped=1 privateErr=0 status=0' not in cases['mixed']:
        raise RuntimeError('case count or summary mismatch')
    for case, trace in cases.items():
        if case != 'no-private' and 'path=/private stage=' + aliases.get(case, case) + ' ' not in trace:
            raise RuntimeError(f'bad {case} probe: {trace}')
    print('PASS 18 firmlink scenarios: path, errno, probes, reference balance and creation count')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('source', type=Path, help='transformed macOS patch or assembled kern_exec.c')
    args = parser.parse_args()
    function = extract(args.source)
    with tempfile.TemporaryDirectory(prefix='owner-links-') as d:
        check(function, Path(d), False)
        check(function, Path(d), True)
