// Palette indexes to 24-bit pixels, sixteen at a time. See P4IndexedRow.h.

#include "P4IndexedRow.h"

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_IDF_TARGET_ESP32P4)

#include "P4Vectors.h"

namespace DekiEsp32::Blit
{

bool HasIndexedRow()
{
    return true;
}

// There is no instruction that looks sixteen numbers up at once, but the
// addresses are made so, four in each register, and the colours put together:
// the CPU itself only loads them.
//
// Four colours in place of their addresses in the register `q`.
#define DEKI_LOOK_UP_FOUR(q)          \
    "esp.movi.32.a " q ", t3, 0\n"    \
    "esp.movi.32.a " q ", t4, 1\n"    \
    "esp.movi.32.a " q ", t5, 2\n"    \
    "esp.movi.32.a " q ", t6, 3\n"    \
    "lw t3, 0(t3)\n"                  \
    "lw t4, 0(t4)\n"                  \
    "lw t5, 0(t5)\n"                  \
    "lw t6, 0(t6)\n"                  \
    "esp.movi.32.q " q ", t3, 0\n"    \
    "esp.movi.32.q " q ", t4, 1\n"    \
    "esp.movi.32.q " q ", t5, 2\n"    \
    "esp.movi.32.q " q ", t6, 3\n"

int32_t P4IndexedRow(const uint8_t* indexes, const uint32_t* palette, uint8_t* to, int32_t count)
{
    const uintptr_t past = reinterpret_cast<uintptr_t>(indexes) & 15u;
    // Sixteen indexes are the end of one register's worth and the start of the
    // next, and that one is only read when the row has some of it.
    const int32_t rounds = (past != 0 ? count : count - 1) / 16;
    if (rounds <= 0 || (reinterpret_cast<uintptr_t>(to) & 15u) != 0 || !VectorsReach(indexes) || !VectorsReach(to))
    {
        return 0;
    }
    register const uint8_t* in asm("a0") = indexes - past;
    register uint8_t* out asm("a1") = to;
    register int32_t left asm("a2") = rounds;
    register const uint32_t* colours asm("a3") = palette;
    register uint32_t shift asm("a4") = past;
    asm volatile("li t3, 2\n"
                 "esp.movx.w.sar t3\n"
                 "esp.movx.w.sar.bytes %[shift]\n"
                 "esp.movi.32.q q6, %[colours], 0\n"
                 "esp.movi.32.q q6, %[colours], 1\n"
                 "esp.movi.32.q q6, %[colours], 2\n"
                 "esp.movi.32.q q6, %[colours], 3\n"
                 "esp.vld.128.ip q5, %[in], 16\n"
                 "1:\n"
                 "esp.vld.128.ip q4, %[in], 16\n"
                 "esp.src.q.qup q0, q5, q4\n"
                 // Bytes to words, in order in q0, q2, q1 and q3.
                 "esp.zero.q q1\n"
                 "esp.vzip.8 q0, q1\n"
                 "esp.zero.q q2\n"
                 "esp.vzip.16 q0, q2\n"
                 "esp.zero.q q3\n"
                 "esp.vzip.16 q1, q3\n"
                 // Four bytes a colour, from where the palette is.
                 "esp.vsl.32 q0, q0\n"
                 "esp.vsl.32 q2, q2\n"
                 "esp.vsl.32 q1, q1\n"
                 "esp.vsl.32 q3, q3\n"
                 "esp.vadd.u32 q0, q0, q6\n"
                 "esp.vadd.u32 q2, q2, q6\n"
                 "esp.vadd.u32 q1, q1, q6\n"
                 "esp.vadd.u32 q3, q3, q6\n"
                 DEKI_LOOK_UP_FOUR("q0")
                 DEKI_LOOK_UP_FOUR("q2")
                 DEKI_LOOK_UP_FOUR("q1")
                 DEKI_LOOK_UP_FOUR("q3")
                 // Their fourth bytes left out: every other byte twice over
                 // leaves a channel each in q0, q1 and q2.
                 "esp.vunzip.8 q0, q2\n"
                 "esp.vunzip.8 q1, q3\n"
                 "esp.vunzip.8 q0, q1\n"
                 "esp.vunzip.8 q2, q3\n"
                 "esp.vzipt.8 q0, q2, q1\n"
                 "esp.vst.128.ip q0, %[out], 16\n"
                 "esp.vst.128.ip q2, %[out], 16\n"
                 "esp.vst.128.ip q1, %[out], 16\n"
                 "addi %[left], %[left], -1\n"
                 "bnez %[left], 1b\n"
                 : [in] "+r"(in), [out] "+r"(out), [left] "+r"(left)
                 : [colours] "r"(colours), [shift] "r"(shift)
                 : "t3", "t4", "t5", "t6", "memory");
    return rounds * 16;
}

}  // namespace DekiEsp32::Blit

#else

namespace DekiEsp32::Blit
{

bool HasIndexedRow()
{
    return false;
}

int32_t P4IndexedRow(const uint8_t*, const uint32_t*, uint8_t*, int32_t)
{
    return 0;
}

}  // namespace DekiEsp32::Blit

#endif
