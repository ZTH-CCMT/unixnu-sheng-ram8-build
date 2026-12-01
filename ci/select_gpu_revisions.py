#!/usr/bin/env python3
"""Select the GPU submodule revisions from the source manifest."""
import argparse
import json
from pathlib import Path
import re
import subprocess


GPU_CHECKOUTS = ('Adreno740', 'AdrenoMetal', 'GopFramebuffer')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', type=Path, required=True)
    args = parser.parse_args()
    lock = Path(__file__).resolve().parents[1] / 'build-sources/manifest.json'
    pins = json.loads(lock.read_bytes())['base_pins']
    for driver in GPU_CHECKOUTS:
        key = f'UniXNU/drivers/{driver}'
        pin = pins[key]
        if not re.fullmatch(r'[0-9a-f]{40}', pin):
            raise SystemExit(f'{key}: invalid pinned commit')
        checkout = args.top / key
        git = ['git', '-C', str(checkout)]
        head = subprocess.check_output([*git, 'rev-parse', 'HEAD'], text=True).strip()
        if head == pin:
            continue
        subprocess.run([*git, 'diff', '--quiet', 'HEAD', '--'], check=True)
        if subprocess.run([*git, 'cat-file', '-e', f'{pin}^{{commit}}'],
                          stderr=subprocess.DEVNULL).returncode:
            subprocess.run([*git, 'fetch', '--no-tags', '--depth=1', 'origin', pin], check=True)
        subprocess.run([*git, 'checkout', '--detach', pin], check=True)


if __name__ == '__main__':
    main()
