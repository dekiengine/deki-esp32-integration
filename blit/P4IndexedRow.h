#pragma once

#include <cstdint>

// A row of palette indexes as 24-bit pixels in the ESP32-P4's vector
// instructions, for QuadBlit::RegisterIndexedRow.

namespace DekiEsp32::Blit
{

/// True when this build has it: the ESP32-P4.
bool HasIndexedRow();

/// Draws the first pixels of a row of `count`, sixteen at a time, and returns
/// how many. `to` is on 16 bytes; the indexes may start anywhere.
int32_t P4IndexedRow(const uint8_t* indexes, const uint32_t* palette, uint8_t* to, int32_t count);

}  // namespace DekiEsp32::Blit
