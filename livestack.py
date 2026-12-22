#!/usr/bin/env python3
"""
Minimal auto-resetting live stacker watching a folder.

- Watches a directory for incoming .nef / .fit images (taken with gphoto2 or anything else).
- Feeds each new image to headless Siril (siril-cli -p).
- If it matches the current stack -> stacks it and updates the live mpv stream + live.jpg.
- If it fails to match (e.g. camera moved) -> saves previous stack (if >= 3 frames),
  resets Siril onto that latest image, and immediately displays it.
"""

import argparse
import os
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from datetime import datetime
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
RENDER_BIN = SCRIPT_DIR / "astro_render"
IMAGE_EXTS = {".nef", ".fit", ".fits", ".dng", ".cr2", ".arw"}


class SirilPipe:
    FAIL_PATTERNS = (
        "cannot perform star matching",
        "images that failed",
        "sequence processing failed",
        "not enough stars",
        "registration failed",
        "stacking failed",
        "failed to",
        "not stacked",
        "aborted",
        "skipped",
    )

    def __init__(self, work_dir: Path, sigma: float = 3.5, rotate: bool = True):
        self.work_dir = work_dir
        self.sigma = sigma
        self.rotate = rotate
        self.inpipe = work_dir / "in.fifo"
        self.outpipe = work_dir / "out.fifo"
        self.proc = None
        self.fd_in = None
        self.fd_out = None
        self.ls_active = False

    def start(self):
        self.stop()
        self.work_dir.mkdir(parents=True, exist_ok=True)
        for p in (self.inpipe, self.outpipe):
            if p.exists():
                p.unlink()
            os.mkfifo(p)

        self.fd_in = os.open(self.inpipe, os.O_RDWR | os.O_NONBLOCK)
        self.fd_out = os.open(self.outpipe, os.O_RDWR | os.O_NONBLOCK)
        self.proc = subprocess.Popen(
            ["siril-cli", "-d", str(self.work_dir), "-p", "-r", str(self.inpipe), "-w", str(self.outpipe)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        if "ready" not in self._read_until(("ready\n",), timeout=15.0):
            raise RuntimeError("siril-cli failed to start")
        self.send(f"setfindstar -sigma={self.sigma:.2f} -radius=5 -roundness=0.4", timeout=10.0)
        self._start_ls()

    def _read_until(self, markers, timeout=45.0) -> str:
        buf = ""
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            r, _, _ = select.select([self.fd_out], [], [], 0.2)
            if r:
                try:
                    chunk = os.read(self.fd_out, 65536).decode("utf-8", "ignore")
                except BlockingIOError:
                    continue
                if not chunk:
                    break
                buf += chunk
                if any(m in buf for m in markers):
                    time.sleep(0.05)
                    while True:
                        try:
                            more = os.read(self.fd_out, 65536).decode("utf-8", "ignore")
                            if not more:
                                break
                            buf += more
                        except BlockingIOError:
                            break
                    break
        return buf

    def send(self, cmd: str, timeout=30.0) -> str:
        os.write(self.fd_in, (cmd.strip() + "\n").encode("utf-8"))
        return self._read_until(("status: success", "status: error", "status: exit"), timeout=timeout)

    def _start_ls(self):
        self.send("start_ls -rotate" if self.rotate else "start_ls", timeout=15.0)
        self.ls_active = True

    def reset(self):
        if self.ls_active:
            self.send("stop_ls", timeout=15.0)
            self.ls_active = False
        for pat in ("*.fit", "*.fits", "*.seq", "*.nef", "*.NEF", "*.txt"):
            for f in self.work_dir.glob(pat):
                f.unlink(missing_ok=True)
        self.send(f"setfindstar -sigma={self.sigma:.2f} -radius=5 -roundness=0.4", timeout=10.0)
        self._start_ls()

    def livestack(self, frame_path: Path):
        link_name = f"in_{int(time.time() * 1000)}_{frame_path.name}"
        link_path = self.work_dir / link_name
        link_path.unlink(missing_ok=True)
        os.symlink(frame_path.resolve(), link_path)

        os.write(self.fd_in, f"livestack {link_name}\n".encode("utf-8"))
        out = self._read_until(
            (
                "log: Waiting for second image",
                "log: Time to process the last image for live stacking:",
                "log: Execution time:",
                "log: Stacking failed",
                "log: Registration failed",
                "log: Sequence processing failed",
                "log: Aborted",
            ),
            timeout=45.0,
        )
        if "log: Sequence processing succeeded." in out and "log: Time to process the last image for live stacking:" not in out:
            out += self._read_until(
                ("log: Time to process the last image for live stacking:", "log: Stacking failed", "log: Aborted"),
                timeout=45.0,
            )

        if frame_path.suffix.lower() not in (".fit", ".fits", ".fts"):
            (self.work_dir / (Path(link_name).stem + ".fit")).unlink(missing_ok=True)

        low = out.lower()
        ok_marker = (
            "log: waiting for second image" in low
            or "log: time to process the last image for live stacking:" in low
            or "log: stacked image" in low
        )
        failed = (not ok_marker) or any(p in low for p in self.FAIL_PATTERNS)

        stars, fwhm = 0, 0.0
        m = re.search(r"Found\s+(\d+)\s+.*stars.*FWHM\s+([0-9.]+)", out)
        if m:
            stars, fwhm = int(m.group(1)), float(m.group(2))

        live_fits = self.work_dir / "live_stack_00001.fit"
        if not live_fits.exists():
            failed = True
        return (not failed), stars, fwhm

    def stop(self):
        if self.proc is not None:
            try:
                if self.proc.poll() is None and self.fd_in is not None:
                    os.write(self.fd_in, b"exit\n")
                    self.proc.wait(timeout=3)
            except Exception:
                self.proc.kill()
            self.proc = None
        for attr in ("fd_in", "fd_out"):
            fd = getattr(self, attr)
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    pass
                setattr(self, attr, None)
        self.ls_active = False


class MpvStream:
    """Pushes updated JPEG frames straight into an mpv window (zero-lag video stream)."""

    def __init__(self):
        self.proc = None

    def push(self, jpg_path: Path):
        if not jpg_path.exists():
            return
        data = jpg_path.read_bytes()
        if self.proc is None or self.proc.poll() is not None:
            self.proc = subprocess.Popen(
                [
                    "mpv",
                    "--title=Live Stack",
                    "--demuxer=lavf",
                    "--demuxer-lavf-format=mjpeg",
                    "--demuxer-lavf-probesize=32768",
                    "--demuxer-lavf-analyzeduration=0",
                    "--profile=low-latency",
                    "--no-cache",
                    "--untimed",
                    "--no-correct-pts",
                    "-",
                ],
                stdin=subprocess.PIPE,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        try:
            # Write frame twice so FFmpeg's mjpeg demuxer emits the frame immediately
            self.proc.stdin.write(data)
            self.proc.stdin.write(data)
            self.proc.stdin.flush()
        except BrokenPipeError:
            self.proc = None

    def close(self):
        if self.proc is not None and self.proc.poll() is None:
            try:
                self.proc.stdin.close()
            except Exception:
                pass
            self.proc.terminate()


def list_inputs(watch_dir: Path):
    files = [
        p for p in watch_dir.iterdir()
        if p.is_file() and p.suffix.lower() in IMAGE_EXTS and not p.name.startswith("live.")
    ]
    files.sort(key=lambda p: (p.stat().st_mtime, p.name))
    return files


def wait_stable(path: Path, timeout: float = 10.0) -> bool:
    end = time.monotonic() + timeout
    last_sz, stable = -1, 0
    while time.monotonic() < end:
        try:
            sz = path.stat().st_size
        except OSError:
            return False
        if sz > 10000 and sz == last_sz:
            stable += 1
            if stable >= 2:
                return True
        else:
            stable = 0
        last_sz = sz
        time.sleep(0.15)
    return path.exists() and path.stat().st_size > 10000


def render_preview(src: Path, dst: Path, width: int, target_bg: float, shadow_clip: float) -> bool:
    res = subprocess.run(
        [str(RENDER_BIN), str(src), str(dst), str(width), f"{target_bg:.3f}", f"{shadow_clip:.2f}"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    if res.returncode != 0:
        print(f"[render] error: {res.stderr.strip()}", flush=True)
        return False
    return True


def main():
    ap = argparse.ArgumentParser(description="Watch a folder and auto-resetting live-stack with Siril.")
    ap.add_argument("dir", nargs="?", default=str(Path.home() / "Documents/astro/stream"),
                    help="Folder to watch (default: ~/Documents/astro/stream)")
    ap.add_argument("--sigma", type=float, default=3.5, help="Siril star-finder sigma (default: 3.5)")
    ap.add_argument("--width", type=int, default=1920, help="Preview JPEG width (default: 1920)")
    ap.add_argument("--stretch", type=float, default=0.20, help="AutoStretch target background (default: 0.20)")
    ap.add_argument("--clip", type=float, default=-2.8, help="Shadow clip in sigmas (default: -2.8)")
    ap.add_argument("--shift-only", action="store_true", help="Disable rotation alignment (EQ mount only)")
    ap.add_argument("--save-min", type=int, default=3, help="Auto-save old stack on reset if >= N frames (0=off)")
    ap.add_argument("--no-view", action="store_true", help="Do not open mpv; only update live.jpg on disk")
    args = ap.parse_args()

    watch_dir = Path(args.dir).expanduser().resolve()
    watch_dir.mkdir(parents=True, exist_ok=True)
    saved_dir = watch_dir / "saved_stacks"
    live_jpg = watch_dir / "live.jpg"
    work_dir = Path(tempfile.mkdtemp(prefix="livestack_"))
    live_fits = work_dir / "live_stack_00001.fit"

    siril = SirilPipe(work_dir, sigma=args.sigma, rotate=(not args.shift_only))
    viewer = None if args.no_view else MpvStream()
    running = True

    def on_sig(sig, frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, on_sig)
    signal.signal(signal.SIGTERM, on_sig)

    seen = {p.name for p in list_inputs(watch_dir)}
    stack_count = 0

    def maybe_save():
        if args.save_min > 0 and stack_count >= args.save_min and live_fits.exists():
            saved_dir.mkdir(parents=True, exist_ok=True)
            ts = datetime.now().strftime("%Y%m%d_%H%M%S")
            out = saved_dir / f"stack_{ts}_{stack_count}f.fit"
            shutil.copy2(live_fits, out)
            if live_jpg.exists():
                shutil.copy2(live_jpg, out.with_suffix(".jpg"))
            print(f"[{datetime.now():%H:%M:%S}] Saved previous stack -> {out}", flush=True)

    print(f"Starting headless Siril... watching {watch_dir}", flush=True)
    siril.start()
    print("Ready. Drop .nef/.fit files into the folder (Ctrl+C to quit).", flush=True)

    try:
        while running:
            unseen = [p for p in list_inputs(watch_dir) if p.name not in seen]
            if unseen:
                # Always jump to the newest image if more than one arrived while busy
                for skipped in unseen[:-1]:
                    seen.add(skipped.name)
                latest = unseen[-1]
                seen.add(latest.name)

                if not wait_stable(latest):
                    continue

                now = datetime.now().strftime("%H:%M:%S")
                ok, stars, fwhm = siril.livestack(latest)

                if ok:
                    stack_count += 1
                    render_preview(live_fits, live_jpg, args.width, args.stretch, args.clip)
                    if viewer:
                        viewer.push(live_jpg)
                    extra = f", {stars} stars, FWHM {fwhm:.1f}" if stars else ""
                    print(f"[{now}] {latest.name} -> STACKED ({stack_count} frames{extra})", flush=True)
                else:
                    maybe_save()
                    prev = stack_count
                    siril.reset()
                    stack_count = 0
                    ok2, stars2, fwhm2 = siril.livestack(latest)
                    if ok2:
                        stack_count = 1
                        render_preview(live_fits, live_jpg, args.width, args.stretch, args.clip)
                        if viewer:
                            viewer.push(live_jpg)
                        print(f"[{now}] {latest.name} -> RESET (was {prev}f, now 1 frame)", flush=True)
                    else:
                        siril.reset()
                        render_preview(latest, live_jpg, args.width, args.stretch, args.clip)
                        if viewer:
                            viewer.push(live_jpg)
                        print(f"[{now}] {latest.name} -> RAW (no star match, showing latest)", flush=True)
            else:
                time.sleep(0.25)
    finally:
        print("\nStopping...", flush=True)
        maybe_save()
        if viewer:
            viewer.close()
        siril.stop()
        shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
