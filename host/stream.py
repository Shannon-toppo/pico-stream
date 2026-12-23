#!/usr/bin/env python3
"""Stream video to a Raspberry Pi Pico driving a GC9A01 240x240 LCD.

Two codecs:
  jpeg (default)  baseline JPEG decoded on the Pico. By default each frame is
                  sent as two JPEGs (top 240x128, bottom 240x112) so both Pico
                  cores decode at once (--split 1: one JPEG/frame). Every frame
                  is compressed just enough for USB to keep up with --fps, and
                  colours are as fine as the Pico has time for
  raw             uncompressed RGB565 (115 KB/frame), limited by USB bandwidth

Late frames are skipped so playback keeps real-time speed.

Examples:
  python stream.py video.mp4
  python stream.py video.mp4 --quality 5 --loop --fit pad
  python stream.py desktop --region 0,0,800,800
  python stream.py testsrc --benchmark
  python stream.py video.mp4 --codec raw
  python stream.py video.mp4 --null          # no Pico: test the PC side only
"""

from __future__ import annotations

import argparse
import ctypes
import functools
import io
import json
import queue
import shutil
import signal
import struct
import subprocess
import sys
import threading
import time
from fractions import Fraction

W = H = 240
RAW_FRAME_BYTES = W * H * 2
RGB_FRAME_BYTES = W * H * 3
MAGIC_RAW = b"PSF1"
MAGIC_JPEG = b"PSJ1"  # shown with 16 bits per pixel
MAGIC_JPEG18 = b"PSJ2"  # shown with 18 bits per pixel
MAGIC_DITHERED = b"PSJ3"  # the same, dithered
MAGIC_INFO = b"PSI?"
PICO_VID = 0x2E8A
DEFAULT_MAX_PAYLOAD = 24576  # used only without a device (--null / --save)
PIXELS_SENT = 48384  # per frame, those inside the round panel
FULL_CHROMA_CYCLES = 6_000_000  # of each Pico core per 4:4:4 frame: 5.0 million measured at worst, plus 20 %
SPLIT_Y = 128  # top JPEG covers rows 0..127; a multiple of 16 (one 4:2:0 MCU row)
DEFAULT_FPS = 30
USB_BYTES_PER_S = 860_000  # planned for JPEG frames: 90 % of what USB really carries


def corner_boxes(mcu: int = 16) -> list[tuple[int, int, int, int]]:
    """The areas (left, top, right, bottom) made of MCUs lying wholly outside
    the round panel's inscribed circle.

    They follow the MCU grid (aligned with both split halves; 16x16 pixels for
    4:2:0, 8x8 for 4:4:4), so blanking them changes no visible MCU. A flat MCU costs the Pico almost
    nothing to decode and shrinks the JPEG; its colour is never seen.
    """
    def visible(x: int, y: int) -> bool:  # same test as jpeg_frame.c
        dx, dy = 2 * x - (W - 1), 2 * y - (H - 1)
        return dx * dx + dy * dy <= W * W

    boxes = []
    for my in range(0, H, mcu):
        outside = [not any(visible(x, y) for y in range(my, my + mcu) for x in range(mx, mx + mcu))
                   for mx in range(0, W, mcu)]
        left = next((i for i, o in enumerate(outside) if not o), len(outside))
        right = next((i for i, o in enumerate(reversed(outside)) if not o), 0)
        if left:
            boxes.append((0, my, left * mcu, my + mcu))
        if right and left < len(outside):
            boxes.append((W - right * mcu, my, W, my + mcu))
    return boxes


def raw_header(x: int, y: int, w: int, h: int) -> bytes:
    return MAGIC_RAW + struct.pack("<4H", x, y, w, h)


def jpeg_header(x: int, y: int, length: int, deep_color: bool = False, dither: bool = False) -> bytes:
    magic = MAGIC_DITHERED if dither else MAGIC_JPEG18 if deep_color else MAGIC_JPEG
    return magic + struct.pack("<2HI", x, y, length)


def deep_color_max_fps(info: dict) -> float:
    """Up to which frame rate 18-bit colour is safe: 90 % of what the SPI bus
    can carry with 3 bytes per pixel (about 51 fps at 66.7 MHz)."""
    spi_hz = int(info.get("spi", 66_666_666))
    return 0.9 * spi_hz / (PIXELS_SENT * 24)


def use_deep_color(args, info: dict) -> bool:
    """Whether to show 18 instead of 16 bits per pixel: finer gradients, but
    the Pico needs 1.5 times as long to send a frame to the LCD."""
    supported = args.codec == "jpeg" and info.get("depth") == "18"
    if args.color == "18" and not supported:
        sys.exit("--color 18 needs --codec jpeg and a Pico with the current pico_stream.uf2.")
    if args.color == "auto":
        return supported and not args.benchmark and args.fps <= deep_color_max_fps(info)
    return args.color == "18"


def full_chroma_max_fps(info: dict) -> float:
    """Up to which frame rate the Pico can decode 4:4:4 (33 fps at 200 MHz)."""
    mhz = info.get("sys", "200MHz").removesuffix("MHz")
    return int(mhz) * 1e6 / FULL_CHROMA_CYCLES if mhz.isdigit() else 0


def use_full_chroma(args, info: dict, deep_color: bool) -> bool:
    """Whether to send 4:4:4 instead of 4:2:0 JPEGs: a colour for every pixel
    instead of every 2x2, but more to decode for the Pico."""
    supported = args.codec == "jpeg" and deep_color and info.get("chroma") == "444"
    if args.chroma == "444" and not supported:
        sys.exit("--chroma 444 needs --codec jpeg, 18-bit colour and a Pico with the current pico_stream.uf2.")
    if args.chroma == "auto":
        return supported and not args.benchmark and args.split == 2 and args.fps <= full_chroma_max_fps(info)
    return args.chroma == "444"


def check_dither(args, info: dict, deep_color: bool) -> None:
    if args.dither and not (deep_color and info.get("dither") == "1"):
        sys.exit("--dither needs --codec jpeg, 18-bit colour and a Pico with the current pico_stream.uf2.")


def parse_info(line: str) -> dict:
    """'PSTREAM 3 240x240 rp2040 fw=1.0.0 sys=200MHz spi=66666666 ...' -> dict."""
    parts = line.split()
    info = {"line": line, "version": int(parts[1]) if len(parts) > 1 and parts[1].isdigit() else 0}
    for p in parts[2:]:
        if "=" in p:
            k, v = p.split("=", 1)
            info[k] = v
    return info


# --------------------------------------------------------------------------
# Output side: the Pico (serial), or a stand-in for testing without hardware
# --------------------------------------------------------------------------


class NullSink:
    name = "null (discarded)"
    info = {"version": 3, "max": str(DEFAULT_MAX_PAYLOAD), "jpeg": "1", "dec": "2", "depth": "18", "chroma": "444",
            "dither": "1"}

    def write(self, data: bytes) -> None:
        pass

    def query(self) -> dict | None:
        return None

    def close(self) -> None:
        pass


class FileSink(NullSink):
    def __init__(self, path: str):
        self.name = f"file {path}"
        self.f = open(path, "wb")

    def write(self, data: bytes) -> None:
        self.f.write(data)

    def close(self) -> None:
        self.f.close()


class SerialSink:
    def __init__(self, ser, info: dict):
        self.ser = ser
        self.info = info
        self.name = ser.port

    def write(self, data: bytes) -> None:
        # The Pico receives in 8 KB USB transfers that end early only on a
        # short packet. A write that is an exact multiple of 64 bytes ends
        # without one, and its tail would wait on the Pico until the next
        # write; a zero byte (skipped by the Pico) makes the last packet short.
        if len(data) % 64 == 0:
            data += b"\0"
        # On macOS and Linux, Ctrl+C would stop in the middle of the data. The
        # Pico would then take what comes next (the query for its counters) for
        # the rest of the frame. So finish writing first.
        interrupted = []
        previous = signal.signal(signal.SIGINT, lambda *_: interrupted.append(True))
        try:
            self.ser.write(data)
        finally:
            signal.signal(signal.SIGINT, previous)
        if interrupted:
            raise KeyboardInterrupt

    def query(self) -> dict | None:
        """Ask for the device's counters (answered after queued frames)."""
        self.ser.timeout = 5
        line = probe(self.ser)
        return parse_info(line) if line else None

    def close(self) -> None:
        try:
            self.ser.flush()
        finally:
            self.ser.close()


def probe(ser) -> str | None:
    """Ask the device who it is; returns its info line or None."""
    ser.reset_input_buffer()
    ser.write(MAGIC_INFO)
    ser.flush()
    line = ser.readline().decode("ascii", "replace").strip()
    return line if line.startswith("PSTREAM") else None


def open_device(port: str | None):
    try:
        import serial
        from serial.tools import list_ports
    except ImportError:
        sys.exit("pyserial is missing: pip install -r requirements.txt")

    if port:
        candidates = [port]
    else:
        ports = list(list_ports.comports())
        ours = [p for p in ports if (p.serial_number or "").upper().startswith("PSTREAM")]
        picos = [p for p in ports if p.vid == PICO_VID and p not in ours]
        candidates = [p.device for p in ours + picos]
        if not candidates:
            listing = "\n".join(f"  {p.device}: {p.description}" for p in ports) or "  (none)"
            sys.exit(f"No Pico found. Serial ports:\n{listing}\n"
                     "Use --port, for example COM3 or /dev/cu.usbmodem101 (macOS).")

    for dev in candidates:
        try:
            # Baud rate is ignored by USB CDC (but 1200 would reboot the Pico).
            ser = serial.Serial(dev, 115200, timeout=0.5, write_timeout=5)
        except serial.SerialException as e:
            print(f"{dev}: cannot open ({e})", file=sys.stderr)
            continue
        line = probe(ser)
        if line:
            print(f"{dev}: {line}")
            return SerialSink(ser, parse_info(line))
        print(f"{dev}: no pico-stream reply, skipping", file=sys.stderr)
        ser.close()
    sys.exit("No pico-stream device answered. Is the firmware flashed?")


# --------------------------------------------------------------------------
# Input side: ffmpeg decodes and scales, Pillow makes the JPEGs
# --------------------------------------------------------------------------


@functools.lru_cache
def video_info(path: str) -> dict:
    """What ffprobe says about a file's video; empty if it says nothing."""
    try:
        out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                              "stream=height,color_space,r_frame_rate,avg_frame_rate", "-of", "json", path],
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout
        return json.loads(out)["streams"][0]
    except (OSError, ValueError, KeyError, IndexError):
        return {}


def input_color_matrix(path: str) -> str:
    """The YUV-to-RGB matrix ffmpeg should use for a file ("auto": the one the
    file names). Without a name ffmpeg takes BT.601, but HD video is BT.709."""
    video = video_info(path)
    unnamed = video.get("color_space", "unknown") == "unknown"
    return "bt709" if unnamed and video.get("height", 0) >= 720 else "auto"


def input_fps(path: str) -> float:
    """The frame rate to play a file at: its own if that is below 30. More would
    only send some frames twice, and leave fewer bytes for each. With a variable
    rate, the average would skip frames where the video is faster: 30 as well."""
    video = video_info(path)
    try:
        # Lowest rate that has all timestamps on its grid, and frames per second.
        grid, average = (float(Fraction(video[key])) for key in ("r_frame_rate", "avg_frame_rate"))
    except (KeyError, ValueError, ZeroDivisionError):
        return DEFAULT_FPS
    constant = abs(grid - average) <= 0.01 * average
    return average if constant and 0 < average < DEFAULT_FPS else DEFAULT_FPS


def check_screen_permission() -> None:
    """Without the permission to record the screen, macOS gives ffmpeg neither
    a picture nor an error, and it would wait forever."""
    core_graphics = ctypes.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
    core_graphics.CGRequestScreenCaptureAccess.restype = ctypes.c_bool
    if not core_graphics.CGRequestScreenCaptureAccess():  # macOS asks the user the first time
        sys.exit("macOS does not let this program record the screen. Allow it for your terminal app in System Settings > "
                 "Privacy & Security > Screen & System Audio Recording, then restart that app.")


def ffmpeg_command(args) -> list[str]:
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin"]
    matrix = "auto"
    cut = ""
    if args.input == "desktop":
        x, y, w, h = (int(v) for v in args.region.split(",")) if args.region else (0, 0, 0, 0)
        if sys.platform == "darwin":
            # The main display, by name: its number depends on the cameras. It
            # comes as RGB (bgr0), so no colour matrix has to be guessed.
            cmd += ["-f", "avfoundation", "-pixel_format", "bgr0", "-capture_cursor", "1",
                    "-framerate", str(args.fps), "-i", "Capture screen 0:none"]
            if args.region:  # avfoundation can only capture everything
                cut = f"crop={w}:{h}:{x}:{y},"
        else:
            cmd += ["-f", "gdigrab", "-framerate", str(args.fps)]
            if args.region:
                cmd += ["-offset_x", str(x), "-offset_y", str(y), "-video_size", f"{w}x{h}"]
            cmd += ["-i", "desktop"]
    elif args.input == "testsrc":
        cmd += ["-f", "lavfi", "-i", f"testsrc2=size={W}x{H}:rate={args.fps}"]
    else:
        matrix = input_color_matrix(args.input)
        if args.loop:
            cmd += ["-stream_loop", "-1"]
        cmd += ["-i", args.input]

    # Scale and convert to RGB in one step, so the video's own colour matrix is
    # applied here: a JPEG always means BT.601, HD video is mostly BT.709. The
    # default flags are faster but make everything about 2 levels of 255 darker.
    scale = (f"in_color_matrix={matrix}:flags=bicubic+accurate_rnd+full_chroma_int+full_chroma_inp,"
             "format=rgb24")
    if args.fit == "crop":
        fit = f"scale={W}:{H}:force_original_aspect_ratio=increase:{scale},crop={W}:{H}"
    else:
        fit = f"scale={W}:{H}:force_original_aspect_ratio=decrease:{scale},pad={W}:{H}:(ow-iw)/2:(oh-ih)/2"
    pix_fmt = "rgb24" if args.codec == "jpeg" else "rgb565be"
    return cmd + ["-an", "-vf", f"{cut}{fit},fps={args.fps}", "-pix_fmt", pix_fmt, "-f", "rawvideo", "pipe:1"]


def raw_frames(pipe, frame_bytes: int):
    while True:
        buf = bytearray()
        while len(buf) < frame_bytes:
            chunk = pipe.read(frame_bytes - len(buf))
            if not chunk:
                return
            buf += chunk
        yield bytes(buf)


# The quantiser steps of ffmpeg's MJPEG encoder at quality 8 (MPEG's intra matrix).
QUANT_MATRIX = (
    8, 16, 19, 22, 26, 27, 29, 34,
    16, 16, 22, 24, 27, 29, 34, 37,
    19, 22, 26, 27, 29, 34, 34, 38,
    22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48,
    26, 27, 29, 32, 35, 40, 48, 58,
    26, 27, 29, 34, 38, 46, 56, 69,
    27, 29, 35, 38, 46, 56, 69, 83,
)
BEST_QUALITY, WORST_QUALITY = 0.5, 31.0  # at 0.5 most steps are 1 or 2: hardly any loss


def quant_table(quality: float) -> list[int]:
    """Steps for a quality on the scale of ffmpeg's -q:v. The first one, for a
    block's mean, is always 2 (ffmpeg: 8): it costs little and avoids banding."""
    return [2] + [min(255, max(1, round(q * quality / 8))) for q in QUANT_MATRIX[1:]]


class JpegEncoder:
    """Makes the JPEGs of a frame, with the best quality that fits.

    `quality` is the best one to use. A frame that would be larger than
    `max_frame` bytes, or one of its JPEGs larger than `max_payload`, gets the
    next coarser one that fits.
    """

    def __init__(self, split: int, mask: bool, quality: float, max_payload: int, max_frame: float,
                 full_chroma: bool = False):
        try:
            from PIL import Image
        except ImportError:
            sys.exit("Pillow is missing: pip install -r requirements.txt")
        self.image = Image
        self.subsampling = "4:4:4" if full_chroma else "4:2:0"
        self.boxes = corner_boxes(8 if full_chroma else 16) if mask else []
        self.parts = [(0, 0, W, SPLIT_Y), (0, SPLIT_Y, W, H)] if split == 2 else [(0, 0, W, H)]
        self.max_payload = max_payload
        self.max_frame = max_frame
        self.qualities = [quality]
        while self.qualities[-1] < WORST_QUALITY:
            self.qualities.append(min(WORST_QUALITY, self.qualities[-1] * 1.12))
        self.tables = [quant_table(q) for q in self.qualities]

    def encode(self, rgb: bytes) -> tuple[list[bytes], float]:
        """The JPEGs, top to bottom, and the quality they got."""
        frame = self.image.frombytes("RGB", (W, H), rgb)
        for box in self.boxes:
            frame.paste(0, box)
        images = [frame.crop(part) for part in self.parts]

        def compress(i: int) -> list[bytes]:
            jpegs = []
            for image in images:
                f = io.BytesIO()
                image.save(f, "JPEG", qtables=[self.tables[i]], subsampling=self.subsampling, optimize=True)
                jpegs.append(f.getvalue())
            return jpegs

        # Search for the first quality that fits; the coarsest has to do in any case.
        lo, hi, best = 0, len(self.tables) - 1, None
        i = lo  # mostly it is the best one with a fixed quality, and often without
        while lo < hi:
            jpegs = compress(i)
            if sum(map(len, jpegs)) <= self.max_frame and max(map(len, jpegs)) <= self.max_payload:
                hi, best = i, jpegs
            else:
                lo = i + 1
            i = (lo + hi) // 2
        return best or compress(hi), self.qualities[hi]


def frame_budget(fps: float, split: int) -> float:
    """Bytes per frame that USB can carry at this rate. With one JPEG per frame
    a single core decodes everything, so it gets half as much."""
    return USB_BYTES_PER_S / fps * split / 2


def adapt_budget(current: float, full: float, busy: float, period: float) -> float:
    """Next frame's budget after one whose transfer took `busy` seconds. The
    Pico accepts data only as fast as it can show it, so a slower build or USB
    connection shows up here: send less then, rather than skip frames."""
    if busy > 0.95 * period:
        return max(0.9 * current, 0.1 * full)
    return min(1.01 * current, full)


def prefetch(items, depth: int = 2):
    """Run an iterator in its own thread, `depth` items ahead: a frame can be
    encoded while the last one is still being sent."""
    ready: queue.Queue = queue.Queue(depth)

    def work() -> None:
        try:
            for item in items:
                ready.put((item, None))
            ready.put((None, None))
        except BaseException as e:  # raised again in the main thread
            ready.put((None, e))

    threading.Thread(target=work, daemon=True).start()
    while True:
        item, error = ready.get()
        if error:
            raise error
        if item is None:
            return
        yield item


# --------------------------------------------------------------------------


def run_stats(before: dict, after: dict) -> tuple[dict, bool]:
    """The Pico's counters cover everything since it booted. Subtract the
    reading taken when we connected so the report covers this run only.

    Averages come as integers per payload, so totals are rebuilt as
    average x count; the rounding error is under 1 us per payload.
    Returns (numbers for this run, True) or, if the Pico restarted in
    between or gave no starting reading, (its own cumulative numbers, False).
    """
    def num(d: dict, key: str) -> int | None:
        v = d.get(key)
        return int(v) if v is not None and str(v).isdigit() else None

    counters = ("shown", "c0", "c1", "jpeg_err", "resyncs")
    avgs = (
        ("avg_us", "shown"),
        ("spi_wait_us", "shown"),
        ("c0_avg_us", "c0"),
        ("c0_wait_us", "c0"),
        ("c1_avg_us", "c1"),
        ("c1_wait_us", "c1"),
    )
    b_shown, a_shown = num(before, "shown"), num(after, "shown")
    if b_shown is None or a_shown is None or a_shown < b_shown:
        return {k: num(after, k) for k in counters + tuple(k for k, _ in avgs)}, False

    out = {}
    for k in counters:
        b, a = num(before, k), num(after, k)
        out[k] = a - b if a is not None and b is not None else a
    for k, count_key in avgs:
        b, a = num(before, k), num(after, k)
        b_cnt, a_cnt = num(before, count_key), num(after, count_key)
        cnt = out[count_key]
        if a is None or b is None or a_cnt is None or b_cnt is None or not cnt:
            out[k] = None
        else:
            out[k] = round((a * a_cnt - b * b_cnt) / cnt)
    return out, True


def format_pico_stats(before: dict, after: dict) -> str:
    st, this_run = run_stats(before, after)
    scope = "this run" if this_run else "since Pico boot"
    line = f"pico ({scope}): shown={st['shown']} payloads"
    if st["avg_us"] is not None:
        line += f", decode+draw avg {st['avg_us'] / 1000:.1f} ms/payload"
        if st["spi_wait_us"] is not None:
            line += f" (of which waiting for SPI {st['spi_wait_us'] / 1000:.1f} ms)"
    if st["c0"] is not None:
        def core_detail(n, avg, wait):
            s = str(n)
            if avg is not None:
                s += f" ({avg / 1000:.1f} ms"
                if wait is not None:
                    s += f", wait {wait / 1000:.1f} ms"
                s += ")"
            return s

        c0_s = core_detail(st["c0"], st.get("c0_avg_us"), st.get("c0_wait_us"))
        c1_s = core_detail(st["c1"], st.get("c1_avg_us"), st.get("c1_wait_us"))
        line += f", core0={c0_s} core1={c1_s}"
    line += (f", jpeg_err={st['jpeg_err']} resyncs={st['resyncs']}"
             f" | sys={after.get('sys')} spi={after.get('spi')}")
    if "ram" in after:
        line += f" run_from={'RAM' if after['ram'] == '1' else 'flash'}"
    return line


def jpeg_quality(text: str) -> float | str:
    if text == "auto":
        return text
    value = float(text)
    if not BEST_QUALITY <= value <= WORST_QUALITY:
        raise argparse.ArgumentTypeError(f"must be auto or between {BEST_QUALITY} and {WORST_QUALITY:.0f}")
    return value


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input", help="video file, 'desktop' (screen capture) or 'testsrc'")
    ap.add_argument("--port", help="serial port (default: auto-detect)")
    ap.add_argument("--codec", choices=["jpeg", "raw"], default="jpeg", help="frame format (default jpeg)")
    ap.add_argument("--quality", type=jpeg_quality, default="auto",
                    help=f"JPEG quality, {BEST_QUALITY} (best, larger) .. {WORST_QUALITY:.0f} (worst, smaller), like "
                         "ffmpeg's -q:v; a frame too large for the frame rate still gets a coarser one. "
                         "Default auto: always the best that fits (5 with --benchmark)")
    ap.add_argument("--color", choices=["auto", "16", "18"], default="auto",
                    help="bits per pixel on the LCD: 18 has finer gradients but reaches only about 55 fps "
                         "(default: 18 up to about --fps 50, otherwise and with --benchmark 16)")
    ap.add_argument("--chroma", choices=["auto", "420", "444"], default="auto",
                    help="colour resolution of the JPEGs: 444 has a colour for every pixel, 420 for every 2x2; 444 "
                         "needs 18-bit colour (default: 444 up to --fps 33 on a Pico at 200 MHz, otherwise and with "
                         "--split 1 or --benchmark 420)")
    ap.add_argument("--dither", action="store_true",
                    help="show colours between two of the panel's 64 levels as a 2x2 pattern of both: smoother "
                         "gradients, but slight noise in areas of one colour; needs 18-bit colour")
    ap.add_argument("--split", type=int, choices=[1, 2], default=2,
                    help="JPEGs per frame: 2 = top/bottom halves decoded by both Pico cores (default)")
    ap.add_argument("--no-mask", action="store_true",
                    help="keep the corners outside the round panel (normally blanked to speed up decoding)")
    ap.add_argument("--fps", type=float,
                    help=f"frames per second to show (default: those of the video, at most {DEFAULT_FPS}; {DEFAULT_FPS} "
                         "for a video with a variable rate, the desktop and testsrc)")
    ap.add_argument("--fit", choices=["crop", "pad"], default="crop", help="fill the circle or letterbox")
    ap.add_argument("--loop", action="store_true", help="repeat the video forever")
    ap.add_argument("--region", help="desktop capture area x,y,w,h in pixels (Retina displays: twice the points)")
    ap.add_argument("--no-drop", action="store_true", help="send every frame (slow motion instead of skipping)")
    ap.add_argument("--benchmark", action="store_true", help="send as fast as possible and report throughput")
    ap.add_argument("--max-frames", type=int, default=0, help="stop after this many sent frames")
    ap.add_argument("--null", action="store_true", help="no device: discard output (test PC side)")
    ap.add_argument("--save", metavar="FILE", help="no device: write the byte stream to FILE")
    args = ap.parse_args()

    if not shutil.which("ffmpeg"):
        sys.exit("ffmpeg not found on PATH")
    if args.fps is None:
        args.fps = DEFAULT_FPS if args.input in ("desktop", "testsrc") else input_fps(args.input)
    if args.input == "desktop" and sys.platform == "darwin":
        check_screen_permission()

    if args.null:
        sink = NullSink()
    elif args.save:
        sink = FileSink(args.save)
    else:
        sink = open_device(args.port)

    info = sink.info
    if info.get("version", 0) < 2:
        max_payload = RAW_FRAME_BYTES  # first firmware: whole raw frames only
        if args.codec == "jpeg":
            sink.close()
            sys.exit("The Pico runs the raw-only firmware. Flash the new pico_stream.uf2, or use --codec raw.")
    else:
        max_payload = int(info.get("max", DEFAULT_MAX_PAYLOAD))

    # Raw frames are sent as strips that each fit one receive slot on the Pico.
    strip_rows = max(1, min(H, max_payload // (W * 2)))

    deep_color = use_deep_color(args, info)
    full_chroma = use_full_chroma(args, info, deep_color)
    check_dither(args, info, deep_color)

    pace = not args.benchmark
    drop = pace and not args.no_drop
    period = 1.0 / args.fps

    encoder = None
    if args.codec == "jpeg":
        quality = args.quality if args.quality != "auto" else BEST_QUALITY if pace else 5
        full_budget = frame_budget(args.fps, args.split) if pace else float("inf")
        encoder = JpegEncoder(args.split, not args.no_mask, quality, max_payload, full_budget, full_chroma)

    proc = subprocess.Popen(ffmpeg_command(args), stdout=subprocess.PIPE, bufsize=0)
    if encoder:
        frames = prefetch(encoder.encode(rgb) for rgb in raw_frames(proc.stdout, RGB_FRAME_BYTES))
    else:
        frames = raw_frames(proc.stdout, RAW_FRAME_BYTES)
    mode = "raw"
    if encoder:
        mode = f"jpeg x{args.split} ({encoder.subsampling}), {18 if deep_color else 16}-bit colour"
        mode += " (dithered)," if args.dither else ","
    rate = f"at {args.fps:.5g} fps" if pace else "as fast as possible"
    print(f"streaming {mode} {rate} to {sink.name}  (Ctrl+C to stop)")

    ffmpeg_error = 0
    sent = dropped = too_big = 0
    sent_bytes = 0
    quality_sum = 0.0
    win_sent, win_bytes, win_t = 0, 0, time.perf_counter()
    total_t0 = win_t
    t0 = None
    try:
        for index, frame in enumerate(frames):
            now = time.perf_counter()
            if t0 is None:
                t0 = now
            if pace:
                due = t0 + index * period
                if drop and now > due + period:
                    dropped += 1
                    continue
                if now < due:
                    time.sleep(due - now)

            if encoder:
                jpegs, quality = frame
                if any(len(part) > max_payload for part in jpegs):
                    too_big += 1
                    continue
                quality_sum += quality
                packet = b"".join(jpeg_header(0, i * SPLIT_Y, len(part), deep_color, args.dither) + part
                                  for i, part in enumerate(jpegs))
            else:
                parts = []
                for y in range(0, H, strip_rows):
                    rows = min(strip_rows, H - y)
                    parts.append(raw_header(0, y, W, rows))
                    parts.append(frame[y * W * 2:(y + rows) * W * 2])
                packet = b"".join(parts)

            write_t = time.perf_counter()
            sink.write(packet)
            if encoder and pace:
                encoder.max_frame = adapt_budget(encoder.max_frame, full_budget, time.perf_counter() - write_t, period)
            sent += 1
            sent_bytes += len(packet)
            win_sent += 1
            win_bytes += len(packet)

            now = time.perf_counter()
            if now - win_t >= 1.0:
                dt = now - win_t
                print(
                    f"\r{win_sent / dt:5.1f} fps  {win_bytes / dt / 1e6:5.2f} MB/s  "
                    f"{win_bytes / max(win_sent, 1) / 1024:5.1f} KB/frame  "
                    f"sent {sent}  skipped {dropped}   ",
                    end="",
                    flush=True,
                )
                win_sent, win_bytes, win_t = 0, 0, now
            if args.max_frames and sent >= args.max_frames:
                break
        else:  # no more frames: the end of the video, or ffmpeg gave up
            ffmpeg_error = proc.wait()
            if ffmpeg_error == 255 and sent:  # Ctrl+C, and ffmpeg was faster than Python
                ffmpeg_error = 0
    except KeyboardInterrupt:
        pass
    finally:
        proc.kill()
        proc.wait()

    elapsed = time.perf_counter() - total_t0
    if sent and elapsed > 0:
        print(f"\ndone: {sent} frames in {elapsed:.1f} s = {sent / elapsed:.1f} fps, "
              f"{sent_bytes / elapsed / 1e6:.2f} MB/s, {sent_bytes / sent / 1024:.1f} KB/frame, "
              f"skipped {dropped}" + (f", quality {quality_sum / sent:.1f}" if encoder else ""))
    if too_big:
        print(f"warning: {too_big} frames had a JPEG larger than {max_payload} bytes and were not sent")

    try:
        stats = sink.query()
        if stats:
            print(format_pico_stats(info, stats))
    except Exception as e:  # stats are a nicety; never fail the run over them
        print(f"(could not read Pico stats: {e})", file=sys.stderr)
    finally:
        sink.close()
    if ffmpeg_error:
        sys.exit(f"ffmpeg stopped with an error (exit code {ffmpeg_error}).")


if __name__ == "__main__":
    main()
