import struct
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(ROOT / "tools"))
import phone_image  # noqa: E402
import vbmeta  # noqa: E402


def signed_shaped_image() -> bytes:
    descriptor = phone_image.avb_hash_descriptor(b"stock boot", bytes(32))
    key = bytes(range(256)) * 4
    auxiliary = descriptor + key
    auxiliary += bytes(-len(auxiliary) % 64)
    auth = bytes(range(256)) * 2 + bytes(64)
    fields = (
        1, 0, len(auth), len(auxiliary), 2,
        0, 32, 32, 512,
        len(descriptor), len(key), len(descriptor) + len(key), 0,
        0, len(descriptor), 1796428800, 0, 0,
    )
    header = b"AVB0" + struct.pack(vbmeta.FIELDS, *fields)
    header += b"test metadata".ljust(48, b"\0") + bytes(80)
    assert len(header) == vbmeta.HEADER
    image = header + auth + auxiliary
    return image + bytes(-len(image) % 4096)


class UnlockedVbmeta(unittest.TestCase):
    def test_preserves_descriptors_rollback_and_release(self):
        stock = signed_shaped_image()
        before = struct.unpack_from(vbmeta.FIELDS, stock, 4)
        stock_aux = stock[vbmeta.HEADER + before[2]:vbmeta.HEADER + before[2] + before[3]]
        out = vbmeta.unlocked_vbmeta(stock)
        after = struct.unpack_from(vbmeta.FIELDS, out, 4)

        self.assertEqual(len(out), len(stock))
        self.assertEqual(out[:4], b"AVB0")
        self.assertEqual(after[2], 0)
        self.assertEqual(after[4], 0)
        self.assertEqual(after[5:13], (0,) * 8)
        self.assertEqual(after[13:16], before[13:16])
        self.assertEqual(after[16], 3)
        self.assertEqual(after[17], before[17])
        self.assertEqual(out[128:vbmeta.HEADER], stock[128:vbmeta.HEADER])
        self.assertEqual(out[vbmeta.HEADER:vbmeta.HEADER + after[3]], stock_aux)
        self.assertEqual(out[vbmeta.HEADER + after[3]:], bytes(len(out) - vbmeta.HEADER - after[3]))

    def test_rejects_malformed_or_already_unsigned_input(self):
        for image in (b"", b"AVB0" + bytes(100), signed_shaped_image()[:300]):
            with self.subTest(length=len(image)), self.assertRaises(ValueError):
                vbmeta.unlocked_vbmeta(image)
        unsigned = bytearray(signed_shaped_image())
        struct.pack_into(">I", unsigned, 28, 0)
        with self.assertRaisesRegex(ValueError, "signed"):
            vbmeta.unlocked_vbmeta(unsigned)

    def test_factory_signature_is_checked_when_present(self):
        stock_path = ROOT / "build/tokay/stock/vbmeta.img"
        if not stock_path.is_file():
            self.skipTest("fetched Pixel 9 factory vbmeta not present")
        stock = stock_path.read_bytes()
        said = phone_image.avb_verify(stock)
        self.assertEqual(said["key_sha256"], "acb5a4dd184e2c44cfa6a53d2d5c5e8674c9498a59f8ae8019942ac1fceb1e6c")
        out = vbmeta.unlocked_vbmeta(stock)
        fields = struct.unpack_from(vbmeta.FIELDS, out, 4)
        self.assertEqual((fields[2], fields[4], fields[15], fields[16]), (0, 0, said["rollback_index"], 3))


if __name__ == "__main__":
    unittest.main()
