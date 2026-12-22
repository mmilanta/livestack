#!/usr/bin/env python3
"""
D810 Auto-Resetting Live Stream Stacker (Siril headless pipe + fast FITS/RAW autostretch)

Watches a stream folder for incoming Nikon .NEF (or .FIT) frames:
- If the new frame aligns with the current stack -> Siril stacks it (smoother, deeper image).
- If it fails to align (e.g., you moved/panned the camera) -> automatically saves the
  previous stack (if >= 3 frames), resets Siril, and immediately starts a fresh stack
  with the latest frame (or shows the raw stretched frame if mid-pan with no stars).
- Serves a dark-adapted, zero-flicker live web viewer at http://127.0.0.1:<port>.
"""

import argparse
import glob
import json
import math
import os
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

SCRIPT_DIR = Path(__file__).resolve().parent
RENDER_BIN = SCRIPT_DIR / "astro_render"

HTML_PAGE = r"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>D810 Night-Vision Live Stacker</title>
<style>
  :root {
    --bg: #050507;
    --panel: rgba(14, 10, 12, 0.86);
    --border: rgba(220, 68, 55, 0.28);
    --text: #e6c9c5;
    --muted: #9b7a77;
    --accent: #e0483e;
    --ok: #5ec27e;
    --warn: #e5a54b;
  }
  * { box-sizing: border-box; user-select: none; }
  html, body {
    margin: 0; padding: 0; width: 100%; height: 100%;
    background: var(--bg); color: var(--text);
    font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
    overflow: hidden;
  }
  #stage {
    position: fixed; inset: 0; overflow: hidden;
    display: flex; align-items: center; justify-content: center;
    cursor: grab; background: #000;
  }
  #stage.dragging { cursor: grabbing; }
  #view {
    max-width: none; max-height: none;
    transform-origin: center center;
    image-rendering: auto;
    will-change: transform;
    display: none;
  }
  #placeholder {
    color: var(--muted); text-align: center; padding: 24px; max-width: 520px; line-height: 1.6;
  }
  #placeholder h2 { color: var(--text); font-weight: 600; margin: 0 0 8px; font-size: 16px; }
  #hud-top {
    position: fixed; top: 12px; left: 12px; right: 12px;
    display: flex; align-items: center; justify-content: space-between; gap: 10px;
    pointer-events: none; z-index: 10;
  }
  .pill {
    pointer-events: auto;
    background: var(--panel); border: 1px solid var(--border);
    backdrop-filter: blur(8px);
    padding: 7px 12px; border-radius: 8px;
    font-size: 12px; display: flex; align-items: center; gap: 10px;
  }
  .dot {
    width: 9px; height: 9px; border-radius: 50%; background: var(--muted);
    flex-shrink: 0;
  }
  .dot.stacking { background: var(--ok); box-shadow: 0 0 8px var(--ok); }
  .dot.reset { background: var(--warn); box-shadow: 0 0 8px var(--warn); }
  .dot.raw { background: var(--accent); box-shadow: 0 0 8px var(--accent); }
  #controls {
    position: fixed; bottom: 12px; left: 12px; right: 12px;
    display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: 10px;
    background: var(--panel); border: 1px solid var(--border);
    backdrop-filter: blur(8px);
    padding: 10px 14px; border-radius: 10px; font-size: 12px; z-index: 10;
  }
  .group { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
  button, select {
    background: #1a1113; color: var(--text); border: 1px solid var(--border);
    border-radius: 6px; padding: 5px 10px; font-family: inherit; font-size: 12px;
    cursor: pointer;
  }
  button:hover { border-color: var(--accent); background: #261619; }
  button.primary { background: #5a1916; border-color: var(--accent); color: #fff; }
  button.primary:hover { background: #7a211d; }
  button.active { background: #1e4b2c; border-color: var(--ok); color: #dff8e7; }
  label { display: inline-flex; align-items: center; gap: 5px; color: var(--muted); }
  input[type=range] { width: 84px; accent-color: var(--accent); }
  .val { color: var(--text); min-width: 32px; display: inline-block; text-align: right; }
  .sep { width: 1px; height: 20px; background: var(--border); margin: 0 2px; }
  body.hud-hidden #hud-top, body.hud-hidden #controls { opacity: 0; pointer-events: none; transition: opacity 0.2s; }
  #toast {
    position: fixed; top: 56px; left: 50%; transform: translateX(-50%);
    background: rgba(20, 12, 14, 0.92); border: 1px solid var(--accent);
    padding: 6px 14px; border-radius: 8px; font-size: 12px;
    opacity: 0; transition: opacity 0.25s; pointer-events: none; z-index: 20;
  }
  #toast.show { opacity: 1; }
</style>
</head>
<body>
  <div id="stage">
    <img id="view" alt="Live stack">
    <div id="placeholder">
      <h2>Waiting for frames…</h2>
      <div>Watching <code id="watch-dir"></code></div>
      <div style="margin-top:8px">Click <b>Start Capture</b> below, or drop <code>.nef</code> files into the watch folder with <code>gphoto2</code>.</div>
      <div style="margin-top:8px;font-size:11px">Scroll to zoom · Drag to pan · Double-click to fit · Press <b>H</b> to hide HUD</div>
    </div>
  </div>

  <div id="hud-top">
    <div class="pill">
      <span class="dot" id="status-dot"></span>
      <strong id="status-mode">WAITING</strong>
      <span id="status-detail" style="color:var(--muted)">Ready</span>
    </div>
    <div class="pill">
      <span id="status-meta" style="color:var(--muted)">No frames yet</span>
      <button id="btn-fit" title="Reset zoom (double-click)">Fit</button>
      <button id="btn-hud" title="Hide HUD (H)">Hide (H)</button>
    </div>
  </div>

  <div id="toast"></div>

  <div id="controls">
    <div class="group">
      <button id="btn-capture" class="primary">▶ Start Capture</button>
      <label>Shutter
        <select id="sel-shutter">
          <option value="1/4">0.25s</option>
          <option value="1/2" selected>0.5s</option>
          <option value="1">1.0s</option>
          <option value="13/10">1.3s</option>
          <option value="2">2.0s</option>
          <option value="4">4.0s</option>
          <option value="5">5.0s</option>
          <option value="10">10s</option>
          <option value="15">15s</option>
          <option value="30">30s</option>
        </select>
      </label>
      <label>ISO
        <select id="sel-iso">
          <option value="800">800</option>
          <option value="1600">1600</option>
          <option value="3200" selected>3200</option>
          <option value="6400">6400</option>
        </select>
      </label>
      <label>Aperture
        <select id="sel-fnum">
          <option value="f/2">f/2</option>
          <option value="f/2.2" selected>f/2.2</option>
          <option value="f/2.8">f/2.8</option>
          <option value="f/4">f/4</option>
          <option value="f/5.6">f/5.6</option>
        </select>
      </label>
      <label>Every
        <select id="sel-interval">
          <option value="0" selected>Auto</option>
          <option value="4">4s</option>
          <option value="5">5s</option>
          <option value="7">7s</option>
          <option value="10">10s</option>
          <option value="15">15s</option>
          <option value="20">20s</option>
          <option value="35">35s</option>
        </select>
      </label>
    </div>

    <div class="sep"></div>

    <div class="group">
      <label>Stretch <input id="rng-bg" type="range" min="0.06" max="0.45" step="0.01" value="0.20"><span class="val" id="val-bg">0.20</span></label>
      <label>Black <input id="rng-clip" type="range" min="-4.0" max="-1.2" step="0.1" value="-2.8"><span class="val" id="val-clip">-2.8</span></label>
      <label>Sigma <input id="rng-sigma" type="range" min="1.5" max="8.0" step="0.5" value="3.5"><span class="val" id="val-sigma">3.5</span></label>
    </div>

    <div class="sep"></div>

    <div class="group">
      <button id="btn-reset">↺ Reset Stack</button>
      <button id="btn-save">💾 Save Stack</button>
    </div>
  </div>

<script>
const img = document.getElementById('view');
const stage = document.getElementById('stage');
const placeholder = document.getElementById('placeholder');
let scale = 1, tx = 0, ty = 0, dragging = false, sx = 0, sy = 0;
let lastVersion = -1;
let capturing = false;
let initializedFit = false;

function toast(msg) {
  const t = document.getElementById('toast');
  t.textContent = msg;
  t.classList.add('show');
  clearTimeout(window._toastT);
  window._toastT = setTimeout(() => t.classList.remove('show'), 2500);
}

function applyTransform() {
  img.style.transform = `translate(${tx}px, ${ty}px) scale(${scale})`;
}

function fitToWindow() {
  if (!img.naturalWidth || !img.naturalHeight) return;
  const sw = window.innerWidth, sh = window.innerHeight;
  scale = Math.min(sw / img.naturalWidth, sh / img.naturalHeight);
  tx = 0; ty = 0;
  applyTransform();
}

stage.addEventListener('wheel', e => {
  e.preventDefault();
  const factor = e.deltaY < 0 ? 1.18 : 1 / 1.18;
  scale = Math.max(0.1, Math.min(12, scale * factor));
  applyTransform();
}, { passive: false });

stage.addEventListener('mousedown', e => {
  if (e.button !== 0) return;
  dragging = true; sx = e.clientX - tx; sy = e.clientY - ty;
  stage.classList.add('dragging');
});
window.addEventListener('mousemove', e => {
  if (!dragging) return;
  tx = e.clientX - sx; ty = e.clientY - sy;
  applyTransform();
});
window.addEventListener('mouseup', () => {
  dragging = false; stage.classList.remove('dragging');
});
stage.addEventListener('dblclick', fitToWindow);
window.addEventListener('resize', () => { if (!dragging) fitToWindow(); });
document.getElementById('btn-fit').onclick = fitToWindow;
document.getElementById('btn-hud').onclick = () => document.body.classList.toggle('hud-hidden');
window.addEventListener('keydown', e => {
  if (e.key === 'h' || e.key === 'H') document.body.classList.toggle('hud-hidden');
  if (e.key === 'f' || e.key === 'F') fitToWindow();
});

function swapImage(ver) {
  const pre = new Image();
  pre.onload = () => {
    img.src = pre.src;
    img.style.display = 'block';
    placeholder.style.display = 'none';
    if (!initializedFit) {
      initializedFit = true;
      fitToWindow();
    }
  };
  pre.src = `/image.jpg?v=${ver}&t=${Date.now()}`;
}

function updateState(s) {
  document.getElementById('watch-dir').textContent = s.watch_dir || '';
  const dot = document.getElementById('status-dot');
  dot.className = 'dot ' + (s.mode === 'stacking' ? 'stacking' : s.mode === 'reset' ? 'reset' : s.mode === 'raw' ? 'raw' : '');
  document.getElementById('status-mode').textContent = s.headline || 'WAITING';
  document.getElementById('status-detail').textContent = s.detail || '';
  const metaParts = [];
  if (s.last_file) metaParts.push(s.last_file);
  if (s.stars > 0) metaParts.push(`${s.stars} stars${s.fwhm ? ` (FWHM ${s.fwhm.toFixed(1)})` : ''}`);
  if (s.render_ms) metaParts.push(`${s.render_ms}ms`);
  document.getElementById('status-meta').textContent = metaParts.join(' · ') || 'No frames yet';

  capturing = !!s.capturing;
  const bc = document.getElementById('btn-capture');
  bc.textContent = capturing ? '■ Stop Capture' : '▶ Start Capture';
  bc.className = capturing ? 'active' : 'primary';

  if (s.version && s.version !== lastVersion) {
    lastVersion = s.version;
    swapImage(s.version);
  }
}

async function api(path, body) {
  const r = await fetch(path, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(body || {})
  });
  return r.json();
}

document.getElementById('btn-capture').onclick = async () => {
  if (capturing) {
    const res = await api('/api/capture/stop');
    toast(res.message || 'Capture stopped');
  } else {
    const res = await api('/api/capture/start', {
      shutter: document.getElementById('sel-shutter').value,
      iso: document.getElementById('sel-iso').value,
      fnumber: document.getElementById('sel-fnum').value,
      interval: parseInt(document.getElementById('sel-interval').value, 10)
    });
    toast(res.message || 'Capture started');
  }
};

document.getElementById('btn-reset').onclick = async () => {
  const res = await api('/api/reset');
  toast(res.message || 'Stack reset');
};

document.getElementById('btn-save').onclick = async () => {
  const res = await api('/api/save');
  toast(res.message || 'Saved');
};

let paramTimer = null;
function pushParams() {
  const bg = parseFloat(document.getElementById('rng-bg').value);
  const clip = parseFloat(document.getElementById('rng-clip').value);
  const sigma = parseFloat(document.getElementById('rng-sigma').value);
  document.getElementById('val-bg').textContent = bg.toFixed(2);
  document.getElementById('val-clip').textContent = clip.toFixed(1);
  document.getElementById('val-sigma').textContent = sigma.toFixed(1);
  clearTimeout(paramTimer);
  paramTimer = setTimeout(() => api('/api/params', { target_bg: bg, shadow_clip: clip, sigma }), 160);
}
document.getElementById('rng-bg').oninput = pushParams;
document.getElementById('rng-clip').oninput = pushParams;
document.getElementById('rng-sigma').oninput = pushParams;

// Connect SSE with automatic fallback polling
function connectEvents() {
  const es = new EventSource('/events');
  es.onmessage = e => {
    try { updateState(JSON.parse(e.data)); } catch {}
  };
  es.onerror = () => {
    es.close();
    setTimeout(connectEvents, 2000);
  };
}
fetch('/api/state').then(r => r.json()).then(updateState).catch(() => {});
connectEvents();
</script>
</body>
</html>
"""


def parse_shutter_seconds(val: str) -> float:
    if "/" in val:
        a, b = val.split("/", 1)
        return float(a) / float(b)
    return float(val)


class SirilPipe:
    """Manages a persistent headless siril-cli -p process for live stacking."""

    LS_DONE_MARKERS = (
        "log: Waiting for second image",
        "log: Time to process the last image for live stacking:",
        "log: Sequence processing partially succeeded",
        "log: Sequence processing failed",
        "log: Cannot perform star matching",
        "log: Not enough stars",
        "log: Registration failed",
        "log: Stacking failed",
        "log: Aborted",
        "log: No file",
        "log: Opening",
    )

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
        self.inpipe = work_dir / "siril_in.fifo"
        self.outpipe = work_dir / "siril_out.fifo"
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
            [
                "siril-cli",
                "-d", str(self.work_dir),
                "-p",
                "-r", str(self.inpipe),
                "-w", str(self.outpipe),
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        out = self._read_until(("ready\n",), timeout=15.0)
        if "ready" not in out:
            raise RuntimeError(f"siril-cli did not become ready: {out!r}")

        self.apply_findstar(self.sigma)
        self.start_ls()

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
                    # Drain any trailing buffered log lines briefly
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

    def send(self, cmd: str, timeout: float = 45.0) -> str:
        if self.proc is None or self.proc.poll() is not None:
            self.start()
        os.write(self.fd_in, (cmd.strip() + "\n").encode("utf-8"))
        return self._read_until(("status: success", "status: error", "status: exit"), timeout=timeout)

    def apply_findstar(self, sigma: float):
        self.sigma = sigma
        was_active = self.ls_active
        if was_active:
            self.stop_ls()
        self.send(f"setfindstar -sigma={sigma:.2f} -radius=5 -roundness=0.4", timeout=10.0)
        if was_active:
            self.start_ls()

    def start_ls(self):
        flag = " -rotate" if self.rotate else ""
        self.send(f"start_ls{flag}", timeout=15.0)
        self.ls_active = True

    def stop_ls(self):
        if self.ls_active:
            self.send("stop_ls", timeout=15.0)
            self.ls_active = False

    def clean_work_files(self):
        for pat in ("*.fit", "*.fits", "*.seq", "*.nef", "*.NEF", "*.txt"):
            for f in self.work_dir.glob(pat):
                try:
                    f.unlink()
                except OSError:
                    pass

    def reset_session(self):
        self.stop_ls()
        self.clean_work_files()
        self.send(f"setfindstar -sigma={self.sigma:.2f} -radius=5 -roundness=0.4", timeout=10.0)
        self.start_ls()

    def livestack(self, frame_path: Path):
        """Feed one frame to Siril livestack. Returns (ok: bool, stars: int, fwhm: float, log: str)."""
        # Symlink frame into work_dir so Siril reads it cleanly without cluttering watch_dir
        link_name = f"in_{int(time.time()*1000)}_{frame_path.name}"
        link_path = self.work_dir / link_name
        if link_path.exists() or link_path.is_symlink():
            link_path.unlink()
        os.symlink(frame_path.resolve(), link_path)

        if self.proc is None or self.proc.poll() is not None:
            self.start()
        os.write(self.fd_in, f"livestack {link_name}\n".encode("utf-8"))

        # Note: siril-cli -p prints a spurious early `status: error livestack` before
        # the async worker thread finishes. Wait for the actual worker completion log!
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
        # If we stopped at "log: Execution time:" during registration (before stacking started),
        # check whether registration succeeded; if so, continue waiting for stacking to finish!
        if (
            "log: Sequence processing succeeded." in out
            and "log: Time to process the last image for live stacking:" not in out
        ):
            out += self._read_until(
                (
                    "log: Time to process the last image for live stacking:",
                    "log: Stacking failed",
                    "log: Aborted",
                ),
                timeout=45.0,
            )

        # Keep input symlink alive for Siril's live_stack_00001.fit symlink until reset_session();
        # only remove any intermediate converted .fit if input was a RAW (.nef etc.)
        if frame_path.suffix.lower() not in (".fit", ".fits", ".fts"):
            conv_fit = self.work_dir / (Path(link_name).stem + ".fit")
            if conv_fit.exists():
                try:
                    conv_fit.unlink()
                except OSError:
                    pass

        low = out.lower()
        succeeded_marker = (
            "log: waiting for second image" in low
            or "log: time to process the last image for live stacking:" in low
            or "log: stacked image" in low
        )
        failed = (not succeeded_marker) or any(pat in low for pat in self.FAIL_PATTERNS)

        stars = 0
        fwhm = 0.0
        m = re.search(r"Found\s+(\d+)\s+.*stars.*FWHM\s+([0-9.]+)", out)
        if m:
            stars = int(m.group(1))
            fwhm = float(m.group(2))

        live_fits = self.work_dir / "live_stack_00001.fit"
        if not live_fits.exists():
            failed = True

        return (not failed), stars, fwhm, out

    def stop(self):
        if self.proc is not None:
            try:
                if self.proc.poll() is None and self.fd_in is not None:
                    os.write(self.fd_in, b"exit\n")
                    self.proc.wait(timeout=3)
            except Exception:
                try:
                    self.proc.kill()
                except Exception:
                    pass
            self.proc = None
        for fd_attr in ("fd_in", "fd_out"):
            fd = getattr(self, fd_attr)
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    pass
                setattr(self, fd_attr, None)
        self.ls_active = False


class LiveStreamEngine:
    def __init__(self, watch_dir: Path, sigma: float = 3.5, max_width: int = 1920,
                 auto_save_min: int = 3, rolling_keep: int = 0):
        self.watch_dir = watch_dir.resolve()
        self.watch_dir.mkdir(parents=True, exist_ok=True)
        self.saved_dir = self.watch_dir / "saved_stacks"
        self.work_dir = Path(tempfile.mkdtemp(prefix="d810_livestack_"))
        self.preview_jpg = self.work_dir / "preview.jpg"
        self.siril = SirilPipe(self.work_dir, sigma=sigma, rotate=True)

        self.max_width = max_width
        self.target_bg = 0.20
        self.shadow_clip = -2.8
        self.sigma = sigma
        self.auto_save_min = auto_save_min
        self.rolling_keep = rolling_keep

        self.lock = threading.Lock()
        self.siril_lock = threading.Lock()
        self.stop_event = threading.Event()
        self.listeners = []

        self.stack_count = 0
        self.current_source = None  # Path to current FITS or RAW being displayed
        self.version = 0
        self.state = {
            "watch_dir": str(self.watch_dir),
            "mode": "waiting",
            "headline": "WAITING FOR FRAMES",
            "detail": f"Watching {self.watch_dir}",
            "stack_count": 0,
            "stars": 0,
            "fwhm": 0.0,
            "last_file": "",
            "render_ms": 0,
            "version": 0,
            "capturing": False,
        }

        self.seen_files = set()
        self.capture_proc = None
        self.capture_thread = None
        self.capture_stop = threading.Event()

    def start(self):
        # Record pre-existing files so we only stream newly arriving frames
        for f in self._list_input_files():
            self.seen_files.add(f.name)
        print(f"[engine] Starting headless Siril in {self.work_dir}...", flush=True)
        self.siril.start()
        print(f"[engine] Siril ready. Watching {self.watch_dir}", flush=True)
        self.watch_thread = threading.Thread(target=self._watch_loop, daemon=True)
        self.watch_thread.start()

    def shutdown(self):
        self.stop_event.set()
        self.stop_capture()
        with self.siril_lock:
            self.siril.stop()
        shutil.rmtree(self.work_dir, ignore_errors=True)

    def _list_input_files(self):
        exts = {".nef", ".fit", ".fits", ".dng", ".cr2", ".arw"}
        files = []
        for entry in self.watch_dir.iterdir():
            if entry.is_file() and entry.suffix.lower() in exts:
                files.append(entry)
        files.sort(key=lambda p: (p.stat().st_mtime, p.name))
        return files

    def _wait_stable(self, path: Path, timeout: float = 10.0) -> bool:
        end = time.monotonic() + timeout
        last_size = -1
        stable_ticks = 0
        while time.monotonic() < end and not self.stop_event.is_set():
            try:
                sz = path.stat().st_size
            except OSError:
                return False
            if sz > 10000 and sz == last_size:
                stable_ticks += 1
                if stable_ticks >= 2:
                    return True
            else:
                stable_ticks = 0
            last_size = sz
            time.sleep(0.15)
        return path.exists() and path.stat().st_size > 10000

    def _render(self, src_path: Path) -> int:
        t0 = time.monotonic()
        cmd = [
            str(RENDER_BIN),
            str(src_path),
            str(self.preview_jpg),
            str(self.max_width),
            f"{self.target_bg:.3f}",
            f"{self.shadow_clip:.2f}",
        ]
        res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if res.returncode != 0:
            print(f"[render] error ({res.returncode}): {res.stderr.strip()}", flush=True)
            return 0
        self.current_source = src_path
        return int((time.monotonic() - t0) * 1000)

    def _broadcast(self):
        payload = json.dumps(self.get_state())
        dead = []
        with self.lock:
            for q in self.listeners:
                try:
                    q.append(payload)
                except Exception:
                    dead.append(q)
            for d in dead:
                self.listeners.remove(d)

    def get_state(self):
        with self.lock:
            return dict(self.state)

    def _set_state(self, **kwargs):
        with self.lock:
            self.state.update(kwargs)
        self._broadcast()

    def _auto_save_if_worthy(self, reason: str = "auto"):
        live_fits = self.work_dir / "live_stack_00001.fit"
        if self.stack_count >= self.auto_save_min and live_fits.exists():
            return self._save_stack_files(prefix=f"{reason}_stack")
        return None

    def _save_stack_files(self, prefix: str = "stack"):
        live_fits = self.work_dir / "live_stack_00001.fit"
        if not live_fits.exists():
            return None
        self.saved_dir.mkdir(parents=True, exist_ok=True)
        ts = datetime.now().strftime("%Y%m%d_%H%M%S")
        base = self.saved_dir / f"{prefix}_{ts}_{self.stack_count}f"
        shutil.copy2(live_fits, base.with_suffix(".fit"))
        if self.preview_jpg.exists():
            shutil.copy2(self.preview_jpg, base.with_suffix(".jpg"))
        print(f"[engine] Saved stack -> {base}.fit", flush=True)
        return base.with_suffix(".fit")

    def _prune_rolling(self):
        if self.rolling_keep <= 0:
            return
        files = self._list_input_files()
        if len(files) > self.rolling_keep:
            for old in files[:-self.rolling_keep]:
                try:
                    old.unlink()
                except OSError:
                    pass

    def process_frame(self, path: Path):
        if not self._wait_stable(path):
            return

        print(f"[engine] Processing {path.name} (current stack={self.stack_count})...", flush=True)
        with self.siril_lock:
            live_fits = self.work_dir / "live_stack_00001.fit"
            ok, stars, fwhm, _log = self.siril.livestack(path)

            if ok:
                self.stack_count += 1
                ms = self._render(live_fits)
                self.version += 1
                self._set_state(
                    mode="stacking",
                    headline=f"STACKING · {self.stack_count} {'frame' if self.stack_count == 1 else 'frames'}",
                    detail="Aligned & stacked via Siril",
                    stack_count=self.stack_count,
                    stars=stars,
                    fwhm=fwhm,
                    last_file=path.name,
                    render_ms=ms,
                    version=self.version,
                )
            else:
                # Failed to match current stack -> save old stack if good, reset, and use LATEST frame!
                saved = None
                if self.stack_count >= 1:
                    saved = self._auto_save_if_worthy("auto")
                prev = self.stack_count
                print(f"[engine] Match failed on {path.name} (was {prev}f) -> resetting to latest frame!", flush=True)
                self.siril.reset_session()
                self.stack_count = 0

                # Now seed Siril with THIS latest frame as Frame #1
                ok2, stars2, fwhm2, _log2 = self.siril.livestack(path)
                if ok2 and live_fits.exists():
                    self.stack_count = 1
                    ms = self._render(live_fits)
                    self.version += 1
                    note = f"Previous {prev}f saved · New angle started" if saved else "New angle — stack reset to latest"
                    self._set_state(
                        mode="reset",
                        headline="NEW ANGLE · 1 frame",
                        detail=note,
                        stack_count=1,
                        stars=stars2,
                        fwhm=fwhm2,
                        last_file=path.name,
                        render_ms=ms,
                        version=self.version,
                    )
                else:
                    # Even Frame #1 couldn't be stacked (e.g. panning blur / 0 stars):
                    # still show the latest RAW frame immediately so the video stream never freezes!
                    self.siril.reset_session()
                    self.stack_count = 0
                    ms = self._render(path)
                    self.version += 1
                    self._set_state(
                        mode="raw",
                        headline="LIVE RAW · latest frame",
                        detail="Could not align (panning/blur) — showing latest frame",
                        stack_count=0,
                        stars=0,
                        fwhm=0.0,
                        last_file=path.name,
                        render_ms=ms,
                        version=self.version,
                    )
        self._prune_rolling()

    def _watch_loop(self):
        while not self.stop_event.is_set():
            try:
                files = self._list_input_files()
                unseen = [f for f in files if f.name not in self.seen_files]
                if unseen:
                    # Always mark skipped backlog as seen and jump straight to the LATEST frame
                    # if multiple frames queued up, so the stream stays real-time!
                    if len(unseen) > 1:
                        for skipped in unseen[:-1]:
                            self.seen_files.add(skipped.name)
                            print(f"[engine] Skipping backlog frame {skipped.name} to stay live", flush=True)
                    latest = unseen[-1]
                    self.seen_files.add(latest.name)
                    self.process_frame(latest)
            except Exception as exc:
                print(f"[watch] error: {exc}", flush=True)
            time.sleep(0.25)

    def manual_reset(self):
        with self.siril_lock:
            saved = self._auto_save_if_worthy("manual")
            self.siril.reset_session()
            self.stack_count = 0
        self._set_state(
            mode="waiting",
            headline="STACK RESET",
            detail="Waiting for next frame" + (f" (saved {saved.name})" if saved else ""),
            stack_count=0,
        )
        return "Stack reset" + (f" (saved {saved.name})" if saved else "")

    def manual_save(self):
        with self.siril_lock:
            saved = self._save_stack_files("saved")
        if saved:
            return f"Saved {saved.name}"
        return "No stacked FITS to save yet"

    def update_params(self, target_bg=None, shadow_clip=None, sigma=None):
        re_render = False
        if target_bg is not None:
            self.target_bg = max(0.04, min(0.60, float(target_bg)))
            re_render = True
        if shadow_clip is not None:
            self.shadow_clip = max(-5.0, min(-0.5, float(shadow_clip)))
            re_render = True
        if sigma is not None and abs(float(sigma) - self.sigma) >= 0.1:
            self.sigma = max(1.0, min(12.0, float(sigma)))
            with self.siril_lock:
                self.siril.apply_findstar(self.sigma)
        if re_render and self.current_source and self.current_source.exists():
            with self.siril_lock:
                ms = self._render(self.current_source)
                self.version += 1
            self._set_state(render_ms=ms, version=self.version)

    def start_capture(self, shutter="1/2", iso="3200", fnumber="f/2.2", interval=0):
        if self.capture_thread and self.capture_thread.is_alive():
            return "Capture already running"
        self.capture_stop.clear()

        sh_sec = parse_shutter_seconds(shutter)
        if not interval or interval <= 0:
            interval = max(4, int(math.ceil(sh_sec)) + 4)

        def worker():
            self._set_state(capturing=True, detail=f"Configuring D810 ({fnumber}, {shutter}s, ISO {iso})…")
            cfg_cmd = [
                "gphoto2",
                "--set-config", "expprogram=M",
                "--set-config", "imagequality=NEF (Raw)",
                "--set-config", f"f-number={fnumber}",
                "--set-config", f"iso={iso}",
                "--set-config", f"shutterspeed2={shutter}",
                "--set-config", "longexpnr=Off",
            ]
            r = subprocess.run(cfg_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if r.returncode != 0:
                print(f"[capture] config failed: {r.stderr.strip()}", flush=True)
                self._set_state(capturing=False, detail=f"D810 error: {r.stderr.strip().splitlines()[-1] if r.stderr.strip() else 'check USB'}")
                return

            ts_tag = datetime.now().strftime("%H%M%S")
            cap_cmd = [
                "gphoto2",
                "--capture-image-and-download",
                "--frames", "0",
                "--interval", str(interval),
                "--filename", str(self.watch_dir / f"stream_{ts_tag}_%04n.%C"),
            ]
            print(f"[capture] running: {' '.join(cap_cmd)}", flush=True)
            self.capture_proc = subprocess.Popen(cap_cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
            while not self.capture_stop.is_set() and self.capture_proc.poll() is None:
                time.sleep(0.25)
            if self.capture_proc and self.capture_proc.poll() is None:
                self.capture_proc.terminate()
                try:
                    self.capture_proc.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    self.capture_proc.kill()
            self.capture_proc = None
            self._set_state(capturing=False)

        self.capture_thread = threading.Thread(target=worker, daemon=True)
        self.capture_thread.start()
        return f"Capturing {shutter}s @ {fnumber} ISO {iso} every {interval}s"

    def stop_capture(self):
        self.capture_stop.set()
        if self.capture_proc and self.capture_proc.poll() is None:
            try:
                self.capture_proc.terminate()
            except OSError:
                pass
        self._set_state(capturing=False)
        return "Capture stopped"


def make_handler(engine: LiveStreamEngine):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def _json(self, obj, status=HTTPStatus.OK):
            data = json.dumps(obj).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            path = urlparse(self.path).path
            if path == "/":
                data = HTML_PAGE.encode("utf-8")
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
            elif path == "/api/state":
                self._json(engine.get_state())
            elif path == "/image.jpg":
                if not engine.preview_jpg.exists():
                    self.send_error(HTTPStatus.NOT_FOUND)
                    return
                data = engine.preview_jpg.read_bytes()
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
            elif path == "/events":
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                q = [json.dumps(engine.get_state())]
                with engine.lock:
                    engine.listeners.append(q)
                try:
                    while not engine.stop_event.is_set():
                        if q:
                            msg = q.pop(0)
                            self.wfile.write(f"data: {msg}\n\n".encode("utf-8"))
                            self.wfile.flush()
                        else:
                            time.sleep(0.2)
                except (BrokenPipeError, ConnectionResetError):
                    pass
                finally:
                    with engine.lock:
                        if q in engine.listeners:
                            engine.listeners.remove(q)
            else:
                self.send_error(HTTPStatus.NOT_FOUND)

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length) if length > 0 else b"{}"
            try:
                body = json.loads(raw.decode("utf-8"))
            except Exception:
                body = {}
            path = urlparse(self.path).path
            if path == "/api/reset":
                self._json({"ok": True, "message": engine.manual_reset()})
            elif path == "/api/save":
                self._json({"ok": True, "message": engine.manual_save()})
            elif path == "/api/params":
                engine.update_params(
                    target_bg=body.get("target_bg"),
                    shadow_clip=body.get("shadow_clip"),
                    sigma=body.get("sigma"),
                )
                self._json({"ok": True})
            elif path == "/api/capture/start":
                msg = engine.start_capture(
                    shutter=str(body.get("shutter", "1/2")),
                    iso=str(body.get("iso", "3200")),
                    fnumber=str(body.get("fnumber", "f/2.2")),
                    interval=int(body.get("interval", 0)),
                )
                self._json({"ok": True, "message": msg})
            elif path == "/api/capture/stop":
                self._json({"ok": True, "message": engine.stop_capture()})
            else:
                self.send_error(HTTPStatus.NOT_FOUND)

    return Handler


def main():
    parser = argparse.ArgumentParser(description="D810 Auto-Resetting Live Stream Stacker")
    parser.add_argument("--dir", default=str(Path.home() / "Documents/astro/stream"),
                        help="Stream watch folder (default: ~/Documents/astro/stream)")
    parser.add_argument("--port", type=int, default=8765, help="Web UI port (default: 8765)")
    parser.add_argument("--sigma", type=float, default=3.5, help="Siril findstar sigma (default: 3.5)")
    parser.add_argument("--width", type=int, default=1920, help="Preview width in px (default: 1920)")
    parser.add_argument("--rolling", type=int, default=0,
                        help="Keep only last N raw files in watch folder (0 = keep all)")
    args = parser.parse_args()

    if not RENDER_BIN.exists():
        print(f"ERROR: Missing renderer binary at {RENDER_BIN}", file=sys.stderr)
        sys.exit(1)

    engine = LiveStreamEngine(
        watch_dir=Path(args.dir).expanduser(),
        sigma=args.sigma,
        max_width=args.width,
        rolling_keep=args.rolling,
    )
    engine.start()

    server = ThreadingHTTPServer(("127.0.0.1", args.port), make_handler(engine))
    url = f"http://127.0.0.1:{args.port}"
    print(f"[web] Live viewer ready at {url}", flush=True)

    def handle_sig(sig, frame):
        print("\n[engine] Shutting down...", flush=True)
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    try:
        server.serve_forever()
    finally:
        engine.shutdown()


if __name__ == "__main__":
    main()
