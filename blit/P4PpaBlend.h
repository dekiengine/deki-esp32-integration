#pragma once

#include "deki-rendering/QuadBlit.h"

// P4PpaBlend: faded pictures blended by the ESP32-P4's pixel-processing
// accelerator (PPA), registered as QuadBlit's rectangle blend
// (QuadBlit::RegisterRectBlend).
//
// Measured on a P4 (chip v1.3, PSRAM at 200 MHz): the PPA blends an RGB565
// picture over an RGB565 target at 16 ns a pixel into internal RAM and 22
// into PSRAM, where the CPU's loop takes 80 to 100. It is driven directly
// (P4PpaFast.h), not through ESP-IDF's driver, whose 85 microseconds a blend
// is more than a strip of most pictures takes on the CPU.
//
// Onto an RGB888 target it takes 24 to 30 ns a pixel, where both cores
// together take 57 to 72. It also converts large RGB565 pictures there: a
// 1280x720 one in 21 ms, where both cores take 34.

namespace DekiEsp32::Blit
{

/// QuadBlit's rectangle blend. False (the CPU draws it) for a target or a
/// picture the PPA cannot reach: a target not on a cache line, a picture in
/// flash.
bool PpaBlendRect(const QuadBlit::RectBlend& blend);

/// Rectangles smaller than this stay on the CPU.
constexpr int32_t kPpaBlendMinPixels = 256;

/// What the copies it reads may hold (QuadBlit::RegisterRectBlend), on a
/// board with PSRAM to spare: a picture drawn in a colour, or with an alpha
/// of its own, is blended from a copy.
constexpr size_t kPpaBlendCopyBytes = 6u * 1024u * 1024u;

/// Whether this chip has the blender.
bool HasPpaBlend();

}
