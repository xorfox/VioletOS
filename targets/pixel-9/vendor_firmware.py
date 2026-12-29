"""List and extract files from a Pixel factory image's vendor.img.

    python3 targets/pixel-9/vendor_firmware.py fetch URL OUT
    python3 targets/pixel-9/vendor_firmware.py list IMAGE [PATTERN ...]
    python3 targets/pixel-9/vendor_firmware.py extract IMAGE OUT_DIR [PATTERN ...]

The Pixel 9's Wi-Fi and Bluetooth firmware lives in the stock /vendor
partition, which VioletOS cannot read at runtime (the UFS host does not
complete a transfer yet), so it has to be embedded in the boot image. This
tool gets it out of the factory image.

vendor.img is a plain ext4 filesystem, not a sparse image: measured on the
first megabyte of the member of tokay-cp4a.261205.008.b2 it has the volume
name "vendor", 4096-byte blocks, extents and metadata checksums. It is
deflated inside the factory zip, so unlike boot.img it cannot be reached with
HTTP range requests; `fetch` inflates the whole member (about 540 MB of
download, 1.1 GB on disk).

PATTERNs are fnmatch patterns matched against the whole path, for example
'*bcmdhd*' or '*.hcd'. With no pattern every file is listed or extracted.
"""
import argparse
import fnmatch
import io
import os
import stat
import struct
import sys
import urllib.request
import zipfile
from pathlib import Path

SUPERBLOCK_OFFSET = 1024
EXT4_MAGIC = 0xEF53
INCOMPAT_FILETYPE = 0x2
INCOMPAT_EXTENTS = 0x40
INCOMPAT_64BIT = 0x80
RO_COMPAT_METADATA_CSUM = 0x400
EXTENTS_FL = 0x80000
INLINE_DATA_FL = 0x10000000
EXTENT_MAGIC = 0xF30A
# An extent length above this marks an uninitialized extent, which reads as
# zeros; the real length is the value minus 32768.
EXTENT_UNINITIALIZED = 32768
# Nothing in the radio firmware is this large; refuse rather than fill memory.
DEFAULT_MAX_BYTES = 64 * 1024 * 1024


class Ext4Error(Exception):
    pass


def _u16(b, off):
    return struct.unpack_from("<H", b, off)[0]


def _u32(b, off):
    return struct.unpack_from("<I", b, off)[0]


class Inode:
    __slots__ = ("ino", "mode", "size", "flags", "block")

    def __init__(self, ino, mode, size, flags, block):
        self.ino, self.mode, self.size, self.flags, self.block = ino, mode, size, flags, block

    @property
    def is_dir(self):
        return stat.S_ISDIR(self.mode)

    @property
    def is_reg(self):
        return stat.S_ISREG(self.mode)

    @property
    def is_link(self):
        return stat.S_ISLNK(self.mode)


class Ext4:
    """A read-only ext4 reader for extent-mapped files and directories."""

    def __init__(self, path):
        self.path = Path(path)
        self.f = open(self.path, "rb")
        try:
            self._load_superblock()
        except Exception:
            self.f.close()
            raise

    def _load_superblock(self):
        self.size = self.path.stat().st_size
        sb = self._read(SUPERBLOCK_OFFSET, 1024)
        if _u16(sb, 0x38) != EXT4_MAGIC:
            raise Ext4Error(f"{self.path} is not an ext4 filesystem")
        self.inodes_count = _u32(sb, 0x00)
        self.blocks_count = _u32(sb, 0x04) | (_u32(sb, 0x150) << 32)
        self.first_data_block = _u32(sb, 0x14)
        self.block_size = 1024 << _u32(sb, 0x18)
        self.blocks_per_group = _u32(sb, 0x20)
        self.inodes_per_group = _u32(sb, 0x28)
        self.inode_size = _u16(sb, 0x58)
        self.incompat = _u32(sb, 0x60)
        self.ro_compat = _u32(sb, 0x64)
        self.desc_size = _u16(sb, 0xFE) if self.incompat & INCOMPAT_64BIT else 32
        self.volume_name = sb[0x78:0x88].split(b"\0", 1)[0].decode("utf-8", "replace")
        if not (self.incompat & INCOMPAT_EXTENTS):
            raise Ext4Error(f"{self.path} has no extents feature; this reader needs it")
        if not self.block_size or self.block_size > 65536 or self.inode_size < 128:
            raise Ext4Error(f"{self.path} has an implausible block or inode size")

    def close(self):
        self.f.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def _read(self, offset, length):
        if offset < 0 or length < 0 or offset + length > self.size:
            raise Ext4Error(f"read of {length} bytes at {offset:#x} is outside {self.path}")
        self.f.seek(offset)
        data = self.f.read(length)
        if len(data) != length:
            raise Ext4Error(f"short read at {offset:#x}")
        return data

    def _block(self, number):
        return self._read(number * self.block_size, self.block_size)

    def _group_inode_table(self, group):
        off = (self.first_data_block + 1) * self.block_size + group * self.desc_size
        desc = self._read(off, self.desc_size)
        table = _u32(desc, 0x08)
        if self.desc_size >= 64:
            table |= _u32(desc, 0x28) << 32
        return table

    def inode(self, ino):
        if ino < 1 or ino > self.inodes_count:
            raise Ext4Error(f"inode {ino} is outside the filesystem")
        group, index = divmod(ino - 1, self.inodes_per_group)
        table = self._group_inode_table(group)
        raw = self._read(table * self.block_size + index * self.inode_size, self.inode_size)
        mode = _u16(raw, 0x00)
        size = _u32(raw, 0x04)
        if stat.S_ISREG(mode):
            size |= _u32(raw, 0x6C) << 32
        return Inode(ino, mode, size, _u32(raw, 0x20), raw[0x28:0x64])

    def _extents(self, node, out, depth_left=8):
        magic, entries, _max, depth = struct.unpack_from("<HHHH", node, 0)
        if magic != EXTENT_MAGIC:
            raise Ext4Error("bad extent header")
        if depth_left <= 0:
            raise Ext4Error("extent tree is deeper than this reader walks")
        for i in range(entries):
            off = 12 + 12 * i
            if depth == 0:
                logical, length, start_hi, start_lo = struct.unpack_from("<IHHI", node, off)
                initialized = length <= EXTENT_UNINITIALIZED
                if not initialized:
                    length -= EXTENT_UNINITIALIZED
                out.append((logical, length, start_lo | (start_hi << 32), initialized))
            else:
                _logical, leaf_lo, leaf_hi = struct.unpack_from("<III", node, off)
                self._extents(self._block(leaf_lo | (leaf_hi << 32)), out, depth_left - 1)
        return out

    def read_data(self, inode, limit=None):
        """The inode's bytes: extent-mapped, with holes and uninitialized
        extents reading as zeros, truncated to the inode's size."""
        if inode.flags & INLINE_DATA_FL:
            raise Ext4Error(f"inode {inode.ino} stores its data inline; not supported")
        if not inode.flags & EXTENTS_FL:
            raise Ext4Error(f"inode {inode.ino} is not extent-mapped; not supported")
        size = inode.size if limit is None else min(inode.size, limit)
        blocks = (size + self.block_size - 1) // self.block_size
        mapping = {}
        for logical, length, physical, initialized in self._extents(inode.block, []):
            for i in range(length):
                if logical + i < blocks:
                    mapping[logical + i] = physical + i if initialized else 0
        data = bytearray()
        for number in range(blocks):
            physical = mapping.get(number)
            data += self._block(physical) if physical else bytes(self.block_size)
        return bytes(data[:size])

    def read_dir(self, inode):
        raw = self.read_data(inode)
        entries = []
        for base in range(0, len(raw), self.block_size):
            block = raw[base:base + self.block_size]
            pos = 0
            while pos + 8 <= len(block):
                ino, rec_len, name_len, file_type = struct.unpack_from("<IHBB", block, pos)
                if rec_len < 8 or pos + rec_len > len(block):
                    break
                if ino:
                    name = block[pos + 8:pos + 8 + name_len].decode("utf-8", "replace")
                    entries.append((name, ino, file_type))
                pos += rec_len
        return entries

    def read_link(self, inode):
        if inode.size < 60 and not inode.flags & EXTENTS_FL:
            return inode.block[:inode.size].decode("utf-8", "replace")
        return self.read_data(inode).decode("utf-8", "replace")

    def walk(self):
        """(path, inode) for every file and directory below the root, root
        excluded. Directories end in '/'."""
        stack = [(2, "")]
        while stack:
            ino, prefix = stack.pop()
            for name, child, _file_type in self.read_dir(self.inode(ino)):
                if name in (".", ".."):
                    continue
                inode = self.inode(child)
                path = f"{prefix}{name}"
                if inode.is_dir:
                    yield path + "/", inode
                    stack.append((child, path + "/"))
                else:
                    yield path, inode


class _Range(io.RawIOBase):
    """A seekable HTTP range reader, as fetch_stock.py uses."""

    def __init__(self, url, base=0, size=None):
        self.url, self.base, self.pos = url, base, 0
        if size is None:
            head = urllib.request.urlopen(urllib.request.Request(url, method="HEAD"))
            size = int(head.headers["Content-Length"])
        self.size, self.fetched = size, 0

    def seekable(self):
        return True

    def readable(self):
        return True

    def tell(self):
        return self.pos

    def seek(self, offset, whence=0):
        self.pos = offset if whence == 0 else self.pos + offset if whence == 1 else self.size + offset
        return self.pos

    def read(self, count=-1):
        if count < 0 or self.pos + count > self.size:
            count = self.size - self.pos
        if count <= 0:
            return b""
        start = self.base + self.pos
        request = urllib.request.Request(self.url, headers={"Range": f"bytes={start}-{start + count - 1}"})
        data = urllib.request.urlopen(request, timeout=300).read()
        self.pos += len(data)
        self.fetched += len(data)
        return data

    def readinto(self, buffer):
        data = self.read(len(buffer))
        buffer[:len(data)] = data
        return len(data)


def fetch_vendor_image(url, out):
    """Inflate vendor.img out of a factory zip into `out`."""
    outer_raw = _Range(url)
    outer = zipfile.ZipFile(io.BufferedReader(outer_raw, 1 << 20))
    inner_info = next(i for i in outer.infolist() if i.filename.endswith(".zip") and "image-" in i.filename)
    if inner_info.compress_type != 0:
        raise SystemExit("pixel-9: the inner image zip is compressed; range reading will not work")
    outer_raw.seek(inner_info.header_offset)
    header = outer_raw.read(30)
    start = (inner_info.header_offset + 30 + int.from_bytes(header[26:28], "little")
             + int.from_bytes(header[28:30], "little"))
    inner_raw = _Range(url, base=start, size=inner_info.file_size)
    inner = zipfile.ZipFile(io.BufferedReader(inner_raw, 1 << 20))
    info = inner.getinfo("vendor.img")
    out = Path(out)
    out.parent.mkdir(parents=True, exist_ok=True)
    with inner.open(info) as source, open(out, "wb") as sink:
        while True:
            chunk = source.read(1 << 22)
            if not chunk:
                break
            sink.write(chunk)
    print(f"wrote {out} ({out.stat().st_size:,} bytes) from {info.compress_size:,} compressed")
    return out


def _matches(path, patterns):
    return not patterns or any(fnmatch.fnmatch(path, pattern) for pattern in patterns)


def _selected(fs, patterns):
    for path, inode in fs.walk():
        if not inode.is_dir and _matches(path, patterns):
            yield path, inode


def list_files(image, patterns):
    with Ext4(image) as fs:
        print(f"{image}: volume {fs.volume_name!r}, {fs.blocks_count} blocks of {fs.block_size} bytes, "
              f"{fs.inodes_count} inodes")
        return [(path, inode.size) for path, inode in _selected(fs, patterns)]


def extract_files(image, out_dir, patterns, max_bytes=DEFAULT_MAX_BYTES):
    out_dir = Path(out_dir)
    written = []
    with Ext4(image) as fs:
        for path, inode in _selected(fs, patterns):
            if inode.size > max_bytes:
                raise Ext4Error(f"{path} is {inode.size} bytes, above the {max_bytes} byte limit")
            relative = path.lstrip("/")
            if not relative or ".." in Path(relative).parts:
                raise Ext4Error(f"refusing to write {path!r} outside {out_dir}")
            target = out_dir / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            data = fs.read_data(inode) if inode.is_reg else fs.read_link(inode).encode()
            target.write_bytes(data)
            written.append((path, len(data)))
    return written


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    fetch = sub.add_parser("fetch", help="inflate vendor.img out of a factory zip")
    fetch.add_argument("url")
    fetch.add_argument("out")
    listing = sub.add_parser("list", help="list files in a vendor.img")
    listing.add_argument("image")
    listing.add_argument("patterns", nargs="*")
    extract = sub.add_parser("extract", help="write matching files out of a vendor.img")
    extract.add_argument("image")
    extract.add_argument("out_dir")
    extract.add_argument("patterns", nargs="*")
    extract.add_argument("--max-bytes", type=int, default=DEFAULT_MAX_BYTES)
    args = parser.parse_args()
    if args.command == "fetch":
        fetch_vendor_image(args.url, args.out)
        return
    try:
        if args.command == "list":
            for path, size in list_files(args.image, args.patterns):
                print(f"{size:>12}  {path}")
        else:
            for path, size in extract_files(args.image, args.out_dir, args.patterns, args.max_bytes):
                print(f"{size:>12}  {path}")
    except Ext4Error as error:
        sys.exit(f"pixel-9: {error}")


if __name__ == "__main__":
    main()
