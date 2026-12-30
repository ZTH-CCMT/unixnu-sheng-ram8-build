"""Expand a packed file into a new private sparse file."""

def expand(codec, packed, raw, size):
    logical, regions = codec.regions(packed.read_bytes())
    if logical != size:
        raise ValueError('incorrect size after packing')
    end = 0
    with raw.open('xb') as handle:
        handle.truncate(logical)
        for offset, data in regions:
            if offset < end or offset % 4096 or not data or len(data) % 4096 or offset + len(data) > logical:
                raise ValueError('bad image extent')
            handle.seek(offset)
            handle.write(data)
            end = offset + len(data)
        if not end:
            raise ValueError('no APFS extents')
