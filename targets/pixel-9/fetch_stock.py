"""Fetch single files from a Pixel factory image without downloading all of it.

    python3 targets/pixel-9/fetch_stock.py URL OUT_DIR NAME [NAME ...]

URL is a factory zip from https://developers.google.com/android/images, for
example the build the test handset runs:
  https://dl.google.com/dl/android/aosp/tokay-cp4a.261205.008.b2-factory-47c089b6.zip
NAME is a member of the inner image zip: boot.img, vendor_kernel_boot.img,
dtbo.img, vendor_boot.img, init_boot.img and so on. The inner zip is stored
uncompressed in the outer one, so HTTP range requests reach its members
directly: boot.img costs about 15 MB of a 4.3 GB download.
"""
import io, sys, urllib.request, zipfile
URL = sys.argv[1]; OUT = sys.argv[2]; WANT = sys.argv[3:]
class Range(io.RawIOBase):
    def __init__(self, url, base=0, size=None):
        self.url, self.base, self.pos = url, base, 0
        if size is None:
            r = urllib.request.urlopen(urllib.request.Request(url, method="HEAD")); size = int(r.headers["Content-Length"])
        self.size = size; self.fetched = 0
    def seekable(self): return True
    def readable(self): return True
    def tell(self): return self.pos
    def seek(self, off, whence=0):
        self.pos = off if whence == 0 else self.pos + off if whence == 1 else self.size + off
        return self.pos
    def read(self, n=-1):
        if n < 0 or self.pos + n > self.size: n = self.size - self.pos
        if n <= 0: return b""
        a = self.base + self.pos
        req = urllib.request.Request(self.url, headers={"Range": f"bytes={a}-{a+n-1}"})
        data = urllib.request.urlopen(req, timeout=120).read()
        self.pos += len(data); self.fetched += len(data)
        return data
    def readinto(self, b):
        d = self.read(len(b)); b[:len(d)] = d; return len(d)
outer_raw = Range(URL)
print("outer size", outer_raw.size)
outer = zipfile.ZipFile(io.BufferedReader(outer_raw, 1 << 20))
for i in outer.infolist(): print("outer:", i.filename, i.file_size, "stored" if i.compress_type == 0 else "deflated")
inner_info = next(i for i in outer.infolist() if i.filename.endswith(".zip") and "image-" in i.filename)
assert inner_info.compress_type == 0, "inner zip is compressed; range reading will not work"
# Data offset of a stored member: local header (30 bytes + name + extra) after header_offset.
outer_raw.seek(inner_info.header_offset); lh = outer_raw.read(30)
start = inner_info.header_offset + 30 + int.from_bytes(lh[26:28], "little") + int.from_bytes(lh[28:30], "little")
inner_raw = Range(URL, base=start, size=inner_info.file_size)
inner = zipfile.ZipFile(io.BufferedReader(inner_raw, 1 << 20))
for i in inner.infolist(): print("inner:", i.filename, i.file_size)
for name in WANT:
    data = inner.read(name); open(f"{OUT}/{name}", "wb").write(data); print("saved", name, len(data))
print("bytes fetched:", outer_raw.fetched + inner_raw.fetched)
