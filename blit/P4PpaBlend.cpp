// Faded pictures by the ESP32-P4's PPA. See P4PpaBlend.h.

#include "P4PpaBlend.h"

#if defined(ESP32)
// CONFIG_IDF_TARGET_*
#include <sdkconfig.h>
#endif

#if defined(ESP32) && defined(CONFIG_IDF_TARGET_ESP32P4)

#include "P4PpaFast.h"

#include <esp_memory_utils.h>

namespace DekiEsp32::Blit
{

bool HasPpaBlend()
{
    return true;
}

bool PpaBlendRect(const QuadBlit::RectBlend& b)
{
    // The picture: in memory the PPA's DMA reads (not flash), its rows and the
    // target's a whole number of 32-bit words apart.
    const int32_t sourceBytes = b.sourceBytes;
    const int32_t targetBytes = b.targetRgb888 ? 3 : 2;
    if (b.sourceStrideBytes <= 0 || (b.sourceStrideBytes & 3) != 0 || b.sourceStrideBytes % sourceBytes != 0 ||
        ((b.targetWidth * targetBytes) & 3) != 0 ||
        !(esp_ptr_external_ram(b.source) || esp_ptr_internal(b.source)))
    {
        return false;
    }
    // The target: in such memory too, and on a line of its cache (128 bytes
    // covers both of the chip's), so the lines the blender writes can be
    // dropped from the cache without anything else's being on them.
    if (!(esp_ptr_external_ram(b.target) || esp_ptr_internal(b.target)) ||
        (reinterpret_cast<uintptr_t>(b.target) & 63u) != 0 ||
        (esp_ptr_external_ram(b.target) && (reinterpret_cast<uintptr_t>(b.target) & 127u) != 0))
    {
        return false;
    }
    // The 2D-DMA's fields are 14 bits.
    if (b.targetWidth > 16383 || b.targetHeight > 16383 || b.sourceStrideBytes / sourceBytes > 16383 ||
        b.sourceHeight > 16383)
    {
        return false;
    }
    if (!DekiPpaFastStart())
    {
        return false;
    }
    // A copy QuadBlit made is written out of the cache once, whole; any
    // other picture, the rows blended each time.
    bool inMemory = false;
    if (b.sourceSerial != 0)
    {
        static uint32_t s_Synced[64] = {};
        static uint32_t s_Next = 0;
        for (const uint32_t serial : s_Synced)
        {
            inMemory = inMemory || serial == b.sourceSerial;
        }
        if (!inMemory)
        {
            DekiPpaFastSync(b.source, static_cast<uint32_t>(b.sourceStrideBytes) * static_cast<uint32_t>(b.sourceHeight));
            s_Synced[s_Next++ % 64u] = b.sourceSerial;
            inMemory = true;
        }
    }
    DekiPpaBlend blend = {};
    blend.sourceInMemory = inMemory;
    blend.sourceAlpha = b.sourceAlpha;
    blend.rgb888 = b.targetRgb888;
    blend.sourceBytes = static_cast<uint32_t>(sourceBytes);
    blend.source = b.source;
    blend.sourceWidth = static_cast<uint32_t>(b.sourceStrideBytes / sourceBytes);
    blend.sourceHeight = static_cast<uint32_t>(b.sourceHeight);
    blend.sourceX = static_cast<uint32_t>(b.sourceX);
    blend.sourceY = static_cast<uint32_t>(b.sourceY);
    blend.target = b.target;
    blend.targetWidth = static_cast<uint32_t>(b.targetWidth);
    blend.targetHeight = static_cast<uint32_t>(b.targetHeight);
    blend.x = static_cast<uint32_t>(b.x);
    blend.y = static_cast<uint32_t>(b.y);
    blend.width = static_cast<uint32_t>(b.width);
    blend.height = static_cast<uint32_t>(b.height);
    blend.alpha = b.alpha;
    return DekiPpaFastBlend(&blend);
}

}

// not an ESP32-P4
#else

namespace DekiEsp32::Blit
{

bool HasPpaBlend()
{
    return false;
}

bool PpaBlendRect(const QuadBlit::RectBlend&)
{
    return false;
}

}

#endif
