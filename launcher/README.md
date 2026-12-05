# VectorNX Setup (Windows launcher)

A small, fast Rust/egui launcher that prepares a Vector game folder from your
own Vector APK. It does **not** launch the game and it does **not** contain or
download game data. You choose any folder; when it is ready, copy the contents
to `sdmc:/switch/vector/` on the Switch SD card.

## What it does

1. Reads the APK's Android manifest and checks the package
   (`com.nekki.vector.paid`) and version (`1.5.0`).
2. Shows the APK SHA-256, signature presence, and a best-effort patch status.
   Patched/unverified APKs are allowed after an explicit warning; stock or
   wrong-version APKs are flagged. Patch detection is heuristic (known dev
   hash + Play licensing strings), not a cryptographic verification.
3. Extracts `lib/arm64-v8a/{libmain,libunity,libil2cpp}.so` and
   `assets/bin/Data` (joining `.splitN` groups).
4. **Always** builds and verifies `assets.nxpack` + `assets.nxidx` (the asset
   pack is not optional).
5. **Pack only** (default): removes the loose `assets` tree after the pack
   verifies, so the install folder is just the NRO, libraries, pack, config,
   and saves. Requires loader 0.6.2 or newer.
6. Copies `vector_nx.nro` and writes `config.txt`.
7. Never deletes `save/`, `UserData.data`, or `prefs.kv`.

## Build

Requirements: Rust stable (MSVC toolchain) and Visual Studio C++ Build Tools.

```powershell
# From a Developer PowerShell, or use build.bat which finds VsDevCmd via vswhere:
cd launcher
cargo build --release
# or
.\build.bat --release
```

Output: `launcher/target/release/launcher.exe`.

## Release layout

Put these next to the exe:

```text
vectornx-launcher.exe
vector_nx.nro
```

The launcher looks for `vector_nx.nro` beside the exe, in `payload/`, or in the
current directory. You can also browse for it. The NRO is not embedded in the
binary, so releases can update the loader independently.

## Use

1. Select your legally obtained Vector 1.5.0 APK.
2. Select any install folder you want. The launcher writes the game files
   directly into that folder (no `switch\vector` subfolder is added).
3. Choose language, render size, logging, and whether to replace existing game
   data. Leave **Pack only** checked for the small SD layout (loader 0.6.2+).
4. Install. The progress panel shows extraction, packing, verification and
   removal of the loose assets.
5. Copy the contents of that folder to `sdmc:/switch/vector/` on the SD card,
   then launch `vector_nx.nro` from hbmenu on the console.

The pack is mandatory and verified by a second read pass. If an existing
`assets/bin/Data` tree is present and "Replace existing game data" is on, it is
replaced; save files outside that tree are left alone.

## CLI (for testing / automation)

```powershell
launcher.exe --check <apk>
launcher.exe --install --apk <apk> --out <install-folder> --nro <nro> [--lang en] [--width 960] [--height 540] [--log 1] [--replace 1] [--pack-only 1]
```

## Notes

- 60 fps is hard-locked in the loader; the launcher writes `framerate=60`.
- `Performance` is 960x540; `Quality` is 1280x720. The compositor upscales.
- The asset pack is stored in the install folder next to the NRO. With
  **Pack only** enabled, the loose `assets` tree is removed after verification,
  leaving just `assets.nxpack` and `assets.nxidx`. Copy the install folder's
  contents to the SD card afterwards.
- No APK, game libraries, assets, or pack files are committed to this
  repository.

## Artwork

`assets/vector_bg.jpg` is the Vector key art supplied by the project owner.
`assets/icon.png` is the project's user-supplied Vector icon; `assets/icon.ico`
is generated from it and embedded into the Windows executable by `build.rs`.
The launcher shows the art behind a single dark panel and uses only one accent
colour (Vector blue) plus amber/red for warnings and errors.
