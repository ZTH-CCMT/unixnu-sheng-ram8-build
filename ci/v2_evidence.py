"""Verify sheng's iPadOS 27 input objects without changing the board build scripts."""
import json
from pathlib import Path
import subprocess
import tempfile


def touch_evidence(tree, device, stage):
    from native_build import archived_object, digest, json_file, require

    src = tree / 'build/sheng-source-drivers'
    out = tree / 'build/native-legacy-display'
    report_path = src / 'report.json'
    report = json_file(report_path)
    late = out / 'libNativeLegacyDisplay.late.a'
    display = json_file(out / 'build-report.json')
    require(report['compile_pass'] and report['partial_link']['passed']
            and report['target'] == 'arm64e-apple-ios27.0', 'Unexpected input build or target')
    require(display['archive_sha256'] == digest(late), 'Legacy late archive differs from build report')

    # Match build-sheng-source-drivers.py, including its resolved script root.
    root = (tree / 'scripts/build-sheng-source-drivers.py').resolve().parents[1]
    nvt = device / 'drivers/ShengNovatekTouch'
    transport = [device / 'package/TouchProbe.cpp', device / 'package/ButtonProbe.cpp',
                 root / 'drivers/QcomGeniSpi/GeniSpi.c', nvt / 'NvtProtocol.c',
                 nvt / 'NvtTouchCore.c', src / 'NvtFirmware.c']
    hid = device / 'drivers/ShengHidInput/NativeHidInput.cpp'
    evidence = {}

    def verify_component(name, sources):
        component = report['components'][name]
        archive = src / f'lib{name}.a'
        require(Path(component['archive']).resolve() == archive.resolve()
                and component['archive_sha256'] == digest(archive), f'{name} archive differs')
        by_stem = {Path(row['source']).stem: row for row in component['objects']}
        require(len(by_stem) == len(component['objects']) and set(by_stem) == {s.stem for s in sources},
                f'Unexpected, duplicate or missing {name} objects')
        for source in sources:
            row = by_stem[source.stem]
            obj = src / (source.stem + '.o')
            require(Path(row['source']).resolve() == source.resolve()
                    and Path(row['object']).resolve() == obj.resolve()
                    and row['source_sha256'] == digest(source) and row['object_sha256'] == digest(obj),
                    f'Source or object differs for {source.name}')
            archived_object(archive, obj)
            member = out / 'NativeHidInput.late.o' if source == hid else obj
            meta = archived_object(late, member)
            evidence[source.stem] = dict(source=source.name, source_sha256=row['source_sha256'],
                                         object=obj.name, object_sha256=row['object_sha256'],
                                         late_member=member.name, late_sha256=meta['object_sha256'])
        return component['archive_sha256']

    transport_sha = verify_component('ShengInputTransport', transport)
    hid_sha = verify_component('ShengHidInput', [hid])
    # The board converts NativeHidInput.o before archiving it. Reproduce that
    # operation with the board's toolchain to reject a stale .late.o.
    llvm = Path(subprocess.check_output(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
    with tempfile.TemporaryDirectory() as tmp:
        rebuilt = Path(tmp) / 'NativeHidInput.late.o'
        subprocess.run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                        '--globalize-symbol=__GLOBAL__sub_I_NativeHidInput.cpp',
                        src / 'NativeHidInput.o', rebuilt], check=True)
        require(digest(rebuilt) == evidence['NativeHidInput']['late_sha256'],
                'NativeHidInput.late.o is not derived from the reported input object')

    probe = tree / 'kits/sheng/HidInputProbe.cpp'
    probe_sha = digest(device / 'package/HidInputProbe.cpp')
    require(display['source_sha256']['kits/sheng/HidInputProbe.cpp'] == digest(probe) == probe_sha,
            'HID probe differs from device package')
    probe_obj = out / 'HidInputProbe.o'
    meta = archived_object(late, probe_obj)
    evidence[probe.stem] = dict(source=probe.name, source_sha256=probe_sha,
                                object=probe_obj.name, object_sha256=meta['object_sha256'],
                                late_member=probe_obj.name, late_sha256=meta['object_sha256'])

    fw = report['touch_firmware']
    binary = Path(fw['path'])
    require(binary.name == 'novatek_nt36532_n81a_fw_csot.bin' and binary.stat().st_size == fw['size'] > 0
            and digest(binary) == fw['sha256'], 'Novatek firmware differs from source report')
    output = stage / 'touch-link-evidence.json'
    output.write_text(json.dumps(dict(
        status='COMPILED_OBJECTS_IN_ACTUAL_LATE_ARCHIVE', target=report['target'],
        source_report_sha256=digest(report_path), transport_archive_sha256=transport_sha,
        hid_archive_sha256=hid_sha, late_archive_sha256=display['archive_sha256'],
        touch_firmware_sha256=fw['sha256'], objects=evidence,
    ), indent=2, sort_keys=True) + '\n')
    return output, report_path
