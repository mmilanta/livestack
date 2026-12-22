# D810 LiveStack

Minimal, low-latency auto-resetting live-stacking folder watcher powered by headless **Siril** (`siril-cli -p`), a single-pass C++ FITS/RAW AutoStretch renderer, and **`mpv`**.

Take pictures however you like (e.g. `gphoto2`), and point `livestack` at the folder:

- **Camera stays still:** Siril aligns and stacks each incoming `.nef`/`.fit` image and updates `mpv` + `live.jpg`.
- **Camera moves / match fails:** Immediately displays the new frame in `mpv` (zero extra decode/render delay), auto-saves the previous stack to `saved_stacks/` (if ≥ `--save-min`), and resets Siril onto the latest photo.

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

## CLI Options

Run `./livestack --help` for full details:

- **Siril stacking:** `--dark <file>`, `--flat <file>`, `--shift-only`, `--32bits`, `--full-res`
- **Star detection:** `--sigma 3.5`, `--radius 4`, `--roundness 0.4`, `--relax`
- **Reset & buffer:** `--max-misses 1`, `--max-frames 0`, `--save-min 3`, `--rolling 0`, `--existing`
- **Stretch & viewer:** `--stretch 0.20`, `--clip -2.8`, `--linked`, `--width 1920`, `--no-osd`, `--no-view`

In `mpv`: `Alt` + `+`/`-` to zoom, `Alt` + arrows to pan, `q` to close.
