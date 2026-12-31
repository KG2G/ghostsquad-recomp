# Ghost Squad Recompiled

<a href="https://recomplauncher.com/game/ghostsquad-recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

A static recompilation of **Ghost Squad** (Sega Chihiro arcade, 2004) to native x86-64 code,
with a small runtime that stands in for the Chihiro hardware: the Xbox kernel, the NV2A GPU
(rendered with OpenGL 4.5 or Vulkan 1.3), the APU, the JVS I/O board, the base board (IC card
readers) and the media board.

**No game data is included.** Use a dump of the game you legally own (set name `ghostsqu`):

| File | What it is | SHA-1 checked |
|---|---|---|
| `ghostsqu.zip` (containing `317-0398-com.pic`) | the security PIC | `eaa6663cfc49a7bda0ee60844f9d710c99a2b48a` (`317-0398-com.pic`) |
| `gdx-0012a.chd` | the GD-ROM | `d14adac9cdfd8095362fa9600c50bf038d4e5a99` (CHD data hash) |
| *Optional:* extracted Wii disc, **Ghost Squad (USA, RGSE8P)** | only for the [Wii version's modes](#the-wii-versions-modes) | `3c68fc28ef606bd260c06267077202b4b468b17f` (`sys/main.dol`) |

The installer checks the first two, decrypts and unpacks the game, then checks the game executable
(`vsg.xbe`, SHA-1 `0359561d1f4a1638e52c0dd10a03651c8ad39782`) against the one this code was
recompiled from.

## Features

- **Native code**: the arcade game's own code, recompiled to x86-64; runs on Windows and Linux at a steady 60 fps.
- **Graphics**: Vulkan 1.3 or OpenGL 4.5; up to 8x the original 640x480; widescreen (16:9, 16:10, 21:9) with
  aiming across the whole picture, the HUD at the screen edges and the 4:3 menus framed with matching side bars;
  SMAA anti-aliasing, anisotropic filtering, gamma / contrast / brightness; a shader cache so new effects don't stutter.
- **Two players**, each with their own aim device: mouse, a lightgun read on its own (Sinden, GUN4IR, ...), a
  gamepad stick or gyro, keyboard, a Wiimote with a sensor bar; Sinden border; crosshairs (standard, the game's own
  cursor, or your own image).
- **Display weapon** (new, only in this port): each player's gun shown in their corner of the screen, following the
  aim, kicking back at each shot and reloading in place.
- **The Wii version's extras** (with your own Wii disc): its Training mode (Combat Exercise, Shooting Match, Quick
  Hit), Ninja mode and Paradise mode -- see [The Wii version's modes](#the-wii-versions-modes).
- **Netplay** (experimental): two players over a home network or the internet, each on their own PC (Windows and
  Linux play together).
- **IC cards**: the cabinet's card readers, emulated. Each player's card keeps their name, rank, mission levels,
  weapons and costumes from game to game.
- **Recoil / force feedback**: RS3 Reaper light guns driven directly (recoil, ammo LEDs, slide, rumble; no other
  program needed), and outputs for MAMEHooker, QMamehook and similar tools (the standard output names) for recoil guns,
  rumble and lamps; also gamepad rumble and DualSense adaptive triggers tuned for each of the game's 25 weapons.
- **Cheats**: infinite ammo (firing modes included) and life, all mission levels, all weapons, all costumes, turbo
  fire, fast-forward.
- **The cabinet**: free play, coins, the full test menu (settings kept like the cabinet's battery-backed memory),
  difficulty presets.
- **Languages**: the launcher, the pause menu and the game's subtitles and on-screen text in English, German, French,
  Spanish, Italian, Korean, Russian or Simplified Chinese (the game's through an optional language pack, downloaded
  from [ghostsquad-recomp-translations](https://github.com/KG2G/ghostsquad-recomp-translations), drawn in the game's
  own style); Japanese plays the game's own Japanese version.
- **Launcher** with game file install, settings and an update check; a pause menu in the game.

## System requirements

| | Minimum | Recommended |
|---|---|---|
| **OS** | Windows 10 version 1803 (64-bit), or Linux x86-64 with glibc 2.35+ (e.g. Ubuntu 22.04, SteamOS 3) | Windows 10/11 64-bit, or a current Linux distribution |
| **CPU** | x86-64 with SSE4.2 (Intel Core 2009+, AMD FX / Ryzen), 4 threads | 4 cores / 8 threads or better |
| **GPU** | OpenGL 4.5 (e.g. NVIDIA GTX 600, AMD HD 7000, Intel HD 500 series or newer) | Vulkan 1.3 (e.g. NVIDIA GTX 900, AMD RX 400, Intel UHD 600 series or newer) |
| **RAM** | 4 GB | 8 GB |
| **Disk** | about 1 GB free (about 150 MB more for the Wii version's modes), on any drive (exFAT / FAT32 USB drives and SD cards work too) | an SSD |

- Higher **Resolution** settings (up to 8x) and **SMAA** need a faster graphics card; on older cards keep
  *Match display* (or 1x-2x) and SMAA off. Cards whose drivers lack Vulkan 1.3 use OpenGL automatically.
- Input: mouse, keyboard and gamepads (also gyro aiming on pads with motion sensors); lightguns that act as a
  mouse (e.g. Sinden, GUN4IR) or a joystick, and Wiimotes (with a sensor bar), can aim for each player separately.
- Netplay (experimental): both PCs need to run the game well on their own; the slower one sets the pace.

## Playing a release build

1. Download the AppImage (Linux) or the Windows build from the Releases page.
2. Start it. The launcher opens on **Game files**: pick your `ghostsqu.zip` and `gdx-0012a.chd`
   with Browse (files in the program's own folder are filled in for you) and choose where to install.
3. Press **INSTALL**. When it's done the launcher shows **Graphics** so you can set things up
   (renderer, window, controls, ...); then press **PLAY**. From then on the button is just **PLAY**.

By default the game, its settings, IC cards and the log live in the per-user data folder (Linux:
`~/.local/share/ghostsquad-recomp/ghostsquad-recomp/`, Windows: `%APPDATA%\ghostsquad-recomp\ghostsquad-recomp\`).
Choose another **Install to** folder and everything goes there instead (the game files, saves, cards and shader
caches in `work`, plus `settings.ini` and `ghostsquad.log`): it's portable. Install into the program's own folder
and that folder can be moved or copied as a whole; for a folder elsewhere, a one-line `location.txt` in the
per-user folder points the program to it.
Command-line options and environment variables: [docs/OPTIONS.md](docs/OPTIONS.md).

**With [RecompLauncher](https://recomplauncher.com)**: its setup asks for the same two files (and, optionally, the
extracted Wii disc), installs the game and starts it straight away; the main settings are on the game's page there,
the rest in the pause menu (or set **Start With** to the recomp's own launcher there, for netplay, light guns and
every other setting). The launcher keeps the program up to date and keeps everything (game files, settings,
IC cards, saves, log) in the game's own folder, so the update check and the **Install to** folder are left to it.

### The Wii version's modes

Optional: the Wii version's extra modes, made from your own copy of **Ghost Squad for Wii (USA, RGSE8P)**.
**No Wii data is included** either.

1. Extract your disc with a Wii disc extraction tool or Dolphin (right-click the game > Properties > Filesystem > Extract Entire Disc). Disc images
   can't be read directly: they are encrypted.
2. In the launcher's **Game files** page, pick that folder under *Extracted Wii disc* and press **Import** (the
   game's `sys/main.dol` is checked, SHA-1 `3c68fc28ef606bd260c06267077202b4b468b17f`).
3. **Game > Game mode** then offers:
   - **Training**: the Wii's Training menu -- Combat Exercise (part of mission 1 at a level of your choice),
     Shooting Match and Quick Hit on the firing range (players take turns). Played without a crosshair, as on the Wii.
   - **Ninja**: the enemies, bosses, props and voice lines turned into the Wii's Ninja mode; shuriken and the ninja
     costume for every player.
   - **Paradise**: the Wii's Paradise mode, with the dolphin water gun.

   In Ninja and Paradise, Start goes straight to the mission select (no IC card, no profile), as on the Wii.

### Launcher

- **Graphics**: renderer (OpenGL / Vulkan), 3D resolution (Match display or 1x-8x), aspect ratio (4:3, 16:9,
  16:10, 21:9) with aiming across the whole picture, videos in widescreen (4:3, black cinema bars or zoomed), the HUD
  at the screen edges (or kept in the 4:3 middle), anisotropic filtering, SMAA, shader cache.
- **Display**: display mode (fullscreen / windowed), window size, gamma, contrast, brightness, vsync, crosshair
  (both players, one of them, off with the game's own cursor in its menus, or none at all; style: standard, the
  game's own cursor or a custom image per player; size, colours), Sinden lightgun border.
- **Sound**: sound on / off, master volume, music volume and sound effects volume.
- **Game**: game mode (Arcade; Training, Ninja and Paradise once the Wii files are imported), free play, a difficulty preset (Very easy to Very hard, or Custom: the test menu's enemy (Easy / Normal /
  Hard) and life (1-7 blocks, one per normal hit) settings), attract mode sound; they apply while playing and leave the test menu's
  own settings alone. IC cards: on / off and each player's card (a new card, or one made earlier).
- **Game files**: Language: the launcher's, the pause menu's and the game's (System: the computer's; English, Deutsch,
  Français, Español, Italiano, 日本語, 한국어, Русский, 简体中文), with its language pack for the subtitles and on-screen text (Download /
  Update / Remove). Japanese plays the game's Japanese version.
- **Cheats**: infinite ammo (the earned firing modes' rounds too), infinite life, all mission levels (Lv. 1-16),
  all weapons, all costumes (a card keeps only what its player really earned), turbo fire (hold the trigger, or a
  Turbo button), fast-forward while a key is held (Tab by default).
- **Controls**: per player, the aim device (system mouse, a gamepad stick, keyboard / buttons, one specific mouse
  or lightgun read on its own, a Wiimote's IR pointer, a light gun in joystick mode) and the inputs for trigger,
  reload, change (shot selector), action, start, coin and aim up / down / left / right; test / service; gamepad
  stick mode (relative or absolute), gyro aim (DualSense, DualShock 4, Switch Pro / Joy-Con, Steam Deck) with a
  Recenter button, aim speed, stick dead zone and response, mouse sensitivity; rumble; DualSense adaptive triggers
  (each weapon feels different, only while you can shoot); off-screen reload; press Start to join; aim calibration
  screen at game start (off by default; the result is saved); recoil /
  force feedback (Auto by default: outputs for MAMEHooker, QMamehook and similar tools, game name `ghostsqu`, and RS3
  Reaper light guns picked as an aiming device driven directly -- recoil, ammo LEDs, slide and rumble -- except a gun
  such a tool already drives; or MAME outputs only, RS3 Reaper only, Off; see [docs/OPTIONS.md](docs/OPTIONS.md)). On Linux,
  separate mice, lightguns and Wiimotes are read from `/dev/input` (be in the `input` group); on Windows mice and
  lightguns through Raw Input and Wiimotes over HID.
- **Netplay** (experimental): two-player over a home network or the internet. One player hosts (over the internet, with
  the UDP port forwarded to the host PC on its router), the other joins with the host's address; Windows and Linux
  play together, with the same release on both PCs. In the lobby the host picks who is player 1, the input mode
  (Fair Input Delay: both players' shots a few frames late alike, the input delay automatic from the connection or 1-10
  frames; Host Input Authority: no delay for the host, the other player's shots a round trip late), Synced pause (on:
  either player's pause menu freezes both games; off: it opens over the running game) and the game settings for both:
  difficulty, game mode (Arcade, or Ninja / Paradise when both PCs have imported the Wii files; Training
  can't be played online), Display weapon and cheats. A netplay game is always free play, without IC cards or the
  calibration screen, and
  saves to its own folder (your own saves are left alone). Both PCs run the whole game in step, so the slower one sets
  the pace: netplay needs more from a PC than playing alone. On-screen keyboards for the name, address and port work
  with a controller (Steam Deck).
- **Game files**: install as above.
- **Updates**: when the launcher starts it can check GitHub for a newer version (Game > Updates > Check for updates; on by default). If there is one, its
  changes are shown and you choose whether to update: only the program file is downloaded (its SHA-256 checked
  against the release) and replaced, then it restarts -- the installed game, settings and saves stay.

Default controls (player 1): mouse aims, left button fires, right button reloads, Space is Change (the shot
selector), middle button or `E` is Action, `1` starts, `5` inserts a coin (player 2: `2` and `6`); F2 / F3 test /
service; F11 or Alt+Enter toggles fullscreen.
Gamepads: right trigger fires, left trigger reloads, A Change, X Action, Start, Back coin.
While playing, the mouse stays inside the game window (no click lands on another window or screen); it's free
while the pause menu is open.
**Esc** (or the gamepad's guide button) opens the pause menu: the game stands still; Resume, Options in pages like
the launcher's tabs (Graphics, Display, Sound, Controls -- changed live and saved), Exit to launcher and Exit to
desktop. Controls -> Cabinet -> Exit game sets a key / button that closes the game at once (none by default; handy
with frontends).
TEST (F2) during play restarts into the game's test menu, as on the cabinet (SERVICE moves, TEST selects). Its
settings (difficulty, life, gun adjustment, bookkeeping) are kept like the cabinet's battery-backed memory, in
`work/hdd` of the install folder.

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
* **Fonts**: Noto Sans, Noto Serif and Noto Sans / Serif CJK JP / KR / SC (Google / Adobe; SIL Open Font License 1.1, [third_party/fonts/OFL.txt](third_party/fonts/OFL.txt)), cut down to the characters the menus, the subtitles and the translated words use

## License

[PolyForm Noncommercial 1.0.0](LICENSE): free for any non-commercial purpose. Selling it, or using it
to make money, is not allowed. When you pass it on, include the licence (or its link) and the
`Required Notice` line at the top of it.

That covers this project's source only. Ghost Squad belongs to Sega (you supply your own dump;
nothing of the game is in this repository), and the third-party libraries keep their own licences
(all permissive: MIT, BSD, zlib, Apache 2.0, public domain; the font: SIL OFL 1.1).

Ghost Squad is a trademark of Sega. This project contains no Sega code or data; it only works
with a dump you supply.
