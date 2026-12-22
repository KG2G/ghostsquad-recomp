// A screen of the game module's own drawn over the game picture (games/ghostsquad/training.cpp: the Wii Training
// menus): triangles in the game's 640x480 screen coordinates, mapped onto the 4:3 part of the picture by the renderer
// (OpenGL and Vulkan alike), under the pause menu.
#pragma once
#include <memory>

#include "gpu/device.h"

namespace gsq::game_overlay {

// Any thread. nullptr: nothing shown.
void set(std::shared_ptr<const gpu::dev::UiDraw> d);
std::shared_ptr<const gpu::dev::UiDraw> get();
// Drawn INTO the game's picture instead (same 640x480 coordinates; may reach past 0..640 over the widescreen sides):
// once the game's world is drawn, before its own view of the player (the held gun, which then covers it) -- the
// moment the game copies its world picture for its screen effects. nullptr: nothing. (The Training range's board.)
void set_scene(std::shared_ptr<const gpu::dev::UiDraw> d);
std::shared_ptr<const gpu::dev::UiDraw> scene();
// The game module asks for the game to stand still behind its screen (any thread); the window loop applies it
// (pause::game_hold) and, while it holds, calls the tick function once per pass (the window thread; the game's
// threads are parked) -- the screen's own input and drawing go on.
void request_hold(bool on);
bool hold_requested();
void set_tick(void (*fn)());
void tick();
// The overlay (if any) mapped into the window: the game's 4:3 screen at (x, y), size (w, h) window pixels, with `top`
// (the pause menu, already in window pixels; may be null) drawn after it. nullptr when neither is shown.
std::shared_ptr<const gpu::dev::UiDraw> combined(float x, float y, float w, float h, std::shared_ptr<const gpu::dev::UiDraw> top);

// The 4:3 screen's height in window pixels at the latest combined() (0 before the first): for drawing things a set
// number of window pixels big (the crosshairs).
float screen_height();
// The widescreen side beside the 4:3 picture, in the screens' 640x480 units (0 when none).
float screen_side();

}  // namespace gsq::game_overlay
