# LiveStack

Minimal, low-latency auto-resetting live-stacking folder watcher for any RAW DSLR, mirrorless, or astro FITS camera, powered by headless **Siril** (`siril-cli -p`), a single-pass C++ native Bayer CFA FITS / AutoStretch renderer, and a lightweight native **Qt6** viewer (`livestack-view`).

- **Camera stays still:** Siril aligns and stacks each incoming RAW (`.nef`, `.cr2`, `.cr3`, `.arw`, `.raf`, `.orf`, `.rw2`, `.pef`, `.dng`) or `.fit`/`.fits` frame at full native sensor quality and updates the lossless display with a persistent stack counter and lag indicator.
- **New photo arrives:** Immediately displays a compact **`New photo · + stacking…`** pill in the bottom-right corner, then hides it cleanly once stacked.
- **Camera moves / match fails:** Immediately displays the new frame, auto-saves the previous stack to `saved_stacks/` (if ≥ `--save-min`), and resets Siril onto the latest photo.

## Dependencies

- **Arch / Omarchy Linux:** `gphoto2`, `siril` (with `libraw`), `qt6-base`, `cfitsio`, `libraw`, `libjpeg-turbo`, `gcc`, `make`, `python3` (`mpv` optional, only for Live View focusing)
- **macOS (Homebrew):**
  ```bash
  brew install gphoto2 qt cfitsio libraw jpeg-turbo pkg-config mpv
  brew install --cask siril
  ```
  *(On macOS, `livestack` automatically finds `/Applications/Siril.app/Contents/MacOS/siril-cli`. Before running `gphoto2`, run `killall PTPCamera` if macOS grabs the camera over USB.)*

## Build

```bash
make
```

---

## Camera Prep (Nikon D810 Example)

Set once on the camera body before starting:
- **Autofocus:** `M` (manual) · **Lens VR / IS / IBIS:** `Off`
- **Long Exposure NR:** `Off` · **High ISO NR:** `Off`
- **Exposure delay mode:** `2 s` (on Nikon: **Menu → Custom Settings `d` → Exposure delay mode**) — eliminates mirror-slap vibration while keeping the sensor cool between shots
- **Cable:** Loop/clip the USB cable to a tripod leg for strain relief; if saving to an external SSD, plug the camera and SSD into separate laptop USB ports

*(Note: The `gphoto2 --set-config` keys below are tested on Nikon D810. For Canon/Sony/Fuji bodies, run `gphoto2 --list-config` to check the exact config key names for shutter, ISO, aperture, and image quality.)*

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

### Native C++ preview for Nikon NEF

For a fast, in-memory preview, install OpenCV (4 or 5, including development headers and pkg-config metadata) alongside the build dependencies. The first run builds the C++ worker automatically. Start the watcher before starting camera downloads in Terminal 2.

```bash
./livestack --cpp --width 0 ~/Documents/astro/stream
```

For full sensor resolution and 30 s exposures with matching calibration masters, use

```bash
./livestack --cpp --full-res --width 0 ~/Documents/astro/stream \
  --dark ~/Documents/astro/session1/masters/master_dark.fit \
  --flat ~/Documents/astro/session1/masters/master_flat.fit
```

The worker reads each new RGGB NEF directly with LibRaw and applies the optional masters to the sensor samples. The default groups each 2×2 Bayer block into one RGB pixel. With `--full-res`, bilinear demosaicing keeps each measured sample at its original location and interpolates the two missing colors. This uses more memory and processing time.

`--full-res` controls the stack. `--width` only limits the preview sent to the viewer. On the D810 the dimensions are

| Mode | Stack and viewer with `--width 0` | Viewer with default width limit |
| --- | --- | --- |
| `--cpp` | 3690 × 2464 | 1845 × 1232 |
| `--cpp --full-res` | 7380 × 4928 | 2460 × 1642 |

Both modes locate stars on the same 2×2 green grid and align each frame to the first with translation and rotation. The viewer reports rotation, center shift, matched stars, residual RMS and estimated FWHM. Pixel measurements use the original sensor scale. Use `--shift-only` to disable rotation or `--existing` to include NEFs already in the folder.

In `FWHM 3.22-frame 3.33-stack`, the first number is the median star width in the latest exposure. The second is measured on the accumulated green channel before display stretching and resizing. The star count refers to the latest exposure. A dash means no reliable measurement was available. With 2×2 binning, the stack width can differ from the frame width even on the first exposure.

By default (`--max-misses 1`), a failed match immediately displays the latest frame and makes it frame 1 of a new stack. The next frame is aligned to that new reference. Higher values hold the previous stack on screen and skip unmatched frames until the specified number of consecutive misses is reached.

The stack stays in memory and is discarded on reset or exit. `--no-view` writes only the current `live.ppm`. Use the default Siril mode for saved FITS stacks.

Run `make test-native` to test both resolutions, Bayer interpolation, rotation, translation, missing stars, edge coverage and resets.

### Terminal 1 — Start the folder watcher (`livestack-view` opens immediately)

```bash
./livestack ~/Documents/astro/stream
```

**Viewer shortcuts (also shown in the bottom-left corner):**
- `Scroll` / `+` / `-` zoom · `Drag` pan · `F` / double-click fit · `R` reset stack
- `1` / `2` contrast · `3` / `4` brightness · `0` reset tone
- `H` toggle HUD · `Q` / `Esc` quit

Or streaming directly to an external SSD (Siril's heavy temp files stay in `/tmp`, capped at ~450 MB):
```bash
./livestack /run/media/$USER/<SSD_NAME>/astro/stream      # Linux
./livestack /Volumes/<SSD_NAME>/astro/stream              # macOS
```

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
- **Interval guide:** Full 36 MP Siril stacking takes ~7–8s/frame, so `--interval 10` keeps the HUD green (`OK`) with zero lag. On a static tripod, keep shutter short enough to avoid star trails (`1/2`s at 135mm); on an equatorial mount, use `15`–`30`s at `ISO 800` with `--interval` set to exposure + ~10s.

### `livestack` CLI Options (`./livestack --help`)

- **Stacking** includes `--cpp`, `--full-res`, `--dark <file.fit>`, `--flat <file.fit>`, `--shift-only` (EQ mount) and `--32bits` (Siril only).
- **Star detection:** `--sigma 3.5`, `--radius 5`, `--roundness 0.4`, `--relax`
- **Reset & buffer:** `--max-misses 1`, `--max-frames 0`, `--save-min 3`, `--rolling 0`, `--existing`
- **Stretch & viewer:** `--stretch 0.20`, `--clip -2.8`, `--linked`, `--width 2560` (`0`=full res), `--no-osd`, `--no-view`

---

## 3. Target Mode (Capture Lights for Full Post-Processing in Siril)

Create Siril's standard 4-folder layout for a session:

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

### Stacking the target session in Siril

1. Open **Siril** and run `cd ~/Documents/astro/session1` in the bottom command bar.
2. Run **Scripts → `OSC_Preprocessing`** (calibrates with `darks`/`biases`/`flats`, debayers, aligns, sigma-clips, and saves `result.fit`).

## License

MIT — see [LICENSE](LICENSE).
