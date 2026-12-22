# D810 LiveStack

Minimal auto-resetting live-stacking folder watcher powered by headless **Siril** (`siril-cli -p`), a fast C++ FITS/RAW AutoStretch renderer, and **`mpv`**.

Take pictures however you like (e.g. `gphoto2`), and point `livestack` at the folder:

- **Camera stays still:** Siril aligns and stacks each incoming `.nef`/`.fit` image and pushes the updated image to `mpv` (and `live.jpg`).
- **Camera moves / match fails:** Saves the previous stack (if ≥ 3 frames) to `saved_stacks/`, resets Siril onto the latest photo, and shows it immediately—so it behaves like a continuous live video stream that smooths out whenever you hold still.

## Dependencies (Arch / Omarchy)

`siril`, `mpv`, `cfitsio`, `libraw`, `libjpeg-turbo`, `gcc`, `make`, `python3`

## Usage

```bash
make
./livestack ~/Documents/astro/stream
```

In another terminal, shoot into that folder with `gphoto2`:
```bash
gphoto2 --capture-image-and-download --frames 0 --interval 5 \
  --filename ~/Documents/astro/stream/light_%04n.%C
```

### Options

- `--sigma 3.5` — Siril star-finder sigma threshold
- `--stretch 0.20` — AutoStretch brightness (`0.08`–`0.40`)
- `--clip -2.8` — Black-point shadow clip in sigmas
- `--shift-only` — Faster shift-only registration (for equatorial mounts)
- `--save-min 3` — Auto-save stacks with at least N frames on reset (`0` to disable)
- `--no-view` — Only write `live.jpg` to disk without launching `mpv`

In `mpv`: `Alt` + `+`/`-` to zoom, `Alt` + arrows to pan, `q` to close.
