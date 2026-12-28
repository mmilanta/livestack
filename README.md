# LiveStack

Minimal, low-latency auto-resetting live-stacking folder watcher for RGGB Nikon NEF frames — built as a single native **C++17 / Qt6** binary (`livestack`).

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

Run tests with:

```bash
make test
```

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
  --filename ~/Documents/astro/stream/sky_%Y%m%d_%H%M%S.%C
```

- Using `%Y%m%d_%H%M%S` prevents overwrite prompts and ensures every frame is treated as new.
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

### Exposures up to 30 seconds (example: 120 × 15s at ISO 800 on EQ mount)

```bash
gphoto2 \
  --set-config expprogram=M \
  --set-config imagequality="NEF (Raw)" \
  --set-config f-number=f/2.2 \
  --set-config iso=800 \
  --set-config shutterspeed2=15 \
  --set-config longexpnr=Off

gphoto2 \
  --capture-image-and-download \
  --frames 120 \
  --interval 20 \
  --filename ~/Documents/astro/session1/lights/light_%04n.%C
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
    --filename ~/Documents/astro/session1/lights/light_${i}.%C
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
  --filename ~/Documents/astro/session1/biases/bias_%04n.%C
```

### Darks (20–30 frames — lens cap ON, same shutter speed & temperature as lights)

For exposures ≤ 30s (e.g. matching `15`s lights):
```bash
gphoto2 --set-config shutterspeed2=15
gphoto2 \
  --capture-image-and-download \
  --frames 25 \
  --interval 20 \
  --filename ~/Documents/astro/session1/darks/dark_%04n.%C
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
    --filename ~/Documents/astro/session1/darks/dark_${i}.%C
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
  --filename ~/Documents/astro/session1/flats/flat_%04n.%C
```

## License

MIT — see [LICENSE](LICENSE).
