#pragma once

#include <cstdint>

// The ESP32-P4's own loops for making a picture from some of
// its pixels (deki-rendering's Upscale.h). On every other chip the file that has them is
// empty and nothing refers to them.

namespace DekiEsp32::Blit
{

/// UpscaleLoops::row, sixteen pixels at a time.
void P4UpscaleRow(const uint32_t* above, const uint32_t* here, const uint32_t* below, bool oddRow, uint32_t* to,
                  int width);

/// UpscaleLoops::quarter, sixteen pixels at a time.
void P4UpscaleQuarter(const uint32_t* near, const uint32_t* far, uint32_t* to, int width);

/// UpscaleLoops::pack, sixteen pixels at a time.
void P4UpscalePack(const uint32_t* from, uint8_t* to, int width);

/// UpscaleLoops::fill, four words at a time.
void P4UpscaleFill(uint32_t* to, uint32_t value, int count);

/// UpscaleLoops::repeat.
void P4UpscaleRepeat(uint8_t* to, const uint8_t bytes[48], int times);

}  // namespace DekiEsp32::Blit
