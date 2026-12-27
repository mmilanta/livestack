#!/usr/bin/env python3
"""
Minimal, low-latency auto-resetting live stacker watching a folder.

- Watches a directory for incoming .nef / .fit images (captured externally with gphoto2 etc.).
- Converts DSLR RAWs into FITS + stretched preview in a single fast C++ pass (astro_render --prepare).
- Feeds FITS to headless Siril (siril-cli -p):
  * Match succeeds -> updates live.jpg + mpv with the deeper stacked image.
  * Match fails (camera moved) -> IMMEDIATELY displays the new frame in mpv, auto-saves
    previous stack if >= --save-min frames, and resets Siril onto the already-converted FITS.
"""

import argparse
import json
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
VIEWER_BIN = SCRIPT_DIR / "livestack-view"
FITS_EXTS = {".fit", ".fits", ".fts"}
RAW_EXTS = {".nef", ".dng", ".cr2", ".cr3", ".arw", ".raf", ".orf", ".rw2", ".pef"}
IMAGE_EXTS = FITS_EXTS | RAW_EXTS


def find_siril_cli() -> str:
    found = shutil.which("siril-cli")
    if found:
        return found
    mac_path = Path("/Applications/Siril.app/Contents/MacOS/siril-cli")
    if mac_path.exists():
        return str(mac_path)
    return "siril-cli"


class SirilPipe:
    DONE_MARKERS = (
        "log: waiting for second image",
        "log: time to process the last image for live stacking:",
        "log: execution time:",
        "log: preparing sequence processing failed",
        "log: sequence processing failed",
        "log: failed to open",
        "log: stacking failed",
        "log: registration failed",
        "log: live stacking failed",
        "log: aborted",
    )

    FAIL_PATTERNS = (
        "cannot perform star matching",
        "images that failed",
        "preparing sequence processing failed",
        "sequence processing failed",
        "not enough stars",
        "registration failed",
        "stacking failed",
        "live stacking failed",
        "failed to open",
        "failed to",
        "not stacked",
        "aborted",
        "skipped",
    )

    def __init__(
        self,
        work_dir: Path,
        sigma: float = 3.5,
        radius: int = 4,
        roundness: float = 0.4,
        relax: bool = False,
        rotate: bool = True,
        bits32: bool = False,
        dark: Path = None,
        flat: Path = None,
    ):
        self.work_dir = work_dir
        self.sigma = sigma
        self.radius = radius
        self.roundness = roundness
        self.relax = relax
        self.rotate = rotate
        self.bits32 = bits32
        self.dark = dark.resolve() if dark else None
        self.flat = flat.resolve() if flat else None

        self.inpipe = work_dir / "in.fifo"
        self.outpipe = work_dir / "out.fifo"
        self.proc = None
        self.fd_in = None
        self.fd_out = None
        self.ls_active = False

    def _findstar_cmd(self) -> str:
        relax = "on" if self.relax else "off"
        return f"setfindstar -sigma={self.sigma:.2f} -radius={self.radius} -roundness={self.roundness:.2f} -relax={relax}"

    def _start_ls_cmd(self) -> str:
        parts = ["start_ls"]
        if self.dark:
            parts.append(f"-dark={self.dark}")
        if self.flat:
            parts.append(f"-flat={self.flat}")
        if self.rotate:
            parts.append("-rotate")
        if self.bits32:
            parts.append("-32bits")
        return " ".join(parts)

    def start(self):
        self.stop()
        self.work_dir.mkdir(parents=True, exist_ok=True)
        for p in (self.inpipe, self.outpipe):
            p.unlink(missing_ok=True)
            os.mkfifo(p)

        self.fd_in = os.open(self.inpipe, os.O_RDWR | os.O_NONBLOCK)
        self.fd_out = os.open(self.outpipe, os.O_RDWR | os.O_NONBLOCK)
        self.proc = subprocess.Popen(
            [find_siril_cli(), "-d", str(self.work_dir), "-p", "-r", str(self.inpipe), "-w", str(self.outpipe)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        if "ready" not in self._read_until(("ready\n",), timeout=15.0).lower():
            raise RuntimeError("siril-cli failed to start")
        self.send(self._findstar_cmd(), timeout=10.0)
        self._start_ls()

    def _drain_pending(self):
        while True:
            try:
                if not os.read(self.fd_out, 65536):
                    break
            except BlockingIOError:
                break

    def _read_until(self, markers_lower, timeout=30.0, idle_timeout=8.0) -> str:
        buf = ""
        low = ""
        now = time.monotonic()
        end = now + timeout
        last_activity = now
        while time.monotonic() < end:
            r, _, _ = select.select([self.fd_out], [], [], 0.15)
            if r:
                try:
                    chunk = os.read(self.fd_out, 65536).decode("utf-8", "ignore")
                except BlockingIOError:
                    continue
                if not chunk:
                    break
                buf += chunk
                low += chunk.lower()
                last_activity = time.monotonic()
                if any(m in low for m in markers_lower):
                    time.sleep(0.04)
                    while True:
                        try:
                            more = os.read(self.fd_out, 65536).decode("utf-8", "ignore")
                            if not more:
                                break
                            buf += more
                            low += more.lower()
                        except BlockingIOError:
                            break
                    break
            elif buf and (time.monotonic() - last_activity) > idle_timeout:
                break
        return buf

    def send(self, cmd: str, timeout=20.0) -> str:
        self._drain_pending()
        os.write(self.fd_in, (cmd.strip() + "\n").encode("utf-8"))
        return self._read_until(("status: success", "status: error", "status: exit"), timeout=timeout)

    def _start_ls(self):
        self.send(self._start_ls_cmd(), timeout=15.0)
        self.ls_active = True

    def prune_temp_fits(self, keep: Path = None):
        """Delete finished per-frame/registered FITS so /tmp stays constant (~450 MB) forever."""
        live1 = self.work_dir / "live_stack_00001.fit"
        live1_target = live1.resolve() if live1.exists() else None
        keep_name = keep.name if keep else None
        for p in list(self.work_dir.glob("*.fit")):
            if p.name == "live_stack_00001.fit" or p.name == keep_name:
                continue
            try:
                if live1_target and p.resolve() == live1_target:
                    continue
            except OSError:
                pass
            p.unlink(missing_ok=True)

    def reset(self, keep: Path = None):
        if self.ls_active:
            self.send("stop_ls", timeout=10.0)
            self.ls_active = False
        keep_name = keep.name if keep else None
        for pat in ("*.fit", "*.fits", "*.seq", "*.txt"):
            for f in self.work_dir.glob(pat):
                if f.name != keep_name:
                    f.unlink(missing_ok=True)
        self.send(self._findstar_cmd(), timeout=10.0)
        self._start_ls()

    def livestack_fits(self, fits_path: Path):
        """Feed an already-prepared FITS file inside work_dir to Siril livestack."""
        self._drain_pending()
        os.write(self.fd_in, f"livestack {fits_path.name}\n".encode("utf-8"))
        out = self._read_until(self.DONE_MARKERS, timeout=30.0, idle_timeout=8.0)
        low = out.lower()
        if (
            "log: sequence processing succeeded." in low
            and "log: time to process the last image for live stacking:" not in low
        ):
            more = self._read_until(
                (
                    "log: time to process the last image for live stacking:",
                    "log: stacking failed",
                    "log: aborted",
                ),
                timeout=30.0,
                idle_timeout=8.0,
            )
            out += more
            low += more.lower()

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


class NativeStack:
    """Keep calibration, reference stars and the RGB mean in one C++ process."""

    def __init__(self, args, preview):
        self.proc = None
        self.cmd = [
            SCRIPT_DIR / "native-stack", preview,
            args.dark.expanduser().resolve() if args.dark else "-",
            args.flat.expanduser().resolve() if args.flat else "-",
            str(args.width), str(args.stretch), str(args.clip),
            str(int(args.linked)), str(int(not args.shift_only)), str(args.max_misses), str(int(args.full_res)),
        ]

    def start(self):
        subprocess.run(["make", "-s", "native-stack"], cwd=SCRIPT_DIR, check=True)
        env = os.environ.copy()
        env.setdefault("OMP_NUM_THREADS", "4")
        self.proc = subprocess.Popen(self.cmd, env=env, text=True, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE)
        if self.proc.stdout.readline().strip() != "READY":
            raise SystemExit("Native stacker could not initialize. Check the master files.")

    def send(self, line):
        print(line, file=self.proc.stdin, flush=True)
        result = self.proc.stdout.readline().strip()
        if not result:
            raise SystemExit("Native stacker stopped unexpectedly.")
        return result

    def reset(self):
        if self.send("RESET") != "READY":
            raise RuntimeError("Could not reset the native stack")

    def add(self, path):
        if "\n" in str(path) or "\r" in str(path):
            print(f"Skipping unsupported filename {str(path)!r}", flush=True)
            return None
        reply = self.send(path)
        if reply == "ERROR":
            return None
        state, count, stars, fwhm, seconds, dx, dy, angle, matches, rms, stack_fwhm = reply.split()
        motion = f"{float(seconds):.1f}s exp"
        if int(matches):
            motion += (f" · rot {float(angle):+.4f}° · shift ({float(dx):+.1f}, {float(dy):+.1f}) px"
                       f" · {matches} matches · RMS {float(rms):.2f} px")
        return state, int(count), int(stars), float(fwhm), float(stack_fwhm), motion

    def stop(self):
        if self.proc is not None:
            self.proc.stdin.close()
            self.proc.wait()
            self.proc.stdout.close()


def format_focus(stars, frame_fwhm, stack_fwhm):
    frame = f"{frame_fwhm:.2f}" if frame_fwhm > 0 else "—"
    stack = f"{stack_fwhm:.2f}" if stack_fwhm > 0 else "—"
    return f"{stars} stars · FWHM {frame}-frame {stack}-stack"


class QtViewer:
    """Drives our lightweight native Qt6 viewer (livestack-view) over stdin JSON lines.
    Displays lossless RGB .ppm frames, a persistent stack counter + lag HUD, and a
    temporary '+ stacking...' incoming-photo card that disappears once stacking finishes."""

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

    def notify_stacking(self, filename: str, queued: int = 0):
        self._send({"type": "stacking", "file": filename, "queued": queued})

    def show_frame(self, img_path: Path, count: int, stars: int = 0, fwhm: float = 0.0,
                   status: str = "", slow: bool = False, reset: bool = False, queued: int = 0,
                   stack_fwhm=None):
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
            "focus": format_focus(stars, fwhm, stack_fwhm) if stack_fwhm is not None else "",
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


def list_inputs(watch_dir: Path, extensions=IMAGE_EXTS):
    files = [
        p for p in watch_dir.iterdir()
        if p.is_file() and p.suffix.lower() in extensions and not p.name.startswith("live.")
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


def prepare_frame(src: Path, work_dir: Path, width: int, stretch: float, clip: float,
                  full_res: bool, linked: bool):
    """Single-pass decode: prepares FITS inside work_dir + lossless stretched preview PPM."""
    # Siril parses the temporary filename as a single command argument.
    tag = f"in_{time.time_ns()}"
    out_fit = work_dir / f"{tag}.fit"
    out_img = work_dir / "candidate.ppm"
    is_fits = src.suffix.lower() in FITS_EXTS
    if is_fits:
        out_fit.unlink(missing_ok=True)
        os.symlink(src.resolve(), out_fit)

    cmd = [str(RENDER_BIN), "--prepare"]
    if full_res:
        cmd.append("--full-res")
    if linked:
        cmd.append("--linked")
    cmd += [str(src), str(out_fit), str(out_img), str(width), f"{stretch:.3f}", f"{clip:.2f}"]
    res = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0:
        print(f"[prepare] error: {res.stderr.strip()}", flush=True)
        return None, None
    return out_fit, out_img


def render_fits_jpg(src_fits: Path, dst_jpg: Path, width: int, stretch: float, clip: float, linked: bool) -> bool:
    cmd = [str(RENDER_BIN)]
    if linked:
        cmd.append("--linked")
    cmd += [str(src_fits), str(dst_jpg), str(width), f"{stretch:.3f}", f"{clip:.2f}"]
    res = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0:
        print(f"[render] error: {res.stderr.strip()}", flush=True)
        return False
    return True


def main():
    ap = argparse.ArgumentParser(
        description="Watch a folder and stack incoming images with Siril or native C++ and Qt.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    ap.add_argument("dir", nargs="?", default=str(Path.home() / "Documents/astro/stream"),
                    help="Folder to watch for incoming .nef/.fit images")

    ap.add_argument("--cpp", action="store_true",
                    help="Native RGGB NEF preview with rotation correction, 2x2 binning by default and no saved stacks")
    g_siril = ap.add_argument_group("Stacking")
    g_siril.add_argument("--dark", type=Path, default=None, help="Master dark FITS file for live calibration")
    g_siril.add_argument("--flat", type=Path, default=None, help="Master flat FITS file for live calibration")
    g_siril.add_argument("--shift-only", action="store_true", help="Shift-only alignment (faster on EQ mount)")
    g_siril.add_argument("--32bits", dest="bits32", action="store_true", help="Use 32-bit float stacking instead of 16-bit")
    g_siril.add_argument("--full-res", action="store_true", help="Stack at sensor resolution (bilinear demosaicing with --cpp, already default with Siril)")

    g_star = ap.add_argument_group("Siril star detection")
    g_star.add_argument("--sigma", type=float, default=3.5, help="Star detection threshold above noise")
    g_star.add_argument("--radius", type=int, default=5, help="Star PSF search radius in pixels")
    g_star.add_argument("--roundness", type=float, default=0.4, help="Minimum star roundness (0.0-0.95)")
    g_star.add_argument("--relax", action="store_true", help="Relax star-shape checks (setfindstar -relax=on)")

    g_flow = ap.add_argument_group("Reset & file handling")
    g_flow.add_argument("--max-misses", type=int, default=1,
                        help="After this many consecutive misses, show the latest frame and start a new stack. "
                             "Use 1 to switch immediately. Higher values hold the old preview until reset.")
    g_flow.add_argument("--max-frames", type=int, default=0, help="Auto-save and reset stack after N frames (0=unlimited)")
    g_flow.add_argument("--save-min", type=int, default=3, help="Siril auto-save on reset if >= N frames (0=off)")
    g_flow.add_argument("--rolling", type=int, default=0, help="Keep only the newest N raw files in watch folder (0=keep all)")
    g_flow.add_argument("--existing", action="store_true", help="Process images already present in the folder on startup")

    g_view = ap.add_argument_group("Stretch & viewer")
    g_view.add_argument("--stretch", type=float, default=0.20, help="AutoStretch target background (0.05-0.50)")
    g_view.add_argument("--clip", type=float, default=-2.8, help="Shadow clip in sigmas (e.g. -2.8)")
    g_view.add_argument("--linked", action="store_true", help="Linked RGB stretch (preserve natural color balance)")
    g_view.add_argument("--width", type=int, default=2560, help="Preview width limit in pixels (0=full stack resolution)")
    g_view.add_argument("--no-view", action="store_true", help="Headless mode; do not open UI window, write live.ppm on disk")
    args = ap.parse_args()
    if args.cpp and (args.bits32 or args.relax or args.radius != 5
                     or args.sigma != 3.5 or args.roundness != 0.4):
        ap.error("Siril bit-depth and star detection options do not apply to --cpp")

    watch_dir = Path(args.dir).expanduser().resolve()
    watch_dir.mkdir(parents=True, exist_ok=True)
    saved_dir = watch_dir / "saved_stacks"
    work_dir = Path(tempfile.mkdtemp(prefix="livestack_"))
    live_fits = work_dir / "live_stack_00001.fit"
    live_preview = (watch_dir / "live.ppm") if args.no_view else (work_dir / "live.ppm")
    viewer = None if args.no_view else QtViewer(work_dir)

    engine = NativeStack(args, live_preview) if args.cpp else SirilPipe(
        work_dir,
        sigma=args.sigma,
        radius=args.radius,
        roundness=args.roundness,
        relax=args.relax,
        rotate=(not args.shift_only),
        bits32=args.bits32,
        dark=args.dark,
        flat=args.flat,
    )
    running = True

    def on_sig(sig, frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, on_sig)
    signal.signal(signal.SIGTERM, on_sig)

    def inputs():
        return list_inputs(watch_dir, {".nef"} if args.cpp else IMAGE_EXTS)

    existing = inputs()
    seen = set() if args.existing else {p.name for p in existing}
    stack_count = 0
    miss_streak = 0
    last_frame_mtime = None
    cadence_s = None
    total_dropped = 0

    def count_queued() -> int:
        return sum(p.name not in seen for p in inputs())

    def timing_status(proc_s: float, frame_mtime: float, dropped_now: int):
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

    def maybe_save(tag="stack"):
        if not args.cpp and args.save_min > 0 and stack_count >= args.save_min and live_fits.exists():
            saved_dir.mkdir(parents=True, exist_ok=True)
            ts = datetime.now().strftime("%Y%m%d_%H%M%S")
            out = saved_dir / f"{tag}_{ts}_{stack_count}f.fit"
            shutil.copy2(live_fits, out)
            render_fits_jpg(live_fits, out.with_suffix(".jpg"), args.width, args.stretch, args.clip, args.linked)
            print(f"[{datetime.now():%H:%M:%S}] Saved stack -> {out}", flush=True)

    def prune_rolling():
        if args.rolling <= 0:
            return
        files = inputs()
        for old in files[:-args.rolling]:
            old.unlink(missing_ok=True)

    def perform_manual_reset(keep_fits: Path = None):
        nonlocal stack_count, miss_streak, total_dropped
        prev = stack_count
        maybe_save("manual")
        if args.cpp:
            engine.reset()
        else:
            engine.reset(keep=keep_fits)
        stack_count = 0
        miss_streak = 0
        total_dropped = 0
        if viewer and keep_fits is None:
            viewer.notify_reset(queued=count_queued())
        now_str = datetime.now().strftime("%H:%M:%S")
        print(f"[{now_str}] Manual reset (was {prev}f)", flush=True)

    try:
        mode = "headless Siril"
        if args.cpp:
            resolution = "full resolution" if args.full_res else "2×2 binned"
            mode = f"native C++ NEF preview ({resolution}, no saved stacks)"
        print(f"Starting {mode}... watching {watch_dir}", flush=True)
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
            unseen = [p for p in inputs() if p.name not in seen]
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

            if args.cpp:
                if args.max_frames > 0 and stack_count >= args.max_frames:
                    engine.reset()
                    stack_count = 0
                result = engine.add(latest)
                if viewer and viewer.consume_reset():
                    perform_manual_reset()
                    continue
                if result is None:
                    if viewer:
                        viewer.notify_idle(status="NEF decode failed", missed=True, queued=count_queued())
                    continue
                state, stack_count, stars, fwhm, stack_fwhm, motion = result
                sub, slow, queued = timing_status(time.monotonic() - t0, frame_mtime, dropped_now)
                status = f"{motion} · {sub}"
                if viewer:
                    if state == "SKIPPED":
                        viewer.notify_idle(status="alignment failed", missed=True, queued=queued)
                    else:
                        viewer.show_frame(live_preview, stack_count, stars, fwhm, status=status,
                                          slow=slow, reset=state == "RESET", queued=queued,
                                          stack_fwhm=stack_fwhm)
                focus = format_focus(stars, fwhm, stack_fwhm)
                print(f"[{now}] {latest.name} -> {state}: {stack_count}f · {focus} · {status} | {queued} in queue",
                      flush=True)
                prune_rolling()
                continue

            # Single-pass RAW -> FITS + lossless candidate preview
            fits_in, cand_img = prepare_frame(
                latest, work_dir, args.width, args.stretch, args.clip, args.full_res, args.linked
            )
            if fits_in is None:
                if viewer:
                    viewer.notify_idle(queued=count_queued())
                continue

            # Update top header with current filename & live queue depth while Siril stacks it
            if viewer:
                viewer.notify_stacking(latest.name, queued=count_queued())

            # Honor manual reset requested during frame decode before feeding Siril
            if viewer and viewer.consume_reset():
                perform_manual_reset(keep_fits=fits_in)

            # If we've hit --max-frames, save and start fresh with this frame
            if args.max_frames > 0 and stack_count >= args.max_frames:
                maybe_save("max")
                engine.reset(keep=fits_in)
                stack_count = 0
                miss_streak = 0

            ok, stars, fwhm = engine.livestack_fits(fits_in)

            # Honor manual reset requested while Siril was busy stacking this frame
            if viewer and viewer.consume_reset():
                perform_manual_reset()
                prune_rolling()
                continue

            if ok:
                miss_streak = 0
                stack_count += 1
                if stack_count == 1:
                    shutil.copy2(cand_img, live_preview)
                else:
                    render_fits_jpg(live_fits, live_preview, args.width, args.stretch, args.clip, args.linked)
                engine.prune_temp_fits()
                proc_s = time.monotonic() - t0
                sub, is_slow, q_now = timing_status(proc_s, frame_mtime, dropped_now)
                extra = f" · {stars} stars (FWHM {fwhm:.1f})" if stars else ""
                if viewer:
                    viewer.show_frame(
                        live_preview,
                        count=stack_count,
                        stars=stars,
                        fwhm=fwhm,
                        status=sub,
                        slow=is_slow,
                        reset=False,
                        queued=q_now,
                    )
                print(f"[{now}] {latest.name} -> STACKED: {stack_count}f{extra} | {sub} | {q_now} in queue", flush=True)
            else:
                miss_streak += 1
                if miss_streak < max(1, args.max_misses) and stack_count > 0:
                    engine.prune_temp_fits()
                    proc_s = time.monotonic() - t0
                    sub, is_slow, q_now = timing_status(proc_s, frame_mtime, dropped_now)
                    if viewer:
                        viewer.notify_idle(
                            status=f"skipped ({miss_streak}/{args.max_misses}) · {sub}",
                            slow=is_slow,
                            queued=q_now,
                            missed=True,
                        )
                    print(f"[{now}] {latest.name} -> SKIPPED ({miss_streak}/{args.max_misses}) | {sub}", flush=True)
                else:
                    # IMMEDIATELY swap main canvas to the new angle & clear stacking status
                    prev = stack_count
                    shutil.copy2(cand_img, live_preview)
                    ui_dt = time.monotonic() - t0
                    sub_ui, is_slow_ui, q_now = timing_status(ui_dt, frame_mtime, dropped_now)
                    if viewer:
                        viewer.show_frame(
                            live_preview,
                            count=1,
                            stars=0,
                            fwhm=0.0,
                            status=sub_ui,
                            slow=is_slow_ui,
                            reset=True,
                            queued=q_now,
                        )

                    maybe_save("auto")
                    miss_streak = 0
                    engine.reset(keep=fits_in)
                    stack_count = 0

                    ok2, _, _ = engine.livestack_fits(fits_in)
                    total_s = time.monotonic() - t0
                    sub_tot, is_slow_tot, q_tot = timing_status(total_s, frame_mtime, dropped_now)
                    if ok2:
                        stack_count = 1
                        engine.prune_temp_fits()
                        print(f"[{now}] {latest.name} -> RESET (was {prev}f, now 1f | UI {ui_dt:.2f}s) | {sub_tot}", flush=True)
                    else:
                        engine.reset()
                        if viewer:
                            viewer.show_frame(
                                live_preview,
                                count=0,
                                status=sub_tot,
                                slow=is_slow_tot,
                                reset=True,
                                queued=q_tot,
                            )
                        print(f"[{now}] {latest.name} -> RAW (unalignable | UI {ui_dt:.2f}s) | {sub_tot}", flush=True)

            prune_rolling()
    finally:
        print("\nStopping...", flush=True)
        maybe_save("final")
        if viewer:
            viewer.close()
        engine.stop()
        shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
