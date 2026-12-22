# D810 LiveStack

Auto-resetting night-vision live stacker for Nikon D810 (and other `gphoto2` DSLRs) on Linux, powered by headless **Siril** (`siril-cli -p`), **`gphoto2`**, and a fast native C++ FITS/RAW MTF AutoStretch renderer.

## How It Works

- **Hold still on a target:** Siril debayers, star-aligns (with rotation), and stacks every incoming `.nef` frame live (`STACKING · 1 → 2 → 3 → …`), smoothing noise and bringing out fainter stars.
- **Move / pan to a new angle:** When a new frame fails to match the previous stack, any stack with ≥ 3 frames is automatically saved to `saved_stacks/`, Siril resets, and the viewer immediately displays the latest frame (`NEW ANGLE · 1 frame`, or `LIVE RAW` if still mid-pan).

## Dependencies (Arch / Omarchy)

- `gphoto2`
- `siril` (with `libraw` support)
- `cfitsio`, `libraw`, `libjpeg-turbo`, `gcc`, `make`, `python3`

## Build & Run

```bash
make
./d810-livestack
```

Then open **http://127.0.0.1:8765** in your browser and click **▶ Start Capture**.

### CLI Options

```bash
./d810-livestack \
  --dir ~/Documents/astro/stream \
  --port 8765 \
  --sigma 3.5 \
  --width 1920 \
  --rolling 0
```

- `--dir`: Folder watched for incoming `.nef` / `.fit` frames (and where built-in `gphoto2` capture saves).
- `--sigma`: Siril `setfindstar -sigma=` star-detection threshold (default `3.5`).
- `--rolling N`: Keep only the latest `N` raw files in the watch folder (`0` = keep all).

### Viewer Controls

- **Scroll:** Zoom · **Drag:** Pan · **Double-click / `F`:** Fit to screen
- **`H`:** Toggle night-vision HUD on/off
- **Stretch / Black / Sigma sliders:** Live MTF AutoStretch & star-detection tuning
- **Reset Stack / Save Stack:** Manual reset or export to `<dir>/saved_stacks/`
