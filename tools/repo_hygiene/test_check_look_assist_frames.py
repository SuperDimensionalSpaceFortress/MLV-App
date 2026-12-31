"""Synthetic image controls for the local Look Assist rendered-frame check."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "profiling"))
from check_look_assist_frames import failures, measure

try:
    from PIL import Image
except ImportError:
    Image = None


def frame(mean=50, dark=0.1, bright=0.02, aspect=2.4, rgb=(180, 185, 177)):
    result = dict(mean=mean, dark=dark, bright=bright, aspect=aspect)
    if rgb is not None:
        result["rgb"] = rgb
    return result


class LookAssistFrames(unittest.TestCase):
    @unittest.skipIf(Image is None, "install Pillow for the PNG integration check")
    def test_exact_neutral_drift_for_fractional_means(self):
        from io import BytesIO

        def patch(red, extra=0):
            image = Image.new("RGB", (3, 1))
            image.putdata([(v + red + (extra if i == 0 else 0), v, v)
                           for i, v in enumerate((58, 59, 59))])
            data = BytesIO()
            image.save(data, format="PNG")
            with Image.open(data) as png:
                return measure(png, neutral=(0, 0, 3, 1))

        self.assertEqual([], failures(patch(0), patch(6)))
        self.assertEqual(["neutral channel drift"], failures(patch(0), patch(6, 1)))

    def test_luma_and_aspect_limits_are_inclusive(self):
        ref = frame(mean=25.5, aspect=1)
        for mean, aspect in ((30.6, 1.01), (20.4, 0.99)):
            self.assertEqual([], failures(ref, frame(mean=mean, aspect=aspect)))
        for mean, aspect in ((30.61, 1.0101), (20.39, 0.9899)):
            self.assertEqual(["content aspect mismatch", "mean luma drift"],
                             failures(ref, frame(mean=mean, aspect=aspect)))

    @unittest.skipIf(Image is None, "install Pillow for the PNG integration check")
    def test_integer_pixel_sums_at_luma_and_aspect_limits(self):
        def gray(width, height, total):
            base, extra = divmod(total, width * height)
            img = Image.new("RGB", (width, height))
            img.putdata([(base + (i < extra),) * 3 for i in range(width * height)])
            img.format = "PNG"
            return measure(img)

        ref = gray(10, 10, 2550)
        self.assertEqual([], failures(ref, gray(10, 10, 3060)))
        self.assertEqual(["mean luma drift"], failures(ref, gray(10, 10, 3061)))
        self.assertEqual([], failures(ref, gray(101, 100, 10100 * 26)))
        self.assertEqual(["content aspect mismatch"], failures(ref, gray(102, 100, 10200 * 26)))

    def test_equal_loss_limits_pass_and_an_extra_pixel_fails(self):
        ref = frame(dark=0.15, bright=0.06)
        self.assertEqual([], failures(ref, frame(dark=0.20, bright=0.07)))
        self.assertEqual(["shadow loss", "highlight loss"], failures(ref, frame(dark=0.21, bright=0.08)))

    @unittest.skipIf(Image is None, "install Pillow for the PNG integration check")
    def test_exact_png_loss_boundaries(self):
        from io import BytesIO

        def pixels(dark, bright):
            data = BytesIO()
            image = Image.new("RGB", (10, 10))
            image.putdata([(0, 0, 0)] * dark + [(255, 255, 255)] * bright
                          + [(110, 110, 110)] * (100 - dark - bright))
            image.save(data, format="PNG")
            with Image.open(data) as png:
                return measure(png)

        ref = pixels(15, 6)
        self.assertEqual([], failures(ref, pixels(20, 7)))
        self.assertEqual(["shadow loss", "highlight loss"], failures(ref, pixels(21, 8)))

    @unittest.skipIf(Image is None, "install Pillow for the PNG integration check")
    def test_crops_letterboxing_and_reads_absolute_neutral_box(self):
        from io import BytesIO
        data = BytesIO()
        frame_image = Image.new("RGBA", (10, 12), (0, 0, 0, 255))
        frame_image.paste((100, 100, 100, 255), (0, 1, 10, 11))
        frame_image.paste((180, 185, 177, 255), (0, 1, 2, 3))
        frame_image.paste((255, 255, 255, 255), (9, 10, 10, 11))
        frame_image.save(data, format="PNG")
        with Image.open(data) as png:
            result = measure(png, (0, 1, 10, 11), (0, 1, 2, 3))
            self.assertEqual([180, 185, 177], result["rgb"])
            self.assertEqual(0, result["dark"])
            self.assertEqual(0.01, result["bright"])
            self.assertEqual(1, result["aspect"])
            self.assertGreater(measure(png)["dark"], 0.15)
            for patch in ((0, 0, 2, 2), (1, 1, 1, 1), (8, 8, 11, 11)):
                with self.assertRaises(ValueError):
                    measure(png, (0, 1, 10, 11), patch)
            png.putpixel((2, 3), (0, 0, 0, 0))
            with self.assertRaises(ValueError):
                measure(png)

    def test_retains_small_lift_and_common_channel_offset(self):
        self.assertFalse(failures(frame(), frame(mean=57, rgb=(185, 190, 182))))
        self.assertFalse(failures(frame(rgb=None), frame(rgb=None)))

    def test_dark_completion_and_lost_detail(self):
        self.assertIn("mean luma drift", failures(frame(), frame(mean=23)))
        self.assertIn("mean luma drift", failures(frame(), frame(mean=68)))
        self.assertIn("shadow loss", failures(frame(), frame(dark=0.49)))
        self.assertIn("highlight loss", failures(frame(), frame(bright=0.04)))

    def test_warm_cool_and_green_casts_at_same_mean(self):
        for patch in ((184, 183, 172), (176, 185, 181), (180, 193, 177)):
            with self.subTest(patch=patch):
                self.assertIn("neutral channel drift", failures(frame(), frame(rgb=patch)))

    def test_rejects_unusable_controls(self):
        for ref in (frame(mean=0), frame(mean=255), frame(rgb=None), frame(rgb=(180, 0, 10))):
            self.assertTrue(failures(ref, frame()))
        for bad in (frame(aspect=1.5), frame(rgb=None), frame(rgb=(0, 0, 0))):
            self.assertTrue(failures(frame(), bad))


if __name__ == "__main__":
    unittest.main()
