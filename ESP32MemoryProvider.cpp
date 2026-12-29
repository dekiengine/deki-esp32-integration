#include "ESP32MemoryProvider.h"

#if defined(ESP32)
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "soc/soc_caps.h"
#endif

namespace Deki
{

#if defined(ESP32)

namespace
{
// Says what a failed allocation asked for and what the heap had left. ESP-IDF
// aborts on some of these (a FreeRTOS lock it cannot create), and the abort
// alone does not say that memory ran out, or which memory. Printed with the
// ROM's printf: logging could itself allocate.
//
// Printing takes the serial port some 30 ms, in which a game that goes on
// (WiFi asks again for a packet's buffer) shows no frame: the same failure is
// said again only after a while, with how many there were. One that has not
// been said is always said.
constexpr int64_t kSameFailureEveryUs = 30 * 1000 * 1000;

void OnAllocationFailed(size_t size, uint32_t caps, const char* functionName)
{
    static size_t s_Size = 0;
    static uint32_t s_Caps = 0;
    static int64_t s_SaidAt = 0;
    static uint32_t s_Unsaid = 0;
    const int64_t now = esp_timer_get_time();
    if (s_SaidAt != 0 && size == s_Size && caps == s_Caps && now - s_SaidAt < kSameFailureEveryUs)
    {
        s_Unsaid = s_Unsaid + 1;
        return;
    }
    if (s_Unsaid > 0)
    {
        esp_rom_printf("Deki: %u more allocations of %u bytes (caps 0x%x) failed since.\n",
                       static_cast<unsigned>(s_Unsaid), static_cast<unsigned>(s_Size), static_cast<unsigned>(s_Caps));
    }
    s_Size = size;
    s_Caps = caps;
    s_SaidAt = now;
    s_Unsaid = 0;
    multi_heap_info_t internal = {};
    heap_caps_get_info(&internal, MALLOC_CAP_INTERNAL);
    multi_heap_info_t dma = {};
    heap_caps_get_info(&dma, MALLOC_CAP_DMA);
    esp_rom_printf("Deki: %u bytes (caps 0x%x) could not be allocated in %s. Internal: %u free, largest block %u, "
                   "lowest ever %u. DMA-capable: %u free, largest block %u.\n",
                   static_cast<unsigned>(size), static_cast<unsigned>(caps), functionName ? functionName : "?",
                   static_cast<unsigned>(internal.total_free_bytes), static_cast<unsigned>(internal.largest_free_block),
                   static_cast<unsigned>(internal.minimum_free_bytes), static_cast<unsigned>(dma.total_free_bytes),
                   static_cast<unsigned>(dma.largest_free_block));
    const MemoryStats engine = Memory::GetStats();
    esp_rom_printf("Deki: of which the engine placed %u bytes internal and %u external.\n",
                   static_cast<unsigned>(engine.internalRamAllocated), static_cast<unsigned>(engine.externalAllocated));
}
}  // namespace

bool ESP32MemoryProvider::Initialize()
{
    size_t psramSize = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    m_HasPSRAM = (psramSize > 0);
    heap_caps_register_failed_alloc_callback(&OnAllocationFailed);
    return true;
}

void ESP32MemoryProvider::Shutdown()
{
    // Nothing to clean up
}

// PSRAM on the ESP32-S3 is cached, so a buffer a DMA engine also reads must
// sit on a cache line or the two disagree. MALLOC_CAP_CACHE_ALIGNED asks the
// heap for that together with the DMA capability, in one call. ESP-IDF 6
// names it as the replacement for esp_dma_malloc.
//
// Only where PSRAM can do DMA at all (the S2 and S3). The classic ESP32
// registers its PSRAM without MALLOC_CAP_DMA, so asking for it there fails
// every External allocation, on a board with megabytes free.
void* ESP32MemoryProvider::AllocateExternalBytes(size_t size, [[maybe_unused]] bool needsDma)
{
#if SOC_PSRAM_DMA_CAPABLE
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_CACHE_ALIGNED);
#else
    if (needsDma)
    {
        return nullptr;  // this chip's PSRAM is out of a DMA engine's reach
    }
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
}

bool ESP32MemoryProvider::Serves(Memory::Region region) const
{
    if (region == Deki::Memory::Internal)
    {
        return true;
    }
    if (region == Deki::Memory::External)
    {
        return m_HasPSRAM;
    }
    // Anything else (a region some package defined) this board does not
    // have. Saying so lets the allocation fail by name instead of landing
    // somewhere it does not belong.
    return false;
}

void* ESP32MemoryProvider::Allocate(Memory::Region region, size_t bytes, bool needsDma)
{
    if (region == Deki::Memory::External)
    {
        if (!m_HasPSRAM)
        {
            return nullptr;
        }
        return AllocateExternalBytes(bytes, needsDma);
    }

    if (region != Deki::Memory::Internal)
    {
        return nullptr;  // a region this board does not serve
    }

    // 16-byte alignment lets the QuadBlit dispatcher use the S3 PIE SIMD
    // kernels. heap_caps_aligned_alloc pairs with heap_caps_free, which
    // Free() below uses for either capability.
    //
    // MALLOC_CAP_DMA when the caller needs DMA: most internal RAM on this part
    // is DMA-reachable but not all, and a display peripheral reading a
    // framebuffer outside it corrupts the image without an error.
    const uint32_t caps = needsDma ? (MALLOC_CAP_DMA | MALLOC_CAP_8BIT) : (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return heap_caps_aligned_alloc(16, bytes, caps);
}

void ESP32MemoryProvider::Free([[maybe_unused]] Memory::Region region, void* ptr)
{
    if (!ptr)
    {
        return;
    }
    // Everything this provider hands out comes from the heap_caps allocator,
    // and heap_caps_free takes any of it, so the region changes nothing here.
    heap_caps_free(ptr);
}

size_t ESP32MemoryProvider::GetAvailable(Memory::Region region) const
{
    if (region == Deki::Memory::Internal)
    {
        return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (region == Deki::Memory::External)
    {
        return m_HasPSRAM ? heap_caps_get_free_size(MALLOC_CAP_SPIRAM) : 0;
    }
    return 0;
}

// What operator new, std::vector and std::string leave free in internal RAM
// that DMA can reach. ESP-IDF's malloc keeps small blocks internal
// (SPIRAM_MALLOC_ALWAYSINTERNAL) until internal RAM is gone, and only then uses
// PSRAM: a scene of many small objects took the last bytes, and a task stack,
// a DMA buffer or a driver asking for internal RAM afterwards failed. Past this
// line they go to PSRAM instead; what was allocated before stays in the fast
// memory. Counted in DMA-capable memory, not all internal RAM: an ESP32-S3's
// RTC fast memory (about 8 KB) is internal but no driver's DMA can use it, so
// "16 KB internal free" could leave 1.3 KB for SD transfers and audio.
//
// WiFi on a second chip (esp_hosted) takes every packet from this memory, 1.5 KB
// each and many at once when a server answers, besides its tasks and queues.
// With 16 KB left those took most of it, packets were dropped and a long answer
// never arrived. With 48 KB left an ESP32-P4 that also moves and blends its
// picture by DMA came down to 5 KB in use, and dropped packets when many came at
// once: the connection went. SPIRAM_MALLOC_RESERVE_INTERNAL does not help: malloc may use
// that reserve too.
//
// An ESP32-P4 without it needs the room as well: its picture moves by DMA, and
// USB asks for more each time something is plugged in. With 16 KB left a scene of
// a few hundred objects left 1 KB, and USB could not open what was plugged in.
// With 64 KB left the strips' own copiers and the USB host took it down to
// 11 KB, and USB could not open a mouse. A picture's rows brought ahead of the
// CPU (blit/P4FetchRows.cpp) want some 30 KB more.
#if CONFIG_IDF_TARGET_ESP32P4
static constexpr size_t kRawInternalHeadroom = 96 * 1024;
#elif CONFIG_ESP_HOSTED
static constexpr size_t kRawInternalHeadroom = 64 * 1024;
#else
static constexpr size_t kRawInternalHeadroom = 16 * 1024;
#endif

void* ESP32MemoryProvider::AllocateRaw(size_t size)
{
    if (m_HasPSRAM && heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) < kRawInternalHeadroom + size)
    {
        void* ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ptr)
        {
            return ptr;
        }
    }
    return malloc(size);
}

void ESP32MemoryProvider::FreeRaw(void* ptr)
{
    heap_caps_free(ptr);  // takes a block from either
}

size_t ESP32MemoryProvider::GetRawBlockSize(void* ptr) const
{
    // Reads the block header the heap already keeps, so the raw path can
    // account for itself without a header of its own. The usable size, not
    // the requested one, which is the truer footprint anyway.
    return ptr ? heap_caps_get_allocated_size(ptr) : 0;
}

#endif  // ESP32

}  // namespace Deki
