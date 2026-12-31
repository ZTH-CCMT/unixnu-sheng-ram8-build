"""Read the main device's deferred frees from the pinned APFS layout at build time."""
import struct

from system_data_lab import require
from live_system import validate_live

# Apple File System Reference, spaceman_phys_t.sm_fq[SFQ_MAIN].
# The internal-pool queue at index 0 has a separate allocator.
MAIN_QUEUE = 200 + 40
BLOCK = 4096
NODE_DATA = 56
VALUES_END = BLOCK - 40  # root btree_info_t
GHOST = 0xffff


def main_runs(tx, pages):
    """Return the old-image release schedule. Support fixed, single-node trees only."""
    # t.Transaction has already checked the object checksums and checkpoint map.
    total, oid, oldest = struct.unpack_from('<QQQ', tx.sm, MAIN_QUEUE)
    if not oid and not total and not oldest:
        return []
    node = tx.objects.get(oid)
    require(oid and node is not None and len(node) == BLOCK, 'missing main free queue')
    obj, xid, kind, subtype, flags, level, count, start, size = struct.unpack_from(
        '<QQIIHHIHH', node, 8)
    require(obj == oid and 0 < xid <= tx.old_xid and kind == 0x80000002 and subtype == 9,
            'wrong main free queue object')
    require(flags == 7 and not level, 'unsupported main free queue tree')
    _, block, kl, vl, _, _, nkeys, nodes = struct.unpack_from('<IIIIIIQQ', node, VALUES_END)
    require((block, kl, vl, nkeys, nodes) == (BLOCK, 16, 8, count, 1), 'bad queue footer')
    toc = NODE_DATA + start
    keys = toc + size
    require(count * 4 <= size and keys <= VALUES_END, 'bad queue index')
    runs = []
    key_end, value_start = keys, VALUES_END
    for index in range(count):
        key, value = struct.unpack_from('<HH', node, toc + 4 * index)
        key_end = max(key_end, keys + key + kl)
        # A ghost entry has no stored value. In the free queue it means one block.
        if value == GHOST:
            length = 1
        else:
            require(vl <= value <= VALUES_END - keys, 'invalid queue value offset')
            value_start = min(value_start, VALUES_END - value)
            length, = struct.unpack_from('<Q', node, VALUES_END - value)
        require(key_end <= value_start, 'overlapping queue keys and values')
        when, first = struct.unpack_from('<QQ', node, keys + key)
        require(0 < when <= tx.old_xid and 0 < first < first + length <= pages,
                'invalid main free queue range')
        require(not runs or runs[-1][:2] < (when, first), 'unordered free queue')
        runs.append((when, first, length))
    require(sum(n for _, _, n in runs) == total and (runs[0][0] if runs else 0) == oldest,
            'inconsistent main free queue summary')
    return runs


def include_deferred(t, old, replay, bits, pages):
    """Only admit inherited deferred frees into the overlay, never into the base device."""
    runs = main_runs(replay, pages)
    require(runs == main_runs(old, pages), 'changed main free queue after pairing')
    candidate = bytearray(bits)
    for _, start, length in runs:
        for page in range(start, start + length):
            index, bit = divmod(page, 8)
            require(not (candidate[index] & (1 << bit)), 'duplicate or already writable queue page')
            candidate[index] |= 1 << bit

    # Independently enumerate the live System tree. Even a structurally valid queue
    # must not add a single page still owned by System or leave unexplained holes.
    protected = validate_live(t, replay, candidate, pages)
    bits[:] = candidate
    print('Pair deferred COW pages:', sum(n for _, _, n in runs),
          'protected System pages:', protected, flush=True)
