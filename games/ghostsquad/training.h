// Training mode (setting game_mode = training): the Wii version's Training menu and its Combat Exercise, on the arcade
// game. The menus are our own screens over the game (game_overlay), drawn with the Wii's own pictures from the
// player's Wii import (spr/TRAINING_MODE.gvx, spr/TRAINING.gvx); the exercise is mission 1 cut down as the Wii does it
// (games/ghostsquad/training.cpp has the rules). Nothing of either game is in this source.
#pragma once
#include <cstdint>
#include <filesystem>

namespace gsq {
struct Cpu;
}

namespace gsq::training {

// Training mode is on (and the Wii files are there).
bool on();
// Once per vblank (hooks.cpp per_vblank): the menus, their input, the exercise's rules.
void per_vblank(unsigned long vblank);
// The exercise is being played (the crosshair stays hidden; the menus are closed).
bool playing();
// An exercise is under way (starting, played or being left).
bool active();
// The exercise's hooks (config/hooks.txt: 0xd07e0, 0x99ad0, 0x999d0, 0x6c680, 0x9c280, 0xb84f0); true = the function was answered here.
bool guest_hook(Cpu& c, uint32_t entry);

// Player p's gun not shown (option show_gun): the Shooting Match shows the turn's player's alone.
bool gun_hidden(int p);

// The folder with Training mode's changed game files (kernel/io.cpp reads \media\ files from there when it has them):
// spr_anime_game.xts with the result's "Event Clear Bonus" label made "Level Bonus" (from that label's own letters,
// as the Wii's Combat Exercise result shows a LEVEL row). Written at the first call; empty when Training mode is off.
std::filesystem::path overlay_dir();
// While our screen covers the running game (the way into the exercise): the game's streamed voice files (\media\voice,
// the announcer's "Mission 1") are read as silence -- the Wii says nothing there. kernel/io.cpp asks.
bool voices_silenced();

}  // namespace gsq::training
