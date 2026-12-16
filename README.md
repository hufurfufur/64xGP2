# GP2Recomp — Code-Only BYOA Static Recompilation Engine (ARM64 Android)

A clean, **code-only** native engine framework for **Grand Prix 2 (1996, MS-DOS / DOS4GW)** targeting **Android ARM64 (`arm64-v8a`)** without DOSBox.

## Pure Code Skeleton & Copyright Separation (BYOA)
This repository contains **zero** copyrighted game binaries or data files (`GP2.EXE`, `CIRCUITS/`, `GAMEJAMS/`, `SOUND/`, `BITMAPS/`, `*.DAT`, `*.SAV`).
All original game files reside locally in the gitignored `original_assets_backup/` folder and are **never** committed or bundled into the APK.

At runtime, users supply their own legally owned game directory (**Bring Your Own Assets — BYOA**):
- **Android:** `LauncherActivity` opens Android's Storage Access Framework (`ACTION_OPEN_DOCUMENT_TREE`), validates the user's Grand Prix 2 folder (`SafAssetCopier`), imports assets into app-private storage (`byoa_assets/`), isolates saves into `byoa_saves/`, and launches `GP2SDLActivity`.
- **Desktop:** Pass the BYOA folder path via CLI argument or `GP2_BYOA_DIR`.

## Layered Engine Architecture
```
src/
├── engine/      # GP2Engine facade (boot, frame stepping, clean shutdown)
├── recomp/      # LE/BW loader & relocator (44,216 fixups), x86->C++ static lifter, runtime
├── hal/         # SDL2 Video (VGA Mode 12h/13h + VESA LFB), HMI SOS Audio, DOS/DPMI/Joystick
├── byoa/        # BYOAManifest validation, case-insensitive DOS VFS, save overlay isolation
└── main.cpp     # Thin SDL2 + Android JNI platform runner
tools/           # Offline static lifter CLI (gp2_lift)
android/         # Gradle/NDK arm64-v8a shell + SAF BYOA launcher + touch racing overlay
.github/         # Cloud APK build workflow (GitHub Actions)
```

See [byoa_assets.example/README.txt](byoa_assets.example/README.txt) for the expected user folder layout.
