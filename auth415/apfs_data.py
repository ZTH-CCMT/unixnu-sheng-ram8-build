"""Operations on the private disk image created by make-macos-data-seed, never the boot disk."""
import plistlib
import re
import subprocess
import time
import uuid


def data_entry(info, store, container, nx, expected):
    if not (re.fullmatch(r'disk[0-9]+', store) and re.fullmatch(r'disk[0-9]+', container)
            and store != container and uuid.UUID(nx).int and uuid.UUID(expected).int):
        raise ValueError('invalid image binding')
    (entry,) = info['Containers']
    (physical,) = entry['PhysicalStores']
    if (physical['DeviceIdentifier'] != store or entry['ContainerReference'] != container
            or uuid.UUID(entry['APFSContainerUUID']) != uuid.UUID(nx)):
        raise ValueError('not the attached seed container')
    (vol,) = entry['Volumes']
    dev = vol['DeviceIdentifier']
    if (not re.fullmatch(container + r's[0-9]+', dev) or vol.get('MountPoint')
            or vol.get('Name') != 'Data' or uuid.UUID(vol['APFSVolumeUUID']) != uuid.UUID(expected)
            or vol.get('Roles') not in ([], ['Data'])):
        raise ValueError('unexpected volume, role or mount')
    return dev, vol['Roles'] == ['Data']


def seed_role(store, container, nx, expected):
    def read():
        plist = subprocess.check_output(['diskutil', 'apfs', 'list', '-plist', container], timeout=30)
        return data_entry(plistlib.loads(plist), store, container, nx, expected)
    dev, ready = read()
    if not ready:
        subprocess.run(['diskutil', 'apfs', 'changeVolumeRole', dev, 'D'], check=True, timeout=45)
        for attempt in range(15):
            current, ready = read()
            if current != dev:
                raise ValueError('seed volume device changed')
            if ready:
                break
            time.sleep(0.2)
        if not ready:
            raise ValueError('APFS did not publish Data role')
    print('APFS seed verified: one Data volume, original volume and container identities retained')


def seed_info(regions):
    # Historical checkpoint blocks may predate a successful role change.
    # Require one volume, and consistent role metadata at the newest transaction.
    ids, latest, roles = set(), -1, set()
    for _, chunk in regions:
        for pos in range(0, len(chunk), 4096):
            if chunk[pos+32:pos+36] != b'APSB' or chunk[pos+24:pos+26] != b'\r\0':
                continue
            page = chunk[pos:pos+4096]
            if len(page) != 4096 or page[704:709] != b'Data\0':
                raise ValueError('expected a complete Data volume header')
            ids.add(uuid.UUID(bytes=bytes(page[240:256])))
            xid = int.from_bytes(page[16:24], 'little')
            if xid > latest:
                latest = xid
                roles.clear()
            if xid == latest:
                roles.add((int.from_bytes(page[964:966], 'little'), any(page[1008:1024])))
    (identity,) = ids
    (role, grouped), = roles
    if not identity.int or latest < 1 or grouped or role not in (0, 64):
        raise ValueError('not a single standalone macOS Data seed')
    return str(identity), role
