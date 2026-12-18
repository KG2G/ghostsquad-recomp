# Ghost Squad Recompiled

A static recompilation of **Ghost Squad** (Sega Chihiro arcade, 2004) to native x86-64 code,
with a small runtime that stands in for the Chihiro hardware: the Xbox kernel, the NV2A GPU
(rendered with OpenGL 4.5 or Vulkan 1.3), the APU, the JVS I/O board, the base board (IC card
readers) and the media board.

**No game data is included.** Use a dump of the game you legally own (MAME set `ghostsqu`):

| File | What it is | SHA-1 checked |
|---|---|---|
| `ghostsqu.zip` (containing `317-0398-com.pic`) | the security PIC | `eaa6663cfc49a7bda0ee60844f9d710c99a2b48a` (`317-0398-com.pic`) |
| `gdx-0012a.chd` | the GD-ROM | `d14adac9cdfd8095362fa9600c50bf038d4e5a99` (CHD data hash) |

The installer checks both, decrypts and unpacks the game, then checks the game executable
(`vsg.xbe`, SHA-1 `0359561d1f4a1638e52c0dd10a03651c8ad39782`) against the one this code was
recompiled from.

## System requirements

| | Minimum | Recommended |
|---|---|---|
| **OS** | Windows 10 version 1803 (64-bit), or Linux x86-64 with glibc 2.35+ (e.g. Ubuntu 22.04, SteamOS 3) | Windows 10/11 64-bit, or a current Linux distribution |
| **CPU** | x86-64 with SSE4.2, 4 threads | 4 cores / 8 threads or better |
| **GPU** | OpenGL 4.5 | Vulkan 1.3 |
| **RAM** | 4 GB | 8 GB |
| **Disk** | about 1 GB free | an SSD |

## Playing a release build

1. Download the AppImage (Linux) or the Windows build from the Releases page.
2. Start it. The launcher opens on **Game files**: pick your `ghostsqu.zip` and `gdx-0012a.chd`
   with Browse (files in the program's own folder are filled in for you) and choose where to install.
3. Press **INSTALL**, then **PLAY**.

By default the game, its settings, IC cards and the log live in the per-user data folder (Linux:
`~/.local/share/ghostsquad-recomp/ghostsquad-recomp/`, Windows: `%APPDATA%\ghostsquad-recomp\ghostsquad-recomp\`).
Choose another **Install to** folder and everything goes there instead: it's portable.
Command-line options and environment variables: [docs/OPTIONS.md](docs/OPTIONS.md).

### Launcher

- **Graphics**: renderer (OpenGL / Vulkan), 3D resolution (Match display or 1x-8x), aspect ratio
  (4:3, 16:9, 16:10, 21:9) with aiming across the whole picture, videos and HUD in widescreen,
  anisotropic filtering, SMAA, shader cache.
- **Display**: fullscreen / windowed, window size, gamma / contrast / brightness, vsync, crosshair
  (both players, one, the game's own cursor in menus only, or none; style: standard, the game's cursor or
  a custom image; size, colours), Sinden lightgun border.
- **Sound**: on / off, master, music and sound effects volume.
- **Game**: free play, difficulty presets (or the test menu's enemies and life settings), attract mode
  sound, language, IC cards (saved per player in the data folder; they keep your progress, levels,
  weapons and costumes across updates), cheats (infinite ammo / life, all mission levels, all weapons,
  all costumes, turbo fire, fast-forward while a key is held).
- **Controls**: per player, the aim device (system mouse, gamepad stick, keyboard, one specific mouse or
  lightgun, Wiimote IR, a light gun in joystick mode) and the inputs for trigger, reload, change (shot
  selector), action, start and coin; gyro aim, rumble, DualSense adaptive triggers (per weapon), aim
  calibration at game start, recoil / lamp outputs for MAMEHooker, QMamehook and similar tools (as MAME
  sends them, game name `ghostsqu`).
- **Updates**: checks GitHub for a newer version at start (can be turned off).

**Esc** (or the gamepad's guide button) opens the pause menu. TEST (F2) during play restarts into the
game's test menu, as on the cabinet; its settings are kept like the cabinet's battery-backed memory.

## Building from source

Requirements: CMake 3.24+, Ninja, a C++20 compiler, SDL3, libepoxy (EGL + OpenGL 4.5). For the
Vulkan renderer (optional): Vulkan headers and loader, and shaderc. Other libraries (Zydis, Dear
ImGui, miniz, libchdr, volk, stb_image, SMAA) are fetched by CMake.

The recompiled game code is generated from your own `vsg.xbe`, so the build has three steps:

```sh
# 1. Build the recompiler and a first runtime (without game code), and install your game files
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
build/runtime/ghostsquad --install /path/to/ghostsqu.zip /path/to/gdx-0012a.chd

# 2. Recompile the game executable to C++
build/recompiler/gsqrecomp work/fs/vsg.xbe generated \
    --entries-file games/ghostsquad/config/entries.txt --hooks-file games/ghostsquad/config/hooks.txt

# 3. Build the runtime with the game code, and play
cmake -S . -B build
cmake --build build
build/runtime/ghostsquad
```

`tools/appimage/build.sh` builds the Linux AppImage inside an Ubuntu 22.04 container, and
`tools/windows/build.sh` cross-compiles the Windows `.exe` with MinGW-w64 (both need Docker and
step 2 done).

## Credits

* **[hotd3-recomp](https://github.com/Kerubu/hotd3-recomp)**: the inspiration behind many features; netplay and the deterministic mode it runs on are adapted from its code
* **Claude (Anthropic)**: the recompiler, the runtime and most of the code
* **Sega**: the original game. Please support official releases.
* **Libraries**: SDL3, libepoxy, shaderc, Zydis, Dear ImGui, miniz, libchdr, volk, stb_image and SMAA

## License

[PolyForm Noncommercial 1.0.0](LICENSE): free for any non-commercial purpose. Selling it, or using it
to make money, is not allowed. When you pass it on, include the licence (or its link) and the
`Required Notice` line at the top of it.

That covers this project's source only. Ghost Squad belongs to Sega (you supply your own dump;
nothing of the game is in this repository), and the third-party libraries keep their own licences
(all permissive: MIT, BSD, zlib, Apache 2.0, public domain).

Ghost Squad is a trademark of Sega. This project contains no Sega code or data; it only works
with a dump you supply.
