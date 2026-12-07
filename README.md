<p align="center">
  <img src="vectornx.png" alt="VectorNX logo" width="200">
</p>

<h1 align="center">VectorNX</h1>

<p align="center">Play <b>Vector</b> (Nekki) on your Nintendo Switch.</p>

VectorNX is a homebrew loader that runs the Android build of Vector on the Switch. It contains no game code or game data, so you need to own Vector and supply your own APK.

> **Legal:** buy Vector on Google Play and keep your APK private. Never share the APK, the extracted `.so` files, or `assets/bin/Data`. Nothing in this repository replaces the game.

---

## What you need

- A Switch running Atmosphère with hbmenu
- A microSD card (FAT32 or exFAT)
- **Vector Full 1.5.0** (`com.nekki.vector.paid`, build 5000131), bought on [Google Play](https://play.google.com/store/apps/details?id=com.nekki.vector.paid)
- A **patched, single `.apk`** of your own purchased copy. The stock Play Store APK checks Google Play Services for a license and may not boot, so the check must be removed. Split bundles (`.apks` / `.xapk`) will not work.
- **`vector_nx.nro`** from the [Releases](../../releases) page (or [build it yourself](#building-from-source))
- Either the Windows launcher or Python 3 (see below)

---

## Setup

### Option A: Windows launcher (easiest)

The `launcher/` app does everything for you. Pick your APK and an install folder (such as your SD card) and it will:

1. Check that the APK is Vector 1.5.0
2. Extract the files the loader needs
3. Build and verify the asset pack
4. Copy `vector_nx.nro` and write `config.txt`

See `launcher/README.md` for details.

### Option B: Python script

```powershell
python tools/stage_sd.py <patched-vector.apk> --out stage/vector --nro vector_nx.nro --pack --pack-only
```

This reads your APK without changing it and creates a `stage/vector/` folder ready to copy.

### Copy to the SD card

Copy the **contents** of the output folder to:

```text
sdmc:/switch/vector/
```

### Launch

Open hbmenu, hold **R** over any game, and choose `vector_nx`.

---

## Controls

**Handheld:** use the touchscreen.

**Controller:**

| Input | Action |
|---|---|
| B / D-pad Up | Swipe up |
| Y / D-pad Right | Swipe right |
| A / D-pad Down | Swipe down |
| X / D-pad Left | Swipe left |
| ZL / ZR | Tap / confirm |
| Right-stick click | Back |
| Left stick | Move cursor (appears on movement, hides after 5 s idle) |
| `-` | Gyro pointing |
| Left-stick click + D-pad Up/Down | Pointer sensitivity |

Menu and gameplay use different swipe anchors automatically: in the menu the
D-pad gestures start from the fixed screen centre, while in gameplay they follow
the cursor. The loader detects the `Level` scene (`LevelSceneController`) and
switches profiles without a manual toggle. In the menu, **A** is tap/confirm and
**B** is Back; in gameplay the face buttons keep the swipe mapping above.

The on-screen cursor only appears while the left stick (or a mouse/gyro) is in
use. Touching A/B/X/Y or the D-pad hides it, and it also fades out after 5 seconds
without stick movement, so gesture play stays unobstructed.

---

## Settings

Edit `sdmc:/switch/vector/config.txt` (created on first run):

```ini
language=auto
render_width=960
render_height=540
framerate=60
log=0
```

| Setting | What it does |
|---|---|
| `language` | `auto`, or a code such as `en`, `ru`, `ja`, `zh_CN` |
| `render_width` / `render_height` | Render size. `960x540` is the stable-60 setting; `1280` / `720` is best quality but is GPU-bound in heavy scenes |
| `handheld_quality` | `1` (default) keeps the configured size in handheld; `0` caps handheld rendering at `960x540` as a last-resort performance mode |
| `msaa` | `0` (default) forces anti-aliasing off for a large GPU saving at 720p; `1` keeps the game's requested MSAA |
| `framerate` | Locked to 60. Other values are ignored |
| `log` | `1` writes `debug.log` for troubleshooting, `0` for normal play |
| `perf` | `1` arms the low-overhead frame-time harness (`perf.csv`, `perf_summary.txt`); `0` is off |
| `perf_gpu` | `1` adds GL timer-query GPU timing while `perf=1`; set `0` for an A/B run |
| `wait_cap_ms` | Safety cap for otherwise infinite cond/futex waits. Default `100`; must stay above one 60 Hz frame. `16` was the old value; the A/B showed it was not the 60 fps limiter |

With `perf=1`, boot creates `perf.csv` (header only) and `perf_status.txt`; if
those are absent, check `debug.log` for `[perf] armed` and confirm you copied the
latest NRO. The harness records in RAM and flushes from a background worker, so
it does not put SD writes on the render thread. See
[docs/PERFORMANCE.md](docs/PERFORMANCE.md) for the frame path, the repeatable
3x3000-frame test, and how to read the CSV. `python tools/perf_report.py
perf.csv` prints the summary and run-to-run variance.

---

## Save files

Progress is stored on the SD card in `sdmc:/switch/vector/`:

- `prefs.kv` (settings and progress flags)
- `UserData.data` (your game progress)

To back up or move your progress, copy both files. Exit the game with HOME and wait a moment before removing the SD card so saving can finish.

---

## Troubleshooting

- **Black screen:** set `log=1` in `config.txt`, relaunch, and open `sdmc:/switch/vector/debug.log`. The first line should say `vector_nx 0.6.2-pack`.
- **No sound:** check the `[fmod]` lines in `debug.log` to see which stage failed.
- **Slow first level load:** this is the SD card. Make sure you are using the asset pack (the boot log should say `[pack] mounted`). A faster card also helps.
- **Hash warning when staging:** usually harmless if your APK has the same arm64 libraries and Unity data. The development copy was a patched single APK of 156,088,008 bytes (SHA-256 `72EB91A77604D53BF896458B1D8EC6927EC1A8ED929DA4DB964C5004A243FFAD`). A different patch tool will give a different hash.

## Known limitations

- The intro and ending cinematics are skipped, because there is no Android video decoder. The game continues at the title menu.

---

## Building from source

You only need this if you do not want to use the release NRO.

Install devkitPro with the Switch toolchain:

```bash
pacman -S switch-dev devkitA64 switch-tools
pacman -S switch-mesa switch-libdrm_nouveau switch-sdl2 switch-zlib switch-libpng
export DEVKITPRO=/opt/devkitpro
make
```

The result is `vector_nx.nro`. The build converts `icon.png` from the repository root into the required 256x256 JPEG NRO icon (this needs Pillow: `python -m pip install Pillow`), so make sure you have the right to redistribute whatever artwork you use.

---

## Credits

Built on the MIT-licensed SoLoader lineage (badpiggies_nx, colorsheep_nx, laytonbmr_nx) and the Phigros/aota Unity ports. Uses devkitPro, libnx, Mesa, SDL2 and zlib.

Vector is (c) Nekki. This project is not affiliated with Nekki.
