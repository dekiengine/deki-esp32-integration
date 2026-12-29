// 24-bit copies with red and blue swapped, by the ESP32-P4's 2D-DMA. See
// P4SwapCopy.h.
//
// It goes through ESP-IDF's esp_private 2D-DMA API, which its own
// esp_async_color_convert is built on, and shares the channels with that,
// the PPA and the JPEG units.

#include "P4SwapCopy.h"
#include "PastCache.h"

#if defined(ESP32)
#include <sdkconfig.h>
#endif

#if defined(ESP32) && defined(CONFIG_IDF_TARGET_ESP32P4)

#include <deki/LogSystem.h>

#include <esp_attr.h>
#include <esp_cache.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_private/dma2d.h>
#include <esp_private/esp_cache_private.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <hal/dma2d_ll.h>
#include <hal/dma2d_types.h>
#include <soc/dma2d_channel.h>

#include <new>

namespace DekiEsp32::Blit
{

struct SwapEngine::State
{
    dma2d_pool_handle_t pool = nullptr;
    SemaphoreHandle_t ended = nullptr;
    // What is read, then what is written: each alone on its cache lines.
    dma2d_descriptor_t* from = nullptr;
    dma2d_descriptor_t* to = nullptr;
    size_t descriptorBytes = 0;
    dma2d_trans_t* transfer = nullptr;
    dma2d_trans_config_t config = {};
};

namespace
{

// Twice what esp_async_color_convert uses, for a third more pixels in the same
// time. With 128 a 1280x720 panel's stream ran short of pixels when the CPU
// wrote much to the PSRAM too; with 64 it did not.
constexpr uint32_t kBurstBytes = 64;

bool IRAM_ATTR OnEnded(dma2d_channel_handle_t, dma2d_event_data_t*, void* ended)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(ended), &woken);
    return woken == pdTRUE;
}

void Describe(dma2d_descriptor_t& d, uint8_t* buffer, int32_t stride, int32_t x, int32_t pixels, int32_t rows)
{
    d = dma2d_descriptor_t{};
    d.owner = DMA2D_DESCRIPTOR_BUFFER_OWNER_DMA;
    d.suc_eof = 1;
    d.dma2d_en = 1;
    d.ha_length = static_cast<uint32_t>(stride);
    d.va_size = static_cast<uint32_t>(rows);
    d.hb_length = static_cast<uint32_t>(pixels);
    d.vb_size = static_cast<uint32_t>(rows);
    d.x = static_cast<uint32_t>(x);
    d.pbyte = dma2d_desc_pixel_format_to_pbyte_value(ESP_COLOR_FOURCC_RGB24);
    d.mode = DMA2D_DESCRIPTOR_BLOCK_RW_MODE_SINGLE;
    d.buffer = ForDma(buffer);
}

void Sync(const void* at, size_t bytes, int flags)
{
    if (esp_cache_get_line_size_by_addr(at) > 0)
    {
        esp_cache_msync(const_cast<void*>(at), bytes, flags | ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }
}

}  // namespace

// Both channels ready to run: called once the driver has found them, maybe
// from the interrupt that freed them.
static bool OnChannels(uint32_t count, const dma2d_trans_channel_info_t* channels, void* context)
{
    struct Ready
    {
        dma2d_descriptor_t* from;
        dma2d_descriptor_t* to;
        SemaphoreHandle_t ended;
    };
    const Ready& ready = *static_cast<const Ready*>(context);
    dma2d_channel_handle_t tx = nullptr, rx = nullptr;
    for (uint32_t i = 0; i < count; ++i)
    {
        (channels[i].dir == DMA2D_CHANNEL_DIRECTION_TX ? tx : rx) = channels[i].chan;
    }
    dma2d_trigger_t trigger = {};
    trigger.periph = DMA2D_TRIG_PERIPH_M2M;
    trigger.periph_sel_id = SOC_DMA2D_TRIG_PERIPH_M2M_TX;
    dma2d_connect(tx, &trigger);
    trigger.periph_sel_id = SOC_DMA2D_TRIG_PERIPH_M2M_RX;
    dma2d_connect(rx, &trigger);

    dma2d_transfer_ability_t ability = {};
    ability.desc_burst_en = true;
    ability.data_burst_length = kBurstBytes;
    ability.access_ext_mem = true;
    ability.mb_size = DMA2D_MACRO_BLOCK_SIZE_NONE;
    dma2d_set_transfer_ability(tx, &ability);
    dma2d_set_transfer_ability(rx, &ability);

    dma2d_csc_config_t swap = {};
    swap.tx_csc_option = DMA2D_CSC_TX_SCRAMBLE;
    swap.pre_scramble = DMA2D_SCRAMBLE_ORDER_BYTE0_1_2;
    swap.post_scramble = DMA2D_SCRAMBLE_ORDER_BYTE2_1_0;
    dma2d_configure_color_space_conversion(tx, &swap);

    dma2d_rx_event_callbacks_t callbacks = {};
    callbacks.on_recv_eof = &OnEnded;
    dma2d_register_rx_event_callbacks(rx, &callbacks, ready.ended);

    dma2d_set_desc_addr(rx, reinterpret_cast<intptr_t>(ForDma(ready.to)));
    dma2d_set_desc_addr(tx, reinterpret_cast<intptr_t>(ForDma(ready.from)));
    dma2d_start(rx);
    dma2d_start(tx);
    return false;
}

SwapEngine::~SwapEngine()
{
    // Not with a copy still under way (Wait gave up on it): it ends with
    // what is freed here.
    if (!m_State || !Wait())
    {
        return;
    }
    State& s = *m_State;
    if (s.pool)
    {
        dma2d_release_pool(s.pool);
    }
    if (s.ended)
    {
        vSemaphoreDelete(s.ended);
    }
    heap_caps_free(s.config.user_config);
    heap_caps_free(ForDma(s.from));
    heap_caps_free(ForDma(s.to));
    heap_caps_free(s.transfer);
    delete m_State;
}

bool SwapEngine::Open()
{
    if (m_State)
    {
        return true;
    }
    m_State = new (std::nothrow) State;
    if (!m_State)
    {
        return false;
    }
    State& s = *m_State;
    constexpr uint32_t kFast = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    size_t line = 0;
    esp_cache_get_alignment(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA, &line);
    s.descriptorBytes = line > sizeof(dma2d_descriptor_t) ? line : sizeof(dma2d_descriptor_t);
    const size_t align = line > DMA2D_LL_DESC_ALIGNMENT ? line : DMA2D_LL_DESC_ALIGNMENT;
    s.from = static_cast<dma2d_descriptor_t*>(
        heap_caps_aligned_calloc(align, 1, s.descriptorBytes, kFast | MALLOC_CAP_DMA));
    s.to = static_cast<dma2d_descriptor_t*>(
        heap_caps_aligned_calloc(align, 1, s.descriptorBytes, kFast | MALLOC_CAP_DMA));
    s.transfer = static_cast<dma2d_trans_t*>(heap_caps_calloc(1, dma2d_get_trans_elm_size(), kFast));
    s.ended = xSemaphoreCreateBinary();
    // What OnChannels reads: both descriptors and what is given at the end.
    void** ready = static_cast<void**>(heap_caps_calloc(3, sizeof(void*), kFast));
    s.config.user_config = ready;
    if (!s.from || !s.to || !s.transfer || !s.ended || !ready)
    {
        return false;
    }
    // Written past the cache from here on (PastCache.h).
    Sync(s.from, s.descriptorBytes, ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    Sync(s.to, s.descriptorBytes, ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    s.from = PastCache(s.from);
    s.to = PastCache(s.to);
    ready[0] = s.from;
    ready[1] = s.to;
    ready[2] = s.ended;
    s.config.tx_channel_num = 1;
    s.config.rx_channel_num = 1;
    s.config.channel_flags = DMA2D_CHANNEL_FUNCTION_FLAG_SIBLING | DMA2D_CHANNEL_FUNCTION_FLAG_TX_CSC;
    s.config.on_job_picked = &OnChannels;

    dma2d_pool_config_t pool = {};
    pool.pool_id = 0;
    return dma2d_acquire_pool(&pool, &s.pool) == ESP_OK;
}

bool SwapEngine::Start(const Copy& c)
{
    if (m_Failed || !Wait())
    {
        return false;
    }
    constexpr int32_t kMost = DMA2D_LL_DESC_2D_FIELD_MAX;
    if (!c.src || !c.dst || c.pixels <= 0 || c.rows <= 0 || c.srcX < 0 || c.dstX < 0 ||
        c.srcX + c.pixels > c.srcStride || c.dstX + c.pixels > c.dstStride || c.srcStride > kMost ||
        c.dstStride > kMost || c.rows > kMost)
    {
        return false;
    }
    if (!Open())
    {
        m_Failed = true;
        DEKI_LOG_WARNING("SwapCopy (%s): no 2D-DMA to swap pixels with; the CPU does, slowly", m_Name);
        return false;
    }
    State& s = *m_State;
    Describe(*s.from, const_cast<uint8_t*>(c.src), c.srcStride, c.srcX, c.pixels, c.rows);
    Describe(*s.to, c.dst, c.dstStride, c.dstX, c.pixels, c.rows);
    if (c.srcCached)
    {
        Sync(c.src, static_cast<size_t>(c.srcStride) * c.rows * 3, ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
    if (c.dstCached)
    {
        Sync(c.dst, static_cast<size_t>(c.dstStride) * c.rows * 3,
             ESP_CACHE_MSYNC_FLAG_INVALIDATE | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }

    xSemaphoreTake(s.ended, 0);
    const esp_err_t err = dma2d_enqueue(s.pool, &s.config, s.transfer);
    if (err != ESP_OK)
    {
        m_Failed = true;
        DEKI_LOG_WARNING("SwapCopy (%s): the 2D-DMA took no copy (%s); the CPU does them from now on, slowly", m_Name,
                         esp_err_to_name(err));
        return false;
    }
    m_Running = true;
    return true;
}

bool SwapEngine::Wait()
{
    if (!m_Running)
    {
        return true;
    }
    // A whole 1280x720 frame from PSRAM to PSRAM takes 40 ms.
    if (xSemaphoreTake(m_State->ended, pdMS_TO_TICKS(500)) == pdTRUE)
    {
        m_Running = false;
        return true;
    }
    if (!m_Failed)
    {
        m_Failed = true;
        DEKI_LOG_ERROR("SwapCopy (%s): a copy by the 2D-DMA did not end; the CPU does them from now on, slowly",
                       m_Name);
    }
    return false;
}

}  // namespace DekiEsp32::Blit

#else

namespace DekiEsp32::Blit
{

struct SwapEngine::State
{
};

SwapEngine::~SwapEngine() = default;

bool SwapEngine::Open()
{
    return false;
}

bool SwapEngine::Start(const Copy&)
{
    return false;
}

bool SwapEngine::Wait()
{
    return true;
}

}  // namespace DekiEsp32::Blit

#endif
