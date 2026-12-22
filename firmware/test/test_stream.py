#!/usr/bin/env python3
"""Tests of host/stream.py that need no Pico: colours, JPEG sizes, pacing.

Needs ffmpeg and Pillow. Run by run_tests.py, or directly.
"""

import io
import random
import subprocess
import sys
import tempfile
import time
import unittest
from argparse import Namespace
from pathlib import Path

from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent.parent.parent / "host"))
import stream  # noqa: E402

W, H = stream.W, stream.H
PATCHES = [(200, 30, 30), (30, 180, 40), (30, 50, 200), (220, 180, 150), (240, 200, 40), (40, 190, 200),
           (128, 128, 128), (200, 60, 180), (250, 250, 250)]
SIZE = 48  # of a patch on the panel; 3 x 3 of them in the middle


def encoder(quality=stream.BEST_QUALITY, max_frame=1e9, max_payload=24576, split=2, mask=True, full_chroma=False):
    return stream.JpegEncoder(split, mask, quality, max_payload, max_frame, full_chroma)


def noise(sigma: float, seed: int = 1) -> bytes:
    rng = random.Random(seed)
    return bytes(min(255, max(0, round(rng.gauss(128, sigma)))) for _ in range(stream.RGB_FRAME_BYTES))


def decode(jpegs: list[bytes], mode: str = "RGB") -> Image.Image:
    out = Image.new(mode, (W, H))
    for i, jpeg in enumerate(jpegs):
        image = Image.open(io.BytesIO(jpeg))
        image.draft(mode, image.size)  # with "L", only the brightness is decoded
        out.paste(image, (0, i * stream.SPLIT_Y))
    return out


class Colours(unittest.TestCase):
    """What arrives in the JPEG is the colour that a video player would show."""

    def check(self, size: int, matrix: str, tag: str, codec: str = "jpeg", fit: str = "crop") -> None:
        k = size // W
        picture = Image.new("RGB", (size, size))
        for i, colour in enumerate(PATCHES):
            x, y = (48 + i % 3 * SIZE) * k, (48 + i // 3 * SIZE) * k
            picture.paste(colour, (x, y, x + SIZE * k, y + SIZE * k))
        with tempfile.TemporaryDirectory() as d:
            path = str(Path(d) / "patches.mkv")
            subprocess.run(["ffmpeg", "-v", "error", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{size}x{size}",
                            "-r", "30", "-i", "-", "-vf",
                            f"scale=out_color_matrix={matrix}:out_range=tv:flags=accurate_rnd,format=yuv420p,setparams=colorspace={tag}",
                            "-c:v", "ffv1", path], input=picture.tobytes(), check=True)
            args = Namespace(input=path, fit=fit, fps=30, codec=codec, loop=False, region=None)
            frame = subprocess.run(stream.ffmpeg_command(args), stdout=subprocess.PIPE, check=True).stdout
        if codec == "raw":
            self.assertEqual(len(frame), stream.RAW_FRAME_BYTES)
            limit = 255 / 31  # one step
        else:
            self.assertEqual(len(frame), stream.RGB_FRAME_BYTES)
            shown, limit = decode(encoder(full_chroma=size == 480).encode(frame)[0]), 2
        for i, colour in enumerate(PATCHES):
            x, y = 48 + i % 3 * SIZE + SIZE // 2, 48 + i // 3 * SIZE + SIZE // 2
            if codec == "raw":  # dithered, so take the mean of an area
                area = [int.from_bytes(frame[(r * W + c) * 2:][:2], "big")
                        for r in range(y - 8, y + 8) for c in range(x - 8, x + 8)]
                got = [sum(p >> shift & top for p in area) / len(area) * 255 / top
                       for shift, top in ((11, 31), (5, 63), (0, 31))]
            else:
                got = shown.getpixel((x, y))
            self.assertLessEqual(max(abs(a - b) for a, b in zip(got, colour)), limit, f"{colour} became {got}")

    def test_hd(self):
        self.check(960, "bt709", "bt709")

    def test_hd_without_tag(self):
        self.check(960, "bt709", "unknown")

    def test_sd(self):
        self.check(480, "bt601", "smpte170m")

    def test_sd_without_tag(self):
        self.check(480, "bt601", "unknown")

    def test_letterbox(self):
        self.check(960, "bt709", "bt709", fit="pad")

    def test_raw(self):
        self.check(960, "bt709", "bt709", codec="raw")

    def test_missing_file(self):
        self.assertEqual(stream.input_color_matrix("no such file.mp4"), "auto")


class Sizes(unittest.TestCase):
    def test_quant_table_order(self):
        jpeg = encoder(8).encode(noise(20))[0][0]
        table = Image.open(io.BytesIO(jpeg)).quantization[0]
        self.assertEqual(list(table)[0], 2)
        self.assertEqual(list(table)[1:], list(stream.QUANT_MATRIX)[1:])

    def test_parts(self):
        for split, sizes in ((1, [(240, 240)]), (2, [(240, 128), (240, 112)])):
            jpegs, _ = encoder(split=split).encode(noise(5))
            self.assertEqual([Image.open(io.BytesIO(j)).size for j in jpegs], sizes)

    def test_fills_the_budget(self):
        frame = noise(25)
        for budget in (12_000, 20_000, 28_000):
            enc = encoder(max_frame=budget)
            jpegs, quality = enc.encode(frame)
            i = enc.qualities.index(quality)
            self.assertLessEqual(sum(map(len, jpegs)), budget)
            self.assertGreater(i, 0)
            finer, _ = encoder(quality=enc.qualities[i - 1]).encode(frame)  # the next better one
            self.assertGreater(sum(map(len, finer)), budget)

    def test_payload_limit(self):
        jpegs, quality = encoder(max_payload=9_000).encode(noise(25))
        self.assertLessEqual(max(map(len, jpegs)), 9_000)
        self.assertGreater(quality, stream.BEST_QUALITY)

    def test_easy_frame_gets_the_asked_quality(self):
        for quality in (stream.BEST_QUALITY, 5, stream.WORST_QUALITY):
            self.assertEqual(encoder(quality, max_frame=28_000).encode(bytes(stream.RGB_FRAME_BYTES))[1], quality)

    def test_impossible_budget_gives_the_coarsest(self):
        jpegs, quality = encoder(max_frame=100).encode(noise(25))
        self.assertEqual((len(jpegs), quality), (2, stream.WORST_QUALITY))

    def test_mask_changes_only_the_corners(self):
        # Compare the brightness: Pillow smooths the colours across blocks, unlike the Pico.
        frame = noise(25)
        for full_chroma, mcu, count in ((False, 16, 24), (True, 8, 144)):
            masked, plain = (decode(encoder(mask=m, max_payload=10**6, full_chroma=full_chroma).encode(frame)[0], "L")
                             for m in (True, False))
            boxes = stream.corner_boxes(mcu)
            self.assertEqual(sum((r - l) * (b - t) for l, t, r, b in boxes), count * mcu * mcu)
            for box in boxes:
                self.assertEqual(masked.crop(box).getextrema(), (0, 0))
                masked.paste(plain.crop(box), box)
            self.assertEqual(masked.tobytes(), plain.tobytes())

    def test_full_chroma(self):
        """4:4:4 keeps the colour of single pixels, 4:2:0 cannot."""
        red_and_blue = bytes([200, 30, 30, 30, 50, 200] * (W * H // 2))
        for full_chroma, ok in ((True, True), (False, False)):
            jpegs, _ = encoder(full_chroma=full_chroma).encode(red_and_blue)
            for jpeg in jpegs:  # sampling factors in the frame header
                self.assertEqual(jpeg[jpeg.index(b"\xff\xc0") + 11], 0x11 if full_chroma else 0x22)
            shown = decode(jpegs)
            off = max(abs(a - b) for x, want in ((120, (200, 30, 30)), (121, (30, 50, 200)))
                      for a, b in zip(shown.getpixel((x, 60)), want))
            self.assertEqual(off <= 4, ok, f"4:4:4 {full_chroma}: off by {off}")


class Modes(unittest.TestCase):
    """What is chosen without being asked for, depending on the Pico and the frame rate."""

    INFO = {"depth": "18", "chroma": "444", "spi": "66666666", "sys": "200MHz"}

    def modes(self, info=None, **changes) -> tuple[bool, bool]:
        args = Namespace(**{"codec": "jpeg", "color": "auto", "chroma": "auto", "benchmark": False, "split": 2,
                            "fps": 30, **changes})
        info = self.INFO if info is None else info
        deep_color = stream.use_deep_color(args, info)
        return deep_color, stream.use_full_chroma(args, info, deep_color)

    def test_auto(self):
        self.assertEqual(self.modes(), (True, True))
        self.assertEqual(self.modes(fps=50), (True, False))
        self.assertEqual(self.modes(fps=60), (False, False))
        self.assertEqual(self.modes(benchmark=True), (False, False))
        self.assertEqual(self.modes(split=1), (True, False))
        self.assertEqual(self.modes(color="16"), (False, False))
        self.assertEqual(self.modes(codec="raw"), (False, False))

    def test_slower_or_older_pico(self):
        slow = {**self.INFO, "sys": "125MHz"}
        self.assertEqual(self.modes(slow), (True, False))
        self.assertEqual(self.modes(slow, fps=20), (True, True))
        self.assertEqual(self.modes({"depth": "18", "sys": "200MHz"}), (True, False))
        self.assertEqual(self.modes({}), (False, False))

    def test_asked_for(self):
        self.assertEqual(self.modes(chroma="420"), (True, False))
        self.assertEqual(self.modes(chroma="444", fps=40), (True, True))
        for changes in ({"color": "16"}, {"info": {"depth": "18"}}, {"codec": "raw"}):
            with self.assertRaises(SystemExit):
                self.modes(chroma="444", **changes)


class Pacing(unittest.TestCase):
    def test_budget_at_30_fps(self):
        self.assertAlmostEqual(stream.frame_budget(30, 2) / 1024, 28, delta=0.1)
        self.assertEqual(stream.frame_budget(30, 1), stream.frame_budget(30, 2) / 2)

    def test_budget_settles_at_what_the_link_carries(self):
        full, period = stream.frame_budget(30, 2), 1 / 30
        for bytes_per_s in (2_000_000, 950_000, 600_000, 300_000):
            budget, late = full, 0
            for i in range(300):
                busy = budget / bytes_per_s
                late += i >= 30 and busy > period
                budget = stream.adapt_budget(budget, full, busy, period)
            self.assertEqual(late, 0, f"{bytes_per_s} bytes/s")
            self.assertGreaterEqual(budget, min(full, 0.8 * bytes_per_s * period))
            self.assertLessEqual(budget, full)

    def test_prefetch(self):
        def slow():
            for i in range(10):
                time.sleep(0.02)
                yield i

        t0 = time.perf_counter()
        got = []
        for i in stream.prefetch(slow()):
            time.sleep(0.02)  # at the same time as the one above
            got.append(i)
        self.assertEqual(got, list(range(10)))
        self.assertLess(time.perf_counter() - t0, 0.36)

    def test_prefetch_passes_errors_on(self):
        def broken():
            yield 1
            raise ValueError("broken")

        with self.assertRaisesRegex(ValueError, "broken"):
            list(stream.prefetch(broken()))


if __name__ == "__main__":
    unittest.main()
