#pragma once

// P4PpaFast: the ESP32-P4's PPA blender, driven directly. C, for the chip's
// own register headers; P4PpaBlend.cpp is what the engine calls.
//
// ESP-IDF's PPA driver takes 85 microseconds a blend before a pixel moves:
// each one is queued, given 2D-DMA channels, started from a callback, and
// ended by an interrupt that wakes the caller. A strip of a faded picture is
// a thousand pixels or two, which the CPU blends in that time. Here the
// channels are taken once and kept (as one 2D-DMA transaction that is never
// ended), and a blend is three descriptors, a dozen registers and a wait on
// the channel's own status: 17 microseconds before a pixel moves, and 16
// nanoseconds a pixel after.
//
// While this holds them, two of the chip's three 2D-DMA output channels and
// one of its two input channels are not there for anything else (ESP-IDF's
// own PPA blends, a JPEG codec and a DSI panel's 2D-DMA copies would wait).

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
    // the picture is ARGB8888; RGB565 otherwise
    bool sourceAlpha;
    // its first pixel
    const void* source;
    // its width in pixels, which is its stride
    uint32_t sourceWidth;
    uint32_t sourceHeight;
    // the part blended starts here in it
    uint32_t sourceX, sourceY;
    // RGB565, on a cache line
    void* target;
    uint32_t targetWidth, targetHeight;
    // where the part goes in it
    uint32_t x, y;
    // the part
    uint32_t width, height;
    // 1..255, over each pixel's own
    uint32_t alpha;
    // the picture is out of the cache already (DekiPpaFastSync)
    bool sourceInMemory;
} DekiPpaBlend;

/// Takes the blender and its channels. False when they cannot be had; it is
/// said once in the log.
bool DekiPpaFastStart(void);

/// Writes a whole picture out of the cache to memory, where the blender
/// reads it: once for a picture that does not change after.
void DekiPpaFastSync(const void* pixels, uint32_t bytes);

/// One blend, waited for. False when the blender did not finish it: nothing
/// is blended by it again.
bool DekiPpaFastBlend(const DekiPpaBlend* blend);

#ifdef __cplusplus
}
#endif
