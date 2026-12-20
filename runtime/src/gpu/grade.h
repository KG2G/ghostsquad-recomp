// Picture adjustments on the finished picture (settings Brightness, Contrast, Gamma: GSQUAD_BRIGHTNESS,
// GSQUAD_CONTRAST, GSQUAD_GAMMA), run through the device layer like SMAA, so both renderers have them. Per colour
// channel: gamma first (above 1 lifts the mid-tones while black stays black and white stays white), then contrast
// about mid-grey, then brightness added.
#pragma once
#include <cstdint>

#include "gpu/device.h"

namespace gsq::gpu::grade {

// Brightness (-1..1, 0: unchanged), contrast (1: unchanged), gamma (1: unchanged). Any thread; from the next frame.
void set(float brightness, float contrast, float gamma);
// The game's gamma ramp (the video DAC palette: entry 0-255, channel 0-2 red/green/blue), applied before the above.
void set_ramp_entry(int index, int channel, uint8_t value);
bool enabled();  // anything other than unchanged
// Adjusts `src` (w x h, BGRA8) into `dst`. false: nothing written (its shader is still being built in the
// background) -- the caller copies instead.
bool apply(dev::Device& d, dev::Tex src, dev::Tex dst, int w, int h);

}  // namespace gsq::gpu::grade
