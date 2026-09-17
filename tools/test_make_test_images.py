"""make_test_images の単体テスト。 実行: python -m unittest (tools/ で)"""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))

import make_test_images as m  # noqa: E402


def checker_u8(w: int, h: int) -> np.ndarray:
    yy, xx = np.indices((h, w))
    v = np.where((xx + yy) % 2 == 1, 255, 0).astype(np.uint8)
    return np.repeat(v[:, :, None], 3, axis=2)


class SrgbLinearTest(unittest.TestCase):
    def test_roundtrip_all_u8_values(self):
        values = np.arange(256, dtype=np.uint8)
        back = m.float_to_u8(m.linear_to_srgb(m.srgb_to_linear(m.u8_to_float(values))))
        np.testing.assert_array_equal(back, values)

    def test_roundtrip_float_error(self):
        x = np.linspace(0.0, 1.0, 10001)
        err = np.abs(m.linear_to_srgb(m.srgb_to_linear(x)) - x)
        self.assertLess(err.max(), 1e-12)

    def test_known_values(self):
        self.assertAlmostEqual(float(m.srgb_to_linear(0.0)), 0.0)
        self.assertAlmostEqual(float(m.srgb_to_linear(1.0)), 1.0)
        # piecewise の境界付近で連続であること
        lo = float(m.srgb_to_linear(0.04045))
        hi = float(m.srgb_to_linear(0.04045 + 1e-9))
        self.assertAlmostEqual(lo, hi, places=6)
        # sRGB 0.5 は linear 約 0.214
        self.assertAlmostEqual(float(m.srgb_to_linear(0.5)), 0.21404114, places=6)


class DownsampleTest(unittest.TestCase):
    def test_checker_linear_ssaa_is_about_188(self):
        out = m.ssaa_linear_2x(checker_u8(8, 6))
        self.assertEqual(out.shape, (3, 4, 3))
        self.assertTrue(np.all(np.abs(out.astype(int) - 188) <= 1), out)

    def test_checker_srgbspace_ssaa_is_127_or_128(self):
        out = m.ssaa_srgbspace_2x(checker_u8(8, 6))
        self.assertTrue(np.all((out == 127) | (out == 128)), out)

    def test_odd_size_rejected(self):
        with self.assertRaises(ValueError):
            m.box_downsample_2x(np.zeros((3, 4, 3)))

    def test_bilinear_output_size_and_flat_color(self):
        img = np.full((1080, 1920, 3), 0.25)
        out = m.bilinear_resize(img, 1280, 720)
        self.assertEqual(out.shape, (720, 1280, 3))
        np.testing.assert_allclose(out, 0.25)


class InputSizeValidationTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def _png(self, name: str, size: tuple[int, int], mode: str = "RGB") -> Path:
        path = self.tmp / name
        Image.new(mode, size).save(path)
        return path

    def test_load_rgb_rejects_wrong_size(self):
        path = self._png("a.png", (1279, 800))
        with self.assertRaises(ValueError):
            m.load_rgb(path, m.NATIVE_SIZE, "--native")

    def test_load_rgb_drops_alpha(self):
        path = self._png("a.png", m.NATIVE_SIZE, mode="RGBA")
        arr = m.load_rgb(path, m.NATIVE_SIZE, "--native")
        self.assertEqual(arr.shape, (800, 1280, 3))

    def test_compare_rejects_wrong_hidpi_size(self):
        native = self._png("a.png", m.NATIVE_SIZE)
        hidpi = self._png("b.png", (1920, 1200))
        out = self.tmp / "out"
        rc = m.main(["compare", "--native", str(native), "--hidpi", str(hidpi), "--out", str(out)])
        self.assertEqual(rc, 2)
        self.assertFalse(out.exists())

    def test_compare_writes_rgb_outputs(self):
        native = self._png("a.png", m.NATIVE_SIZE)
        hidpi = self._png("b.png", m.HIDPI_SIZE)
        fhd = self._png("c.png", m.FHD_SIZE)
        out = self.tmp / "out"
        rc = m.main([
            "compare", "--native", str(native), "--hidpi", str(hidpi), "--fhd", str(fhd), "--out", str(out),
        ])
        self.assertEqual(rc, 0)
        expected = {
            "A_native_1280x800.png": (1280, 800),
            "B_ssaa_linear_2560x1600_to_1280x800.png": (1280, 800),
            "D_ssaa_srgbspace.png": (1280, 800),
            "C_1920x1080_to_1280x720.png": (1280, 720),
        }
        for name, size in expected.items():
            with Image.open(out / name) as im:
                self.assertEqual(im.mode, "RGB", name)
                self.assertEqual(im.size, size, name)


if __name__ == "__main__":
    unittest.main()
