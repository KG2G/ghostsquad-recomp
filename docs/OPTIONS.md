# Command-line options and environment variables

## Command line

```
ghostsquad [options]
```

| Option | Effect |
|---|---|
| `--install <ghostsqu.zip> <gdx-0012a.chd>` | Install the game from your own files and exit (no window). The first file can also be the loose `317-0398-com.pic`. Both are checked by SHA-1. |
| `--prepare [--game=<gdx-0012a.chd>] [--pic=<ghostsqu.zip>] [--wii=<folder>]` | The setup step for [RecompLauncher](https://recomplauncher.com) (no window): installs the game from the two files, and imports the Wii files from an extracted Wii disc folder, unless that's already done. Prints `progress <0..1> <text>` lines; `progress 1 Already built` when there's nothing to do; a wrong file gives `wrong-input <game\|pic\|wii> <reason>` and exit code 1. |
| `--launcher` | Always open the launcher, even if it was set to be skipped. |
| `--no-launcher` | Start the game straight away (the launcher still opens if the game isn't installed). |
| `--no-settings` | Ignore `settings.ini` and use the defaults (environment variables still apply). |
| `--headless` | Run without a window, audio or input (testing). |

In the game: **F11** or **Alt+Enter** toggles fullscreen.

Started by [RecompLauncher](https://recomplauncher.com) (`RECOMPLAUNCHER=1`): the update check is off (the launcher
installs and updates the program), an installed game starts without the launcher (`--launcher` still opens it), and when `RECOMPLAUNCHER_DATA` names a folder, everything the program writes
(`settings.ini`, `work`, `ghostsquad.log`, and the shader cache in `cache/shadercache`) goes there instead of the data folder chosen in the launcher. Its setup
is described in [recomplauncher.json](../recomplauncher.json).

## Settings as environment variables

Every launcher setting can also be given as an environment variable. One that is set wins over
`settings.ini`, and the launcher shows it locked. Example:

```sh
GSQUAD_RENDERER=vulkan GSQUAD_RES_SCALE=3 GSQUAD_WIDESCREEN=16:9 ./ghostsquad
```

| Variable | Setting | Values |
|---|---|---|
| `GSQUAD_RENDERER` | Renderer | `opengl`, `vulkan` |
| `GSQUAD_RES_SCALE` | Resolution | `auto` (match display), `1`, `2`, `3`, `4`, `6`, `8` (times 640x480) |
| `GSQUAD_WIDESCREEN` | Aspect ratio | `auto` (match display), `0` (4:3), `16:9`, `16:10`, `21:9` |
| `GSQUAD_MOVIE_WIDE` | Videos in widescreen (attract mode video) | `black` (4:3), `bars` (zoomed, black bars at top and bottom; default), `zoom` (fill the screen) |
| `GSQUAD_WIDE_HUD` | HUD in widescreen | `1` at the screen edges, `0` in place |
| `GSQUAD_ANISOTROPIC` | Anisotropic filtering | `1` (off), `2`, `4`, `8`, `16` |
| `GSQUAD_SMAA` | Anti-aliasing (SMAA) | `off`, `low`, `medium`, `high`, `ultra` |
| `GSQUAD_SHADER_CACHE` | Shader cache | `1` on (default): shaders are kept in `work/shadercache` (about 50 MB; it doesn't grow: older cache versions, a graphics driver's copy unused for 30 days and duplicate entries are removed at startup) and built at startup; `0` off: nothing is kept or precompiled, every shader builds when first needed -- **the game stutters** whenever something new appears, every run. Off also sets `MESA_SHADER_CACHE_DISABLE=true` and `__GL_SHADER_DISK_CACHE=0` (unless already set) so Mesa and NVIDIA drivers keep no cache either; the AMD Windows driver's cache can only be limited or cleared in AMD Software |
| `GSQUAD_FULLSCREEN` | Display mode | `1` fullscreen (default), `0` windowed |
| `GSQUAD_WINDOW_SIZE` | Window size (windowed) | e.g. `1280x720` (default), `640x480`, `1920x1080` -- scaled down if larger than the screen; `auto`: the aspect ratio, most of the screen |
| `GSQUAD_CROSSHAIR_IMAGE_P1`, `GSQUAD_CROSSHAIR_IMAGE_P2` | Crosshair image P1 / P2 | path of an image file (PNG, BMP, TGA, JPG, GIF); used with the Custom style (empty: the built-in crosshair). Larger than the crosshair size, it is scaled down to fit; transparent parts stay see-through |
| `GSQUAD_CROSSHAIR` | Crosshair | `on` (both players), `p1`, `p2` (that player only), `off` (the game's own cursor in its menus only), `none` (no cursor at all) |
| `GSQUAD_CROSSHAIR_STYLE` | Crosshair style | `standard` (default), `game` (the game's own cursor in its menus and scenes, and its picture in gameplay), `custom` (the images above; unset with images set = `custom`) |
| `GSQUAD_CROSSHAIR_SIZE` | Crosshair size | `0.5` - `3` (1 = 5% of the screen height) |
| `GSQUAD_CROSSHAIR_COLOR_P1`, `GSQUAD_CROSSHAIR_COLOR_P2` | P1 / P2 crosshair color (Standard style) | a hex colour `rrggbb`, e.g. `ff2828` (red, P1 default), `288cff` (blue, P2 default) |
| `GSQUAD_SINDEN_BORDER` | Sinden lightgun border | `0` off, or its thickness in percent of the screen height (`1` - `7`) |
| `GSQUAD_GAMMA` | Gamma (mid-tones; black and white stay) | `0.8` ... `1` (original) ... `1.6` |
| `GSQUAD_CONTRAST` | Contrast | `0.8` ... `1` (original) ... `1.3` |
| `GSQUAD_BRIGHTNESS` | Brightness (added evenly) | `-0.1` ... `0` (original) ... `0.2` |
| `GSQUAD_VSYNC` | Vertical sync | `1`, `0` |
| `GSQUAD_AUDIO` | Sound | `1`, `0` |
| `GSQUAD_VOLUME` | Master volume | `1` (100%) down to `0.1` (10%) in the launcher; any factor works (e.g. `0.25`) |
| `GSQUAD_MUSIC_VOLUME` | Music volume (music and movie sound), times the master volume | `1` (100%) down to `0` (off) |
| `GSQUAD_SFX_VOLUME` | Sound effects volume (effects and voices), times the master volume | `1` (100%) down to `0` (off) |
| `GSQUAD_RUMBLE` | Rumble for both players (a pulse at each shot, a stronger one when hit; otherwise each player's own setting) | `0` off (default), `1` on |
| `GSQUAD_ADAPTIVE_TRIGGERS` | Adaptive triggers for both players (DualSense: the fire and reload triggers resist like the weapon in hand; otherwise each player's own setting) | `0` off (default), `1` on |
| `GSQUAD_OUTPUTS` | Recoil / force feedback (Controls tab) | `auto` (default), `mame`, `reaper`, `0` off -- see below |
| `GSQUAD_RECOIL_MS` | Recoil pulse length: how long `P1/P2_CtmRecoil` stays on per shot (Controls tab) | milliseconds, `50` default (in steps of a game frame, 1/60 s) |
| `GSQUAD_DAMAGE_MS` | Damage pulse length: how long `P1/P2_Damaged` stays on when hit (Controls tab) | milliseconds, `250` default |
| `GSQUAD_CHECK_UPDATES` | Check for updates | `1` (default), `0` |
| `GSQUAD_LANGUAGE` | Menu language (the launcher's and the pause menu's) | `system` (default: the computer's language, if one of these), `english`, `german`, `french`, `spanish`, `italian`, `japanese` |
| `GSQUAD_FREEPLAY` | Free play | `1`, `0` (default) |
| `GSQUAD_DIFFICULTY` | Enemies (test menu GAME ASSIGNMENTS > DIFFICULTY) | `menu` (the test menu selection), `0` easy, `1` normal (factory), `2` hard |
| `GSQUAD_LIFE` | Life in blocks: a normal hit costs one (body armor halves hits; a continue gives 4) | `menu`, `1`-`7` (factory `4`) |
| `GSQUAD_ADVERTISE_SOUND` | Attract mode sound | `menu`, `1` on, `0` off |
| `GSQUAD_CALIBRATION` | Aim calibration screen at game start | `0` no (launcher default), `1` yes, `menu` |
| `GSQUAD_REGION` | Language of the screens and subtitles | `menu` (default), `1` English, `0` Japanese |
| `GSQUAD_IC_CARDS` | IC cards (the card readers; a card keeps a player's name, rank and progress) | `0` off (default), `1` on |
| `GSQUAD_CARD_P1`, `GSQUAD_CARD_P2` | Each player's card | empty (none), `new` (a new card at the next start), or a card's file name in `work/cards` |
| `GSQUAD_CHEAT_AMMO` | Infinite ammo | `1`, `0` |
| `GSQUAD_CHEAT_LIVES` | Infinite life | `1`, `0` |
| `GSQUAD_CHEAT_LEVELS` | All mission levels (a card keeps what its player really reached) | `1`, `0` |
| `GSQUAD_CHEAT_WEAPONS` | All weapons (all 25 in the weapon choice) | `1`, `0` |
| `GSQUAD_CHEAT_COSTUMES` | All costumes | `1`, `0` |
| `GSQUAD_CHEAT_TURBO` | Turbo fire | `0`, `1` (holding the trigger keeps firing the single-shot guns), `2` (each player's Turbo button does that; the trigger fires once per pull) |
| `GSQUAD_CHEAT_FAST_FORWARD` | Fast-forward | `0` off, `2`, `4`, `8` (times as fast while its key is held: set next to it in the launcher, `fast_forward` in `settings.ini`, default `key:Tab`) |

Controls are set in the launcher's Controls tab (stored in `settings.ini`).

### Recoil / force feedback (MAMEHooker, QMamehook, RS3 Reaper)

Controls -> Recoil / force feedback (`GSQUAD_OUTPUTS`): `auto` (default) = both below, `mame` = MAME outputs only,
`reaper` = RS3 Reaper only, `0` = off.

**RS3 Reaper**: Retro Shooter RS3 Reaper guns picked as a player's aiming device (Controls -> Player 1 / 2) are
driven (a Reaper not picked keeps its own recoil) over their own serial port (Retro Shooter's external control commands): recoil and the
side LEDs (rounds left) at each shot, the slide locked back when empty and home at a reload or a new weapon, rumble when hit. They are
found by their USB ids (any COM / ttyACM number) and handed back to their own control when the game closes. In
`auto` the game waits a few seconds at start and leaves alone any gun whose port another program (MAMEHooker, Hook
of the Reaper, QMamehook) already has open, so such a tool can keep driving it (e.g. player 1's Reaper by the game,
player 2's gun by MAMEHooker). Linux: be in the group of `/dev/ttyACM*` (`uucp` or `dialout`).
`GSQUAD_TRACE_REAPER=1` logs every command sent.

**MAME outputs**: the game sends its outputs the way MAME does, under the game name `ghostsqu`,
so recoil guns, rumble and lamp tools can react:

- Windows: MAME's window-message protocol (the hidden `MAMEOutput` window) -- MAMEHooker and
  similar tools pick it up on their own.
- All systems: MAME's network outputs on TCP port 8000, on this PC only (127.0.0.1 / ::1) --
  for QMamehook and other tools that read MAME's `output network`. Each line ends in `\r`:
  `mame_start = ghostsqu`, then `name = value`, `pause = 1` / `pause = 0`, and `mame_stop = 1` at exit.

| Output | Value |
|---|---|
| `P1_CtmRecoil`, `P2_CtmRecoil` | `1` at each shot fired for the Recoil pulse length (50 ms by default), then `0` |
| `P1_Ammo`, `P2_Ammo` | rounds in the magazine |
| `P1_Clip`, `P2_Clip` | `1` rounds left, `0` empty |
| `P1_Life`, `P2_Life` | lives left (`0` when not playing) |
| `P1_Damaged`, `P2_Damaged` | `1` when hit, for the Damage pulse length (250 ms by default) |
| `P1_LmpStart`, `P2_LmpStart` | the start button lamps (blinking when the player can start) |
| `Lamp2`, `Lamp3`, `Lamp5`, `Lamp6` | the cabinet's other lamp outputs (lit normally, flashing when a player is hit) |
| `pause` | `1` while the pause menu is open |

## Other variables

| Variable | Effect |
|---|---|
| `GSQUAD_VK_DEVICE` | Vulkan: index of the graphics card to use (`0`, `1`, ...), when there are several. |
| `GSQUAD_VK_VALIDATION` | Vulkan: `1` enables the validation layer (needs it installed; for reporting renderer bugs). |
| `GSQUAD_WIDE_AIM` | `0` aims only in the 4:3 middle of a widescreen picture, as on the arcade (by default the whole picture, side areas included). |
| `GSQUAD_TRACE_HITCH` | `1` writes every slow frame, with its cause, to `ghostsquad.log` (for reporting stutter). |
| `GSQUAD_GL_STATE_CACHE` | OpenGL: `0` sends every piece of drawing state again for each draw instead of only what changed (for a driver that misbehaves; slower). |
| `GSQUAD_GL_SAMPLERS` | OpenGL: `0` writes texture filtering into each texture for every draw instead of using sampler objects (the older way; slower on some drivers). |

## Files

- `settings.ini`: in the per-user data folder (Linux: `~/.local/share/ghostsquad-recomp/ghostsquad-recomp/`, Windows: `%APPDATA%\ghostsquad-recomp\ghostsquad-recomp\`).
- `ghostsquad.log`: the log, one file with the last few runs (the newest at the end), in the data folder (the launcher's
  **Open log folder** button opens it). Attach it to bug reports: it lists the version, OS, CPU,
  graphics card and driver, display mode, settings, what the game was doing, slow frames and
  crashes. It holds no personal information: no user or computer names, no folder paths (the
  home folder shows as `~`, picked files by name only) and no clock times (lines give seconds
  since start).
- The installed game: `work/` in the data folder, or in the folder chosen in the launcher. IC cards are in
  `work/cards`, the test menu settings and saves in `work/hdd`.
