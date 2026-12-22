// Training mode (setting game_mode = training): the Wii version's Training menu and its Combat Exercise, on the arcade
// game. The menus are our own screens over the game (game_overlay), drawn with the Wii's own pictures from the
// player's Wii import (spr/TRAINING_MODE.gvx, spr/TRAINING.gvx); the exercise is mission 1 cut down as the Wii does it
// (games/ghostsquad/training.cpp has the rules). Nothing of either game is in this source.
#pragma once
#include <cstdint>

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
// The exercise's hooks (config/hooks.txt: 0xd07e0, 0x99ad0, 0x999d0, 0x6c680, 0x9c280); true = the function was answered here.
bool guest_hook(Cpu& c, uint32_t entry);

}  // namespace gsq::training
