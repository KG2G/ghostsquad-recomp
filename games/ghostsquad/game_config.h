// Ghost Squad: hardware-facing constants the shared core needs (gun calibration, ...).
#pragma once

namespace gsq::game_config {

// GUN ADJUSTMENT factory DEFAULT per player (test menu), in the game's centred gun units:
// x at the LEFT / CENTER / RIGHT dots (pixels 15.5 / 319.5 / 623.5), y at TOP / CENTER / BOTTOM
// (pixels 15.5 / 239.5 / 463.5). io/jvs.cpp inverts them so the game's aim lands under the pointer.
struct GunDefault { float x[3], y[3]; };
constexpr GunDefault kGunDefault[2] = {
    {{-318.f, -63.f, 207.f}, {235.f, 30.f, -185.f}},  // player 1
    {{-300.f, -25.f, 242.f}, {229.f, 29.f, -174.f}},  // player 2
};

}  // namespace gsq::game_config
