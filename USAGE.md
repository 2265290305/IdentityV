# Usage Guide

> 🌐 Language: **English** | [中文](使用说明.md)

## 📋 Requirements

| Item | Details |
|------|---------|
| 📱 Device | Android, **arm64-v8a** architecture |
| 🎮 Game | Identity V: both the **Chinese** and the **International (Google Play)** client, all versions |
| 🔓 Permission | **Root** (required) |
| 🧩 Overlay | Standalone Surface overlay (Vulkan-rendered); no extra overlay permission needed |

---

## 🚀 Steps

### 1. Drop in the executable

Put the compiled `.sh` file into the device's `/data` directory.

> ℹ️ The `.sh` file has an **8-random-letter** name that changes every build (e.g. `xemfthqc.sh` in this package),
> so each artifact differs byte-for-byte and dodges hash blacklists. It is a compiled executable, not a shell script.

### 2. Pick a kernel driver

Unzip `hook_ioctl有缓兼容无敌.zip`. It contains one driver per kernel version:

```
5.4.sh  5.4b.sh  5.4c.sh  5.10.sh  5.15.sh  6.1.sh  6.6.sh  6.12.sh  6.18.sh
```

In a root shell run `uname -r` to read your kernel version (or Settings → About phone → Kernel version),
then pick the file matching the **major.minor** version. Examples:
- `5.10.xxx` → use `5.10.sh`
- `6.1.xxx` → use `6.1.sh`
- `5.4.xxx` → try `5.4.sh` first, then `5.4b.sh` / `5.4c.sh` (compatibility variants of the same version)

### 3. Set permissions

Make both the driver and the `.sh` executable world-executable:

```sh
chmod 777 /data/your-random-name.sh
chmod 777 /data/your-chosen-driver.sh
```

### 4. Flash the driver

**Run the driver as root first** and make sure it loads.

### 5. Launch the game

Open Identity V.

> ⚠️ **Important**: the game must be running before you start the main program, otherwise it idles (it will keep waiting for the game process).

### 6. Run the main program

Run the `.sh` from step 1 (the random-named one) **as root**. It daemonizes and stays resident in the background.

### 7. Toggle the overlay

Use the **volume keys** to show/hide the overlay:

| Key | Action |
|-----|--------|
| Volume + | Show overlay |
| Volume − | Hide overlay |

---

## 🎛️ Features

The overlay window (titled `New_Edition`) shows a live status row at the top: **data-acquisition state / FPS / memory / current-match readout** (phase · faction · character · mode), plus buttons for language (EN/CN), screenshot, opacity, save/reset config, and exit.

Every feature is gated by **mode / faction / character** and only runs where it applies:

- **Drawing**: hunter prophet, items, ciphers, bones, boxes, lines, hunter talent tree, spawn picks (drawn on the game's own spawn-pick panel when you are the hunter)
- **Fixed HUD**: talents, gates, cipher/gate panel, hunter trait, survivor talents, knight prediction (position/size tuned in *Settings*)
- **Crosshair**: generic crosshair, style/size/thickness remembered per character
- **Role-specific**: Wax Artist aim assist, Red Queen mirror, Mad Eyes console map, Composer auto-decode, Barmaid auto-serve
- **Fun modes**: Copycat (identity book), Forest's Fable (water-fight BR)
- **Automation**: auto pallet (with fast-hunter prediction), auto QTE calibration, auto struggle

> The main menu only holds toggles and parameters you tune mid-match; the **Settings** button next to each feature opens a secondary window with the set-and-forget stuff (touch-point coordinates, test buttons, HUD positions).

### Config & data paths (on device)

| Purpose | Path |
|---------|------|
| Config file (hand-editable, one `key=value` per line) | `/data/1/IdentityV_config.txt` (directory and file are created if missing) |
| Run logs (current run = `latest.log`, last 30 kept) | `/data/local/tmp/idv_logs/` |
| Screenshot output | `/storage/emulated/0/Pictures/Screenshots/` |

---

## ⚠️ Notes

- ✅ Make sure the device is rooted
- ✅ Make sure the chosen driver's kernel version matches your device
- ✅ Start the game before running the main program, or it idles
- ❌ Flashing a driver for the wrong kernel version can reboot the device (see FAQ)

---

## 📁 Directory layout (repo / release package)

```
IdentityV/
├── 使用说明.md                    Chinese usage guide
├── USAGE.md                       This file (English)
├── README.md                      Project notes + disclaimer
├── SKILL.md                       Memory-analysis handbook (methodology, no target constants)
├── build.ps1                      The only build entry: build main / rtdev, -Push to the phone, sync merges main into rtdev
├── aide_ndk.sh                    On-device AIDE build entry
├── out/<branch>/<date-time>_<8-random-letters>.sh   Build artifacts (one folder per branch, sorted by time)
├── hook_ioctl有缓兼容无敌.zip     Kernel drivers (pick by kernel version, 5.4~6.18)
├── 007开源骨骼进度绘制优化.zip    Snapshot of the old project housing the injection subsystem
│
├── jni/
│   ├── Android.mk / Application.mk
│   ├── include/                   Third-party & shared headers
│   │   ├── Android_draw/          EmbeddedHookSo.h (embedded hook so), SoHookIntegration.h
│   │   ├── Android_Graphics/      OpenGL / Vulkan wrappers
│   │   ├── Android_my_imgui/      ImGui Android adaptation
│   │   ├── Android_touch/         Touch
│   │   ├── ImGui/                 ImGui core, backends, fonts
│   │   ├── My_Utils/              stb_image etc.
│   │   └── native_surface/        Overlay Surface creation
│   └── src/
│       ├── main.cpp               Entry, daemonize, run logging, volume-key thread
│       ├── build_entropy.h        Random bytes generated at build time
│       ├── Android_draw/
│       │   ├── draw_Gui.cpp       Main draw logic + menu + settings window
│       │   ├── Name.h             Class name → display name mapping
│       │   ├── kerneldriver-qxqd.hpp  Driver memory-read interface
│       │   ├── PyRoot.h / PyScene.h / PySelf.h   Python layer: root, scene phase, self ID
│       │   ├── PyProgress.h       Cipher / gate progress (Python layer)
│       │   ├── PyGenius.h / GeniusTree.h  Talents, traits, cooldowns + talent-tree radial chart
│       │   ├── PyItems.h / PyKnight.h / PyMadEye.h / PyPanel.h / PyWaterFight.h  Per-mode data
│       │   ├── NativeBones.h      Native bone reading
│       │   ├── WaxAim.h           Wax Artist aim
│       │   ├── AutoPallet.h / AutoQte.h / AutoMusician.h / AutoDrinker.h  Automation
│       │   ├── SceneLayout.h / DrawTool.h / timer.h
│       │   ├── SoHookIntegration.cpp  Injection subsystem (disabled in release)
│       │   └── AndroidImgui.cpp
│       ├── Android_Graphics/ Android_my_imgui/ Android_touch/ ImGui/ My_Utils/
│       └── res/                   cJSON etc.
│
└── injection-research/            Injection subsystem review & ops (disabled in release)
    ├── injection.md               Full injection notes
    ├── embed_payload.py           View / generate EmbeddedHookSo.h
    ├── probe2.py                  In-process read-only probe
    └── payload_probe2_beautify.py Payload beautifier
```

### On device (after deploy)

```
/data/
├── <8-random-letters>.sh   Compiled executable, perms 777
├── <driver>.sh             Driver picked from hook_ioctl有缓兼容无敌.zip, perms 777
└── 1/IdentityV_config.txt  Config file, auto-created at runtime

/data/local/tmp/idv_logs/     Run logs (latest.log = current run)
/storage/emulated/0/Pictures/Screenshots/   Overlay screenshots
```

---

## 🔧 FAQ

### Q: Program unresponsive / overlay stuck on "Locating game data"?
A: Check that the game was started first (it idles otherwise); give it a few seconds to scan signatures after entering a match. If it still fails, share `/data/local/tmp/idv_logs/latest.log` for diagnosis.

### Q: Overlay not showing?
A: Press **Volume +** to bring it up. If "Hide menu in shot" was ticked, it restores automatically after the screenshot.

### Q: Permission denied / fails to run?
A: Confirm you ran `chmod 777` and launched both the driver and the main program **as root**.

### Q: Phone reboots after flashing the driver?
A: Usually the wrong kernel version. Run `uname -r` first and pick the matching `.sh`. Some devices (e.g. Samsung Exynos) have poorer RT-hook compatibility; this package already ships the RT-hook 1.1 compatibility-fix build. If it still reboots, try a compatibility variant of the same version (`5.4` → `5.4b` / `5.4c`).

### Q: Does it work on the International client?
A: Yes. The program auto-detects the Chinese vs. International (`com.netease.idv`) client with no extra setup; if offsets shift after a major International update, the new build's structure self-healing will try to relocate them.

### Q: How do I collect logs for a bug report?
A: Run logs live in `/data/local/tmp/idv_logs/`; `latest.log` is the current run (`adb pull /data/local/tmp/idv_logs/latest.log`). The old `/data/local/tmp/hack_stdout.log` is deprecated.

---

**By using this software you acknowledge and agree to the [disclaimer](README.md).**
