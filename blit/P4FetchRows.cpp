// Pictures' rows brought into internal RAM ahead of the CPU. See P4FetchRows.h.

#include "P4FetchRows.h"

#if defined(ESP32)
#include <sdkconfig.h>
#endif

#if defined(ESP32) && defined(CONFIG_IDF_TARGET_ESP32P4)

#include "P4DmaCopy.h"

#include <deki/LogSystem.h>

#include <esp_heap_caps.h>
#include <esp_memory_utils.h>

#include <algorithm>
#include <climits>
#include <vector>

namespace DekiEsp32::Blit
{

namespace
{
// An internal line of the cache, which a row starts and ends on.
constexpr size_t kLine = 64;
// Internal RAM left for everything else once the two buffers are there.
constexpr size_t kKeepFree = 24 * 1024;

DmaEngine s_Engine("rows ahead");

// The rows being drawn from, and those on their way, in turns.
struct Buffer
{
    uint8_t* bytes = nullptr;
    size_t room = 0;
};
Buffer s_Buffers[2];
int s_Next = 0;
// This many bytes found no room: not asked for again.
size_t s_Refused = SIZE_MAX;
std::vector<DmaEngine::Piece> s_Pieces;

// Room for `bytes` in the buffer whose turn it is, which nothing reads now.
uint8_t* RoomFor(size_t bytes)
{
    Buffer& b = s_Buffers[s_Next];
    if (bytes <= b.room)
    {
        return b.bytes;
    }
    if (bytes >= s_Refused)
    {
        return nullptr;
    }
    constexpr uint32_t kCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    // The old one first: there may be no room for both.
    heap_caps_free(b.bytes);
    b = Buffer{};
    // The other one will want as much.
    const size_t other = s_Buffers[s_Next ^ 1].room;
    const size_t more = bytes > other ? bytes - other : 0;
    // deki-alloc-ok: asks the size, allocates nothing
    if (heap_caps_get_free_size(kCaps) >= bytes + more + kKeepFree)
    {
        // deki-alloc-ok: the DMA's alignment, which Deki::Memory has no call for
        b.bytes = static_cast<uint8_t*>(heap_caps_aligned_alloc(kLine, bytes, kCaps));
    }
    if (!b.bytes)
    {
        s_Refused = bytes;
        DEKI_LOG_INFO("FetchRows: no internal RAM for two times %u bytes of a picture's rows; read from PSRAM",
                      static_cast<unsigned>(bytes));
        return nullptr;
    }
    b.room = bytes;
    return b.bytes;
}
}  // namespace

bool HasFetchRows()
{
    return true;
}

bool FetchRows(const uint8_t* src, int32_t srcStrideBytes, int32_t rowBytes, int32_t rows, QuadBlit::FetchedRows& out)
{
    if (rows <= 0 || rowBytes <= 0 || srcStrideBytes <= 0 || !esp_ptr_external_ram(src))
    {
        return false;
    }
    // Each row from the start of a line to the end of one, so that the DMA
    // moves whole bursts: what it reads beside the row is on the row's lines.
    const size_t before = reinterpret_cast<uintptr_t>(src) % kLine;
    const bool sameInEvery = static_cast<size_t>(srcStrideBytes) % kLine == 0;
    const size_t lead = sameInEvery ? before : 0;
    const size_t stride = (lead + static_cast<size_t>(rowBytes) + kLine - 1) & ~(kLine - 1);
    const size_t bytes = sameInEvery ? stride : static_cast<size_t>(rowBytes);
    uint8_t* const to = RoomFor(stride * static_cast<size_t>(rows));
    if (!to)
    {
        return false;
    }
    s_Pieces.resize(static_cast<size_t>(rows));
    for (int32_t y = 0; y < rows; ++y)
    {
        s_Pieces[static_cast<size_t>(y)] = { src - lead + static_cast<size_t>(y) * static_cast<size_t>(srcStrideBytes),
                                             to + static_cast<size_t>(y) * stride, static_cast<uint32_t>(bytes) };
    }
    if (s_Engine.CopyPieces(s_Pieces.data(), rows) != QuadBlit::RectCopyResult::Running)
    {
        return false;
    }
    s_Next ^= 1;
    out.pixels = to + lead;
    out.strideBytes = static_cast<int32_t>(stride);
    return true;
}

void FetchWait()
{
    s_Engine.Wait(INT32_MAX);
}

}  // namespace DekiEsp32::Blit

#else

namespace DekiEsp32::Blit
{

bool HasFetchRows()
{
    return false;
}

bool FetchRows(const uint8_t*, int32_t, int32_t, int32_t, QuadBlit::FetchedRows&)
{
    return false;
}

void FetchWait() {}

}  // namespace DekiEsp32::Blit

#endif
