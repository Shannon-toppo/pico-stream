#!/usr/bin/env python3
"""Stream video to a Raspberry Pi Pico driving a GC9A01 240x240 LCD.

Two codecs:
  jpeg (default)  baseline JPEG decoded on the Pico. By default each frame is
                  sent as two JPEGs (top 240x128, bottom 240x112 + padding) so
                  both Pico cores decode at once (--split 1: one JPEG/frame)
  raw             uncompressed RGB565 (115 KB/frame), limited by USB bandwidth

Late frames are skipped so playback keeps real-time speed.

Examples:
  python stream.py video.mp4
  python stream.py video.mp4 --quality 3 --loop --fit pad
  python stream.py desktop --region 0,0,800,800
  python stream.py testsrc --benchmark
  python stream.py video.mp4 --codec raw
  python stream.py video.mp4 --null          # no Pico: test the PC side only
"""

from __future__ import annotations

import argparse
import shutil
import struct
import subprocess
import sys
import time

W = H = 240
RAW_FRAME_BYTES = W * H * 2
MAGIC_RAW = b"PSF1"
MAGIC_JPEG = b"PSJ1"  # shown with 16 bits per pixel
MAGIC_JPEG18 = b"PSJ2"  # shown with 18 bits per pixel
MAGIC_INFO = b"PSI?"
PICO_VID = 0x2E8A
DEFAULT_MAX_PAYLOAD = 24576  # used only without a device (--null / --save)
PIXELS_SENT = 48384  # per frame, those inside the round panel
SPLIT_Y = 128  # top JPEG covers rows 0..127; a multiple of 16 (one 4:2:0 MCU row)


def corner_boxes(mcu: int = 16) -> list[str]:
    """ffmpeg drawbox filters that blank the MCUs lying wholly outside the
    round panel's inscribed circle.

    The boxes follow the 16x16 MCU grid (aligned with both split halves), so
    no visible MCU changes. A flat MCU costs the Pico almost nothing to decode
    and shrinks the JPEG; its colour does not matter because it is never seen.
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
            boxes.append(f"drawbox=x=0:y={my}:w={left * mcu}:h={mcu}:color=black:t=fill")
        if right and left < len(outside):
            boxes.append(f"drawbox=x={W - right * mcu}:y={my}:w={right * mcu}:h={mcu}:color=black:t=fill")
    return boxes


def raw_header(x: int, y: int, w: int, h: int) -> bytes:
    return MAGIC_RAW + struct.pack("<4H", x, y, w, h)


def jpeg_header(x: int, y: int, length: int, deep_color: bool = False) -> bytes:
    return (MAGIC_JPEG18 if deep_color else MAGIC_JPEG) + struct.pack("<2HI", x, y, length)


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


def parse_info(line: str) -> dict:
    """'PSTREAM 2 240x240 rp2040 sys=125MHz max=49152 ...' -> dict."""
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
    info = {"version": 3, "max": str(DEFAULT_MAX_PAYLOAD), "jpeg": "1", "dec": "2", "depth": "18"}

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
        # The Pico receives in 1 KB USB transfers that end early only on a
        # short packet. A write that is an exact multiple of 64 bytes ends
        # without one, and its tail would wait on the Pico until the next
        # write; a zero byte (skipped by the Pico) makes the last packet short.
        if len(data) % 64 == 0:
            data += b"\0"
        self.ser.write(data)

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
            sys.exit(f"No Pico found. Serial ports:\n{listing}\nUse --port COMx.")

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
# Input side: ffmpeg decodes, scales and re-encodes (JPEG) or converts (raw)
# --------------------------------------------------------------------------


def ffmpeg_command(args) -> list[str]:
    if args.fit == "crop":
        fit = f"scale={W}:{H}:force_original_aspect_ratio=increase:out_range=full,crop={W}:{H}"
    else:
        fit = (
            f"scale={W}:{H}:force_original_aspect_ratio=decrease:out_range=full,"
            f"pad={W}:{H}:(ow-iw)/2:(oh-ih)/2"
        )

    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin"]
    if args.input == "desktop":
        cmd += ["-f", "gdigrab", "-framerate", str(args.fps)]
        if args.region:
            x, y, w, h = (int(v) for v in args.region.split(","))
            cmd += ["-offset_x", str(x), "-offset_y", str(y), "-video_size", f"{w}x{h}"]
        cmd += ["-i", "desktop"]
    elif args.input == "testsrc":
        cmd += ["-f", "lavfi", "-i", f"testsrc2=size={W}x{H}:rate={args.fps}"]
    else:
        if args.loop:
            cmd += ["-stream_loop", "-1"]
        cmd += ["-i", args.input]
    cmd += ["-an"]
    if args.codec == "jpeg":
        # Baseline 4:2:0 JPEG, full range: the only kind the Pico's decoder takes.
        # Fix the pixel format first so the blanking below cannot change how
        # ffmpeg scales/converts the picture (it would alter visible pixels).
        vf = f"{fit},fps={args.fps},format=yuv420p"
        if not args.no_mask:
            vf += "," + ",".join(corner_boxes())
        if args.split == 2:
            # Pad to 240x256 and cut into two 240x128 images, emitted top then
            # bottom; the bottom's 16 padding rows fall below the LCD and are
            # never drawn.
            vf += f",pad={W}:{SPLIT_Y * 2}:0:0,untile=1x2"
        cmd += ["-vf", f"{vf},format=yuv420p", "-color_range", "pc",
                "-c:v", "mjpeg", "-q:v", str(args.quality), "-f", "mjpeg", "pipe:1"]
    else:
        cmd += ["-vf", f"{fit},fps={args.fps}", "-pix_fmt", "rgb565be", "-f", "rawvideo", "pipe:1"]
    return cmd


class RawFrames:
    def __init__(self, pipe):
        self.pipe = pipe

    def __iter__(self):
        while True:
            buf = bytearray()
            while len(buf) < RAW_FRAME_BYTES:
                chunk = self.pipe.read(RAW_FRAME_BYTES - len(buf))
                if not chunk:
                    return
                buf += chunk
            yield bytes(buf)


class JpegFrames:
    """Split ffmpeg's MJPEG output (concatenated JPEG files) into frames.

    Walks the marker segments up to SOS, then scans the entropy-coded data for
    the EOI marker, so 0xFFD9 inside a table can't cut a frame short.
    """

    def __init__(self, pipe):
        self.pipe = pipe
        self.buf = bytearray()
        self.eof = False

    def _fill(self, need: int) -> bool:
        while len(self.buf) < need and not self.eof:
            chunk = self.pipe.read1(65536) if hasattr(self.pipe, "read1") else self.pipe.read(65536)
            if not chunk:
                self.eof = True
            else:
                self.buf += chunk
        return len(self.buf) >= need

    def _frame_end(self) -> int | None:
        """Length of the JPEG at the start of buf, reading more as needed."""
        b = self.buf
        pos = 2  # after SOI
        while True:  # header segments
            if not self._fill(pos + 4):
                return None
            if b[pos] != 0xFF:
                raise ValueError("bad JPEG marker")
            marker = b[pos + 1]
            if marker == 0xFF:  # fill byte
                pos += 1
                continue
            seglen = (b[pos + 2] << 8) | b[pos + 3]
            pos += 2 + seglen
            if marker == 0xDA:  # SOS: entropy-coded data follows
                break
        while True:  # entropy-coded data
            i = b.find(b"\xff", pos)
            while i < 0:
                pos = len(b)
                if not self._fill(len(b) + 1):
                    return None
                i = b.find(b"\xff", pos)
            if not self._fill(i + 2):
                return None
            nxt = b[i + 1]
            if nxt == 0xD9:
                return i + 2
            if nxt == 0x00 or 0xD0 <= nxt <= 0xD7 or nxt == 0xFF:
                pos = i + 1
                continue
            # Another marker (e.g. a second scan): keep scanning past it.
            pos = i + 2

    def __iter__(self):
        while True:
            if not self._fill(2):
                return
            if self.buf[:2] != b"\xff\xd8":
                i = self.buf.find(b"\xff\xd8")
                if i < 0:
                    del self.buf[:-1]
                    continue
                del self.buf[:i]
            end = self._frame_end()
            if end is None:
                return
            frame = bytes(self.buf[:end])
            del self.buf[:end]
            yield frame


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


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input", help="video file, 'desktop' (screen capture) or 'testsrc'")
    ap.add_argument("--port", help="serial port (default: auto-detect)")
    ap.add_argument("--codec", choices=["jpeg", "raw"], default="jpeg", help="frame format (default jpeg)")
    ap.add_argument("--quality", type=int, default=5,
                    help="JPEG quality, 2 (best, larger) .. 31 (worst, smaller); default 5")
    ap.add_argument("--color", choices=["auto", "16", "18"], default="auto",
                    help="bits per pixel on the LCD: 18 has finer gradients but reaches only about 55 fps "
                         "(default: 18 up to about --fps 50, otherwise and with --benchmark 16)")
    ap.add_argument("--split", type=int, choices=[1, 2], default=2,
                    help="JPEGs per frame: 2 = top/bottom halves decoded by both Pico cores (default)")
    ap.add_argument("--no-mask", action="store_true",
                    help="keep the corners outside the round panel (normally blanked to speed up decoding)")
    ap.add_argument("--fps", type=float, default=30, help="source frame rate to sample at (default 30)")
    ap.add_argument("--fit", choices=["crop", "pad"], default="crop", help="fill the circle or letterbox")
    ap.add_argument("--loop", action="store_true", help="repeat the video forever")
    ap.add_argument("--region", help="desktop capture area x,y,w,h")
    ap.add_argument("--no-drop", action="store_true", help="send every frame (slow motion instead of skipping)")
    ap.add_argument("--benchmark", action="store_true", help="send as fast as possible and report throughput")
    ap.add_argument("--max-frames", type=int, default=0, help="stop after this many sent frames")
    ap.add_argument("--null", action="store_true", help="no device: discard output (test PC side)")
    ap.add_argument("--save", metavar="FILE", help="no device: write the byte stream to FILE")
    args = ap.parse_args()

    if not shutil.which("ffmpeg"):
        sys.exit("ffmpeg not found on PATH")
    if not 2 <= args.quality <= 31:
        sys.exit("--quality must be between 2 and 31")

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

    pace = not args.benchmark
    drop = pace and not args.no_drop
    period = 1.0 / args.fps

    proc = subprocess.Popen(ffmpeg_command(args), stdout=subprocess.PIPE, bufsize=0)
    if args.codec == "jpeg":
        frames = JpegFrames(proc.stdout)
        if args.split == 2:
            it = iter(frames)
            frames = zip(it, it)  # (top, bottom) pairs
        else:
            frames = ((f,) for f in frames)
    else:
        frames = RawFrames(proc.stdout)
    mode = f"jpeg x{args.split}, {18 if deep_color else 16}-bit colour," if args.codec == "jpeg" else "raw"
    print(f"streaming {mode} to {sink.name}  (Ctrl+C to stop)")

    sent = dropped = too_big = 0
    sent_bytes = 0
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

            if args.codec == "jpeg":
                if any(len(part) > max_payload for part in frame):
                    too_big += 1
                    continue
                packet = b"".join(jpeg_header(0, i * SPLIT_Y, len(part), deep_color) + part
                                  for i, part in enumerate(frame))
            else:
                parts = []
                for y in range(0, H, strip_rows):
                    rows = min(strip_rows, H - y)
                    parts.append(raw_header(0, y, W, rows))
                    parts.append(frame[y * W * 2:(y + rows) * W * 2])
                packet = b"".join(parts)

            sink.write(packet)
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
    except KeyboardInterrupt:
        pass
    finally:
        proc.kill()
        proc.wait()

    elapsed = time.perf_counter() - total_t0
    if sent and elapsed > 0:
        print(f"\ndone: {sent} frames in {elapsed:.1f} s = {sent / elapsed:.1f} fps, "
              f"{sent_bytes / elapsed / 1e6:.2f} MB/s, {sent_bytes / sent / 1024:.1f} KB/frame, "
              f"skipped {dropped}")
    if too_big:
        print(f"warning: {too_big} frames had a JPEG larger than {max_payload} bytes and were not sent; "
              f"raise --quality (e.g. {args.quality + 3})")

    try:
        stats = sink.query()
        if stats:
            print(format_pico_stats(info, stats))
    except Exception as e:  # stats are a nicety; never fail the run over them
        print(f"(could not read Pico stats: {e})", file=sys.stderr)
    finally:
        sink.close()


if __name__ == "__main__":
    main()
