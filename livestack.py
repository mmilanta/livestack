#!/usr/bin/env python3
"""
Minimal, low-latency auto-resetting native NEF live stacker watching a folder.

- Watches a directory for incoming .nef images (captured externally with gphoto2 etc.).
- Decodes RGGB NEF frames directly in C++ (native-stack) with optional master dark/flat
  calibration, full sensor resolution by default (or 2x2 / 4x4 binning with --bin),
  star registration with translation + rotation, and live focus metrics.
- Streams lossless AutoStretched previews to the native Qt6 viewer (livestack-view).
- On alignment failure (camera moved), resets onto the latest frame after --max-misses.
"""

import argparse
import json
import os
import shutil
import signal
import subprocess
import tempfile
import time
from datetime import datetime
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
NATIVE_BIN = SCRIPT_DIR / "native-stack"
VIEWER_BIN = SCRIPT_DIR / "livestack-view"
NEF_EXTS = {".nef"}


class NativeStack:
    """Keep calibration, reference stars and the RGB mean in one C++ process."""

    def __init__(self, args, preview: Path):
        self.proc = None
        self.cmd = [
            str(NATIVE_BIN),
            str(preview),
            str(args.dark.expanduser().resolve()) if args.dark else "-",
            str(args.flat.expanduser().resolve()) if args.flat else "-",
            str(args.width),
            str(args.stretch),
            str(args.clip),
            str(int(args.linked)),
            str(int(not args.shift_only)),
            str(args.max_misses),
            str(args.bin),
        ]

    def start(self):
        subprocess.run(["make", "-s", "native-stack"], cwd=SCRIPT_DIR, check=True)
        env = os.environ.copy()
        env.setdefault("OMP_NUM_THREADS", "4")
        self.proc = subprocess.Popen(
            self.cmd,
            env=env,
            text=True,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
        )
        if self.proc.stdout.readline().strip() != "READY":
            raise SystemExit("Native stacker could not initialize. Check the master files.")

    def send(self, line: str) -> str:
        print(line, file=self.proc.stdin, flush=True)
        result = self.proc.stdout.readline().strip()
        if not result:
            raise SystemExit("Native stacker stopped unexpectedly.")
        return result

    def reset(self):
        if self.send("RESET") != "READY":
            raise RuntimeError("Could not reset the native stack")

    def add(self, path: Path):
        path_str = str(path)
        if "\n" in path_str or "\r" in path_str:
            print(f"Skipping unsupported filename {path_str!r}", flush=True)
            return None
        reply = self.send(path_str)
        if reply == "ERROR":
            return None
        state, count, stars, fwhm, seconds, dx, dy, angle, matches, rms, stack_fwhm = reply.split()
        motion = f"{float(seconds):.1f}s exp"
        if int(matches):
            motion += (
                f" · rot {float(angle):+.4f}° · shift ({float(dx):+.1f}, {float(dy):+.1f}) px"
                f" · {matches} matches · RMS {float(rms):.2f} px"
            )
        return state, int(count), int(stars), float(fwhm), float(stack_fwhm), motion

    def stop(self):
        if self.proc is not None:
            try:
                if self.proc.stdin:
                    self.proc.stdin.close()
            except OSError:
                pass
            self.proc.wait()
            if self.proc.stdout:
                self.proc.stdout.close()
            self.proc = None


def format_focus(stars: int, frame_fwhm: float, stack_fwhm: float) -> str:
    frame = f"{frame_fwhm:.2f}" if frame_fwhm > 0 else "—"
    stack = f"{stack_fwhm:.2f}" if stack_fwhm > 0 else "—"
    return f"{stars} stars · FWHM {frame}-frame {stack}-stack"


class QtViewer:
    """Drives our lightweight native Qt6 viewer (livestack-view) over stdin JSON lines.
    Displays lossless RGB .ppm frames, a persistent stack counter + focus + lag HUD."""

    def __init__(self, work_dir: Path):
        self.work_dir = work_dir
        self.proc = None
        self.toggle = 0
        self._out_buf = ""

    def start(self, initial_msg: str = "Waiting for images…"):
        self.proc = subprocess.Popen(
            [str(VIEWER_BIN)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            bufsize=1,
        )
        os.set_blocking(self.proc.stdout.fileno(), False)
        self._send({"type": "waiting", "text": initial_msg})

    def consume_reset(self) -> bool:
        if self.proc is None or self.proc.stdout is None:
            return False
        fd = self.proc.stdout.fileno()
        while True:
            try:
                chunk = os.read(fd, 4096)
                if not chunk:
                    break
                self._out_buf += chunk.decode("utf-8", "ignore")
            except BlockingIOError:
                break
            except OSError:
                break
        reset_req = False
        while "\n" in self._out_buf:
            line, self._out_buf = self._out_buf.split("\n", 1)
            line = line.strip()
            if not line:
                continue
            try:
                if json.loads(line).get("cmd") == "reset":
                    reset_req = True
            except json.JSONDecodeError:
                pass
        return reset_req

    def is_closed(self) -> bool:
        return self.proc is not None and self.proc.poll() is not None

    def _send(self, obj: dict):
        if self.proc is None or self.proc.poll() is not None or self.proc.stdin is None:
            return
        try:
            self.proc.stdin.write(json.dumps(obj) + "\n")
            self.proc.stdin.flush()
        except BrokenPipeError:
            pass

    def notify_incoming(self, filename: str, queued: int = 0):
        self._send({"type": "incoming", "file": filename, "queued": queued})

    def show_frame(
        self,
        img_path: Path,
        count: int,
        stars: int = 0,
        fwhm: float = 0.0,
        status: str = "",
        slow: bool = False,
        reset: bool = False,
        queued: int = 0,
        stack_fwhm: float = 0.0,
    ):
        if not img_path.exists():
            return
        self.toggle ^= 1
        slot = self.work_dir / f"display_{self.toggle}.ppm"
        shutil.copy2(img_path, slot)
        self._send({
            "type": "frame",
            "image": str(slot),
            "count": count,
            "queued": queued,
            "stars": stars,
            "fwhm": fwhm,
            "focus": format_focus(stars, fwhm, stack_fwhm),
            "status": status,
            "slow": slow,
            "reset": reset,
        })

    def notify_idle(self, status: str = "", slow: bool = False, queued: int = 0, missed: bool = False):
        self._send({"type": "idle", "status": status, "slow": slow, "queued": queued, "missed": missed})

    def notify_reset(self, queued: int = 0):
        self._send({"type": "reset", "queued": queued, "text": "Stack reset — waiting for next image…"})

    def close(self):
        if self.proc is not None and self.proc.poll() is None:
            self._send({"type": "quit"})
            try:
                if self.proc.stdin:
                    self.proc.stdin.close()
                self.proc.wait(timeout=2)
            except Exception:
                self.proc.terminate()


def list_inputs(watch_dir: Path):
    files = [
        p for p in watch_dir.iterdir()
        if p.is_file() and p.suffix.lower() in NEF_EXTS and not p.name.startswith("live.")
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
        time.sleep(0.10)
    return path.exists() and path.stat().st_size > 10000


def main():
    ap = argparse.ArgumentParser(
        prog="livestack",
        description="Watch a folder and live-stack incoming RGGB NEF images in C++ with Qt.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    ap.add_argument(
        "dir",
        nargs="?",
        default=str(Path.home() / "Documents/astro/stream"),
        help="Folder to watch for incoming .nef images",
    )

    g_stack = ap.add_argument_group("Stacking")
    g_stack.add_argument(
        "--bin",
        type=int,
        choices=(1, 2, 4),
        default=1,
        help="Pixel binning factor: 1=full sensor resolution, 2=2x2, 4=4x4 for speed",
    )
    g_stack.add_argument("--dark", type=Path, default=None, help="Master dark FITS file for live calibration")
    g_stack.add_argument("--flat", type=Path, default=None, help="Master flat FITS file for live calibration")
    g_stack.add_argument("--shift-only", action="store_true", help="Shift-only alignment (faster on EQ mount)")

    g_flow = ap.add_argument_group("Reset & file handling")
    g_flow.add_argument(
        "--max-misses",
        type=int,
        default=1,
        help="After this many consecutive misses, show the latest frame and start a new stack. "
        "Use 1 to switch immediately. Higher values hold the old preview until reset.",
    )
    g_flow.add_argument("--max-frames", type=int, default=0, help="Reset stack after N frames (0=unlimited)")
    g_flow.add_argument("--rolling", type=int, default=0, help="Keep only the newest N NEF files in watch folder (0=keep all)")
    g_flow.add_argument("--existing", action="store_true", help="Process images already present in the folder on startup")

    g_view = ap.add_argument_group("Stretch & viewer")
    g_view.add_argument("--stretch", type=float, default=0.20, help="AutoStretch target background (0.05-0.50)")
    g_view.add_argument("--clip", type=float, default=-2.8, help="Shadow clip in sigmas (e.g. -2.8)")
    g_view.add_argument("--linked", action="store_true", help="Linked RGB stretch (preserve natural color balance)")
    g_view.add_argument("--width", type=int, default=2560, help="Preview width limit in pixels (0=full stack resolution)")
    g_view.add_argument("--no-view", action="store_true", help="Headless mode; do not open UI window, write live.ppm on disk")
    args = ap.parse_args()

    if args.max_misses < 1:
        ap.error("--max-misses must be at least 1")
    if args.width < 0:
        ap.error("--width must be >= 0")

    watch_dir = Path(args.dir).expanduser().resolve()
    watch_dir.mkdir(parents=True, exist_ok=True)
    work_dir = Path(tempfile.mkdtemp(prefix="livestack_"))
    live_preview = (watch_dir / "live.ppm") if args.no_view else (work_dir / "live.ppm")
    viewer = None if args.no_view else QtViewer(work_dir)
    engine = NativeStack(args, live_preview)

    running = True

    def on_sig(sig, frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, on_sig)
    signal.signal(signal.SIGTERM, on_sig)

    existing = list_inputs(watch_dir)
    seen = set() if args.existing else {p.name for p in existing}
    stack_count = 0
    last_frame_mtime = None
    cadence_s = None
    total_dropped = 0

    def count_queued() -> int:
        return sum(p.name not in seen for p in list_inputs(watch_dir))

    def timing_status(proc_s: float, dropped_now: int):
        queued_now = count_queued()
        if args.existing:
            # Replaying archived files: mtime is in the past and queue is just remaining files
            return f"{proc_s:.1f}s/frame", False, queued_now

        is_slow = (
            dropped_now > 0
            or queued_now > 0
            or (cadence_s is not None and proc_s > cadence_s * 0.95)
        )
        rate = f"{proc_s:.1f}s / {cadence_s:.1f}s" if cadence_s is not None else f"{proc_s:.1f}s/frame"
        parts = [f"SLOW {rate}" if is_slow else rate]
        if total_dropped > 0:
            parts.append(f"dropped {total_dropped}")
        return " · ".join(parts), is_slow, queued_now

    def prune_rolling():
        if args.rolling <= 0:
            return
        files = list_inputs(watch_dir)
        for old in files[:-args.rolling]:
            old.unlink(missing_ok=True)

    def perform_manual_reset():
        nonlocal stack_count, total_dropped
        prev = stack_count
        engine.reset()
        stack_count = 0
        total_dropped = 0
        if viewer:
            viewer.notify_reset(queued=count_queued())
        now_str = datetime.now().strftime("%H:%M:%S")
        print(f"[{now_str}] Manual reset (was {prev}f)", flush=True)

    try:
        resolution = "full resolution" if args.bin == 1 else f"{args.bin}×{args.bin} binned"
        print(f"Starting native NEF stacker ({resolution})... watching {watch_dir}", flush=True)
        engine.start()
        if viewer:
            viewer.start(f"Watching {watch_dir} — waiting for images...")
        if existing and not args.existing:
            print(f"Skipping {len(existing)} existing files (pass --existing to stack them).", flush=True)
        print("Ready. Take pictures into the folder (R in viewer to reset stack, Ctrl+C to quit).", flush=True)
        while running:
            if viewer and viewer.is_closed():
                break
            if viewer and viewer.consume_reset():
                perform_manual_reset()
            unseen = [p for p in list_inputs(watch_dir) if p.name not in seen]
            if not unseen:
                time.sleep(0.15)
                continue

            dropped_now = 0
            if not args.existing and len(unseen) > 1:
                dropped_now = len(unseen) - 1
                total_dropped += dropped_now
                for skipped in unseen[:-1]:
                    seen.add(skipped.name)
                latest = unseen[-1]
            else:
                latest = unseen[0]
            seen.add(latest.name)

            # Immediately tell the UI a new photo arrived + how many are waiting in queue
            if viewer:
                viewer.notify_incoming(latest.name, queued=count_queued())

            if not wait_stable(latest):
                if viewer:
                    viewer.notify_idle(queued=count_queued())
                continue

            frame_mtime = latest.stat().st_mtime
            if last_frame_mtime is not None:
                dt_in = frame_mtime - last_frame_mtime
                if 0.3 < dt_in < 120.0:
                    cadence_s = dt_in if cadence_s is None else (0.65 * cadence_s + 0.35 * dt_in)
            last_frame_mtime = frame_mtime

            t0 = time.monotonic()
            now = datetime.now().strftime("%H:%M:%S")

            if args.max_frames > 0 and stack_count >= args.max_frames:
                engine.reset()
                stack_count = 0

            result = engine.add(latest)
            if viewer and viewer.consume_reset():
                perform_manual_reset()
                prune_rolling()
                continue
            if result is None:
                if viewer:
                    viewer.notify_idle(status="NEF decode failed", missed=True, queued=count_queued())
                continue

            state, stack_count, stars, fwhm, stack_fwhm, motion = result
            sub, slow, queued = timing_status(time.monotonic() - t0, dropped_now)
            status = f"{motion} · {sub}"
            if viewer:
                if state == "SKIPPED":
                    viewer.notify_idle(status="alignment failed", missed=True, queued=queued)
                else:
                    viewer.show_frame(
                        live_preview,
                        stack_count,
                        stars,
                        fwhm,
                        status=status,
                        slow=slow,
                        reset=(state == "RESET"),
                        queued=queued,
                        stack_fwhm=stack_fwhm,
                    )
            focus = format_focus(stars, fwhm, stack_fwhm)
            print(
                f"[{now}] {latest.name} -> {state}: {stack_count}f · {focus} · {status} | {queued} in queue",
                flush=True,
            )
            prune_rolling()
    finally:
        print("\nStopping...", flush=True)
        if viewer:
            viewer.close()
        engine.stop()
        shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
