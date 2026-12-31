"""Regression for deferred extent releases and single-page ghosts, without a disk."""
import struct
import unittest
from types import SimpleNamespace

from main_free_queue import MAIN_QUEUE, VALUES_END, include_deferred, main_runs

PAGES = 32


def transaction():
    sm = bytearray(4096)
    struct.pack_into('<QQQ', sm, MAIN_QUEUE, 4, 51, 8)
    # An independent pool queue must never grant a write to a main-device page.
    struct.pack_into('<QQQ', sm, MAIN_QUEUE - 40, 1, 52, 8)
    node = bytearray(4096)
    struct.pack_into('<QQIIHHIHH', node, 8, 51, 10, 0x80000002, 9, 7, 0, 2, 0, 32)
    struct.pack_into('<IIIIIIQQ', node, VALUES_END, 14, 4096, 16, 8, 16, 8, 2, 1)
    struct.pack_into('<HHHH', node, 56, 0, 8, 16, 0xffff)
    struct.pack_into('<QQQQ', node, 88, 8, 1, 9, 17)
    struct.pack_into('<Q', node, VALUES_END - 8, 3)
    sb = struct.pack('<HQ', 1, 26)
    return SimpleNamespace(sm=sm, objects={51: node, 52: bytearray(4096)}, old_xid=10,
                           volumes=lambda: [(0, 9, 0, sb)], source=None)


class QueueTest(unittest.TestCase):
    def setUp(self):
        self.old, self.new = transaction(), transaction()
        self.bits = bytearray([1, 0, 0, 128])  # checkpoint and one ordinary free page
        self.volume = SimpleNamespace(metadata=lambda: [4], extents=[(5, 12), (18, 13)])
        self.t = SimpleNamespace(APSB_ROLE=0, APSB_ALLOC=2,
                                 Volume=lambda *_: self.volume,
                                 u64=lambda sb, at: struct.unpack_from('<Q', sb, at)[0])

    def apply(self):
        include_deferred(self.t, self.old, self.new, self.bits, PAGES)

    def rejected(self):
        before = self.bits[:]
        with self.assertRaises(ValueError):
            self.apply()
        self.assertEqual(self.bits, before)

    def test_deferred_then_reused(self):
        self.assertEqual(main_runs(self.new, PAGES), [(8, 1, 3), (9, 17, 1)])
        self.apply()
        self.assertEqual(self.bits, bytes([15, 0, 2, 128]))

    def test_corrupt_leaf(self):
        for fmt, offset, bad in [('Q', 8, 52), ('I', 28, 7), ('H', 34, 1),
                                 ('H', 42, 4), ('H', 56, 4000), ('H', 58, 0),
                                 ('Q', 88, 11), ('Q', 96, 31), ('Q', 112, 32),
                                 ('Q', VALUES_END - 8, 0), ('Q', VALUES_END + 24, 3)]:
            with self.subTest(offset=offset):
                tx = transaction()
                struct.pack_into('<' + fmt, tx.objects[51], offset, bad)
                with self.assertRaises(ValueError):
                    main_runs(tx, PAGES)

    def test_queue_count(self):
        struct.pack_into('<Q', self.new.sm, MAIN_QUEUE, 3)
        self.rejected()

    def test_queue_changed_on_pairing(self):
        struct.pack_into('<Q', self.new.objects[51], 112, 18)
        self.rejected()

    def test_duplicate_release(self):
        for tx in [self.old, self.new]:
            struct.pack_into('<Q', tx.objects[51], 112, 2)
        self.rejected()

    def test_live_page_with_unchanged_total(self):
        for tx in [self.old, self.new]:
            struct.pack_into('<Q', tx.objects[51], 112, 18)
        self.rejected()

    def test_missing_release(self):
        for tx in [self.old, self.new]:
            struct.pack_into('<QQQ', tx.sm, MAIN_QUEUE, 0, 0, 0)
        self.rejected()

    def test_duplicate_extent(self):
        self.volume.extents = [(4, 12), (18, 13)]
        self.rejected()

    def test_already_writable(self):
        self.bits[0] |= 2
        self.rejected()


if __name__ == '__main__':
    unittest.main(verbosity=2)
