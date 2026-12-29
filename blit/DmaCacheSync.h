#pragma once

#include <cstddef>
#include <cstdint>

// What a copy by DMA asks of the CPU's cache, apart from the chip, so it is
// tested off it (tests/DmaCacheSyncTests.cpp).
//
// The CPU reads and writes memory through its cache, a line at a time; a DMA
// reads and writes the memory itself. So before a DMA copies, what the CPU
// wrote to the source must be in memory; and the lines a destination is on
// must leave the cache, or the CPU would go on reading what they held. A
// line is dropped whole, and a copy rarely ends on a line's edge: the line
// it starts or ends in also holds pixels the CPU drew beside it, which are
// lost with the line unless it was written back first.

namespace DekiEsp32::Blit
{

/// The whole cache lines that hold any byte of [begin, end): [first, past),
/// for lines of `line` bytes (a power of two).
struct CacheLines
{
    uintptr_t first = 0;
    uintptr_t past = 0;
};

inline CacheLines WholeCacheLines(uintptr_t begin, uintptr_t end, size_t line)
{
    const uintptr_t mask = ~(static_cast<uintptr_t>(line) - 1);
    return CacheLines{ begin & mask, (end + line - 1) & mask };
}

/// Before a DMA copies `count` pieces (each with `src`, `dst` and `bytes`):
/// the sources' lines written back to memory, and the destinations' lines
/// written back (unless the copy replaces all of them) and then dropped, whole
/// lines both. Neighbours less than
/// `together` bytes apart go in one call, with what lies between them: a
/// call costs more than the lines.
///
/// `Cache` gives LineSize(address) (0: memory the cache does not hold),
/// WriteBack(first, bytes) and Drop(first, bytes).
template <typename Piece, typename Cache>
void SyncCacheForPieces(const Piece* pieces, int32_t count, Cache& cache, uintptr_t together = 4096)
{
    auto sync = [&](bool destination)
    {
        uintptr_t begin = 0, end = 0;
        bool gapless = true;
        auto flush = [&]()
        {
            if (end <= begin)
            {
                return;
            }
            const size_t line = cache.LineSize(begin);
            if (line > 0)
            {
                const CacheLines lines = WholeCacheLines(begin, end, line);
                // Nothing of the CPU's to keep where the copy replaces every
                // byte of the lines.
                if (!destination || !gapless || lines.first != begin || lines.past != end)
                {
                    cache.WriteBack(lines.first, lines.past - lines.first);
                }
                if (destination)
                {
                    cache.Drop(lines.first, lines.past - lines.first);
                }
            }
            begin = end = 0;
            gapless = true;
        };
        for (int32_t i = 0; i < count; ++i)
        {
            const uintptr_t at = reinterpret_cast<uintptr_t>(destination ? pieces[i].dst : pieces[i].src);
            if (end > begin && (at < begin || at > end + together))
            {
                flush();
            }
            gapless = gapless && (end <= begin || at <= end);
            if (end <= begin)
            {
                begin = at;
                end = at + pieces[i].bytes;
            }
            else if (at + pieces[i].bytes > end)
            {
                end = at + pieces[i].bytes;
            }
        }
        flush();
    };
    sync(false);
    sync(true);
}

}
