// The ESP32-P4's vector instructions ("esp.*", 128 bits: four pixels) for
// the loops that make a picture from half or a quarter of its pixels. Compiled only for that
// chip. FreeRTOS keeps the vector registers a task's own.

#include "P4UpscaleLoops.h"

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_IDF_TARGET_ESP32P4)

#include "P4Vectors.h"

#include <deki-rendering/Upscale.h>

namespace DekiEsp32::Blit
{

namespace
{
inline const DekiRendering::UpscaleLoops& Plain() { return DekiRendering::GetPlainUpscaleLoops(); }
}  // namespace

// What a row is made of, four drawn pixels at a time. A channel is added up
// in the wide accumulator, so nothing is rounded but the result.
//
// q0 and q1: the four pixels between the row above and the one below, and
// the four drawn in the row; q2 and q3 the next four of each, which the
// second half finds as the first one left q0 and q1. q6 is all twos and q7
// all ones.

/// `between` and `drawn`: the next four of each.
#define DEKI_NEXT_FOUR(between, drawn)                              \
    "esp.vld.128.ip q4, %[above], 16\n"                             \
    "esp.vld.128.ip q5, %[below], 16\n"                             \
    "esp.mov.u8.qacc q4\n"                                          \
    "esp.vmulas.u8.qacc.ld.ip " drawn ", %[here], 16, q5, q7\n"     \
    "esp.srcmb.u8.qacc " between ", t3, 0\n"

/// Eight pixels out of `even`, `odd` and what each is one pixel on.
#define DEKI_EIGHT_PIXELS(even, odd, evenOn, oddOn)    \
    "esp.mov.u8.qacc " odd "\n"                        \
    "esp.vmulas.u8.qacc " oddOn ", q7\n"               \
    "esp.vmulas.u8.qacc " even ", q6\n"                \
    "esp.srcmb.u8.qacc " odd ", t4, 0\n"               \
    "esp.mov.u8.qacc " even "\n"                       \
    "esp.vmulas.u8.qacc " evenOn ", q7\n"              \
    "esp.vmulas.u8.qacc " oddOn ", q6\n"               \
    "esp.srcmb.u8.qacc " even ", t4, 0\n"              \
    "esp.vzip.32 " odd ", " even "\n"                  \
    "esp.vst.128.ip " odd ", %[to], 16\n"              \
    "esp.vst.128.ip " even ", %[to], 16\n"

#define DEKI_ONE_ON                  \
    "esp.src.q q4, q0, q2\n"         \
    "esp.src.q q5, q1, q3\n"
#define DEKI_ONE_ON_AGAIN            \
    "esp.src.q q4, q2, q0\n"         \
    "esp.src.q q5, q3, q1\n"

/// The whole loop, for a row whose drawn pixels are at even or odd places.
#define DEKI_ROW_LOOP(first, second)                                                                                 \
    asm volatile("li t3, 4\n"                                                                                        \
                 "esp.movx.w.sar.bytes t3\n"                                                                         \
                 "li t3, 1\n"                                                                                        \
                 "li t4, 2\n"                                                                                        \
                 "esp.vldbc.8.ip q7, %[weights], 1\n"                                                                \
                 "esp.vldbc.8.ip q6, %[weights], 0\n" DEKI_NEXT_FOUR("q0", "q1")                                     \
                 "1:\n" DEKI_NEXT_FOUR("q2", "q3") DEKI_ONE_ON first                                                 \
                     DEKI_NEXT_FOUR("q0", "q1") DEKI_ONE_ON_AGAIN second                                             \
                 "addi %[left], %[left], -1\n"                                                                       \
                 "bnez %[left], 1b\n"                                                                                \
                 : [above] "+r"(up), [here] "+r"(mid), [below] "+r"(down), [to] "+r"(out), [left] "+r"(left),        \
                   [weights] "+r"(weights)                                                                           \
                 :                                                                                                   \
                 : "t3", "t4", "memory")

void P4UpscaleRow(const uint32_t* above, const uint32_t* here, const uint32_t* below, bool oddRow, uint32_t* to,
                  int width)
{
    if (!VectorsReach(above) || !VectorsReach(here) || !VectorsReach(below) || !VectorsReach(to))
    {
        return Plain().row(above, here, below, oddRow, to, width);
    }
    alignas(4) static constexpr uint8_t kWeights[2] = { 1, 2 };
    // Vector instructions take addresses from some registers only, which have
    // to be asked for by name.
    register const uint32_t* up asm("a0") = above;
    register const uint32_t* mid asm("a1") = here;
    register const uint32_t* down asm("a2") = below;
    register uint32_t* out asm("a3") = to;
    register const uint8_t* weights asm("a4") = kWeights;
    register int left asm("a5") = (width + 15) / 16;
    if (left <= 0)
    {
        return;
    }
    if (oddRow)
    {
        DEKI_ROW_LOOP(DEKI_EIGHT_PIXELS("q0", "q1", "q4", "q5"), DEKI_EIGHT_PIXELS("q2", "q3", "q4", "q5"));
    }
    else
    {
        DEKI_ROW_LOOP(DEKI_EIGHT_PIXELS("q1", "q0", "q5", "q4"), DEKI_EIGHT_PIXELS("q3", "q2", "q5", "q4"));
    }
}
#undef DEKI_ROW_LOOP
#undef DEKI_ONE_ON
#undef DEKI_ONE_ON_AGAIN
#undef DEKI_EIGHT_PIXELS
#undef DEKI_NEXT_FOUR

/// Four pixels between the drawn row and the one on its other side into `v`,
/// and eight of the picture out of four `before` one place, the same
/// `on` it and one place on again. q6 is all threes.
#define DEKI_QUARTER_STEP(here, next, on, nextOn)     \
    "esp.vld.128.ip " next ", %[near], 16\n"          \
    "esp.vld.128.ip q5, %[far], 16\n"                 \
    "esp.mov.u8.qacc q5\n"                            \
    "esp.vmulas.u8.qacc " next ", q6\n"               \
    "esp.srcmb.u8.qacc " next ", t3, 0\n"             \
    "esp.src.q " nextOn ", " here ", " next "\n"      \
    "esp.src.q q5, " on ", " nextOn "\n"              \
    "esp.mov.u8.qacc q0\n"                            \
    "esp.vmulas.u8.qacc " on ", q6\n"                 \
    "esp.srcmb.u8.qacc q0, t3, 0\n"                   \
    "esp.mov.u8.qacc q5\n"                            \
    "esp.vmulas.u8.qacc " on ", q6\n"                 \
    "esp.srcmb.u8.qacc q5, t3, 0\n"                   \
    "esp.vzip.32 q0, q5\n"                            \
    "esp.vst.128.ip q0, %[to], 16\n"                  \
    "esp.vst.128.ip q5, %[to], 16\n"                  \
    "esp.orq q0, " here ", " here "\n"

void P4UpscaleQuarter(const uint32_t* near, const uint32_t* far, uint32_t* to, int width)
{
    if (!VectorsReach(near) || !VectorsReach(far) || !VectorsReach(to))
    {
        return Plain().quarter(near, far, to, width);
    }
    alignas(4) static constexpr uint8_t kThree = 3;
    register const uint32_t* in asm("a0") = near;
    register const uint32_t* other asm("a1") = far;
    register uint32_t* out asm("a2") = to;
    register const uint8_t* three asm("a3") = &kThree;
    register int left asm("a4") = (width + 15) / 16;
    if (left <= 0)
    {
        return;
    }
    asm volatile("li t3, 4\n"
                 "esp.movx.w.sar.bytes t3\n"
                 "li t3, 2\n"
                 "esp.vldbc.8.ip q6, %[three], 0\n"
                 // The first eight between the rows, and those one on.
                 "esp.vld.128.ip q0, %[near], 16\n"
                 "esp.vld.128.ip q5, %[far], 16\n"
                 "esp.mov.u8.qacc q5\n"
                 "esp.vmulas.u8.qacc q0, q6\n"
                 "esp.srcmb.u8.qacc q0, t3, 0\n"
                 "esp.vld.128.ip q1, %[near], 16\n"
                 "esp.vld.128.ip q5, %[far], 16\n"
                 "esp.mov.u8.qacc q5\n"
                 "esp.vmulas.u8.qacc q1, q6\n"
                 "esp.srcmb.u8.qacc q1, t3, 0\n"
                 "esp.src.q q3, q0, q1\n"
                 "1:\n" DEKI_QUARTER_STEP("q1", "q2", "q3", "q4") DEKI_QUARTER_STEP("q2", "q1", "q4", "q3")
                 "addi %[left], %[left], -1\n"
                 "bnez %[left], 1b\n"
                 : [near] "+r"(in), [far] "+r"(other), [to] "+r"(out), [left] "+r"(left), [three] "+r"(three)
                 :
                 : "t3", "memory");
}
#undef DEKI_QUARTER_STEP

void P4UpscalePack(const uint32_t* from, uint8_t* to, int width)
{
    if (!VectorsReach(from) || !VectorsReach(to))
    {
        return Plain().pack(from, to, width);
    }
    register const uint32_t* in asm("a0") = from;
    register uint8_t* out asm("a1") = to;
    register int left asm("a2") = width / 16;
    if (left <= 0)
    {
        return;
    }
    asm volatile("1:\n"
                 "esp.vld.128.ip q0, %[in], 16\n"
                 "esp.vld.128.ip q1, %[in], 16\n"
                 "esp.vld.128.ip q2, %[in], 16\n"
                 "esp.vld.128.ip q3, %[in], 16\n"
                 // Every other byte: the first and third channels to q0 and
                 // q2, the second and the zeros to q1 and q3.
                 "esp.vunzip.8 q0, q1\n"
                 "esp.vunzip.8 q2, q3\n"
                 // And again: a channel each in q0, q2 and q1.
                 "esp.vunzip.8 q0, q2\n"
                 "esp.vunzip.8 q1, q3\n"
                 "esp.vzipt.8 q0, q1, q2\n"
                 "esp.vst.128.ip q0, %[out], 16\n"
                 "esp.vst.128.ip q1, %[out], 16\n"
                 "esp.vst.128.ip q2, %[out], 16\n"
                 "addi %[left], %[left], -1\n"
                 "bnez %[left], 1b\n"
                 : [in] "+r"(in), [out] "+r"(out), [left] "+r"(left)
                 :
                 : "memory");
}

void P4UpscaleFill(uint32_t* to, uint32_t value, int count)
{
    if (!VectorsReach(to) || !VectorsReach(&value))
    {
        return Plain().fill(to, value, count);
    }
    register uint32_t* out asm("a0") = to;
    register const uint32_t* from asm("a1") = &value;
    register int left asm("a2") = count / 16;
    asm volatile("esp.vldbc.32.ip q0, %[from], 0\n"
                 "beqz %[left], 2f\n"
                 "1:\n"
                 "esp.vst.128.ip q0, %[out], 16\n"
                 "esp.vst.128.ip q0, %[out], 16\n"
                 "esp.vst.128.ip q0, %[out], 16\n"
                 "esp.vst.128.ip q0, %[out], 16\n"
                 "addi %[left], %[left], -1\n"
                 "bnez %[left], 1b\n"
                 "2:\n"
                 : [out] "+r"(out), [from] "+r"(from), [left] "+r"(left)
                 :
                 : "memory");
    for (int i = count & ~15; i < count; ++i)
    {
        to[i] = value;
    }
}

void P4UpscaleRepeat(uint8_t* to, const uint8_t bytes[48], int times)
{
    if (!VectorsReach(to) || !VectorsReach(bytes))
    {
        return Plain().repeat(to, bytes, times);
    }
    register uint8_t* out asm("a0") = to;
    register const uint8_t* from asm("a1") = bytes;
    register int left asm("a2") = times;
    if (left <= 0)
    {
        return;
    }
    asm volatile("esp.vld.128.ip q0, %[from], 16\n"
                 "esp.vld.128.ip q1, %[from], 16\n"
                 "esp.vld.128.ip q2, %[from], 16\n"
                 "1:\n"
                 "esp.vst.128.ip q0, %[out], 16\n"
                 "esp.vst.128.ip q1, %[out], 16\n"
                 "esp.vst.128.ip q2, %[out], 16\n"
                 "addi %[left], %[left], -1\n"
                 "bnez %[left], 1b\n"
                 : [out] "+r"(out), [from] "+r"(from), [left] "+r"(left)
                 :
                 : "memory");
}


}  // namespace DekiEsp32::Blit

#endif  // CONFIG_IDF_TARGET_ESP32P4
