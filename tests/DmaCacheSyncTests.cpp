// What a DMA copy asks of the CPU's cache (blit/DmaCacheSync.h), on a model
// of one: memory, and lines of it the CPU reads and writes through. The CPU
// draws all over a frame, a DMA copies pieces into it that start and end
// anywhere in a line, and the CPU must then read the pieces as copied and
// every pixel it drew beside them: none lost with a line dropped, none stale.

#include <gtest/gtest.h>

#include "blit/DmaCacheSync.h"

#include <cstdint>
#include <cstring>
#include <vector>

using namespace DekiEsp32::Blit;

namespace
{

constexpr size_t kLine = 128;
constexpr size_t kBytes = 64 * kLine;

// Memory behind a cache of `kLine`-byte lines, as the chip's: a line comes
// into the cache when the CPU touches it, a written line is "dirty" until it
// is written back, and a line dropped is read from memory again next time.
// Dropping wants whole lines, as the chip's does; a dirty line dropped loses
// what the CPU wrote. Writing back is taken at its word: only lines that lie
// whole in what was asked for, so nothing here leans on a cache rounding a
// range out by itself.
class ModelCache
{
public:
    ModelCache()
        : m_Store(kBytes + kLine)
    {
        // on a line's edge, whatever the vector's own address is
        const uintptr_t at = reinterpret_cast<uintptr_t>(m_Store.data());
        m_Base = reinterpret_cast<uint8_t*>((at + kLine - 1) & ~(static_cast<uintptr_t>(kLine) - 1));
        std::memset(m_Base, 0, kBytes);
        m_Cached.assign(kBytes, 0);
        m_Valid.assign(kBytes / kLine, false);
        m_Dirty.assign(kBytes / kLine, false);
    }

    uint8_t* At(size_t offset) { return m_Base + offset; }

    void CpuWrite(size_t offset, uint8_t value)
    {
        Load(offset / kLine);
        m_Cached[offset] = value;
        m_Dirty[offset / kLine] = true;
    }
    uint8_t CpuRead(size_t offset)
    {
        Load(offset / kLine);
        return m_Cached[offset];
    }
    // straight to memory and from it, past the cache
    void DmaCopy(const uint8_t* src, uint8_t* dst, size_t bytes) { std::memmove(dst, src, bytes); }

    // DmaCacheSync.h's Cache
    size_t LineSize(uintptr_t) const { return kLine; }
    void WriteBack(uintptr_t first, size_t bytes)
    {
        ++writeBacks;
        const uintptr_t mask = ~(static_cast<uintptr_t>(kLine) - 1);
        for (uintptr_t a = (first + kLine - 1) & mask; a + kLine <= first + bytes; a += kLine)
        {
            const size_t line = (a - reinterpret_cast<uintptr_t>(m_Base)) / kLine;
            if (line < m_Dirty.size() && m_Dirty[line])
            {
                std::memcpy(m_Base + line * kLine, &m_Cached[line * kLine], kLine);
                m_Dirty[line] = false;
            }
        }
    }
    void Drop(uintptr_t first, size_t bytes)
    {
        ++drops;
        if (first % kLine != 0 || bytes % kLine != 0)
        {
            // refused, as the chip refuses it: nothing is dropped
            ++refused;
            return;
        }
        for (uintptr_t a = first; a < first + bytes; a += kLine)
        {
            const size_t line = (a - reinterpret_cast<uintptr_t>(m_Base)) / kLine;
            if (line < m_Valid.size())
            {
                lostWrites += m_Dirty[line] ? 1 : 0;
                m_Valid[line] = false;
                m_Dirty[line] = false;
            }
        }
    }

    int writeBacks = 0;
    int drops = 0;
    int refused = 0;
    int lostWrites = 0;

private:
    void Load(size_t line)
    {
        if (!m_Valid[line])
        {
            std::memcpy(&m_Cached[line * kLine], m_Base + line * kLine, kLine);
            m_Valid[line] = true;
            m_Dirty[line] = false;
        }
    }

    std::vector<uint8_t> m_Store;
    uint8_t* m_Base = nullptr;
    std::vector<uint8_t> m_Cached;
    std::vector<bool> m_Valid;
    std::vector<bool> m_Dirty;
};

struct Piece
{
    const uint8_t* src;
    uint8_t* dst;
    uint32_t bytes;
};

}

TEST(DmaCacheSync, WholeLinesHoldEveryByteAndNoLineMore)
{
    for (size_t line : { size_t{ 32 }, size_t{ 64 }, size_t{ 128 } })
    {
        for (uintptr_t begin = 1000; begin < 1000 + 2 * line; ++begin)
        {
            for (uintptr_t bytes = 1; bytes < 3 * line; bytes += 7)
            {
                const CacheLines lines = WholeCacheLines(begin, begin + bytes, line);
                EXPECT_EQ(lines.first % line, 0u);
                EXPECT_EQ(lines.past % line, 0u);
                EXPECT_LE(lines.first, begin);
                EXPECT_GE(lines.past, begin + bytes);
                EXPECT_LT(begin - lines.first, line);
                EXPECT_LT(lines.past - (begin + bytes), line);
            }
        }
    }
}

// The case a panel showed as a round button with a piece cut off: the CPU
// drew a strip's worth of pixels, and a copy into the middle of the row
// dropped the lines its two ends lay in, with the pixels drawn beside it.
TEST(DmaCacheSync, PixelsDrawnBesideACopyOnItsLinesAreKept)
{
    ModelCache cache;
    for (size_t i = 0; i < kBytes; ++i)
    {
        cache.CpuWrite(i, static_cast<uint8_t>(1 + i % 199));
    }
    // From the frame's first lines into the middle of a later one: it starts
    // 40 bytes into a line and ends 70 bytes into another.
    const size_t from = 3 * kLine + 10, to = 20 * kLine + 40, bytes = 2 * kLine + 30;
    const Piece piece{ cache.At(from), cache.At(to), static_cast<uint32_t>(bytes) };
    SyncCacheForPieces(&piece, 1, cache);
    cache.DmaCopy(piece.src, piece.dst, piece.bytes);

    EXPECT_EQ(cache.refused, 0) << "lines are dropped whole";
    EXPECT_EQ(cache.lostWrites, 0) << "a line is written back before it is dropped";
    for (size_t i = 0; i < kBytes; ++i)
    {
        const size_t source = (i >= to && i < to + bytes) ? from + (i - to) : i;
        ASSERT_EQ(cache.CpuRead(i), static_cast<uint8_t>(1 + source % 199)) << "byte " << i;
    }
}

// Frames of anything: the CPU draws here and there, a batch of pieces is
// copied (rows of a block, near each other or far apart, sources the CPU
// just drew), and the CPU reads the whole frame back.
TEST(DmaCacheSync, FramesOfRandomPiecesAreReadBackRight)
{
    uint32_t seed = 4711u;
    auto rnd = [&](size_t n)
    {
        seed = seed * 1103515245u + 12345u;
        return static_cast<size_t>((seed >> 8) % static_cast<uint32_t>(n));
    };
    for (int round = 0; round < 200; ++round)
    {
        ModelCache cache;
        std::vector<uint8_t> want(kBytes, 0);
        for (int frame = 0; frame < 6; ++frame)
        {
            // The CPU draws runs of pixels.
            for (int run = 0; run < 12; ++run)
            {
                const size_t at = rnd(kBytes - 300), n = 1 + rnd(300);
                const uint8_t v = static_cast<uint8_t>(1 + rnd(250));
                for (size_t i = at; i < at + n; ++i)
                {
                    cache.CpuWrite(i, v);
                    want[i] = v;
                }
            }
            // Pieces into the lower half from the upper, as rows of a block:
            // destinations in rising order, apart, each anywhere in its lines.
            std::vector<Piece> pieces;
            std::vector<uint8_t> was = want;
            size_t dst = kBytes / 2 + rnd(200);
            const size_t rows = 1 + rnd(10);
            const size_t pitch = 150 + rnd(900);
            for (size_t r = 0; r < rows; ++r)
            {
                const size_t n = 1 + rnd(pitch - 1);
                if (dst + n > kBytes)
                {
                    break;
                }
                const size_t src = rnd(kBytes / 2 - n);
                pieces.push_back(Piece{ cache.At(src), cache.At(dst), static_cast<uint32_t>(n) });
                std::memcpy(&want[dst], &was[src], n);
                dst += pitch;
            }
            if (pieces.empty())
            {
                continue;
            }
            SyncCacheForPieces(pieces.data(), static_cast<int32_t>(pieces.size()), cache);
            for (const Piece& p : pieces)
            {
                cache.DmaCopy(p.src, p.dst, p.bytes);
            }
            ASSERT_EQ(cache.refused, 0) << "round " << round << ", frame " << frame;
            ASSERT_EQ(cache.lostWrites, 0) << "round " << round << ", frame " << frame;
            for (size_t i = 0; i < kBytes; ++i)
            {
                ASSERT_EQ(cache.CpuRead(i), want[i]) << "round " << round << ", frame " << frame << ", byte " << i;
            }
        }
    }
}

// Rows of a block lie a row apart: they go in one call with what lies
// between them, and pieces far apart each in their own.
TEST(DmaCacheSync, NeighboursGoInOneCallAndFarOnesApart)
{
    ModelCache cache;
    std::vector<Piece> rows;
    for (size_t r = 0; r < 8; ++r)
    {
        rows.push_back(Piece{ cache.At(r * 40), cache.At(kBytes / 2 + r * 300 + 17), 100 });
    }
    SyncCacheForPieces(rows.data(), static_cast<int32_t>(rows.size()), cache);
    // the sources once, the destinations once
    EXPECT_EQ(cache.writeBacks, 2);
    EXPECT_EQ(cache.drops, 1);

    ModelCache apart;
    const Piece far[2] = { { apart.At(0), apart.At(kBytes / 2), 50 }, { apart.At(100), apart.At(kBytes - 200), 50 } };
    SyncCacheForPieces(far, 2, apart, 1024);
    EXPECT_EQ(apart.drops, 2);
}

// A copy that replaces every byte of its lines leaves nothing of the CPU's to
// write back there; a gap between two rows does.
TEST(DmaCacheSync, LinesReplacedWholeAreDroppedAndNotWrittenBack)
{
    ModelCache cache;
    const size_t to = kBytes / 2;
    cache.CpuWrite(to + 5, 77);
    const Piece whole[2] = { { cache.At(0), cache.At(to), kLine }, { cache.At(kLine), cache.At(to + kLine), kLine } };
    SyncCacheForPieces(whole, 2, cache);
    // the sources only
    EXPECT_EQ(cache.writeBacks, 1);
    EXPECT_EQ(cache.drops, 1);

    ModelCache gap;
    gap.CpuWrite(to + kLine + 5, 77);
    const Piece apart[2] = { { gap.At(0), gap.At(to), kLine }, { gap.At(kLine), gap.At(to + 2 * kLine), kLine } };
    SyncCacheForPieces(apart, 2, gap);
    EXPECT_EQ(gap.writeBacks, 2);
    EXPECT_EQ(gap.lostWrites, 0);
    EXPECT_EQ(gap.CpuRead(to + kLine + 5), 77);
}
