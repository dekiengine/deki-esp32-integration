#pragma once

#include <cstddef>
#include <cstdint>

#include "deki-rendering/QuadBlit.h"

// A picture's rows brought out of PSRAM into internal RAM by DMA while the
// strip before is drawn (QuadBlit::RegisterFetchRows). Only the ESP32-P4 has
// it: its CPU waits for every cache line it reads from PSRAM, about 2 us for
// 100 pixels of one byte against 1.4 out of internal RAM.

namespace DekiEsp32::Blit
{

/// Fewer bytes than this in a strip are read where they are.
constexpr int32_t kFetchMinBytes = 4096;

bool FetchRows(const uint8_t* src, int32_t srcStrideBytes, int32_t rowBytes, int32_t rows, QuadBlit::FetchedRows& out);
void FetchWait();

/// True when this build has it.
bool HasFetchRows();

}  // namespace DekiEsp32::Blit
