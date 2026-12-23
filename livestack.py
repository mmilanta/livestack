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
import socket
import subprocess
import sys
import tempfile
import time
from datetime import datetime
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
RENDER_BIN = SCRIPT_DIR / "astro_render"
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


class ImvViewer:
    """Lightweight Wayland/X11 image viewer (imv) using two ping-pong lossless
    16-bit farbfeld (.ff) slots, imv-msg goto hot-reload, and a live status overlay."""

    ext = ".ff"

    def __init__(self, work_dir: Path, show_osd: bool = True):
        self.work_dir = work_dir
        self.show_osd = show_osd
        self.status_file = work_dir / "status.txt"
        self.conf_file = work_dir / "imv.conf"
        self.slots = [work_dir / "display_0.ff", work_dir / "display_1.ff"]
        self.proc = None
        self.active = 0  # index into self.slots (0 -> imv index 1, 1 -> imv index 2)

    def _write_placeholder(self, path: Path):
        w, h = 640, 400
        hdr = b"farbfeld" + w.to_bytes(4, "big") + h.to_bytes(4, "big")
        px = b"\x00\x00\x00\x00\x00\x00\xff\xff" * (w * h)
        path.write_bytes(hdr + px)

    def _write_status(self, text: str, subtext: str = ""):
        msg = f"{text}   |   {subtext}" if subtext else text
        tmp = self.status_file.with_suffix(".tmp")
        tmp.write_text(msg + "\n", encoding="utf-8")
        tmp.replace(self.status_file)

    def start(self, initial_msg: str = "Waiting for frames..."):
        self._write_status(initial_msg)
        for s in self.slots:
            self._write_placeholder(s)
        self.active = 0
        ovl_flag = "true" if self.show_osd else "false"
        self.conf_file.write_text(
            f"[options]\n"
            f"background = 000000\n"
            f"scaling_mode = full\n"
            f"overlay = {ovl_flag}\n"
            f"overlay_font = Monospace:15\n"
            f"overlay_text_color = e6d5d3\n"
            f"overlay_background_color = 080608\n"
            f"overlay_background_alpha = cc\n"
            f"overlay_text = $(cat '{self.status_file}')\n"
            f"title_text = Live Stack — $(cat '{self.status_file}')\n",
            encoding="utf-8",
        )
        env = dict(os.environ)
        env["imv_config"] = str(self.conf_file)
        # Launch with 2 permanent ping-pong slots (avoids imv 5.0.1 `close` segfault!)
        self.proc = subprocess.Popen(
            ["imv", str(self.slots[0]), str(self.slots[1])],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        time.sleep(0.4)

    def _msg(self, *args) -> bool:
        if self.proc is None or self.proc.poll() is not None:
            return False
        res = subprocess.run(
            ["imv-msg", str(self.proc.pid), *args],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        return res.returncode == 0

    def set_overlay(self, text: str, state: str = "stacking", title: str = None, subtext: str = "", slow: bool = False):
        self._write_status(text, subtext)
        # Copy active image to inactive slot and jump so imv re-evaluates overlay_text
        if self.proc is not None and self.proc.poll() is None:
            nxt = self.active ^ 1
            if self.slots[self.active].exists():
                tmp = self.slots[nxt].with_suffix(".tmp")
                shutil.copy2(self.slots[self.active], tmp)
                tmp.replace(self.slots[nxt])
                self.active = nxt
                self._msg("goto", str(self.active + 1))

    def show(self, img_path: Path, osd_text: str = "", state: str = "stacking", title: str = None,
             subtext: str = "", slow: bool = False):
        if not img_path.exists():
            return
        if self.proc is None or self.proc.poll() is not None:
            self.start()
        if osd_text:
            self._write_status(osd_text, subtext)
        nxt = self.active ^ 1
        tmp = self.slots[nxt].with_suffix(".tmp")
        shutil.copy2(img_path, tmp)
        tmp.replace(self.slots[nxt])
        self.active = nxt
        self._msg("goto", str(self.active + 1))

    def close(self):
        if self.proc is not None and self.proc.poll() is None:
            self._msg("quit")
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.proc.terminate()


class MpvViewer:
    """Opens an mpv window immediately and reloads images cleanly over a PERSISTENT
    JSON IPC socket so the top-left osd-overlay stays permanently visible."""

    ext = ".ppm"

    # ASS colors are BGR (&HBBGGRR&)
    COLORS = {
        "waiting": "&H9999DD&",
        "stacking": "&H77DD66&",  # crisp green when stacking >= 2
        "single": "&H55AAFF&",    # amber for 1 frame / reset
        "raw": "&H5555FF&",       # red for unaligned raw fallback
    }

    def __init__(self, work_dir: Path, show_osd: bool = True):
        self.work_dir = work_dir
        self.show_osd = show_osd
        self.sock_path = work_dir / "mpv.sock"
        self.proc = None
        self.sock = None
        self.toggle = 0

    def _connect(self) -> bool:
        if self.sock is not None:
            return True
        if not self.sock_path.exists():
            return False
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(1.5)
            s.connect(str(self.sock_path))
            s.setblocking(False)
            self.sock = s
            return True
        except OSError:
            return False

    def _disconnect(self):
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    def start(self, initial_msg: str = "Waiting for frames..."):
        self._disconnect()
        self.sock_path.unlink(missing_ok=True)
        self.proc = subprocess.Popen(
            [
                "mpv",
                "--title=Live Stack — Waiting",
                "--force-window=yes",
                "--idle=yes",
                "--keep-open=yes",
                "--image-display-duration=inf",
                "--osd-level=1",
                f"--input-ipc-server={self.sock_path}",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        for _ in range(40):
            if self.sock_path.exists() and self._connect():
                break
            time.sleep(0.1)
        self.set_overlay(initial_msg, state="waiting", title="Live Stack — Waiting")

    def _send(self, cmd) -> bool:
        if not self._connect():
            return False
        try:
            # Drain any pending mpv event lines so the socket receive buffer stays empty
            while True:
                try:
                    if not self.sock.recv(65536):
                        self._disconnect()
                        return False
                except BlockingIOError:
                    break
            self.sock.sendall((json.dumps({"command": cmd}) + "\n").encode("utf-8"))
            return True
        except OSError:
            self._disconnect()
            return False

    def set_overlay(self, text: str, state: str = "stacking", title: str = None, subtext: str = "", slow: bool = False):
        if title:
            self._send(["set_property", "title", title])
        if not self.show_osd:
            return
        color = self.COLORS.get(state, self.COLORS["stacking"])
        safe = text.replace("{", "(").replace("}", ")")
        ass = f"{{\\an7\\pos(18,14)\\fs26\\b1\\bord2\\shad1\\c{color}\\3c&H000000&}}{safe}"
        if subtext:
            safe_sub = subtext.replace("{", "(").replace("}", ")")
            sub_col = "&H3355FF&" if slow else "&HBBBBBB&"
            ass += f"\\N{{\\fs18\\b0\\c{sub_col}}}{safe_sub}"
        self._send({
            "name": "osd-overlay",
            "id": 1,
            "format": "ass-events",
            "data": ass,
        })

    def show(self, img_path: Path, osd_text: str = "", state: str = "stacking", title: str = None,
             subtext: str = "", slow: bool = False):
        if not img_path.exists():
            return
        if self.proc is None or self.proc.poll() is not None:
            self.start()
        self.toggle ^= 1
        slot = self.work_dir / f"display_{self.toggle}{img_path.suffix}"
        shutil.copy2(img_path, slot)
        self._send(["loadfile", str(slot), "replace"])
        if osd_text:
            self.set_overlay(osd_text, state=state, title=title or f"Live Stack · {osd_text}",
                             subtext=subtext, slow=slow)

    def close(self):
        if self.proc is not None and self.proc.poll() is None:
            self._send(["quit"])
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.proc.terminate()
        self._disconnect()
        self.sock_path.unlink(missing_ok=True)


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
        time.sleep(0.10)
    return path.exists() and path.stat().st_size > 10000


def prepare_frame(src: Path, work_dir: Path, width: int, stretch: float, clip: float,
                  full_res: bool, linked: bool, preview_ext: str = ".ff"):
    """Single-pass decode: prepares FITS inside work_dir + lossless stretched preview."""
    tag = f"in_{int(time.time() * 1000)}_{src.stem}"
    out_fit = work_dir / f"{tag}.fit"
    out_img = work_dir / f"candidate{preview_ext}"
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
        description="Watch a folder and auto-resetting live-stack incoming images with Siril + mpv.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    ap.add_argument("dir", nargs="?", default=str(Path.home() / "Documents/astro/stream"),
                    help="Folder to watch for incoming .nef/.fit images")

    g_siril = ap.add_argument_group("Siril stacking")
    g_siril.add_argument("--dark", type=Path, default=None, help="Master dark FITS file for live calibration")
    g_siril.add_argument("--flat", type=Path, default=None, help="Master flat FITS file for live calibration")
    g_siril.add_argument("--shift-only", action="store_true", help="Shift-only alignment (faster on EQ mount)")
    g_siril.add_argument("--32bits", dest="bits32", action="store_true", help="Use 32-bit float stacking instead of 16-bit")
    g_siril.add_argument("--full-res", action="store_true", help="Full 36 MP RAW decode instead of fast 2x2 binned 9 MP")

    g_star = ap.add_argument_group("Star detection")
    g_star.add_argument("--sigma", type=float, default=3.5, help="Star detection threshold above noise")
    g_star.add_argument("--radius", type=int, default=5, help="Star PSF search radius in pixels")
    g_star.add_argument("--roundness", type=float, default=0.4, help="Minimum star roundness (0.0-0.95)")
    g_star.add_argument("--relax", action="store_true", help="Relax star-shape checks (setfindstar -relax=on)")

    g_flow = ap.add_argument_group("Reset & file handling")
    g_flow.add_argument("--max-misses", type=int, default=1, help="Consecutive unmatched frames before resetting to latest")
    g_flow.add_argument("--max-frames", type=int, default=0, help="Auto-save and reset stack after N frames (0=unlimited)")
    g_flow.add_argument("--save-min", type=int, default=3, help="Auto-save previous stack on reset if >= N frames (0=off)")
    g_flow.add_argument("--rolling", type=int, default=0, help="Keep only the newest N raw files in watch folder (0=keep all)")
    g_flow.add_argument("--existing", action="store_true", help="Process images already present in the folder on startup")

    g_view = ap.add_argument_group("Stretch & viewer")
    g_view.add_argument("--stretch", type=float, default=0.20, help="AutoStretch target background (0.05-0.50)")
    g_view.add_argument("--clip", type=float, default=-2.8, help="Shadow clip in sigmas (e.g. -2.8)")
    g_view.add_argument("--linked", action="store_true", help="Linked RGB stretch (preserve natural color balance)")
    g_view.add_argument("--viewer", choices=("auto", "imv", "mpv", "none"), default="auto",
                        help="Live viewer backend (auto prefers imv on Linux, falls back to mpv)")
    g_view.add_argument("--width", type=int, default=2560, help="Preview width in pixels (0=full native resolution)")
    g_view.add_argument("--no-osd", action="store_true", help="Hide on-screen status overlay")
    g_view.add_argument("--no-view", action="store_true", help="Alias for --viewer none; only update live.ppm on disk")
    args = ap.parse_args()

    watch_dir = Path(args.dir).expanduser().resolve()
    watch_dir.mkdir(parents=True, exist_ok=True)
    saved_dir = watch_dir / "saved_stacks"
    work_dir = Path(tempfile.mkdtemp(prefix="livestack_"))
    live_fits = work_dir / "live_stack_00001.fit"

    viewer_choice = "none" if args.no_view else args.viewer
    if viewer_choice == "auto":
        if shutil.which("imv") and shutil.which("imv-msg"):
            viewer_choice = "imv"
        elif shutil.which("mpv"):
            viewer_choice = "mpv"
        else:
            viewer_choice = "none"

    if viewer_choice == "imv":
        viewer = ImvViewer(work_dir, show_osd=(not args.no_osd))
        preview_ext = viewer.ext
        live_preview = work_dir / f"live{preview_ext}"
    elif viewer_choice == "mpv":
        viewer = MpvViewer(work_dir, show_osd=(not args.no_osd))
        preview_ext = viewer.ext
        live_preview = work_dir / f"live{preview_ext}"
    else:
        viewer = None
        preview_ext = ".ppm"
        live_preview = watch_dir / "live.ppm"

    siril = SirilPipe(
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

    existing = list_inputs(watch_dir)
    seen = set() if args.existing else {p.name for p in existing}
    stack_count = 0
    miss_streak = 0
    last_frame_mtime = None
    cadence_s = None
    total_dropped = 0

    def timing_status(proc_s: float, frame_mtime: float, dropped_now: int):
        lag_s = max(0.0, time.time() - frame_mtime)
        # Check if another frame is ALREADY waiting in the folder right now
        queued_now = len([p for p in list_inputs(watch_dir) if p.name not in seen])
        is_slow = (
            dropped_now > 0
            or queued_now > 0
            or (cadence_s is not None and proc_s > cadence_s * 0.90)
        )
        parts = [f"proc {proc_s:.1f}s"]
        if cadence_s is not None:
            parts.append(f"in every {cadence_s:.1f}s")
        parts.append(f"lag {lag_s:.1f}s")
        if queued_now > 0:
            parts.append(f"queued {queued_now}")
        if total_dropped > 0:
            parts.append(f"dropped {total_dropped}")
        prefix = "SLOW (accumulating delay) · " if is_slow else "OK · "
        return prefix + " · ".join(parts), is_slow

    def maybe_save(tag="stack"):
        if args.save_min > 0 and stack_count >= args.save_min and live_fits.exists():
            saved_dir.mkdir(parents=True, exist_ok=True)
            ts = datetime.now().strftime("%Y%m%d_%H%M%S")
            out = saved_dir / f"{tag}_{ts}_{stack_count}f.fit"
            shutil.copy2(live_fits, out)
            render_fits_jpg(live_fits, out.with_suffix(".jpg"), args.width, args.stretch, args.clip, args.linked)
            print(f"[{datetime.now():%H:%M:%S}] Saved stack -> {out}", flush=True)

    def prune_rolling():
        if args.rolling <= 0:
            return
        files = list_inputs(watch_dir)
        for old in files[:-args.rolling]:
            old.unlink(missing_ok=True)

    print(f"Starting headless Siril... watching {watch_dir}", flush=True)
    siril.start()
    if viewer:
        viewer.start(f"Watching {watch_dir} — waiting for images...")
    if existing and not args.existing:
        print(f"Skipping {len(existing)} existing files (pass --existing to stack them).", flush=True)
    print("Ready. Take pictures into the folder (Ctrl+C to quit).", flush=True)

    try:
        while running:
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

            if not wait_stable(latest):
                continue

            frame_mtime = latest.stat().st_mtime
            if last_frame_mtime is not None:
                dt_in = frame_mtime - last_frame_mtime
                if 0.3 < dt_in < 120.0:
                    cadence_s = dt_in if cadence_s is None else (0.65 * cadence_s + 0.35 * dt_in)
            last_frame_mtime = frame_mtime

            t0 = time.monotonic()
            now = datetime.now().strftime("%H:%M:%S")

            # Single-pass RAW -> FITS + lossless candidate preview
            fits_in, cand_jpg = prepare_frame(
                latest, work_dir, args.width, args.stretch, args.clip, args.full_res, args.linked,
                preview_ext=preview_ext,
            )
            if fits_in is None:
                continue

            # If we've hit --max-frames, save and start fresh with this frame
            if args.max_frames > 0 and stack_count >= args.max_frames:
                maybe_save("max")
                siril.reset(keep=fits_in)
                stack_count = 0
                miss_streak = 0

            ok, stars, fwhm = siril.livestack_fits(fits_in)

            if ok:
                miss_streak = 0
                stack_count += 1
                if stack_count == 1:
                    # Frame #1 is identical to cand_jpg — zero extra render needed!
                    shutil.copy2(cand_jpg, live_preview)
                else:
                    render_fits_jpg(live_fits, live_preview, args.width, args.stretch, args.clip, args.linked)
                siril.prune_temp_fits()
                proc_s = time.monotonic() - t0
                sub, is_slow = timing_status(proc_s, frame_mtime, dropped_now)
                extra = f" · {stars} stars (FWHM {fwhm:.1f})" if stars else ""
                osd = f"STACKING: {stack_count} {'frame' if stack_count == 1 else 'frames'}{extra}"
                if viewer:
                    viewer.show(
                        live_preview,
                        osd,
                        state=("stacking" if stack_count >= 2 else "single"),
                        title=f"Live Stack ({stack_count}f){' [SLOW]' if is_slow else ''}",
                        subtext=sub,
                        slow=is_slow,
                    )
                print(f"[{now}] {latest.name} -> {osd} | {sub}", flush=True)
            else:
                miss_streak += 1
                if miss_streak < max(1, args.max_misses) and stack_count > 0:
                    siril.prune_temp_fits()
                    proc_s = time.monotonic() - t0
                    sub, is_slow = timing_status(proc_s, frame_mtime, dropped_now)
                    if viewer:
                        viewer.set_overlay(
                            f"STACKING: {stack_count} frames (skipped {miss_streak}/{args.max_misses})",
                            state="single",
                            title=f"Live Stack ({stack_count}f)",
                            subtext=sub,
                            slow=is_slow,
                        )
                    print(f"[{now}] {latest.name} -> SKIPPED ({miss_streak}/{args.max_misses}) | {sub}", flush=True)
                else:
                    # IMMEDIATELY push lossless preview to mpv BEFORE resetting Siril — zero UI wait!
                    prev = stack_count
                    shutil.copy2(cand_jpg, live_preview)
                    ui_dt = time.monotonic() - t0
                    sub_ui, is_slow_ui = timing_status(ui_dt, frame_mtime, dropped_now)
                    if viewer:
                        viewer.show(
                            live_preview,
                            f"NEW ANGLE · 1 frame ({latest.name})",
                            state="single",
                            title="Live Stack (1f — reset)",
                            subtext=sub_ui,
                            slow=is_slow_ui,
                        )

                    maybe_save("auto")
                    miss_streak = 0
                    siril.reset(keep=fits_in)
                    stack_count = 0

                    # Seed Siril with the ALREADY-CONVERTED FITS (no second RAW decode!)
                    ok2, _, _ = siril.livestack_fits(fits_in)
                    total_s = time.monotonic() - t0
                    sub_tot, is_slow_tot = timing_status(total_s, frame_mtime, dropped_now)
                    if ok2:
                        stack_count = 1
                        siril.prune_temp_fits()
                        if viewer and is_slow_tot != is_slow_ui:
                            viewer.set_overlay(
                                f"NEW ANGLE · 1 frame ({latest.name})",
                                state="single",
                                title=f"Live Stack (1f){' [SLOW]' if is_slow_tot else ''}",
                                subtext=sub_tot,
                                slow=is_slow_tot,
                            )
                        print(f"[{now}] {latest.name} -> RESET (was {prev}f, now 1f | UI {ui_dt:.2f}s) | {sub_tot}", flush=True)
                    else:
                        siril.reset()
                        if viewer:
                            viewer.set_overlay(
                                f"LIVE RAW · 0 stacked ({latest.name})",
                                state="raw",
                                title="Live Stack (raw)",
                                subtext=sub_tot,
                                slow=is_slow_tot,
                            )
                        print(f"[{now}] {latest.name} -> RAW (unalignable | UI {ui_dt:.2f}s) | {sub_tot}", flush=True)

            prune_rolling()
    finally:
        print("\nStopping...", flush=True)
        maybe_save("final")
        if viewer:
            viewer.close()
        siril.stop()
        shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
