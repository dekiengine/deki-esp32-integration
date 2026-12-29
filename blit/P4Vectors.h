#pragma once

#include <cstdint>

#include <soc/soc.h>

// For the loops in the ESP32-P4's vector instructions ("esp.*", 128 bits).

namespace DekiEsp32::Blit
{

/// Whether the vector instructions reach the memory at `at`. Those of 128
/// bits work through the cache only: in the memory beside the cores (the
/// "TCM", which the heap hands out as internal memory too) and at the
/// addresses past the cache they read zeros and write nothing, or fault.
inline bool VectorsReach(const void* at)
{
    const uintptr_t a = reinterpret_cast<uintptr_t>(at);
    return (a >= SOC_DRAM_LOW && a < SOC_DRAM_HIGH) || (a >= SOC_EXTRAM_LOW && a < SOC_EXTRAM_HIGH) ||
           (a >= SOC_IROM_LOW && a < SOC_IROM_HIGH);
}

}  // namespace DekiEsp32::Blit
