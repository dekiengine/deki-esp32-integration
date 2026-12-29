#pragma once

#include <cstddef>
#include <cstdint>

// Copies of 24-bit pixels with the first and the last byte of each swapped
// (red first to blue first, or back), by the ESP32-P4's 2D-DMA: a 24-bit DSI
// panel's strips into its frame buffers. Only the P4 has it.
//
// Two of them at once take turns, so other copies are better left to the
// AXI-DMA (P4DmaCopy.h), which runs beside this one.

namespace DekiEsp32::Blit
{

/// One such copy at a time, of a rectangle out of one picture into another.
///
/// ESP-IDF's esp_async_color_convert does the same, but writes back and drops
/// the CPU's cache over the whole of the destination's rows each time. For a
/// frame sent in strips that is all of the frame buffer in every frame, which
/// the CPU never touches; here the caller says whether the cache can hold any
/// of the destination.
class SwapEngine
{
public:
    explicit SwapEngine(const char* name) : m_Name(name) {}
    ~SwapEngine();
    SwapEngine(const SwapEngine&) = delete;
    SwapEngine& operator=(const SwapEngine&) = delete;

    struct Copy
    {
        // The first row's first pixel in the pictures, `x` pixels in.
        const uint8_t* src = nullptr;
        int32_t srcStride = 0;
        int32_t srcX = 0;
        uint8_t* dst = nullptr;
        int32_t dstStride = 0;
        int32_t dstX = 0;
        int32_t pixels = 0;
        int32_t rows = 0;
        /// The CPU has read or written the destination's rows since the
        /// cache over them was last dropped.
        bool dstCached = true;
        /// The CPU may have written the source's.
        bool srcCached = true;
    };

    /// Starts one, once the one before it has ended, and returns with it
    /// running. False, having started nothing, when it cannot: from then on
    /// it never can.
    bool Start(const Copy& copy);

    /// Waits for the copy running, if there is one. False when it did not
    /// end, which is said in the log.
    bool Wait();

private:
    bool Open();

    const char* m_Name;
    struct State;
    State* m_State = nullptr;
    bool m_Running = false;
    bool m_Failed = false;
};

}  // namespace DekiEsp32::Blit
