"""Bind the sheng audio driver to the iPad collection selected by the build.

The pinned NativeIOA2Audio assembler is for xigua. Sharing a build number
does not imply that the two collections place their extensions together.
Only the calling convention and thunk macro are shared.
"""
from pathlib import Path
import re
import shutil
import struct

from kc_image import Image, scan

FAMILY = 'com.apple.iokit.IOAudio2Family'
# Reviewed j820ap 24A446 IOAudio2Family, not the UUID of the whole collection.
FAMILY_UUID = '0ae42646b8dc3b5a8fe16a3124684c7e'
BINDINGS = Path('abi/ios27-24A446/IOAudio2Bindings.S')
NATIVE = '__ZTV16NativeIOA2Device'
CTOR = '__ZN14IOAudio2DeviceC2EPK11OSMetaClass'
DTOR = '__ZN14IOAudio2DeviceD2Ev'
SLOTS = {
    '__ZN14IOAudio2Device4freeEv': 14,
    '_native_ioa2_super_free': 14,
    '__ZN14IOAudio2Device4initEP12OSDictionary': 21,
    '__ZN14IOAudio2Device13setPropertiesEP8OSObject': 44,
    '__ZN14IOAudio2Device15configureReportEP19IOReportChannelListjPvS2_': 81,
    '__ZN14IOAudio2Device12updateReportEP19IOReportChannelListjPvS2_': 82,
    '__ZN14IOAudio2Device5startEP9IOService': 86,
    '_native_ioa2_super_start': 86,
    '__ZN14IOAudio2Device4stopEP9IOService': 87,
    '__ZN14IOAudio2Device13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient': 140,
    '__ZNK14IOAudio2Device17isIOEngineRunningEv': 168,
    '__ZN14IOAudio2Device13startIOEngineEv': 169,
    '_native_ioa2_super_startIOEngine': 169,
    '__ZN14IOAudio2Device12stopIOEngineEv': 170,
    '_native_ioa2_super_stopIOEngine': 170,
    '__ZN14IOAudio2Device22startIOEngineWithFlagsEjPy': 171,
    '_native_ioa2_super_startIOEngineWithFlags': 171,
    '__ZN14IOAudio2Device21stopIOEngineWithFlagsEjPy': 172,
    '_native_ioa2_super_stopIOEngineWithFlags': 172,
    '__ZN14IOAudio2Device12_ioa2Slot568Eyyyyyy': 173,
    '__ZNK14IOAudio2Device17getIOEngineStatusEv': 174,
    '_native_ioa2_super_getIOEngineStatus': 174,
    '__ZN14IOAudio2Device12_ioa2Slot578Ejjj': 175,
    '__ZN14IOAudio2Device12_ioa2Slot580Ejj': 176,
    '__ZN14IOAudio2Device12_ioa2Slot588Eyyyyyy': 177,
    '__ZN14IOAudio2Device12_ioa2Slot590EP24IOAudio2DeviceUserClient': 178,
    '__ZN14IOAudio2Device24registerNotificationPortEP8ipc_portjj': 179,
    '__ZN14IOAudio2Device22sendSingleNotificationEjjjjyy': 180,
    '__ZN14IOAudio2Device21sendMultiNotificationEjPK20IOAudio2Notification': 181,
    '__ZN14IOAudio2Device19clientMemoryForTypeEjPjPP18IOMemoryDescriptor': 182,
    '__ZN14IOAudio2Device15setControlValueEjjPj': 183,
    '__ZN14IOAudio2Device20setMultiControlValueEPjS0_yPy': 184,
    '__ZN14IOAudio2Device20moveBlockControlDataEjjj': 185,
    '__ZN14IOAudio2Device19requestConfigChangeEjjyy': 186,
    '__ZN14IOAudio2Device18handleConfigChangeEP20IOAudio2Notificationy': 187,
    '__ZN14IOAudio2Device12_ioa2Slot5e0EPvy': 188,
    '__ZN14IOAudio2Device25requestStreamFormatChangeEjP14IOAudio2Formaty': 189,
    '__ZN14IOAudio2Device15setStreamActiveEjj': 190,
    '__ZN14IOAudio2Device12exchangeDataEjjj': 191,
    '__ZN14IOAudio2Device20setClientDescriptionEyx': 192,
    '__ZN14IOAudio2Device20getIOBufferForStreamEjPjPP18IOMemoryDescriptor': 193,
    '__ZN14IOAudio2Device20getDataExchangeBlockEjPjPP18IOMemoryDescriptor': 194,
    '__ZN14IOAudio2Device21getBlockControlBufferEjPjPP18IOMemoryDescriptor': 195,
    '__ZN14IOAudio2Device19performConfigChangeEP20IOAudio2Notification': 196,
}


def check(ok, msg):
    if not ok:
        raise ValueError('sheng IOAudio2: ' + msg)


def words(image, address):
    return struct.unpack('<197Q', image.read(address, 197 * 8))


def resolve(cache):
    """Use relative fixup targets in either the stock or the final fileset."""
    check(cache.kind == 12 and FAMILY in cache.entries, 'missing IOAudio2Family fileset entry')
    family = Image(cache.data, cache.entries[FAMILY][1])
    uid = family.command(0x1b)
    check(uid and uid[1] == 24 and cache.data[uid[0]+8:uid[0]+24].hex() == FAMILY_UUID,
          'unreviewed IOAudio2Family build')
    sections = {(s['segment'], s['name']): s for s in family.sections}
    code = sections['__TEXT_EXEC', '__text']
    const = sections['__DATA_CONST', '__const']
    # In this UUID the first slot (after RTTI) is at __const + 32.
    vt = const['va'] + 32
    check(const['size'] >= 32 + 197 * 8, 'truncated device table')
    table = words(family, vt)
    check(all(w >> 63 == 1 and (w >> 48 & 7) == 1 and not (w >> 30 & 3) for w in table),
          'unexpected device vtable format')
    targets = {name: cache.base + (table[j] & 0x3fffffff) for name, j in SLOTS.items()}
    # These two methods are not virtual. The UUID pins their offsets within
    # __text. Check the constructor's class reference and D2/D1 parent call.
    targets[CTOR] = code['va'] + 0x23e0
    targets[DTOR] = code['va'] + 0x2450
    starts = set(family.function_starts())
    for name, va in targets.items():
        check(va in starts and code['va'] <= va < code['va'] + code['size'],
              f'{name} is not an IOAudio2Family function start')
    check(len(targets) == 46 and len(set(targets.values())) == 39, 'missing or aliased methods')
    ctor = targets[CTOR]
    _, refs, _ = scan(family.read(ctor, 56), ctor)
    check(any(addr == vt - 16 for _, addr, _ in refs), 'constructor references another class')

    def parent(va):
        calls, _, _ = scan(family.read(va, 8), va)
        check(len(calls) == 1, 'unexpected destructor')
        return calls[0][1]

    check(parent(targets[DTOR]) == parent(cache.base + (table[0] & 0x3fffffff)),
          'D2 and D1 call different destructors')
    return vt, targets


def render(template, targets):
    names = re.findall(r'^IOA2_THUNK\s+(\w+),', template, re.M)
    check(len(names) == len(targets) and set(names) == targets.keys(), 'driver binding list changed')
    header, sep, _ = template.partition('\n.text\n')
    check(sep and '.endm' in header, 'missing thunk macro')
    out = [header, '.text', '// Generated from the selected iPad IOAudio2Family.']
    for name in names:
        pieces = ', '.join(f'0x{targets[name] >> shift & 0xffff:04x}' for shift in range(0, 64, 16))
        out.append(f'IOA2_THUNK {name}, {pieces}')
    return '\n'.join(out) + '\n'


def prepare(source, dest, stock, slide):
    """Keep the upstream tree intact. Only the build's private copy changes."""
    cache = Image(stock.read_bytes())
    vt, relative = resolve(cache)
    check(cache.base + slide == 0xfffffff007004000, 'display and audio collections disagree')
    linked = {name: addr + slide for name, addr in relative.items()}
    for part in ('include', 'src', 'scripts', 'abi'):
        shutil.copytree(source / part, dest / part, dirs_exist_ok=True)
    asm = dest / BINDINGS
    asm.write_text(render(asm.read_text(), linked))
    # The upstream checker reads the *stock* file, before the collection move.
    # Preserve the checker and pass its documented --vtable-va input.
    checker = dest / 'scripts/patch_ioa2_asm.py'
    checker.write_text(
        'import subprocess, sys\n'
        f'subprocess.run([sys.executable, {str((source / "scripts" / checker.name).resolve())!r}, '
        f'*sys.argv[1:], "--vtable-va", "{vt:#x}"], check=True)\n')
    return linked


def thunk_target(code):
    op = struct.unpack('<9I', code)
    check(op[0] == 0xd503245f and op[7:] == (0x8b110210, 0xd61f0200), 'unexpected audio thunk')
    value = 0
    for j, ins in enumerate(op[3:7]):
        check(ins & 0xffe0001f == (0xd2800011 if not j else 0xf2800011 | (j << 21)),
              'unexpected audio literal')
        value |= (ins >> 5 & 0xffff) << (j * 16)
    return value


def verify(kernel, generated):
    """Check what actually linked, including stale objects or ignored overrides."""
    cache = Image(kernel.read_bytes())
    vt, expected = resolve(cache)
    check(expected == generated, 'linked collection differs from build inputs')
    native = Image(cache.data, cache.entries['com.apple.kernel'][1])
    addresses = {name: va for va, names in native.symbols().items() for name in names}
    check(NATIVE in addresses, 'missing NativeIOA2Device vtable')
    for j, (own, base) in enumerate(zip(words(native, addresses[NATIVE] + 16), words(cache, vt))):
        # Authentication, key, address diversity and discriminator, excluding chain strides.
        check((own ^ base) & 0x8007ffff00000000 == 0, f'device vtable mismatch at slot {j}')
    bad = [name for name, va in expected.items()
           if name not in addresses or thunk_target(native.read(addresses[name], 36)) != va]
    check(not bad, f'{len(bad)} wrong or missing linked targets: {bad[:3]}')
    print('sheng IOAudio2: 46 linked bindings and 197 device slots verified.')
