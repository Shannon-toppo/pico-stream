#!/usr/bin/env python3
"""Build and run all tests that work without a Pico. Needs gcc (or $CC).

With --sanitize they also check every memory access and for undefined
behaviour. Works on Linux and macOS; gcc for Windows has no such libraries.

The last two test host/stream.py and decode what it really sends; they need
ffmpeg and Pillow and are skipped without. The tests on the Pico itself are in
device_test.c.
"""

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

TEST = Path(__file__).resolve().parent
SRC = TEST.parent / "src"
STREAM = TEST.parent.parent / "host" / "stream.py"
CC = os.environ.get("CC", "gcc")
FLAGS = ["-std=gnu11", "-O2", "-fwrapv", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", f"-I{SRC}"]

LCD = ["test_lcd.c", "lcd.c", f"-I{TEST / 'fake_sdk'}"]
PROGRAMS = {  # name: files from here or from src/, and extra flags
    "test_proto": ["test_proto.c", "proto.c"],
    "test_jpeg420": ["test_jpeg420.c", "jpeg420.c", "-lm"],
    "test_lcd": [*LCD, "-DLCD_USE_PIO=1"],
    "test_lcd_spi": [*LCD, "-DLCD_USE_PIO=0"],
    "test_jpeg": ["test_jpeg.c", "jpeg_frame.c", "jpeg420.c"],
}


def run(cmd: list, **kw) -> tuple[bool, str]:
    p = subprocess.run([str(c) for c in cmd], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                       encoding="utf-8", errors="replace", **kw)
    return p.returncode == 0, p.stdout.strip()


def build(name: str, tmp: Path) -> tuple[bool, str]:
    args = [next((d / a for d in (TEST, SRC) if (d / a).exists()), a) if a.endswith(".c") else a
            for a in PROGRAMS[name]]
    return run([CC, *FLAGS, *args, "-o", tmp / f"{name}.exe"])


def stream_test(tmp: Path) -> tuple[bool, str]:
    report = []
    for args in (["--benchmark"], ["--benchmark", "--quality", "2", "--split", "1", "--color", "18"],
                 [], ["--chroma", "420"], ["--dither"], ["--chroma", "420", "--dither"],
                 ["--benchmark", "--quality", "31", "--no-mask"],
                 ["--benchmark", "--quality", "31", "--no-mask", "--color", "18", "--chroma", "444"]):
        ok, out = run([sys.executable, "-B", STREAM, "testsrc", "--max-frames", "30", *args,
                       "--save", tmp / "stream.bin"])
        if ok:
            ok, out = run([tmp / "test_jpeg.exe", tmp / "stream.bin", tmp / "out.rgb24", "300"])
        report.append(f"stream.py {' '.join(args)}:\n{out}")
        if not ok:
            return False, "\n".join(report)
    return True, "\n".join(report)


def main() -> int:
    if "--sanitize" in sys.argv[1:]:
        FLAGS.extend(["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"])
    if not shutil.which(CC):
        sys.exit(f"{CC} not found on PATH")
    failed = []

    def report(name: str, ok: bool, out: str) -> None:
        print(f"[{'ok' if ok else 'FAILED'}] {name}")
        if out:
            print("    " + out.replace("\n", "\n    "))
        if not ok:
            failed.append(name)

    with tempfile.TemporaryDirectory() as d, ThreadPoolExecutor() as pool:
        tmp = Path(d)
        built = dict(zip(PROGRAMS, pool.map(lambda n: build(n, tmp), PROGRAMS)))
        jobs = {}
        missing = "ffmpeg" if not shutil.which("ffmpeg") else "Pillow" if not importlib.util.find_spec("PIL") else None
        for name, (ok, out) in built.items():
            if not ok:
                report(f"{name} (build)", ok, out)
            elif name != "test_jpeg":
                jobs[name] = pool.submit(run, [tmp / f"{name}.exe"])
            elif not missing:
                jobs[name] = pool.submit(stream_test, tmp)
        if missing:
            print(f"[skipped] test_jpeg, test_stream: {missing} not found")
        else:
            jobs["test_stream"] = pool.submit(run, [sys.executable, "-B", TEST / "test_stream.py"])
        for name, job in jobs.items():
            report(name, *job.result())
    print("all tests passed" if not failed else f"FAILED: {', '.join(failed)}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
