"""Host tests for the Pixel 9 vendor.img reader in vendor_firmware.py.

The reader is checked against a small ext4 image this file builds byte by
byte: two block groups, extent-mapped files with a hole, an uninitialized
extent and a depth-one extent tree, a second-group inode, a fast symlink and
metadata-checksum directory tails. No network, no factory image.
"""
import contextlib
import io
import os
import stat
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import vendor_firmware as vf  # noqa: E402

BLOCK = 4096
BLOCKS_PER_GROUP = 64
GROUPS = 2
INODES_PER_GROUP = 16
INODE_SIZE = 256
INODES_TOTAL = INODES_PER_GROUP * GROUPS
TOTAL_BLOCKS = BLOCKS_PER_GROUP * GROUPS
EXTENTS_FL = 0x80000

ROOT_INO, FIRMWARE_INO, FW_INO, HCD_INO, PROP_INO, LINK_INO, OTHER_INO = 2, 3, 4, 5, 6, 7, 17
DIR_FT, REG_FT, LINK_FT = 0x2, 0x1, 0x7


def extent_header(entries, depth, max_entries=4):
    """An ext4 extent header is twelve bytes: magic, entries, max, depth and
    the generation. An inode's block array holds four entries; a full block
    holds (4096 - 12) / 12 = 340."""
    return struct.pack("<HHHHI", 0xF30A, entries, max_entries, depth, 0)


def leaf_extent(logical, length, physical, initialized=True):
    return struct.pack("<IHHI", logical, length if initialized else length + 32768,
                       (physical >> 32) & 0xFFFF, physical & 0xFFFFFFFF)


def index_entry(logical, leaf):
    return struct.pack("<III", logical, leaf & 0xFFFFFFFF, (leaf >> 32) & 0xFFFFFFFF)


def dir_block(entries):
    """One directory block: the entries, then the metadata-checksum tail, a
    fake entry with inode 0 that covers the rest of the block."""
    block = bytearray(BLOCK)
    pos = 0
    for name, ino, file_type in entries:
        raw = name.encode()
        rec_len = (8 + len(raw) + 3) & ~3
        struct.pack_into("<IHBB", block, pos, ino, rec_len, len(raw), file_type)
        block[pos + 8:pos + 8 + len(raw)] = raw
        pos += rec_len
    assert BLOCK - pos >= 12, "the directory block is full"
    struct.pack_into("<IHBB", block, pos, 0, BLOCK - pos, 0, 0xDE)
    return bytes(block)


def build_image(path, wide=False):
    """Write a small ext4 image and return the expected file contents."""
    image = bytearray(TOTAL_BLOCKS * BLOCK)
    incompat = vf.INCOMPAT_FILETYPE | vf.INCOMPAT_EXTENTS | (vf.INCOMPAT_64BIT if wide else 0)
    sb = bytearray(1024)
    struct.pack_into("<I", sb, 0x00, INODES_TOTAL)
    struct.pack_into("<I", sb, 0x04, TOTAL_BLOCKS)
    struct.pack_into("<I", sb, 0x14, 0)
    struct.pack_into("<I", sb, 0x18, 2)
    struct.pack_into("<I", sb, 0x20, BLOCKS_PER_GROUP)
    struct.pack_into("<I", sb, 0x28, INODES_PER_GROUP)
    struct.pack_into("<H", sb, 0x38, vf.EXT4_MAGIC)
    struct.pack_into("<I", sb, 0x4C, 1)
    struct.pack_into("<H", sb, 0x58, INODE_SIZE)
    struct.pack_into("<I", sb, 0x60, incompat)
    struct.pack_into("<I", sb, 0x64, vf.RO_COMPAT_METADATA_CSUM)
    sb[0x78:0x78 + 6] = b"vendor"
    desc_size = 64 if wide else 32
    if wide:
        struct.pack_into("<H", sb, 0xFE, desc_size)
    image[1024:2048] = sb

    # Blocks 0 and 1 hold the superblock and the group descriptors; each group
    # then has a block bitmap, an inode bitmap and one inode-table block.
    tables = [4, 7]
    for group in range(GROUPS):
        off = BLOCK + group * desc_size
        struct.pack_into("<I", image, off + 0x08, tables[group])
        if wide:
            struct.pack_into("<I", image, off + 0x28, 0)
    next_block = [8]

    def take():
        block = next_block[0]
        next_block[0] += 1
        assert block < TOTAL_BLOCKS
        return block

    def put(data):
        block = take()
        image[block * BLOCK:block * BLOCK + len(data)] = data
        return block

    def write_inode(ino, mode, size, flags, block_bytes):
        group, index = divmod(ino - 1, INODES_PER_GROUP)
        off = tables[group] * BLOCK + index * INODE_SIZE
        raw = bytearray(INODE_SIZE)
        struct.pack_into("<H", raw, 0x00, mode)
        struct.pack_into("<I", raw, 0x04, size & 0xFFFFFFFF)
        struct.pack_into("<H", raw, 0x1A, 1)
        struct.pack_into("<I", raw, 0x20, flags)
        # The block array is a fixed 60 bytes: a shorter value (a fast
        # symlink, a one-entry extent tree) must be padded, or assigning it to
        # the slice would shrink the inode and the image with it.
        raw[0x28:0x28 + 60] = bytes(block_bytes[:60]).ljust(60, b"\0")
        if stat.S_ISREG(mode):
            struct.pack_into("<I", raw, 0x6C, size >> 32)
        assert len(raw) == INODE_SIZE
        image[off:off + INODE_SIZE] = raw
        assert len(image) == TOTAL_BLOCKS * BLOCK

    def dir_inode(ino, entries):
        block = put(dir_block(entries))
        write_inode(ino, stat.S_IFDIR | 0o755, BLOCK, EXTENTS_FL,
                    extent_header(1, 0) + leaf_extent(0, 1, block))

    # Root and the firmware directory.
    dir_inode(ROOT_INO, [(".", ROOT_INO, DIR_FT), ("..", ROOT_INO, DIR_FT),
                         ("firmware", FIRMWARE_INO, DIR_FT), ("build.prop", PROP_INO, REG_FT)])
    dir_inode(FIRMWARE_INO, [(".", FIRMWARE_INO, DIR_FT), ("..", ROOT_INO, DIR_FT),
                             ("fw_bcmdhd.bin", FW_INO, REG_FT), ("BCM.hcd", HCD_INO, REG_FT),
                             ("latest", LINK_INO, LINK_FT), ("other.bin", OTHER_INO, REG_FT)])

    # fw_bcmdhd.bin: an initialized block, a hole, an initialized block, an
    # uninitialized extent whose blocks hold junk, and a short last block.
    junk = put(b"\xff" * BLOCK)
    first = put(b"\xa5" * BLOCK)
    third = put(b"\x5a" * BLOCK)
    last = put(b"\x42" * BLOCK)
    fw_size = 4 * BLOCK + 100
    fw = (b"\xa5" * BLOCK + bytes(BLOCK) + b"\x5a" * BLOCK + bytes(BLOCK) + b"\x42" * 100)
    assert len(fw) == fw_size
    write_inode(FW_INO, stat.S_IFREG | 0o644, fw_size, EXTENTS_FL,
                extent_header(4, 0) + leaf_extent(0, 1, first) + leaf_extent(2, 1, third)
                + leaf_extent(3, 1, junk, initialized=False) + leaf_extent(4, 1, last))

    # BCM.hcd: a depth-one tree, the inode pointing at a leaf block.
    hcd_size = 2 * BLOCK - 7
    hcd = (b"\x11" * BLOCK + b"\x22" * BLOCK)[:hcd_size]
    data_a, data_b = put(b"\x11" * BLOCK), put(b"\x22" * BLOCK)
    leaf = put(extent_header(1, 0, 340) + leaf_extent(0, 2, data_a))
    write_inode(HCD_INO, stat.S_IFREG | 0o644, hcd_size, EXTENTS_FL,
                extent_header(1, 1) + index_entry(0, leaf))

    # A small file in the root and one in the second block group.
    prop = b"ro.build.id=CP4A.261205.008.B2\n"
    prop_block = put(prop + bytes(BLOCK - len(prop)))
    write_inode(PROP_INO, stat.S_IFREG | 0o644, len(prop), EXTENTS_FL,
                extent_header(1, 0) + leaf_extent(0, 1, prop_block))
    other = b"0123456789"
    other_block = put(other + bytes(BLOCK - len(other)))
    write_inode(OTHER_INO, stat.S_IFREG | 0o644, len(other), EXTENTS_FL,
                extent_header(1, 0) + leaf_extent(0, 1, other_block))

    # A fast symlink: the target sits in the inode's block array.
    target = b"fw_bcmdhd.bin"
    write_inode(LINK_INO, stat.S_IFLNK | 0o777, len(target), 0, target)

    Path(path).write_bytes(bytes(image))
    return {
        "firmware/fw_bcmdhd.bin": fw,
        "firmware/BCM.hcd": hcd,
        "firmware/latest": target,
        "firmware/other.bin": other,
        "build.prop": prop,
    }


class VendorFirmwareTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.image = os.path.join(self.dir.name, "vendor.img")
        self.expected = build_image(self.image)

    def test_list_reports_every_file_with_its_size(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            listed = vf.list_files(self.image, [])
        self.assertEqual(dict(listed), {path: len(data) for path, data in self.expected.items()})
        self.assertIn("'vendor'", out.getvalue())

    def test_patterns_select_a_subset(self):
        with contextlib.redirect_stdout(io.StringIO()):
            listed = vf.list_files(self.image, ["*.hcd", "firmware/fw_*"])
        self.assertEqual(sorted(path for path, _ in listed),
                         ["firmware/BCM.hcd", "firmware/fw_bcmdhd.bin"])

    def test_extract_writes_the_bytes_the_inode_describes(self):
        out = os.path.join(self.dir.name, "out")
        with contextlib.redirect_stdout(io.StringIO()):
            written = vf.extract_files(self.image, out, [])
        self.assertEqual(dict(written), {path: len(data) for path, data in self.expected.items()})
        for path, data in self.expected.items():
            self.assertEqual(Path(out, path).read_bytes(), data, path)

    def test_hole_and_uninitialized_extent_read_as_zeros(self):
        with vf.Ext4(self.image) as fs:
            data = fs.read_data(fs.inode(FW_INO))
        self.assertEqual(data[BLOCK:2 * BLOCK], bytes(BLOCK), "the hole is zeros")
        self.assertEqual(data[3 * BLOCK:4 * BLOCK], bytes(BLOCK), "the uninitialized extent is zeros")
        self.assertEqual(data[:BLOCK], b"\xa5" * BLOCK)
        self.assertEqual(len(data), 4 * BLOCK + 100)

    def test_depth_one_extent_tree(self):
        with vf.Ext4(self.image) as fs:
            data = fs.read_data(fs.inode(HCD_INO))
        self.assertEqual(data, self.expected["firmware/BCM.hcd"])

    def test_inode_in_the_second_block_group(self):
        with vf.Ext4(self.image) as fs:
            inode = fs.inode(OTHER_INO)
            self.assertEqual(fs.read_data(inode), b"0123456789")

    def test_fast_symlink(self):
        with vf.Ext4(self.image) as fs:
            self.assertEqual(fs.read_link(fs.inode(LINK_INO)), "fw_bcmdhd.bin")

    def test_wide_group_descriptors(self):
        wide = os.path.join(self.dir.name, "wide.img")
        expected = build_image(wide, wide=True)
        with contextlib.redirect_stdout(io.StringIO()):
            listed = vf.list_files(wide, [])
        self.assertEqual(dict(listed), {path: len(data) for path, data in expected.items()})

    def test_directories_are_listed_but_not_extracted(self):
        with vf.Ext4(self.image) as fs:
            paths = [path for path, _ in fs.walk()]
        self.assertIn("firmware/", paths)
        out = os.path.join(self.dir.name, "out")
        with contextlib.redirect_stdout(io.StringIO()):
            vf.extract_files(self.image, out, [])
        self.assertFalse(Path(out, "firmware").is_dir() and not any(Path(out, "firmware").iterdir()))

    def test_rejects_a_file_that_is_not_ext4(self):
        other = os.path.join(self.dir.name, "other.img")
        Path(other).write_bytes(bytes(64 * 1024))
        with self.assertRaises(vf.Ext4Error):
            vf.Ext4(other)

    def test_rejects_a_read_past_the_end(self):
        with vf.Ext4(self.image) as fs:
            with self.assertRaises(vf.Ext4Error):
                fs._read(fs.size, 4)

    def test_extract_refuses_a_file_above_the_limit(self):
        with self.assertRaises(vf.Ext4Error):
            vf.extract_files(self.image, os.path.join(self.dir.name, "out"), [], max_bytes=8)


if __name__ == "__main__":
    unittest.main()
