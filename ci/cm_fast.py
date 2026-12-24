"""Codemagic-only scheduling for sheng V2. The release path stays in sheng_v2.py."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys
import time

import cm_firmware
import cm_metal

ROOT = Path(__file__).resolve().parents[1]
TOP = ROOT / '.unixnu-build'
CACHE = Path.home() / 'Library/Caches/unixnu-sheng-v2'
DEVICE = TOP / 'device'
CORE = TOP / 'UniXNU'
RUNNER = ROOT / 'ci/codemagic_sheng_v2.sh'
RELEASE = ROOT / 'ci/sheng_v2.py'
REPOS = {
    'UniXNU': 'UniXNU/UniXNU',
    'device': 'UniXNU/UniXNU-sheng',
    'UniXNU-sm8550-common': 'UniXNU/UniXNU-sm8550-common',
    'uefi-sheng': 'UniXNU/uefi-sheng',
    'NativeMetal': 'UniXNU/NativeMetal',
}


def timed(label, task, *args, **kwargs):
    started_at = round(time.time(), 3)
    start = time.monotonic()
    result = 'failed'
    print(f'[time] starting {label}', flush=True)
    try:
        result = task(*args, **kwargs) or 'ok'
    finally:
        row = dict(step=label, start_epoch=started_at, elapsed_s=round(time.monotonic() - start, 2), result=result)
        print('[time]', row, flush=True)
        with (TOP / 'timings.jsonl').open('a', encoding='utf-8') as log:
            log.write(json.dumps(row) + '\n')


def run(*args, cwd=ROOT, **env):
    subprocess.run(args, cwd=cwd, env={**os.environ, **env}, check=True)


def regressions():
    for name in ('test_touch_send.py', 'test_touch_timer.py'):
        run(sys.executable, DEVICE / 'drivers/ShengHidInput' / name)
    run(sys.executable, '-m', 'unittest', 'discover', '-s', CORE / 'kits/XnuPrelink', '-p', 'test_*.py')


def prefetch_os():
    # Only the encrypted component in out/ipsw. No disk mounts, release or shared tree writes.
    try:
        run(sys.executable, CORE / 'unixnu', 'ipsw', 'fetch', 'OS', '-D', DEVICE, '--os', '27',
            '--local-module', f'soc:sm8550={TOP / "UniXNU-sm8550-common"}', cwd=CORE,
            UNIXNU_IPSW_JOBS='24')
    except subprocess.CalledProcessError:
        print('OS prefetch failed; release will retry using the upstream downloader.', flush=True)
        return 'retry-in-release'


def prepare():
    # Three checkout workers plus two independent tool jobs. Join every writer before release.
    with ThreadPoolExecutor(max_workers=5) as pool:
        def submit(label, func, *args):
            return pool.submit(timed, label, func, *args)

        deps = submit('brew-rust', run, 'bash', RUNNER, 'dependencies')
        ipsw = submit('ipsw-tool', run, 'bash', RUNNER, 'ipsw-tool')
        sources = [submit('checkout-' + name, run, 'bash', RUNNER, 'checkout', name, repo)
                   for name, repo in REPOS.items()]
        for job in sources:
            job.result()
        timed('materialize', run, sys.executable, ROOT / 'ci/materialize.py', '--top', TOP,
              '--sources', ROOT / 'build-sources/v2')
        timed('release-plan', run, sys.executable, RELEASE, '--top', TOP, '--check')
        timed('regressions', regressions)
        os_image = submit('ipsw-os', prefetch_os)
        firmware = submit('firmware', cm_firmware.prepare, DEVICE, CACHE / 'firmware')
        # Mirror the two independent fetches in device/scripts/package.sh. That script
        # skips installed Wi-Fi sources and reuses verified vendor blobs.
        downloads = [deps, ipsw, os_image, firmware]
        wifi = DEVICE / 'drivers/Ath12kWifi'
        if (wifi / 'tools/fetch-sources.py').is_file() and not (wifi / 'deps/linux').is_dir():
            downloads.append(submit('wifi', run, sys.executable, wifi / 'tools/fetch-sources.py'))
        vendor = DEVICE / 'scripts/extract-files.py'
        if vendor.is_file():
            downloads.append(submit('vendor', run, sys.executable, vendor, '--device', DEVICE))
        for job in downloads:
            job.result()


def build():
    # Overlay in the disposable checkout only. The original runtime still assembles
    # the GPU addon, audio, trust cache, payload and handoff on every run.
    with cm_metal.runtime_overlay(TOP):
        timed('release-and-verify', run, sys.executable, RELEASE, '--top', TOP,
              SHENG_CM_METAL=str(Path(__file__).resolve()))
    timed('zip', run, 'zip', '-0', '-q', '-r', ROOT / 'os27-ram8-sheng-v2-handoff.zip',
          '.', cwd=TOP / 'os27-ram8-handoff')


def main():
    TOP.mkdir(exist_ok=True)
    if sys.argv[1:] == ['prepare']:
        timed('prepare-total', prepare)
    elif sys.argv[1:] == ['build']:
        timed('build-total', build)
    elif len(sys.argv) == 3 and sys.argv[1] == 'metal':
        timed('native-metal', cm_metal.prepare, Path(sys.argv[2]), CACHE / 'metal')
    else:
        raise SystemExit('expected prepare, build or metal TREE')


if __name__ == '__main__':
    try:
        main()
    except subprocess.CalledProcessError as exc:
        print(exc, file=sys.stderr)
        raise SystemExit(exc.returncode) from exc
