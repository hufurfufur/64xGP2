# 64xGP2

An unofficial ARM64 Android port/recompilation of *Grand Prix 2* (1996), inspired by Hatcher's *x86GP2*.

> **No copyrighted game files are included.** You must supply your own legal copy of *Grand Prix 2* and select its folder on your device.

## Current Status (`v0.5`)
- Locked **25.6 FPS** in High Res (`640x480`) on tested hardware (Realme C55 / Helio G88 / Mali-G52 / Android 15).
- Touch controls (`< STEER`, `STEER >`, `GAS`, `BRAKE`, `GEAR +/-`), `CAM` toggle, `PAUSE` (auto-unpause), and `PIT / MENU`.
- English / Turkish launcher and built-in crash logging (`gp2_crash.txt`).
- Universal ARM64 build (`-march=armv8-a+simd`).
- Experimental rotating cockpit wheel (off by default — may briefly flicker and slightly overlap the cockpit LCD display).

## Installation
1. Download **`64xGP2-v0.5-arm64.apk`** from the **Releases** page and install it on an **ARM64 (64-bit) Android** device (allow installing from unknown sources if prompted).
2. Copy your own legal *Grand Prix 2* PC game files (including `GP2.EXE` and all game data folders) into a clean, dedicated folder on your phone — keep it separate from personal folders.
3. Open **64xGP2**, select that game folder in the launcher, and launch the game.

### Quick Tips
- **Smoothness / FPS Cap:** Inside the game, go to **Options → Graphics** and set **Frame Rate** to the maximum (**25.6 FPS**). Lower values artificially cap the game below what your device can run.
- **Auto-Correcting Steering:** If the car feels like it steers or brakes on its own, disable the assists under **Options → Driving Aids** inside the game.
- **Reporting Crashes:** If the game crashes, use the built-in `gp2_crash.txt` copy/share buttons in the launcher and attach the log to a GitHub issue.

## Credits & Attribution
- **Geoff Crammond** — original creator and designer of *Grand Prix 2* (1996).
- **MicroProse** — original developer and publisher of *Grand Prix 2*.
- **Hatcher (*x86GP2*)** — community modernization project that inspired 64xGP2's name and quality-of-life direction.

## Legal & Disclaimer
- This is an **unofficial, non-commercial, fan-made** compatibility/recompilation project and is **not affiliated with, endorsed by, or sponsored by** Geoff Crammond, MicroProse, Formula One licensing holders, or any other respective rights holders.
- All original game assets, trademarks, team/driver names, circuits, and copyrights belong strictly to their respective owners.
- **No game binaries, tracks, textures, audio, or copyrighted assets** are hosted in this repository or bundled in released APKs.
- Software is provided **"as is"**, without warranty of any kind. Performance, battery drain, and device temperature may vary on older or entry-level devices.
