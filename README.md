# LiveStack

Two native **C++17 / Qt6** tools for astrophotography. `livecapture` controls a USB camera and downloads photos. `livestack` watches a folder and live-stacks incoming RGGB Nikon NEFs. You can run either one on its own.

- **Camera stays still:** Reads each incoming `.nef` directly with LibRaw, applies optional master dark/flat calibration, aligns with translation and rotation, stacks in memory at full native sensor resolution by default (or 2×2 / 4×4 binned with `--bin`), and streams the stretched RGB image directly into the Qt6 viewer in memory with zero temp-file I/O.
- **Camera moves / match fails:** Immediately displays the new frame and starts a new stack on it (or holds the previous stack for `--max-misses` consecutive misses).

## Dependencies

- **Arch / Omarchy Linux:** `gphoto2`, `qt6-base`, `cfitsio`, `libraw`, `opencv`, `gcc`, `make` (`mpv` optional, only for Live View focusing)
- **macOS (Homebrew):**
  ```bash
  brew install gphoto2 qt cfitsio libraw opencv pkg-config mpv
  ```
  *(Before running `gphoto2` on macOS, run `killall PTPCamera` if macOS grabs the camera over USB.)*

## Build

```bash
make
```

`make livecapture` builds just the camera UI. It needs Qt6 Widgets and Concurrent, LibRaw, a C++17 compiler, Make and pkg-config. Real capture also needs the `gphoto2` command.

Run both test suites with:

```bash
make test
```

---

## LiveCapture

### Try it without a camera

```bash
./livecapture --demo
```

Set **Frames** to 3, leave **Interval** at 0 and press **Ctrl+Enter**. Watch the counter, progress bar and last filename. Demo mode never calls `gphoto2`. It uses separate preferences and writes sample star-field PNGs under `~/Pictures/LiveCapture Demo/stream` by default. Each simulated shot takes 1.2 seconds. Selected settings are stored as PNG metadata. These samples won't trigger the NEF stacker.

### Capture from USB

```bash
./livecapture                         # remembers the last root and subfolder
./livecapture ~/Documents/astro/night1 # override the session root
```

Connect the camera, close other camera apps and press **F5**. Select a camera if several are connected. The header shows the port and available battery, serial and firmware details. **Settings** searches the camera's configuration by name or path. Read-only information and one-shot device actions are displayed without controls. Changes are sent at the start of capture. Rescan after changing settings on the camera body.

Choose **Current camera** for a single shot using the camera's settings, or pick **Stream**, **Lights**, **Darks**, **Biases** or **Flats** for the Nikon examples below. Check the settings against your lens and camera before shooting. **Save** creates or replaces a personal preset with the main camera controls, edited advanced settings, frame count, interval and bulb duration. Uncheck **Include subfolder** to leave the current folder alone when loading it. Presets never change the root.

Type a relative subfolder such as `M31/lights`, or leave it blank for the root. Missing folders are created when you start. For live stacking, choose **Stream** and open `./livestack ~/Documents/astro/stream` in another terminal, adjusting the path to match the destination shown.

LiveCapture names each shot using only its local start timestamp down to milliseconds, for example `20261229_004015_237.nef`. A RAW and JPEG pair shares the same timestamp. If a timestamp is taken, LiveCapture advances to the next free millisecond. Demo PNGs follow the same rule. Downloads go into a private temporary directory with overwrite prompts disabled. LiveCapture moves completed files into the session without replacing existing photos. If the move fails, the error shows where to recover the download.

**Frames** set to 0 shoots continuously. **Interval** measures seconds between shot starts. Each download finishes before the next shot starts. Select **Bulb** on supported cameras to show the duration field. LiveCapture requests that the camera retain copies on its card (`--keep`). Check free space before a long run. Stop or close the window to finish the current shot and end the sequence.

### Reviewing shots

Enlarge the window or press **F11** to see a preview next to the controls in a wide window or above them in a tall one. LiveCapture shows the newest JPEG, PNG or embedded NEF preview in the destination folder. Use the arrows to review earlier files and **Latest** to resume following new shots. Scroll to zoom, drag to pan and double-click to fit. This view reads saved photos and leaves the USB connection free for capture.

The window follows the active Omarchy palette and uses a dark fallback elsewhere. All controls are also clickable.

| Key | Action |
|---|---|
| Ctrl+Enter / Esc | Start / stop capture |
| F5 / F1 | Rescan / show shortcuts |
| F11 | Toggle full screen |
| Alt+Left / Right / End | Previous photo / next photo / follow latest |
| Ctrl++ / Ctrl+- / Ctrl+0 | Zoom in / out / fit preview |
| Ctrl+P / Ctrl+S | Pick / save a preset |
| Ctrl+, | Open all camera settings |
| Ctrl+F / ↓ | Filter settings / edit first match |
| Alt+S / A / I | Shutter / aperture / ISO |
| Alt+M / Q / N | Mode / quality / long exposure noise reduction |
| Alt+F / T / B | Frames / interval / bulb duration |
| Alt+R / D | Root / subfolder |
| Tab / Shift+Tab | Next / previous control |
| Ctrl+Q / Ctrl+W | Close |

---

## Camera Prep (Nikon D810 Example)

Set once on the camera body before starting:
- **Autofocus:** `M` (manual) · **Lens VR / IS / IBIS:** `Off`
- **Long Exposure NR:** `Off` · **High ISO NR:** `Off`
- **Exposure delay mode:** `2 s` (on Nikon: **Menu → Custom Settings `d` → Exposure delay mode**) — eliminates mirror-slap vibration while keeping the sensor cool between shots
- **Cable:** Loop/clip the USB cable to a tripod leg for strain relief; if saving to an external SSD, plug the camera and SSD into separate laptop USB ports

---

## 1. Live View Mode (Focusing)

Stream Live View over USB directly into `mpv`:

```bash
gphoto2 --stdout --capture-movie | mpv \
  --demuxer=lavf --demuxer-lavf-format=mjpeg \
  --profile=low-latency --no-cache --untimed -
```

**`mpv` controls:**
- Zoom in / out: `Alt` + `+` / `-` · Pan: `Alt` + Arrow keys · Reset zoom: `Alt` + `Backspace`
- Boost faint stars: `3`/`4` (brightness), `1`/`2` (contrast), `5`/`6` (gamma)
- **Quit Live View:** `q` *(always close Live View before taking stills; USB PTP cannot run both at once)*

---

## 2. Live-Stacking Stream Mode (Auto-Resetting Night Vision)

### Terminal 1 — Start the folder watcher (`livestack` opens immediately)

Full sensor resolution (default, `--bin 1`):

```bash
./livestack ~/Documents/astro/stream
```

With matching calibration masters:

```bash
./livestack ~/Documents/astro/stream \
  --dark ~/Documents/astro/session1/masters/master_dark.fit \
  --flat ~/Documents/astro/session1/masters/master_flat.fit
```

Bin 2×2 or 4×4 pixels together for faster stacking and lower memory usage:

```bash
./livestack --bin 2 ~/Documents/astro/stream
./livestack --bin 4 ~/Documents/astro/stream
```

**Viewer shortcuts (also shown in the bottom-left corner):**
- `T` / `/` pick target deep sky object (plate-solved push-to arrow & `X` reticle)
- `Scroll` / `+` / `-` zoom · `Drag` pan · `Space` / double-click fit · `R` reset stack · `S` cycle stretch (`MTF` / `Asinh` / `Log` / `Linear`) · `F` toggle quality filter
- `1` / `2` contrast · `3` / `4` brightness · `0` reset tone & stretch
- `H` toggle HUD · `Q` / `Esc` quit

Or streaming directly from an external SSD:
```bash
./livestack /run/media/$USER/<SSD_NAME>/astro/stream      # Linux
./livestack /Volumes/<SSD_NAME>/astro/stream              # macOS
```

### How Resolution & Binning Work

`livestack` reads each new RGGB NEF directly with LibRaw and applies optional master dark/flat FITS calibration to the sensor samples:
- **`--bin 1` (default, full resolution):** bilinear demosaicing keeps each measured sample at its original sensor location and interpolates the two missing channels.
- **`--bin 2`:** groups each 2×2 Bayer block into one RGB pixel (4× fewer pixels).
- **`--bin 4`:** averages 2×2 Bayer blocks (4×4 sensor pixels) into one RGB pixel (16× fewer pixels).

The viewer always displays the full stack resolution. On the Nikon D810 the dimensions are:

| Mode | Stack & viewer resolution |
| --- | --- |
| default (`--bin 1`) | 7380 × 4928 |
| `--bin 2` | 3690 × 2464 |
| `--bin 4` | 1845 × 1232 |

All modes locate stars on the same 2×2 green grid and align each frame to the first with translation and rotation. The viewer reports rotation, center shift, matched stars, residual RMS, and estimated FWHM (all in original sensor pixels). Use `--shift-only` to disable rotation or `--existing` to include NEFs already in the folder.

By default (`--max-misses 1`), a failed match immediately displays the latest frame and makes it frame 1 of a new stack. Higher values hold the previous stack on screen and skip unmatched frames until the specified number of consecutive misses is reached.

The stack stays in memory and is discarded on reset or exit. `--no-view` runs headless without opening Qt and writes the current `live.ppm` in the watched folder.

### Terminal 2 — Capture into the watched folder

Run `./livecapture ~/Documents/astro` and choose **Stream**, or use the following commands directly.

```bash
mkdir -p ~/Documents/astro/stream

gphoto2 \
  --set-config expprogram=M \
  --set-config imagequality="NEF (Raw)" \
  --set-config f-number=f/2.2 \
  --set-config iso=3200 \
  --set-config shutterspeed2=1/2 \
  --set-config longexpnr=Off

gphoto2 \
  --capture-image-and-download \
  --frames 0 \
  --interval 10 \
  --skip-existing --filename ~/Documents/astro/stream/%Y%m%d_%H%M%S.%C
```

- The manual commands use second-resolution timestamps. Use LiveCapture for millisecond resolution.
- On a static tripod, keep shutter short enough to avoid star trails (`1/2`s at 135mm); on an equatorial mount, use `15`–`30`s at `ISO 800` with `--interval` set above your exposure + frame processing time (or pass `--bin 2` / `--bin 4` for faster cadence).

### `livestack` CLI Options (`./livestack --help`)

- **Stacking:** `--bin {1,2,4}` (default `1`), `--dark <file.fit>`, `--flat <file.fit>`, `--shift-only` (EQ mount), `--quality-filter` (reject soft/cloudy frames, toggle with `F`)
- **Reset & file handling:** `--max-misses 1`, `--max-frames 0`, `--rolling 0`, `--existing`
- **Stretch & viewer:** `--stretch 0.20`, `--clip -2.8`, `--stretch-mode mtf|asinh|log|linear`, `--no-view`
- **Deep sky finder (plate solving):** `--target <DSO>` (e.g. `M31`, `NGC7000`, `"Orion Nebula"`), `--focal <mm>`, `--fov <deg>`, `--sensor-width <mm>` (default `35.9`), `--catalog-dir <dir>`, `--no-solve`

### Deep Sky Finder (Plate-Solved Push-To)

`livestack` includes an offline C++17 Tetra3-style 4-star geometric plate solver (`data/stars.db`, covering ~6°–60° FOV / 35–300mm lenses using HYG v4.4 stars) and an OpenNGC deep sky catalog (`data/dso.tsv`, 12,165 Messier/NGC/IC objects).

```bash
./livestack ~/Documents/astro/stream --target M31
./livestack ~/Documents/astro/stream --target "Orion Nebula" --focal 135
```

- Press **`T`** (or **`/`**) at any time in the viewer to search and lock onto any Messier, NGC, IC, or named DSO (or press `Del` in the picker to clear the target).
- **Outside FOV:** displays an edge-pinned directional arrow pointing along the shortest great circle toward the object with remaining angular distance (in degrees and FOV multiples).
- **Inside FOV:** draws an **`X`** reticle anchored directly on the object's coordinates (tracks zoom and pan).
- Works completely offline with no GPS, compass, or clock needed; solves frame 1 and each new pointing after a camera move (`RESET`) and reuses the stack's alignment on subsequent frames.

---

## 3. Target Mode (Capture Lights for Offline Post-Processing)

Create a standard 4-folder layout for a session:

```bash
mkdir -p ~/Documents/astro/session1/{lights,darks,biases,flats}
```

### Exposures up to 30 seconds (example: 120 × 30s at ISO 800 on EQ mount)

```bash
gphoto2 \
  --set-config expprogram=M \
  --set-config imagequality="NEF (Raw)" \
  --set-config f-number=f/2.2 \
  --set-config iso=800 \
  --set-config shutterspeed2=30 \
  --set-config longexpnr=Off

gphoto2 \
  --capture-image-and-download \
  --frames 120 \
  --interval 35 \
  --skip-existing --filename ~/Documents/astro/session1/lights/%Y%m%d_%H%M%S.%C
```

### Bulb exposures > 30 seconds (example: 60 × 60s on EQ mount)

```bash
gphoto2 \
  --set-config expprogram=M \
  --set-config imagequality="NEF (Raw)" \
  --set-config f-number=f/2.2 \
  --set-config iso=800 \
  --set-config shutterspeed2=Bulb \
  --set-config longexpnr=Off

for i in $(seq -w 1 60); do
  gphoto2 \
    --set-config bulb=1 \
    --wait-event=60s \
    --set-config bulb=0 \
    --wait-event-and-download=5s \
    --skip-existing --filename ~/Documents/astro/session1/lights/%Y%m%d_%H%M%S.%C
  sleep 3
done
```

---

## 4. Calibration Frames

Keep the **exact same ISO** (and same **aperture & focus** for flats) as your `lights/`.

### Biases (30–50 frames — lens cap ON, fastest shutter `1/8000`)

```bash
gphoto2 --set-config shutterspeed2=1/8000
gphoto2 \
  --capture-image-and-download \
  --frames 40 \
  --interval 3 \
  --skip-existing --filename ~/Documents/astro/session1/biases/%Y%m%d_%H%M%S.%C
```

### Darks (20–30 frames — lens cap ON, same shutter speed & temperature as lights)

For exposures ≤ 30s (e.g. matching `30`s lights):
```bash
gphoto2 --set-config shutterspeed2=30
gphoto2 \
  --capture-image-and-download \
  --frames 25 \
  --interval 35 \
  --skip-existing --filename ~/Documents/astro/session1/darks/%Y%m%d_%H%M%S.%C
```

For Bulb lights (e.g. matching `60`s lights):
```bash
gphoto2 --set-config shutterspeed2=Bulb
for i in $(seq -w 1 20); do
  gphoto2 \
    --set-config bulb=1 \
    --wait-event=60s \
    --set-config bulb=0 \
    --wait-event-and-download=5s \
    --skip-existing --filename ~/Documents/astro/session1/darks/%Y%m%d_%H%M%S.%C
  sleep 3
done
```

### Flats (20–30 frames — same focus & aperture, uniform white light source)

Place a white tablet/phone screen (or evenly lit white t-shirt) flat over the lens hood. Find a shutter speed that puts the camera histogram near the middle (~30–50%, e.g. `1/100` to `1/10`), then shoot:

```bash
gphoto2 --set-config shutterspeed2=1/60
gphoto2 \
  --capture-image-and-download \
  --frames 25 \
  --interval 3 \
  --skip-existing --filename ~/Documents/astro/session1/flats/%Y%m%d_%H%M%S.%C
```

## License

MIT — see [LICENSE](LICENSE).
