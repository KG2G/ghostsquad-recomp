#include "install.h"
#include "platform.h"
#include "settings.h"
#include "i18n.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <set>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace gsq::settings {
namespace {
std::map<std::string, std::string> g_values;

const std::vector<Option> kOptions = {
#ifdef _WIN32  // Windows: Vulkan by default (most dependable there); OpenGL works too
    {"renderer", "GSQUAD_RENDERER", "Graphics", "Renderer",
     "Vulkan (default on Windows) or OpenGL 4.5. Try the other one if a game scene looks wrong or stutters.",
     {{"opengl", "OpenGL"}, {"vulkan", "Vulkan"}}, "vulkan"},
#else
    {"renderer", "GSQUAD_RENDERER", "Graphics", "Renderer",
     "OpenGL works everywhere. Vulkan can be smoother; if it isn't available the game uses OpenGL.",
     {{"opengl", "OpenGL"}, {"vulkan", "Vulkan"}}, "opengl"},
#endif
    {"res_scale", "GSQUAD_RES_SCALE", "Graphics", "Resolution",
     "Internal 3D resolution as a multiple of the original 640x480. Match display picks the "
     "multiple closest to your screen's height (3x for 1440p, 2x for 1080p and the Steam Deck).",
     {{"auto", "Match display"}, {"1", "1x"}, {"2", "2x"}, {"3", "3x"}, {"4", "4x"}, {"6", "6x"}, {"8", "8x"}},
     "auto"},
    {"widescreen", "GSQUAD_WIDESCREEN", "Graphics", "Aspect ratio",
     "Widescreen shows more of the 3D scene at the sides; aiming stays exact. Match display "
     "uses your screen's shape (16:9, 16:10 on the Steam Deck, ultrawide; 4:3 on 4:3 screens).",
     {{"auto", "Match display"}, {"0", "4:3 (original)"}, {"16:9", "16:9"}, {"16:10", "16:10"}, {"21:9", "21:9"}}, "auto"},
    {"movie_wide", "GSQUAD_MOVIE_WIDE", "Graphics", "Videos in widescreen",
     "The attract mode video: kept 4:3 with black side bars, zoomed to fill the width with black bars at the top and "
     "bottom (a cinema look), or zoomed to fill the screen (a little of the top and bottom cut).",
     {{"black", "4:3"}, {"bars", "Black bars"}, {"zoom", "Zoom to fill"}}, "bars"},
    {"wide_hud", "GSQUAD_WIDE_HUD", "Graphics", "HUD in widescreen",
     "Move each player's life, ammo and weapon panels out to the screen edges in widescreen.",
     {{"1", "At the edges"}, {"0", "In the 4:3 area"}}, "1"},
    // (Aiming covers the whole widescreen picture, side areas included. GSQUAD_WIDE_AIM=0, testing: only the
    // 4:3 area, as on the arcade -- io/jvs.cpp.)
    {"anisotropic", "GSQUAD_ANISOTROPIC", "Graphics", "Anisotropic filtering",
     "Sharper textures on surfaces seen at an angle (floors, roads, walls).",
     {{"1", "Off"}, {"2", "2x"}, {"4", "4x"}, {"8", "8x"}, {"16", "16x"}}, "16"},
    {"smaa", "GSQUAD_SMAA", "Graphics", "Anti-aliasing (SMAA)",
     "Smooths jagged edges of the finished picture. Higher presets find more edges and cost a "
     "little more GPU time.",
     {{"off", "Off"}, {"low", "Low"}, {"medium", "Medium"}, {"high", "High"}, {"ultra", "Ultra"}}, "off"},
    {"shader_cache", "GSQUAD_SHADER_CACHE", "Graphics", "Shader cache",
     "On: shaders the game has used are kept on disk (about 50 MB in work/shadercache) and built at "
     "startup, so play is smooth. Off: nothing is kept; every shader is built the first time it is "
     "needed, which WILL CAUSE STUTTERING whenever a new effect or scene appears, every run. Off also "
     "asks Mesa and NVIDIA drivers not to keep their own cache (the AMD Windows driver can't be told; "
     "its cache can be limited or cleared in AMD Software).",
     {{"1", "On"}, {"0", "Off (stutters)"}}, "1"},
    // Shaders are always precompiled at startup (every one the game used before) and new ones
    // built in the background, for smooth play from the start. (GSQUAD_SHADER_PRECOMPILE=0 and
    // GSQUAD_ASYNC_SHADERS=0 turn those off for testing.)
    {"fullscreen", "GSQUAD_FULLSCREEN", "Display", "Display mode",
     "Fullscreen or in a window. F11 or Alt+Enter switches while playing.", {{"1", "Fullscreen"}, {"0", "Windowed"}}, "1"},
    {"window_size", "GSQUAD_WINDOW_SIZE", "Display", "Window size (windowed)",
     "Size of the game window when not fullscreen (it can also be resized by dragging). A size larger "
     "than the screen is scaled down to fit it.",
     {{"640x480", "640x480"}, {"960x720", "960x720"}, {"1280x960", "1280x960"}, {"1280x720", "1280x720"},
      {"1600x900", "1600x900"}, {"1920x1080", "1920x1080"}, {"2560x1440", "2560x1440"}, {"3840x2160", "3840x2160"}},
     "1280x720"},
    {"gamma", "GSQUAD_GAMMA", "Display", "Gamma",
     "Brightens (above 1.0) or darkens (below) the mid-tones while black stays black and white stays white: the best "
     "first choice if the picture looks too dark.",
     {{"0.8", "0.8"}, {"0.9", "0.9"}, {"1", "1.0 (original)"}, {"1.1", "1.1"}, {"1.2", "1.2"}, {"1.3", "1.3"}, {"1.4", "1.4"},
      {"1.5", "1.5"}, {"1.6", "1.6"}}, "1"},
    {"contrast", "GSQUAD_CONTRAST", "Display", "Contrast",
     "The difference between dark and bright parts of the picture (about mid-grey).",
     {{"0.8", "80%"}, {"0.9", "90%"}, {"1", "100% (original)"}, {"1.1", "110%"}, {"1.2", "120%"}, {"1.3", "130%"}}, "1"},
    {"brightness", "GSQUAD_BRIGHTNESS", "Display", "Brightness",
     "Raises (or lowers) the whole picture evenly; blacks turn grey when raised, so try Gamma first.",
     {{"-0.1", "-10"}, {"-0.05", "-5"}, {"0", "0 (original)"}, {"0.05", "+5"}, {"0.1", "+10"}, {"0.15", "+15"}, {"0.2", "+20"}},
     "0"},
    {"vsync", "GSQUAD_VSYNC", "Display", "Vertical sync",
     "Wait for the display refresh (no tearing). Leave on unless you know you need it off.",
     {{"1", "On"}, {"0", "Off"}}, "1"},
    {"crosshair", "GSQUAD_CROSSHAIR", "Display", "Crosshair",
     "A crosshair at each player's aim point (colors below), shown while that player is "
     "playing (either side can play alone). One player only: e.g. "
     "a light gun player without one and a gamepad player with one. Shown in the menus and in gameplay. A player "
     "without one gets the game's own cursor in its menus only.\nOff (game cursor in menus): no crosshair; the game's "
     "own cursor in its menus.\nNone: no cursor at all, not even in the menus.",
     {{"on", "Both players"}, {"p1", "Player 1 only"}, {"p2", "Player 2 only"}, {"off", "Off (game cursor in menus)"},
      {"none", "None"}}, "on"},
    {"crosshair_style", "GSQUAD_CROSSHAIR_STYLE", "Display", "Crosshair style",
     "Standard: a crosshair in each player's color.\nCustom: an image of your own for each player.\n"
     "Game cursor: the game's own cursor in its menus and scenes, and its picture in gameplay (where the game "
     "shows none). With the other styles the game's cursor is left out.",
     {{"standard", "Standard"}, {"game", "Game cursor"}, {"custom", "Custom"}}, "standard"},
    {"crosshair_size", "GSQUAD_CROSSHAIR_SIZE", "Display", "Crosshair size",
     "Relative to the window's height (the screen's when fullscreen); 100% is 5% of it across.",
     {{"0.5", "50%"}, {"0.75", "75%"}, {"1", "100%"}, {"1.25", "125%"}, {"1.5", "150%"}, {"2", "200%"}, {"2.5", "250%"},
      {"3", "300%"}}, "1"},
    {"crosshair_color_p1", "GSQUAD_CROSSHAIR_COLOR_P1", "Display", "P1 crosshair color",
     "Player 1's crosshair. A custom crosshair image is shown in its own colors.",
     {{"ff2828", "Red"}, {"288cff", "Blue"}, {"28dc3c", "Green"}, {"ffdc28", "Yellow"}, {"ff8c1e", "Orange"}, {"b450ff", "Purple"}, {"ff64c8", "Pink"}, {"28e6e6", "Cyan"}, {"ffffff", "White"}}, "ff2828"},
    {"crosshair_color_p2", "GSQUAD_CROSSHAIR_COLOR_P2", "Display", "P2 crosshair color",
     "Player 2's crosshair. A custom crosshair image is shown in its own colors.",
     {{"ff2828", "Red"}, {"288cff", "Blue"}, {"28dc3c", "Green"}, {"ffdc28", "Yellow"}, {"ff8c1e", "Orange"}, {"b450ff", "Purple"}, {"ff64c8", "Pink"}, {"28e6e6", "Cyan"}, {"ffffff", "White"}}, "288cff"},
    // Custom crosshair images (file paths; empty: the built-in crosshair). Edited by their own launcher rows.
    {"crosshair_image_p1", "GSQUAD_CROSSHAIR_IMAGE_P1", "Display", "", "", {}, ""},
    {"crosshair_image_p2", "GSQUAD_CROSSHAIR_IMAGE_P2", "Display", "", "", {}, ""},
    {"show_gun", "GSQUAD_SHOW_GUN", "Display", "Display weapon",
     "Each player's weapon held in view in their own corner of the picture: it follows the aim, moves with each "
     "shot or throw and stays up through reloads.",
     {{"0", "Off"}, {"both", "Both players"}, {"p1", "Player 1 only"}, {"p2", "Player 2 only"}}, "0"},
    {"sinden_border", "GSQUAD_SINDEN_BORDER", "Display", "Sinden lightgun border",
     "A white border at the screen's edges for Sinden lightguns (their camera finds the screen by it), "
     "as thick as this share of the screen height: thicker tracks more reliably, thinner hides less "
     "of the picture. Play fullscreen and aim with the system mouse.",
     {{"0", "Off"}, {"1", "1%"}, {"1.5", "1.5%"}, {"2", "2%"}, {"3", "3%"}, {"4", "4%"}, {"5", "5%"}, {"7", "7%"}},
     "0"},
    {"audio", "GSQUAD_AUDIO", "Sound", "Sound", "", {{"1", "On"}, {"0", "Off"}}, "1"},
    {"volume", "GSQUAD_VOLUME", "Sound", "Master volume", "Loudness of everything the game plays.",
     {{"1", "100%"}, {"0.9", "90%"}, {"0.8", "80%"}, {"0.7", "70%"}, {"0.6", "60%"}, {"0.5", "50%"},
      {"0.4", "40%"}, {"0.3", "30%"}, {"0.2", "20%"}, {"0.1", "10%"}},
     "1"},
    {"music_volume", "GSQUAD_MUSIC_VOLUME", "Sound", "Music volume",
     "Loudness of the music (and the sound of the movies), relative to the master volume.",
     {{"1", "100%"}, {"0.9", "90%"}, {"0.8", "80%"}, {"0.7", "70%"}, {"0.6", "60%"}, {"0.5", "50%"},
      {"0.4", "40%"}, {"0.3", "30%"}, {"0.2", "20%"}, {"0.1", "10%"}, {"0", "Off"}},
     "1"},
    {"sfx_volume", "GSQUAD_SFX_VOLUME", "Sound", "Sound effects volume",
     "Loudness of the sound effects and voices, relative to the master volume.",
     {{"1", "100%"}, {"0.9", "90%"}, {"0.8", "80%"}, {"0.7", "70%"}, {"0.6", "60%"}, {"0.5", "50%"},
      {"0.4", "40%"}, {"0.3", "30%"}, {"0.2", "20%"}, {"0.1", "10%"}, {"0", "Off"}},
     "1"},
    {"check_updates", "GSQUAD_CHECK_UPDATES", "Updates", "Check for updates",
     "When the program starts, look on GitHub for a newer version. If there is one, its changes are shown "
     "and you choose whether to update (only the program is replaced: the installed game, settings and "
     "saves stay as they are).",
     {{"1", "On"}, {"0", "Off"}}, "1"},
    // Game options (games/ghostsquad/hooks.cpp apply_game_options): written over the game's settings while playing.
#ifdef GSQUAD_WII  // (the Wii modes; CMake option GSQUAD_WII, on by default)
    {"game_mode", "GSQUAD_GAME_MODE", "Game", "Game mode",
     "Arcade: the game as in the arcade.\nTraining: the Wii version's Training menu: Combat Exercise (a short part of "
     "mission 1 for one player at a level of your choice), Shooting Match and Quick Hit on the firing range, taking "
     "turns; played without the crosshair. Free play.\n"
     "Ninja / Paradise: the Wii version's modes, converted from your own Wii "
     "files: their enemies, bosses, props and voice lines, every player with the mode's weapon (shuriken / water gun) and "
     "in Ninja mode the ninja costume; Start goes straight to the mission select (no IC card, no profile). Import the "
     "Wii files on the Game files page first (without them the game stays as in the arcade).",
     {{"arcade", "Arcade"}, {"training", "Training"}, {"ninja", "Ninja"}, {"paradise", "Paradise"}}, "arcade"},
#endif
    {"freeplay", "GSQUAD_FREEPLAY", "Game", "Free play",
     "Start and continue without coins.", {{"0", "Off (coins)"}, {"1", "On"}}, "0"},
    // Difficulty presets: each sets the two settings below it (kPresets); those show only for Custom.
    {"difficulty_preset", nullptr, "Game", "Difficulty",
     "Sets the game's two difficulty settings at once: the enemies (Easy, Normal or Hard) and the players' life (1 to "
     "7 blocks; a normal hit costs one, see Life). They are the test menu's DIFFICULTY and LIFE, and override what is set there.\n"
     "Very easy: easy enemies, life 7 (the most).\n"
     "Easy: easy enemies, life 5.\n"
     "Normal: the game's factory settings (normal enemies, life 4).\n"
     "Hard: hard enemies, life 3.\n"
     "Very hard: hard enemies, life 1 (one normal hit ends the game; two with body armor).\n"
     "Custom: shows the two settings, to set each yourself or leave it to the test menu.",
     {{"very_easy", "Very easy"}, {"easy", "Easy"}, {"normal", "Normal"}, {"hard", "Hard"}, {"very_hard", "Very hard"},
      {"custom", "Custom"}}, "normal"},
    {"difficulty", "GSQUAD_DIFFICULTY", "Game", "Enemies",
     "How hard the enemies are: Easy, Normal or Hard (the game has these three). Hits cost the same at every "
     "difficulty (see Life).\nTest menu: GAME ASSIGNMENTS > "
     "DIFFICULTY.\nTest menu selection: whatever is set in the game's test menu.",
     {{"menu", "Test menu selection"}, {"0", "Easy"}, {"1", "Normal (factory)"}, {"2", "Hard"}}, "menu"},
    {"life", "GSQUAD_LIFE", "Game", "Life",
     "Each player's life: 1 to 7 blocks (the game's range). A normal hit costs one block at any difficulty, so this "
     "is how many hits a player can take; body armor picked up in a mission halves what hits cost, a few weaker "
     "attacks cost less than a block, and life pickups give some back. After a continue the game gives 4, "
     "whatever is set here.\n"
     "Test menu: GAME ASSIGNMENTS > LIFE.\nTest menu selection: whatever is set in the game's test menu.",
     {{"menu", "Test menu selection"}, {"1", "1"}, {"2", "2"}, {"3", "3"}, {"4", "4 (factory)"}, {"5", "5"}, {"6", "6"}, {"7", "7"}}, "menu"},
    {"advertise_sound", "GSQUAD_ADVERTISE_SOUND", "Game", "Attract mode sound",
     "Sound during the attract demo.\nTest menu: GAME ASSIGNMENTS > ADVERTISE SOUND.\nTest menu selection: whatever is set in the game's test menu.",
     {{"menu", "Test menu selection"}, {"1", "On (factory)"}, {"0", "Off"}}, "menu"},
    {"ic_cards", "GSQUAD_IC_CARDS", "Game", "IC cards",
     "The cabinet's card readers: a card keeps a player's name, rank and progress from game to game. Choose each "
     "player's card below; \"New card\" makes one the next time that player starts.",
     {{"0", "Off"}, {"1", "On"}}, "0"},
    // Each player's card (io/cards.h): "" none, "new" a new card, else a card's file name in the cards folder. Edited by
    // the launcher's own rows under IC cards.
    {"card_p1", "GSQUAD_CARD_P1", "Game", "", "", {}, ""},
    {"card_p2", "GSQUAD_CARD_P2", "Game", "", "", {}, ""},
    {"cheat_ammo", "GSQUAD_CHEAT_AMMO", "Cheats", "Infinite ammo",
     "The magazine never runs out (no reloading needed).", {{"0", "Off"}, {"1", "On"}}, "0"},
    {"cheat_lives", "GSQUAD_CHEAT_LIVES", "Cheats", "Infinite life",
     "Getting hit doesn't cost any life.", {{"0", "Off"}, {"1", "On"}}, "0"},
    {"cheat_levels", "GSQUAD_CHEAT_LEVELS", "Cheats", "All mission levels",
     "Mission select offers every level of every mission (Lv. 1 to 16; change it with the action button), not "
     "just the ones played up to. A card keeps what its player really reached.",
     {{"0", "Off"}, {"1", "On"}}, "0"},
    {"cheat_weapons", "GSQUAD_CHEAT_WEAPONS", "Cheats", "All weapons",
     "The weapon choice before a mission offers all 25 weapons, not just the ones earned. A card keeps what its "
     "player really earned.",
     {{"0", "Off"}, {"1", "On"}}, "0"},
    {"cheat_costumes", "GSQUAD_CHEAT_COSTUMES", "Cheats", "All costumes",
     "The costume choice before a mission offers every costume, not just the ones earned. A card keeps what its "
     "player really earned.",
     {{"0", "Off"}, {"1", "On"}}, "0"},
    {"cheat_turbo", "GSQUAD_CHEAT_TURBO", "Cheats", "Turbo fire",
     "Rapid fire with the weapons that fire once (or one burst) per pull: handguns, shotguns, burst rifles; the "
     "automatic weapons fire as usual. Hold the trigger: holding the trigger keeps firing. Turbo button: the trigger "
     "works as usual, and holding each player's Turbo button (Controls page) keeps firing.",
     {{"0", "Off"}, {"1", "Hold the trigger"}, {"2", "Turbo button"}}, "0"},
    {"cheat_fast_forward", "GSQUAD_CHEAT_FAST_FORWARD", "Cheats", "Fast-forward",
     "While its key (Tab unless changed, next to this) is held, the game runs this many times as fast -- to "
     "get through a section quickly. Sound and music don't keep up while it's held.",
     {{"0", "Off"}, {"2", "2x"}, {"4", "4x"}, {"8", "8x"}}, "0"},
    // Controls (the launcher's Controls page; see io/input.h for the formats).
    {"input_api", nullptr, "Controls", "Controller API",
     "Windows: which system API reads controllers (Auto lets SDL choose per device). Linux always uses evdev.",
     {{"auto", "Auto"}, {"xinput", "XInput"}, {"dinput", "DirectInput"}, {"rawinput", "Raw Input"}}, "auto"},
    // Per player (the Controls page shows them in the player's block while they aim with a gamepad; the
    // aim speed also for keys). pad_sensitivity: the one shared setting before v0.1.15, kept only so a
    // value set then carries over to both players (load()).
    {"pad_sensitivity", nullptr, "Controls", "",  "",
     {{"0.25", "25%"}, {"0.5", "50%"}, {"0.75", "75%"}, {"1", "100%"}, {"1.25", "125%"}, {"1.5", "150%"}, {"2", "200%"},
      {"3", "300%"}, {"4", "400%"}}, "1"},
// Per player, gyro aiming (shown with the stick settings while aiming with a gamepad stick, relative mode).
#define GSQUAD_GYRO_OPTIONS(P)                                                                                              \
    {P "_gyro", nullptr, "Controls", "Gyro aim",                                                                       \
     "Turning and tilting the gamepad moves the crosshair, like a mouse; the stick still works too. For gamepads "    \
     "with a gyro: DualSense, DualShock 4, Switch Pro Controller, Joy-Con, Steam Deck.",                               \
     {{"0", "Off"}, {"1", "On"}}, "0"},                                                                                 \
    {P "_gyro_sensitivity", nullptr, "Controls", "Gyro speed",                                                         \
     "How far the crosshair moves for a turn of the gamepad. 100%: a turn of about 30 degrees crosses the screen.",   \
     {{"0.25", "25%"}, {"0.5", "50%"}, {"0.75", "75%"}, {"1", "100%"}, {"1.25", "125%"}, {"1.5", "150%"}, {"2", "200%"}, \
      {"3", "300%"}, {"4", "400%"}}, "1"},
#define GSQUAD_PAD_OPTIONS(P)                                                                                               \
    {P "_pad_mode", nullptr, "Controls", "Stick mode",                                                                 \
     "Relative: tilting the stick moves the crosshair.\nAbsolute: the stick's position is the crosshair's position "  \
     "(centre = screen centre, full tilt = screen edge). Light gun: for light guns and gun adapters that act as a "    \
     "gamepad (exact, as the gun reports it). Thumbstick: for a gamepad's own stick (reaches the corners).",           \
     {{"relative", "Relative"}, {"absolute", "Absolute (light gun)"}, {"absolute_stick", "Absolute (thumbstick)"}},    \
     "relative"},                                                 \
    {P "_pad_sensitivity", nullptr, "Controls", "Aim speed",                                                           \
     "How fast the gamepad stick (or the aim keys) moves the crosshair.",                                              \
     {{"0.25", "25%"}, {"0.5", "50%"}, {"0.75", "75%"}, {"1", "100%"}, {"1.25", "125%"}, {"1.5", "150%"}, {"2", "200%"}, \
      {"3", "300%"}, {"4", "400%"}}, "1"},                                                                             \
    {P "_pad_deadzone", nullptr, "Controls", "Stick dead zone",                                                        \
     "How far the stick must tilt before the crosshair moves. Lower for precise sticks, higher if a worn "            \
     "stick drifts on its own.",                                                                                       \
     {{"0.05", "5%"}, {"0.1", "10%"}, {"0.15", "15%"}, {"0.2", "20%"}, {"0.25", "25%"}}, "0.15"},                      \
    {P "_pad_curve", nullptr, "Controls", "Stick response",                                                            \
     "Linear: speed follows the tilt evenly. Precise: small tilts move the crosshair slower, for fine "              \
     "aiming, while full tilt is as fast as before.",                                                                  \
     {{"linear", "Linear"}, {"precise", "Precise"}}, "linear"},
    GSQUAD_GYRO_OPTIONS("p1")
    GSQUAD_GYRO_OPTIONS("p2")
#undef GSQUAD_GYRO_OPTIONS
    GSQUAD_PAD_OPTIONS("p1")
    GSQUAD_PAD_OPTIONS("p2")
#undef GSQUAD_PAD_OPTIONS
    // Per player, shown while aiming with a mouse (the system mouse or a separate one).
#define GSQUAD_MOUSE_OPTION(P)                                                                                              \
    {P "_mouse_sensitivity", nullptr, "Controls", "Mouse sensitivity",                                                  \
     "How fast the mouse moves the crosshair. System mouse at 100%: the crosshair follows the cursor, as "             \
     "before; other values read the mouse's movement directly. Light guns and Wiimotes point directly and "           \
     "aren't affected.",                                                                                                \
     {{"0.25", "25%"}, {"0.5", "50%"}, {"0.75", "75%"}, {"1", "100%"}, {"1.25", "125%"}, {"1.5", "150%"}, {"2", "200%"}, \
      {"3", "300%"}, {"4", "400%"}}, "1"},
    GSQUAD_MOUSE_OPTION("p1")
    GSQUAD_MOUSE_OPTION("p2")
#undef GSQUAD_MOUSE_OPTION
    // Per player, the player's gamepad (shown in the player's block whatever they aim with). Until v0.1.27 one setting
    // each for both players ("rumble", "adaptive_triggers": load() carries a value set then over to both).
#define GSQUAD_FEEL_OPTIONS(P)                                                                                              \
    {P "_rumble", nullptr, "Controls", "Rumble",                                                                       \
     "Gamepad rumble: a short pulse at each shot and a stronger one when you're hit.", {{"0", "Off"}, {"1", "On"}}, "0"}, \
    {P "_adaptive_triggers", nullptr, "Controls", "Adaptive triggers",                                                 \
     "On a DualSense gamepad, the fire and reload triggers resist like the weapon in hand: each gun feels different.", \
     {{"0", "Off"}, {"1", "On"}}, "0"},
    GSQUAD_FEEL_OPTIONS("p1")
    GSQUAD_FEEL_OPTIONS("p2")
#undef GSQUAD_FEEL_OPTIONS
    {"pad_join", nullptr, "Controls", "Press Start to join",
     "A gamepad no player has joins as player 2 when its Start is pressed -- while player 2 aims with a gamepad "
     "stick but has no gamepad of their own (none in their slot, or player 1's). Player 2's own aim and button "
     "settings are used. Not in netplay.",
     {{"1", "On"}, {"0", "Off"}}, "1"},
    {"offscreen_reload", "GSQUAD_OFFSCREEN_RELOAD", "Controls", "Off-screen reload",
     "Pulling the trigger with the aim off the screen (at its edge or past it) reloads, as on the arcade cabinet; "
     "the reload button still works too. For light guns, and for any other way of aiming.",
     {{"0", "Off"}, {"1", "On"}}, "1"},
    {"calibration", "GSQUAD_CALIBRATION", "Controls", "Aim calibration at game start",
     "Shows the game's aim calibration screen when a game starts: shoot the middle of the target (Start skips it). "
     "The result is saved and kept for later games; Reset P1 aim / Reset P2 aim go back to default aim. "
     "Generally not needed: aiming devices are calibrated by their own software and drivers."
     "\nTest menu: GAME ASSIGNMENTS > CALIBRATION.",
     {{"0", "No"}, {"1", "Yes"}}, "0"},
    {"outputs", "GSQUAD_OUTPUTS", "Controls", "Recoil / force feedback",
     "Gun recoil, rumble and lamps from the game.\n"
     "Auto: both below. MAMEHooker, QMamehook and similar tools get the outputs; RS3 Reaper guns picked as a "
     "player's aiming device are driven directly, except a gun such a tool already drives (it keeps it).\n"
     "MAME outputs: the game's outputs the way MAME sends them (game name \"ghostsqu\"): P1/P2_CtmRecoil at each "
     "shot, _Ammo, _Clip, _Life, _Damaged when hit, _LmpStart. Windows: MAME's window messages; all systems: "
     "TCP port 8000, reachable from this PC only.\n"
     "RS3 Reaper: Retro Shooter RS3 Reaper guns only, over their own port: recoil, the side LEDs (rounds left), "
     "the slide (locked back when empty, home at a reload) and rumble when hit; a gun picked as a player's "
     "aiming device, back to its own control when the game closes. Linux: be in the group of "
     "/dev/ttyACM* (uucp or dialout).",
     {{"auto", "Auto"}, {"mame", "MAME outputs (MAMEHooker, ...)"}, {"reaper", "RS3 Reaper"}, {"0", "Off"}}, "auto"},
    {"recoil_ms", "GSQUAD_RECOIL_MS", "Controls", "Recoil pulse length",
     "How long P1/P2_CtmRecoil stays on at each shot (the outputs above). Longer suits rumble motors or a weak "
     "solenoid; shorter, a strong solenoid. With a machine gun a new shot can come sooner: each shot still gets "
     "its own pulse. (Steps of a game frame, 1/60 s.)",
     {{"17", "17 ms (1 frame)"}, {"33", "33 ms"}, {"50", "50 ms (default)"}, {"67", "67 ms"}, {"83", "83 ms"},
      {"100", "100 ms"}, {"150", "150 ms"}, {"200", "200 ms"}}, "50"},
    {"damage_ms", "GSQUAD_DAMAGE_MS", "Controls", "Damage pulse length",
     "How long P1/P2_Damaged stays on when you're hit (the outputs above): for rumble, lights or effects "
     "that need a longer or shorter signal.",
     {{"100", "100 ms"}, {"167", "167 ms"}, {"250", "250 ms (default)"}, {"500", "500 ms"}, {"750", "750 ms"},
      {"1000", "1 s"}, {"1500", "1.5 s"}, {"2000", "2 s"}}, "250"},
    {"p1_aim", nullptr, "Controls", "", "", {}, "mouse"},
    {"p1_pad", nullptr, "Controls", "", "", {}, "1"},
    {"p1_trigger", nullptr, "Controls", "", "", {}, "mouse:left,pad:righttrigger"},
    {"p1_reload", nullptr, "Controls", "", "", {}, "mouse:right,pad:lefttrigger"},
    {"p1_pedal", nullptr, "Controls", "", "", {}, "key:Space,pad:a,mouse:z"},
    {"p1_change", nullptr, "Controls", "", "", {}, "mouse:middle,key:E,pad:x,mouse:c"},
    {"p1_start", nullptr, "Controls", "", "", {}, "key:1,pad:start,mouse:plus"},
    {"p1_coin", nullptr, "Controls", "", "", {}, "key:5,pad:back,mouse:minus"},
    {"p1_up", nullptr, "Controls", "", "", {}, "key:Up,pad:dpup"},
    {"p1_down", nullptr, "Controls", "", "", {}, "key:Down,pad:dpdown"},
    {"p1_left", nullptr, "Controls", "", "", {}, "key:Left,pad:dpleft"},
    {"p1_right", nullptr, "Controls", "", "", {}, "key:Right,pad:dpright"},
    {"p1_rapid", nullptr, "Controls", "", "", {}, "pad:rightshoulder"},
    {"p1_recenter", nullptr, "Controls", "", "", {}, "pad:rightstick"},
    {"p2_aim", nullptr, "Controls", "", "", {}, "pad"},
    {"p2_pad", nullptr, "Controls", "", "", {}, "2"},
    {"p2_trigger", nullptr, "Controls", "", "", {}, "mouse:left,pad:righttrigger"},
    {"p2_reload", nullptr, "Controls", "", "", {}, "mouse:right,pad:lefttrigger"},
    {"p2_pedal", nullptr, "Controls", "", "", {}, "pad:a,mouse:z"},
    {"p2_change", nullptr, "Controls", "", "", {}, "mouse:middle,pad:x,mouse:c"},
    {"p2_start", nullptr, "Controls", "", "", {}, "key:2,pad:start,mouse:plus"},
    {"p2_coin", nullptr, "Controls", "", "", {}, "key:6,pad:back,mouse:minus"},
    {"p2_up", nullptr, "Controls", "", "", {}, "pad:dpup"},
    {"p2_down", nullptr, "Controls", "", "", {}, "pad:dpdown"},
    {"p2_left", nullptr, "Controls", "", "", {}, "pad:dpleft"},
    {"p2_right", nullptr, "Controls", "", "", {}, "pad:dpright"},
    {"p2_rapid", nullptr, "Controls", "", "", {}, "pad:rightshoulder"},
    {"p2_recenter", nullptr, "Controls", "", "", {}, "pad:rightstick"},
    {"test", nullptr, "Controls", "", "", {}, "key:F2"},
    {"service", nullptr, "Controls", "", "", {}, "key:F3"},
    {"pause", nullptr, "Controls", "", "", {}, "key:Escape,pad:guide"},
    {"exit", nullptr, "Controls", "", "", {}, ""},  // quit the program at once (none by default)
    {"fast_forward", nullptr, "Controls", "", "", {}, "key:Tab"},  // held: fast-forward (cheat_fast_forward)
    {"install_dir", nullptr, "Files", "", "", {}, ""},
    {"wii_imported", nullptr, "Files", "", "", {}, "0"},  // (RecompLauncher's page reads it: sync_wii_marker)  // game data folder (empty: per-user data folder)
    {"skip_launcher", nullptr, "Launcher", "Launcher at start",
     "Skip it: the game starts straight away. Turn it back on in the pause menu's Options, or start the program "
     "with --launcher.", {{"0", "Show"}, {"1", "Skip it"}}, "0"},
    // The language of the launcher, the pause menu and the game's texts (i18n.h, subtitles.h). The languages' own names:
    // not translated. (Key and values kept from the menu-only setting it was.)
    {"language", "GSQUAD_LANGUAGE", "Launcher", "Language",
     "The language of the launcher, the pause menu and the game. The game's subtitles and on-screen words need the "
     "language pack shown below; without it, they remain in English. Japanese uses the original Japanese version of the game (in netplay "
     "only when both players choose Japanese; otherwise both games use the English version, each player with their "
     "own language pack). System: the language your system is set to.",
     {{"system", "System"}, {"english", "English"}, {"german", "Deutsch"}, {"french", "Fran\xC3\xA7" "ais"},
      {"spanish", "Espa\xC3\xB1ol"}, {"italian", "Italiano"}, {"japanese", "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"},
      {"korean", "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4"}, {"russian", "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9"},
      {"chinese", "\xE7\xAE\x80\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87"}},
     "system"},
};

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
const Option* find(const char* key) {
    for (const auto& o : kOptions)
        if (!std::strcmp(o.key, key)) return &o;
    return nullptr;
}
}  // namespace

const std::vector<Option>& options() { return kOptions; }

// Where everything lives: the data folder is wherever settings.ini is. The default is the per-user
// data folder. A folder of the player's own ("Install to") holds everything instead -- the game
// files (work/), settings.ini and ghostsquad.log -- so it is portable. At startup it is found:
//   1. beside the program (installed into the program's own folder: the folder can be moved as is);
//   2. through location.txt in the per-user folder (one line, the folder's path), for a folder
//      anywhere else -- the only thing left in the per-user folder then;
//   3. otherwise the per-user folder.
// Started by RecompLauncher: its data folder for the game (RECOMPLAUNCHER_DATA), before all of these.
namespace {
namespace fs = std::filesystem;
std::string g_file;  // the settings file in use (set by load())
// Paths in the settings (and g_file) are UTF-8, as everywhere else: on Windows a narrow fs::path / .string() would use the
// ANSI code page and lose a folder name's other letters (the settings then not found or not saved).
std::string u8s(const fs::path& p) { const std::u8string s = p.u8string(); return std::string(s.begin(), s.end()); }
fs::path u8p(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
// A line older versions wrote on Windows in the ANSI code page (a folder name's accented letters): to UTF-8. Text that is
// valid UTF-8 (ASCII, anything this version wrote) stays as it is; elsewhere nothing to do.
std::string from_old_text(const std::string& s) {
#ifdef _WIN32
    if (s.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0) > 0) return s;
    const int n = MultiByteToWideChar(CP_ACP, 0, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return s;
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.data(), int(s.size()), w.data(), n);
    const int m = WideCharToMultiByte(CP_UTF8, 0, w.data(), n, nullptr, 0, nullptr, nullptr);
    std::string out(size_t(std::max(m, 0)), '\0');
    if (m > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), n, out.data(), m, nullptr, nullptr);
    return out;
#else
    return s;
#endif
}
fs::path pointer_file() { return platform::user_data_dir() / "location.txt"; }
fs::path default_file() { return platform::user_data_dir() / "settings.ini"; }
bool same_dir(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    if (fs::equivalent(a, b, ec) && !ec) return true;
    // (equivalent() fails when a folder doesn't exist yet, e.g. the per-user folder on a first start)
    std::error_code e1, e2;
    const fs::path ca = fs::weakly_canonical(a, e1), cb = fs::weakly_canonical(b, e2);
    return !e1 && !e2 && ca == cb;
}
std::string locate() {
    std::error_code ec;
    if (const fs::path rl = platform::recomplauncher_data(); !rl.empty()) return u8s(rl / "settings.ini");
    const fs::path beside = platform::program_dir() / "settings.ini";
    if (fs::exists(beside, ec)) return u8s(beside);
    if (std::ifstream pf{pointer_file()}) {
        std::string dir;
        std::getline(pf, dir);
        dir = from_old_text(dir);
        dir = trim(dir);
        if (!dir.empty() && fs::exists(u8p(dir) / "settings.ini", ec)) return u8s(u8p(dir) / "settings.ini");
    }
    return u8s(default_file());
}
}  // namespace

std::string file_path() {
    if (g_file.empty()) g_file = locate();
    return g_file;
}

// Difficulty presets: the test menu's DIFFICULTY (0 easy, 1 normal, 2 hard) and LIFE (1-7: the game's range).
constexpr int kPresetN = 2;
struct Preset { const char* name; const char* values[kPresetN]; };
constexpr const char* kPresetKeys[kPresetN] = {"difficulty", "life"};
constexpr Preset kPresets[] = {{"very_easy", {"0", "7"}}, {"easy", {"0", "5"}}, {"normal", {"1", "4"}},
                               {"hard", {"2", "3"}},      {"very_hard", {"2", "1"}}};
// The presets of builds up to 2026-12-18 (life up to 9, beyond the game's 7; an "impossible" preset): a file saved with
// one of them, its values unchanged, gets the preset of the same feel.
constexpr struct { const char* name; const char* to; const char* values[kPresetN]; } kOldPresets[] = {
    {"very_easy", "very_easy", {"0", "9"}}, {"easy", "easy", {"0", "6"}}, {"very_hard", "very_hard", {"2", "2"}},
    {"impossible", "very_hard", {"2", "1"}}};
const Preset* find_preset(const std::string& name) {
    for (const Preset& p : kPresets)
        if (name == p.name) return &p;
    return nullptr;
}
// The preset the four settings match now (Custom if none).
bool preset_matches(const Preset& p) {
    for (int i = 0; i < kPresetN; ++i)
        if (g_values[kPresetKeys[i]] != p.values[i]) return false;
    return true;
}
const char* const* preset_values(const std::string& preset) {
    const Preset* p = find_preset(preset);
    return p ? p->values : nullptr;
}

void load() {
    for (const auto& o : kOptions) g_values[o.key] = o.def;
    g_file = locate();
    std::ifstream f(u8p(g_file));
    std::string line;
    std::set<std::string> seen;  // keys the file sets
    std::map<std::string, std::string> old_shared, raw;
    while (std::getline(f, line)) {
        line = from_old_text(line);
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == '[') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "rumble" || k == "adaptive_triggers") old_shared[k] = v;  // (before v0.1.27: both players)
        if (k == "outputs" && v == "1") {  // (before v0.1.6: on / off)
            g_values[k] = "auto";
            seen.insert(k);
            continue;
        }
        if (k == "difficulty_preset" || k == "life") raw[k] = v;  // (values older builds offered: below)
        const Option* o = find(k.c_str());
        if (!o && !k.rfind("netplay_", 0)) {  // (the Netplay page's own: name, address, port, the host's lobby)
            g_values[k] = v;
            continue;
        }
        if (!o) continue;
        seen.insert(k);
        if (o->choices.empty()) g_values[k] = v;  // free-form (control bindings)
        for (const auto& c : o->choices)  // only values the option offers
            if (v == c.value) g_values[k] = v;
    }
    f.close();
    // Nunchuk C / Z (v0.1.24) in the defaults: buttons still as the old defaults get them -- in settings saved before
    // (without p1_gyro, also new then), so a player who takes them out again keeps that.
    static const char* const kNunchukDefaults[][2] = {{"p1_pedal", "key:Space,pad:a"}, {"p1_change", "mouse:middle,key:E,pad:x"},
                                                      {"p2_pedal", "pad:a"}, {"p2_change", "mouse:middle,pad:x"}};
    for (const auto& [k, old] : kNunchukDefaults)
        if (!seen.count("p1_gyro") && seen.count(k) && g_values[k] == old)
            if (const Option* o = find(k)) g_values[k] = o->def;
    // Crosshair images from before the style setting: they were used whenever set, so the style is Custom.
    if (!seen.count("crosshair_style") && (!g_values["crosshair_image_p1"].empty() || !g_values["crosshair_image_p2"].empty()))
        g_values["crosshair_style"] = "custom";
    // Crosshair "game" (a choice for one build): now the style.
    if (g_values["crosshair"] == "game") g_values["crosshair"] = "on", g_values["crosshair_style"] = "game";
    // Difficulty preset (v0.1.27; Normal by default). Settings from before it: Custom if they set any of its four
    // settings themselves (their choices stay), else Normal. A preset whose settings were changed in the file by hand:
    // Custom. Otherwise the preset's values (a new settings file: Normal's).
    // (life 8 / 9 of before: the longest the game has)
    if (raw.count("life") && std::atoi(raw["life"].c_str()) > 7) g_values["life"] = "7";
    for (const auto& o : kOldPresets)
        if (raw.count("difficulty_preset") && raw["difficulty_preset"] == o.name) {
            // (a file of this build with the preset of the same name, as it is now: nothing to carry over)
            if (const Preset* now = find_preset(o.name)) {
                bool current = true;
                for (int i = 0; i < kPresetN; ++i) {
                    const std::string k = kPresetKeys[i], v = k == "life" && raw.count(k) ? raw[k] : g_values[k];
                    current &= !seen.count(k) || v == now->values[i];
                }
                if (current) continue;
            }
            bool same = true;
            for (int i = 0; i < kPresetN; ++i) {
                const std::string k = kPresetKeys[i], v = k == "life" && raw.count(k) ? raw[k] : g_values[k];
                same &= !seen.count(k) || v == o.values[i];
            }
            if (same) {
                g_values["difficulty_preset"] = o.to;
                for (int i = 0; i < kPresetN; ++i) seen.erase(kPresetKeys[i]);  // (the preset sets them again below)
            } else {
                g_values["difficulty_preset"] = "custom";  // (its values changed by hand: kept, as Custom)
            }
        }
    if (!seen.count("difficulty_preset"))
        for (const char* k : kPresetKeys)
            if (seen.count(k) && g_values[k] != "menu") g_values["difficulty_preset"] = "custom";
    if (const Preset* p = find_preset(g_values["difficulty_preset"])) {
        bool own = false;  // (the file sets one of them, differently)
        for (int i = 0; i < kPresetN; ++i) own |= seen.count(kPresetKeys[i]) && g_values[kPresetKeys[i]] != p->values[i];
        if (own && seen.count("difficulty_preset")) g_values["difficulty_preset"] = "custom";
        else
            for (int i = 0; i < kPresetN; ++i) g_values[kPresetKeys[i]] = p->values[i];
    }
    // Rumble / adaptive triggers of before (one setting for both players): to each player who hasn't one of their own.
    for (const auto& [k, v] : old_shared)
        if (v == "0" || v == "1")
            for (const char* pl : {"p1_", "p2_"})
                if (!seen.count(pl + k)) g_values[pl + k] = v;
    // The shared gamepad aim speed of before: to each player who hasn't one of their own.
    if (seen.count("pad_sensitivity"))
        for (const char* k : {"p1_pad_sensitivity", "p2_pad_sensitivity"})
            if (!seen.count(k)) g_values[k] = g_values["pad_sensitivity"];
    if (!same_dir(u8p(g_file).parent_path(), platform::user_data_dir())) {
        // A folder of the player's own: it is where settings.ini is (also after the folder was moved).
        g_values["install_dir"] = u8s(u8p(g_file).parent_path());
    } else if (!g_values["install_dir"].empty()) {
        // Settings from before (v0.1.6 and older) with an install folder chosen: everything moves there.
        relocate(g_values["install_dir"]);
    }
}

void tidy_default_folder() {
    std::error_code ec;
    fs::remove(platform::user_data_dir(), ec);  // (only if empty)
    fs::remove(platform::user_data_dir().parent_path(), ec);
}

bool relocate(const std::string& dir_in) {
    if (!platform::recomplauncher_data().empty()) return false;  // (the launcher's data folder: it stays there)
    std::error_code ec;
    const std::string old_file = file_path();
    const std::string old_dir_setting = g_values["install_dir"];
    fs::path dir = dir_in.empty() ? platform::user_data_dir() : fs::absolute(u8p(dir_in), ec);
    const bool custom = !dir_in.empty() && !same_dir(dir, platform::user_data_dir());
    fs::create_directories(dir, ec);
    g_file = u8s(dir / "settings.ini");
    g_values["install_dir"] = custom ? u8s(dir) : "";
    if (!save()) {  // (a folder that can't be written: stay where we were)
        g_file = old_file;
        g_values["install_dir"] = old_dir_setting;
        return false;
    }
    // The pointer in the per-user folder: only for a folder of the player's own that isn't the
    // program's folder (that one is found by itself).
    if (custom && !same_dir(dir, platform::program_dir())) {
        fs::create_directories(platform::user_data_dir(), ec);
        std::ofstream(pointer_file()) << u8s(dir) << "\n";
    } else {
        fs::remove(pointer_file(), ec);
    }
    if (old_file != g_file) fs::remove(u8p(old_file), ec);  // the old settings file (game files stay where they are)
    return true;
}

bool save() {
    const std::string p = file_path();
    std::ofstream f(u8p(p));
    if (!f) return false;
    f << "# Ghost Squad (recomp) settings - edited by the launcher\n";
    for (const auto& o : kOptions) {
        if (!std::strcmp(o.key, "wii_imported") && !platform::under_recomplauncher()) continue;  // (only for its page)
        f << o.key << " = " << g_values[o.key] << "\n";
    }
    // The Netplay page's own (no options of their own).
    for (const auto& [k, v] : g_values)
        if (!k.rfind("netplay_", 0) && !find(k.c_str())) f << k << " = " << v << "\n";
    return bool(f);
}

bool game_modes_available() {
#ifdef GSQUAD_WII
    // (a small file: looked at again once a second, the import may have just finished)
    static Uint64 when = 0;
    static bool have = false;
    const Uint64 now = SDL_GetTicks();
    if (when == 0 || now - when > 1000) when = now ? now : 1, have = install::wii::installed();
    return have;
#else
    return false;
#endif
}

void sync_wii_marker() {
    if (!platform::under_recomplauncher()) return;
#ifdef GSQUAD_WII
    const std::string v = install::wii::installed() ? "1" : "0";
#else
    const std::string v = "0";
#endif
    auto it = g_values.find("wii_imported");
    if (it != g_values.end() && it->second == v) return;
    g_values["wii_imported"] = v;
    save();
}

std::string get(const char* key) {
    const Option* o = find(key);
    if (o && o->env && overridden(key)) return std::getenv(o->env);
    auto it = g_values.find(key);
    std::string v = it != g_values.end() ? it->second : (o ? o->def : "");
    if (!std::strcmp(key, "game_mode") && v != "arcade" && !game_modes_available()) v = "arcade";
    return v;
}

void set(const char* key, const std::string& value) {
    g_values[key] = value;
    if (!std::strcmp(key, "difficulty_preset")) {
        if (const Preset* p = find_preset(value))
            for (int i = 0; i < kPresetN; ++i) g_values[kPresetKeys[i]] = p->values[i];
        return;
    }
    for (const char* k : kPresetKeys)
        if (!std::strcmp(key, k)) {  // (one of them by hand: Custom, unless that matches a preset again)
            const Preset* p = find_preset(g_values["difficulty_preset"]);
            if (!p || !preset_matches(*p)) g_values["difficulty_preset"] = "custom";
        }
}

// Options the environment set before apply() exported the rest (apply's own exports aren't "set by the
// environment": the pause menu greyed every option out after it).
std::set<std::string> g_external;
bool g_applied = false;

bool players_share_pad() {
    const std::string pad = get("p1_pad");
    return pad != "0" && !pad.empty() && pad == get("p2_pad") && get("p1_aim") != "none" && get("p2_aim") != "none";
}

// (Ghost Squad has no difficulty presets yet: its difficulty and life rows always show.)
bool preset_row_hidden(const char* key) {
    for (const char* k : kPresetKeys)
        if (!std::strcmp(key, k)) return get("difficulty_preset") != "custom";
    return false;
}

bool crosshair_row_hidden(const char* key) {
    if (!std::strcmp(key, "check_updates")) return platform::under_recomplauncher();  // (RecompLauncher updates it)
    if (!std::strcmp(key, "movie_wide") || !std::strcmp(key, "wide_hud"))
        return get("widescreen") == "0";  // (no side bars in 4:3: nothing to choose)
    if (std::strncmp(key, "crosshair_", 10)) return false;
    if (get("crosshair") == "off" || get("crosshair") == "none") return true;
    if (!std::strncmp(key, "crosshair_color_", 16)) {
        const std::string on = get("crosshair");  // (a player without one: no colour row)
        if ((on == "p1" && key[17] == '2') || (on == "p2" && key[17] == '1')) return true;
    }
    return !std::strncmp(key, "crosshair_color_", 16) && get("crosshair_style") != "standard";
}

bool overridden(const char* key) {
    const Option* o = find(key);
    if (!o || !o->env) return false;
    return g_applied ? g_external.count(key) != 0 : std::getenv(o->env) != nullptr;
}

void unexport() {
    for (const auto& o : kOptions)
        if (o.env && !overridden(o.key)) platform::unset_env(o.env);
}

// A value set from outside after apply() (netplay's lobby): counts as the environment's from now on (shown locked, get()
// returns it, the pause menu can't change it).
void lock_env(const char* env) {
    for (const auto& o : kOptions)
        if (o.env && !std::strcmp(o.env, env)) g_external.insert(o.key);
}
void apply() {
    if (!g_applied)
        for (const auto& o : kOptions)
            if (o.env && std::getenv(o.env)) g_external.insert(o.key);
    g_applied = true;
    for (const auto& o : kOptions)
        if (o.env && !overridden(o.key)) platform::set_env(o.env, get(o.key).c_str());
    // The game's version (the test menu's LANGUAGE, 0x44725C): Japanese for Japanese (its own Japanese subtitles and
    // screens), English otherwise -- from the language setting (or GSQUAD_GAME_TEXT, testing), unless GSQUAD_REGION was
    // set in the environment before the program started. (A netplay game: the lobby's, set after this.)
    static const bool region_external = std::getenv("GSQUAD_REGION") != nullptr;
    i18n::set_language(get("language"));
    const char* gt = std::getenv("GSQUAD_GAME_TEXT");
    const bool ja = gt && *gt ? !std::strcmp(gt, "ja") : !std::strcmp(i18n::language(), "japanese");
    if (!region_external) platform::set_env("GSQUAD_REGION", ja ? "0" : "1");
    // Shader cache off: ask the drivers not to keep one either (read when the GPU device is
    // created). Values the user set themselves are left alone.
    if (const char* sc = std::getenv("GSQUAD_SHADER_CACHE"); sc && !std::strcmp(sc, "0"))
    {
        static const char* const kDriver[][2] = {{"MESA_SHADER_CACHE_DISABLE", "true"}, {"__GL_SHADER_DISK_CACHE", "0"}};
        for (const auto& kv : kDriver)
            if (!std::getenv(kv[0])) platform::set_env(kv[0], kv[1]);
    }
}

}  // namespace gsq::settings
