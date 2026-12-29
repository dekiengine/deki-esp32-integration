#pragma once

#include <cstdint>

#if defined(ESP32)
#include <sdkconfig.h>
#endif
#if defined(CONFIG_IDF_TARGET_ESP32P4)
#include <esp_memory_utils.h>
#include <soc/soc.h>
#endif

// The ESP32-P4's memory has a second address, past the CPU's cache. What the
// CPU writes there is in memory for a DMA at once, with nothing to write back
// or drop first: for lists written once and read by a DMA. Reading there is
// slow, and the vector instructions do not work on it at all.
//
// On the other chips there is one address, and these return it.

namespace DekiEsp32::Blit
{

/// `at`, past the cache. The cache must hold none of it: written back and
/// dropped once, before the first use of this address.
template <typename T>
T* PastCache(T* at)
{
#if defined(CONFIG_IDF_TARGET_ESP32P4)
    if (esp_ptr_external_ram(at))
    {
        return reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(at) + SOC_NON_CACHEABLE_OFFSET_PSRAM);
    }
    if (esp_ptr_internal(at))
    {
        return reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(at) + SOC_NON_CACHEABLE_OFFSET_SRAM);
    }
#endif
    return at;
}

/// The address a DMA knows `at` by, which may be one past the cache.
template <typename T>
T* ForDma(T* at)
{
#if defined(CONFIG_IDF_TARGET_ESP32P4)
    T* const psram = reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(at) - SOC_NON_CACHEABLE_OFFSET_PSRAM);
    if (esp_ptr_external_ram(psram))
    {
        return psram;
    }
    T* const internal = reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(at) - SOC_NON_CACHEABLE_OFFSET_SRAM);
    if (esp_ptr_internal(internal))
    {
        return internal;
    }
#endif
    return at;
}

}  // namespace DekiEsp32::Blit
