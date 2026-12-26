#!/usr/bin/env python3
"""Build the isolated sheng NativeMetal / patched community touch candidate for iPadOS 27."""
import argparse
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import sys
import tomllib
import zlib

from native_build import (
    DATA_BYTES, DUMMY_CHIP, PROFILE, RAM_BYTES, SEED_SHA, WIFI_NOTICES,
    XNU_DEFAULT_CFLAGS, digest, fat_readback, get_locked, gpu_source_identity,
    json_file, property_bytes, require, require_record, run,
)

PIPELINE = Path(__file__).resolve().parents[1]
LOCK = PIPELINE / 'build-sources/v2/manifest.json'


def staged_sources(top, receipt):
    materialized = json_file(receipt)
    lock = json_file(LOCK)
    require(materialized['status'] == 'verified'
            and materialized['source_lock_sha256'] == digest(LOCK)
            and materialized['seed_sha256'] == SEED_SHA
            and materialized['base_pins'] == lock['base_pins'], 'Wrong staging receipt')
    for key, spec in lock['files'].items():
        require(digest(top / key) == spec['sha256'], f'Source changed after staging: {key}')
    return lock['base_pins']


def check_plugin(plugin, pins):
    expected = dict(backend='native_adreno740', driver='NativeAdrenoMetalV2',
                    driver_rev=pins['NativeMetal'], target='ios27',
                    page_size=16384, m2v_runtime=False, turnip_runtime=False)
    for key, value in expected.items():
        require(plugin.get(key) == value, f'Unexpected iPadOS NativeMetal {key}: {plugin.get(key)}')


def check_compositor(addon, environment):
    """Inspect the launchd cache in the actual packaged addon."""
    data = addon.read_bytes()
    require(data[:8] == b'NGPUADD2', 'Unexpected GPU addon layout')
    at, matches = 24, []
    for _ in range(struct.unpack_from('<I', data, 8)[0]):
        length, _, size, packed = struct.unpack_from('<IIQQ', data, at)
        at += 24
        name = data[at:at + length]
        at += (length + 7) & ~7
        if name == b'xpc/launchd.plist\0':
            body = zlib.decompress(data[at:at + packed])
            require(len(body) == size and not matches, 'Unexpected launchd cache')
            matches.append(plistlib.loads(body)['LaunchDaemons'])
        at += (packed + 7) & ~7
    require(len(matches) == 1, 'Missing launchd cache')
    jobs = [j for j in matches[0].values() if j.get('Label') == 'com.apple.backboardd']
    require(len(jobs) == 1 and environment and all(
            jobs[0].get('EnvironmentVariables', {}).get(k) == v for k, v in environment.items()),
            'The packed iPad compositor is missing its display settings')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--top', type=Path, required=True)
    parser.add_argument('--check', action='store_true', help='run host tests and resolve the release plan without building the OS')
    args = parser.parse_args()
    top = args.top.resolve()
    receipt = top / 'materialized-sources.json'
    pins = staged_sources(top, receipt)
    core, device, uefi = (top / name for name in ('UniXNU', 'device', 'uefi-sheng'))
    seed = PIPELINE / 'data/data.dbr'
    require(digest(seed) == SEED_SHA, 'Preserved generic seed SHA-256 mismatch')
    with seed.open('rb') as stream:
        magic, version, block, logical, _ = struct.unpack('<8sIIQQ', stream.read(32))
    require((magic, version, block, logical) == (b'DBRDISK1', 1, 4096, DATA_BYTES),
            'Preserved generic seed logical layout differs')
    board = tomllib.loads((device / 'board.toml').read_text())
    require(board['board']['os_profile'] == PROFILE, 'Unexpected OS profile')
    require(int(str(board['payload']['adt']['owned_memory_size']), 0) == RAM_BYTES,
            'iPadOS 27 memory selection differs from 8 GiB')
    spec = board['payload']['runtime']
    override = board['os_overrides'][PROFILE]['payload']['runtime']['launchd_job_environment']
    require(set(override) == {'com.apple.backboardd'}, 'Unexpected iPad display override scope')
    require(spec['data_gib'] == 215 and spec['wifi_launchd_cache'] and spec['appsync']
            and spec['bluetooth_tool'], 'Required author runtime features differ')
    config_name = board['package']['defconfig'][PROFILE].removesuffix('_defconfig')
    work = core / 'out/sheng' / PROFILE / config_name
    tree = work / 'tree'
    runtime = work / 'runtime'
    boot_args = set(board['payload']['kernel_args'])
    require([arg for arg in board['payload']['kernel_args'] if arg.startswith('audio=')] == ['audio=4'],
            'Normal iPadOS boots need mic and playback without the synthetic power press')
    require({'data-persist=2', 'touch=4', 'touch-hid=1', 'buttons=1'} <= boot_args
            and 'touch-split=1' not in boot_args, 'Unexpected iPadOS input or persistence settings')
    sys.path.insert(0, str(core / 'scripts'))
    from unixnu.runtime import seed_uuid
    expected_uuid = seed_uuid(core, seed)
    # sheng packages the standalone frontend independently of the core gitlink.
    metal = top / 'NativeMetal'
    env = dict(os.environ, UNIXNU_UNIQUE_CHIP_ID=DUMMY_CHIP, UNIXNU_PAGE_SIZE='16384',
               NATIVE_METAL_DIR=str(metal), UNIXNU_NATIVEMETAL_DIR=str(metal),
               UNIXNU_GPU_BACKEND='native', SHENG_RAM_GB='16',
               UNIXNU_FIRMWARE_DEFINES='SHENG_RAM_GB=16')
    env.pop('UNIXNU_WIFI_JOIN', None)
    env['XNU_EXTRA_CFLAGS'] = XNU_DEFAULT_CFLAGS + ' -Os'
    common = ('--os', '27', '--uefi', uefi, '--gpu-backend', 'native',
              '--local-module', f'soc:sm8550={top / "UniXNU-sm8550-common"}',
              '--data-ramdisk', seed)
    if args.check:
        from check_sheng_display_link import check as check_display_imports
        from check_sheng_input_display import run_checks
        check_display_imports(top)
        run_checks(top)
        run(sys.executable, '-B', core / 'unixnu', 'release', '-D', device, *common,
            '--check', '--no-deps', cwd=core, env=env)
        return
    require(sys.platform == 'darwin', 'Native compilation requires macOS')
    sys.path.insert(0, str(core / 'kits/XnuPrelink'))
    import sheng_audio
    from v2_evidence import touch_evidence
    notices = top / 'firmware-notices'
    for name, notice in WIFI_NOTICES.items():
        get_locked(notices / name, *notice)
    gpu_source_sha = gpu_source_identity(core)
    # Firmware uses the physical RAM SKU. The ADT grants XNU only 8 GiB.
    env.pop('UNIXNU_FIRMWARE_DEFINES')
    # Release normally fetches this same pinned file before building the board.
    # Resolve the sheng IOAudio2 targets first, then let release reuse the cache.
    run(sys.executable, '-B', core / 'unixnu', 'ipsw', 'fetch', 'KernelCache',
        '-D', device, *common, cwd=core, env=env)
    stock = core / 'out/ipsw/24A446/kernelcache.decompressed'
    slide = int(json_file(device / 'scripts/legacy-display-24A446.json')['collection_slide'], 16)
    audio = core / 'out/sheng-ioa2-24A446'
    targets = sheng_audio.prepare(core / 'drivers/NativeIOA2Audio', audio, stock, slide)
    env.update(NATIVE_IOA2_AUDIO_DIR=str(audio), UNIXNU_KERNELCACHE_DECOMPRESSED=str(stock),
               UNIXNU_KERNELCACHE=str(stock))
    run('bash', device / 'scripts/package.sh', '--unixnu', core, '--ram', '16gb',
        '--page-size', '16k', *common, cwd=device, env=env)
    staged_sources(top, receipt)
    boot = work / 'boot/boot.img'
    payload = work / 'payload/payload.img'
    kernel = work / 'kernel/kernel.macho'
    sheng_audio.verify(kernel, targets)
    manifest = work / 'package.manifest.json'
    records = json_file(manifest)
    require(records['os_profile'] == PROFILE, 'Author manifest selected another OS')
    for name, path in (('boot.img', boot), ('payload.img', payload), ('kernel.macho', kernel)):
        require_record(path, records['outputs'][name])
    boot_report = work / 'boot/boot.json'
    require(json_file(boot_report)['image_sha256'] == records['outputs']['boot.img']['sha256'],
            'Author boot readback digest differs')
    with kernel.open('rb') as stream:
        require(struct.unpack('<II', stream.read(8)) == (0xfeedfacf, 0x100000c),
                'Kernel output is not an ARM64 Mach-O')

    inputs = json_file(runtime / 'inputs.json')
    require(inputs['data_volume_uuid'].upper() == expected_uuid, 'Runtime Data volume UUID differs')
    config = work / '.config'
    require(f'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="{expected_uuid}"' in config.read_text().splitlines(),
            'Compiled Data UUID differs')
    runtime_files = {}
    for key in ('data_ramdisk', 'trust_cache', 'gpu_addon'):
        item = inputs['inputs'][key]
        path = Path(item['path'])
        require(digest(path) == item['sha256'], f'Runtime input digest differs: {key}')
        runtime_files[key] = path
    require(digest(runtime_files['data_ramdisk']) == SEED_SHA, 'Runtime repacked the original Data seed')
    check_compositor(runtime_files['gpu_addon'], override['com.apple.backboardd'])

    plugin_path = tree / 'build/native-metal-plugin-ios27/NativeAdrenoMetal.bundle/gpu-build.json'
    check_plugin(json_file(plugin_path), pins)
    gpu_trace_path = tree / 'build/adreno740/gpu-trace-build.json'
    gpu_trace = json_file(gpu_trace_path)
    require(gpu_trace['source_sha256'] == gpu_source_sha
            and gpu_trace['trace_source_id'] == gpu_source_sha[:16]
            and gpu_trace['target'] == 'arm64e-apple-ios27.0',
            'Compiled Adreno source identity differs from the declared candidate')
    stage = top / 'os27-ram8-handoff.partial'
    stage.mkdir()
    adt = stage / 'kernel.macho.adt'
    fat_readback(payload, 'Payloads/kernel.macho.adt', adt)
    adt_bytes = adt.read_bytes()
    require(adt_bytes.count(property_bytes('darwinboot-memory-size', RAM_BYTES)) == 1,
            'Packed ADT does not contain the 8 GiB memory request')
    require(adt_bytes.count(property_bytes('unique-chip-id', int(DUMMY_CHIP, 16))) == 1,
            'Packed ADT does not contain the dummy identity')
    payload_report = work / 'payload/payload.json'
    payload_info = json_file(payload_report)
    packed_args = payload_info['kernel_args'].split()
    for key in ('fb-half', 'dpu-scanout', 'log-display', 'audio'):
        require([a for a in packed_args if a.startswith(key + '=')] ==
                [a for a in board['payload']['kernel_args'] if a.startswith(key + '=')],
                f'Packed display option differs from sheng profile: {key}')
    require(digest(adt) == payload_info['adt_sha256'], 'Packed ADT digest differs')
    payload_kernel = stage / 'payload-kernel-check.macho'
    fat_readback(payload, 'Payloads/kernel.macho', payload_kernel)
    require(digest(payload_kernel) == payload_info['payload_kernel_sha256'], 'Packed kernel digest differs')
    payload_kernel.unlink()
    for label, member in (('gpu_addon', 'kernel.macho.gpuaddon'),
                          ('trust_cache', 'kernel.macho.trustcache')):
        packed = stage / 'gpu-runtime-check.bin'
        fat_readback(payload, f'Payloads/{member}', packed)
        require(digest(packed) == digest(runtime_files[label]), f'Packed {label} differs')
        packed.unlink()
    packed_seed = stage / 'packed-seed-check.dbr'
    fat_readback(payload, 'Payloads/scratch-data.img', packed_seed)
    require(digest(packed_seed) == SEED_SHA, 'Packed Data seed differs')
    packed_seed.unlink()
    touch, touch_sources = touch_evidence(tree, device, stage)
    files = {
        'provisional/DO-NOT-BOOT-boot.img': boot,
        'provisional/DO-NOT-BOOT-payload.img': payload,
        'kernel/kernel.macho': kernel,
        '.config': config,
        'source-staging-receipt.json': receipt,
        'author-package.manifest.json': manifest,
        'author-boot-report.json': boot_report,
        'author-payload-report.json': payload_report,
        'gpu-trace-build.json': gpu_trace_path,
        'native-metal-build.json': plugin_path,
        'touch-link-evidence.json': touch,
        'touch-source-report.json': touch_sources,
        'data.dbr': runtime_files['data_ramdisk'],
        'trust-cache.bin': runtime_files['trust_cache'],
        'gpu-addon.bin': runtime_files['gpu_addon'],
        'root-policies.bin': tree / 'build/sheng-source-storage/root-policies.bin',
        'SILICIUM_UEFI.fd': uefi / board['firmware']['fd'].format(target='DEBUG'),
        'sheng.dtb': tree / board['bootimg']['dtb'],
        **{name: runtime / name for name in ('wifi-launchd-cache.json', 'bluetooth-service.json', 'appsync-service.json')},
        **{f'LICENSES/{name}': notices / name for name in WIFI_NOTICES},
    }
    for name, path in files.items():
        target = stage / name
        target.parent.mkdir(parents=True, exist_ok=True)
        if path != target:
            shutil.copyfile(path, target)
    handoff = {
        'status': 'PROVISIONAL_DO_NOT_BOOT_OR_FLASH',
        'profile': PROFILE, 'synthetic_platform_seed': DUMMY_CHIP,
        'candidate_version': 'Sheng NativeMetal v2 + patched community touch',
        'native_metal_revision': pins['NativeMetal'],
        'gpu_source_sha256': gpu_source_sha,
        'gpu_trace_source_id': gpu_trace['trace_source_id'],
        'personalization_required': True, 'hardware_tested': False,
        'memory_request_bytes': RAM_BYTES, 'data_logical_bytes': DATA_BYTES,
        'data_volume_uuid': expected_uuid,
        'files': {p.relative_to(stage).as_posix(): {'bytes': p.stat().st_size, 'sha256': digest(p)}
                  for p in sorted(stage.rglob('*')) if p.is_file()},
    }
    (stage / 'handoff.json').write_text(json.dumps(handoff, indent=2) + '\n')
    stage.rename(top / 'os27-ram8-handoff')
    print('Verified generic 8 GiB boot handoff. Personalize locally before any boot attempt.')


if __name__ == '__main__':
    main()
