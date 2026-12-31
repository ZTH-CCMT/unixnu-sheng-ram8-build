"""Check the paired replay's immutable System pages against the COW mask."""

import struct


def validate_live(t, tx, bits, pages):
    """Return the live page count if the protected set is exactly System."""
    if pages <= 0 or len(bits) != (pages + 7) // 8:
        raise ValueError("wrong System bitmap geometry")
    if pages % 8 and bits[-1] >> (pages % 8):
        raise ValueError("writable bits past the original image")

    systems = [(p, sb) for _, _, p, sb in tx.volumes()
               if struct.unpack_from("<H", sb, t.APSB_ROLE)[0] == 1]
    if len(systems) != 1:
        raise ValueError("expected one System volume")
    block, sb = systems[0]
    try:
        volume = t.Volume(tx.source, block, sb)
    except SystemExit as error:
        raise ValueError(f"cannot verify System metadata: {error}") from error

    # The replay's APSB is mutable container metadata. APFS excludes it from
    # apfs_fs_alloc_count. Volume.runs() includes it and merges overlaps.
    live = bytearray(pages)

    def mark(first, count):
        end = first + count
        if not (0 < first < end <= pages):
            raise ValueError(f"invalid System extent at {first} of length {count}")
        for page in range(first, end):
            if bits[page >> 3] & (1 << (page & 7)):
                raise ValueError(f"live System page {page} is writable")
            if live[page]:
                raise ValueError(f"duplicate System page {page}")
            live[page] = 1

    for page in volume.metadata():
        mark(page, 1)
    for first, count in volume.extents:
        mark(first, count)
    total = live.count(1)
    if total != t.u64(sb, t.APSB_ALLOC):
        raise ValueError(f"System allocation count disagrees with {total} live pages")
    protected = pages - sum(bin(b).count("1") for b in bits)
    if protected != total:
        raise ValueError(f"protected {protected} pages but System owns {total}")
    return total
