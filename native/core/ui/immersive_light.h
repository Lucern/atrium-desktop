// The immersive lyrics' ground: a dark veil over the bottom of the display, and along its very edge a lamp
// in the album's colours that moves with the music (the light under the Xiaomi YU7's Skyline display).
#pragma once

#include "shell/music_pulse.h"
#include "ui/surface.h"

#include <array>

namespace atrium {

// `strength` 0..1: how far it has come in.
void PaintImmersiveLight(Canvas& c, D2D1_SIZE_F size, const std::array<D2D1_COLOR_F, 3>& colors, const MusicPulse::Levels& music, double nowMs, float strength);

} // namespace atrium
