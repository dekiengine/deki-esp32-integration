// The ESP32-P4's PPA blender, driven directly. See P4PpaFast.h.

#if defined(ESP32)
// CONFIG_IDF_TARGET_*
#include <sdkconfig.h>
#endif

#if defined(ESP32) && defined(CONFIG_IDF_TARGET_ESP32P4)

#include "P4PpaFast.h"

#include <driver/ppa.h>
#include <esp_cache.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <esp_private/dma2d.h>
#include <esp_private/esp_cache_private.h>
#include <esp_timer.h>
#include <hal/color_types.h>
#include <hal/dma2d_ll.h>
#include <hal/dma2d_types.h>
#include <hal/ppa_ll.h>
#include <soc/dma2d_channel.h>

#include <string.h>

static const char* TAG = "DekiPpa";

// a descriptor in a cache line of its own
#define DESC_SLOT 64
#define RX_ENDED (DMA2D_LL_EVENT_RX_SUC_EOF | DMA2D_LL_EVENT_RX_ERR_EOF | DMA2D_LL_EVENT_RX_DESC_ERROR)

static bool s_Ready = false;
static bool s_Failed = false;
static volatile bool s_Picked = false;
// keeps the PPA clocked
static ppa_client_handle_t s_Client = NULL;
static dma2d_pool_handle_t s_Pool = NULL;
// the transaction the channels are held by
static dma2d_trans_t* s_Hold = NULL;
static int s_TxBg = -1;
static int s_TxFg = -1;
static int s_Rx = -1;
// blends finished
static uint32_t s_Done = 0;
// three slots: background, foreground, output
static uint8_t* s_Descs = NULL;
static size_t s_InternalAlign = 0;
static size_t s_ExternalAlign = 0;

// The 2D-DMA driver's: the channels are there. Connected to the blender and
// left stopped, with no interrupt of theirs enabled: the driver frees
// channels from the interrupt that ends a transaction, and this one has none.
static bool OnPicked(uint32_t count, const dma2d_trans_channel_info_t* chans, void* user)
{
    (void)user;
    dma2d_channel_handle_t bg = NULL, fg = NULL, rx = NULL;
    for (uint32_t i = 0; i < count; i++)
    {
        if (chans[i].dir == DMA2D_CHANNEL_DIRECTION_TX)
        {
            if (!bg)
            {
                bg = chans[i].chan;
            }
            else
            {
                fg = chans[i].chan;
            }
        }
        else
        {
            rx = chans[i].chan;
        }
    }
    if (!bg || !fg || !rx)
    {
        return false;
    }
    dma2d_trigger_t trigger = {
        .periph = DMA2D_TRIG_PERIPH_PPA_BLEND,
        .periph_sel_id = SOC_DMA2D_TRIG_PERIPH_PPA_BLEND_BG_TX,
    };
    dma2d_connect(bg, &trigger);
    trigger.periph_sel_id = SOC_DMA2D_TRIG_PERIPH_PPA_BLEND_FG_TX;
    dma2d_connect(fg, &trigger);
    trigger.periph_sel_id = SOC_DMA2D_TRIG_PERIPH_PPA_BLEND_RX;
    dma2d_connect(rx, &trigger);
    dma2d_transfer_ability_t ability = {
        .access_ext_mem = true,
        .data_burst_length = 128,
        .desc_burst_en = true,
        .mb_size = DMA2D_MACRO_BLOCK_SIZE_NONE,
    };
    dma2d_set_transfer_ability(bg, &ability);
    dma2d_set_transfer_ability(fg, &ability);
    dma2d_set_transfer_ability(rx, &ability);

    // Which channels they are: each is given its descriptor's address, and
    // the channel that has it is the one.
    dma2d_set_desc_addr(bg, (intptr_t)s_Descs);
    dma2d_set_desc_addr(fg, (intptr_t)(s_Descs + DESC_SLOT));
    dma2d_set_desc_addr(rx, (intptr_t)(s_Descs + 2 * DESC_SLOT));
    dma2d_dev_t* dev = DMA2D_LL_GET_HW(0);
    for (int ch = 0; ch < (int)(sizeof(dev->out_channel) / sizeof(dev->out_channel[0])); ch++)
    {
        const uint32_t at = dev->out_channel[ch].out_link_addr.outlink_addr_chn;
        if (at == (uint32_t)(uintptr_t)s_Descs)
        {
            s_TxBg = ch;
        }
        else if (at == (uint32_t)(uintptr_t)(s_Descs + DESC_SLOT))
        {
            s_TxFg = ch;
        }
    }
    for (int ch = 0; ch < (int)(sizeof(dev->in_channel) / sizeof(dev->in_channel[0])); ch++)
    {
        if (dev->in_channel[ch].in_link_addr.inlink_addr_chn == (uint32_t)(uintptr_t)(s_Descs + 2 * DESC_SLOT))
        {
            s_Rx = ch;
        }
    }
    s_Picked = true;
    return false;
}

static bool Fail(const char* what, esp_err_t err)
{
    s_Failed = true;
    ESP_LOGW(TAG, "%s (%s); fades stay on the CPU", what, esp_err_to_name(err));
    return false;
}

bool DekiPpaFastStart(void)
{
    if (s_Ready)
    {
        return true;
    }
    if (s_Failed)
    {
        return false;
    }
    esp_err_t err = ESP_OK;
    if (!s_Client)
    {
        // The driver's client: it switches the PPA's clock on and leaves it on.
        ppa_client_config_t config = {
            .oper_type = PPA_OPERATION_BLEND,
            .max_pending_trans_num = 1,
        };
        err = ppa_register_client(&config, &s_Client);
        if (err != ESP_OK)
        {
            s_Client = NULL;
            return Fail("no PPA blender", err);
        }
        esp_cache_get_alignment(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA, &s_InternalAlign);
        esp_cache_get_alignment(MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA, &s_ExternalAlign);
        s_Descs = heap_caps_aligned_calloc(DESC_SLOT, 3, DESC_SLOT, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        s_Hold = heap_caps_calloc(1, SIZEOF_DMA2D_TRANS_T, MALLOC_CAP_INTERNAL);
        if (!s_Descs || !s_Hold)
        {
            return Fail("no memory for the blender's descriptors", ESP_ERR_NO_MEM);
        }
        dma2d_pool_config_t pool = { .pool_id = 0 };
        err = dma2d_acquire_pool(&pool, &s_Pool);
        if (err != ESP_OK)
        {
            return Fail("no 2D-DMA", err);
        }
        static dma2d_trans_config_t hold = {
            .tx_channel_num = 2,
            .rx_channel_num = 1,
            .on_job_picked = OnPicked,
        };
        err = dma2d_enqueue(s_Pool, &hold, s_Hold);
        if (err != ESP_OK)
        {
            return Fail("the 2D-DMA channels could not be asked for", err);
        }
    }
    // Picked at once when the channels are free, which at start-up they are.
    if (!s_Picked)
    {
        return false;
    }
    if (s_TxBg < 0 || s_TxFg < 0 || s_Rx < 0)
    {
        return Fail("the blender's 2D-DMA channels were not found", ESP_ERR_NOT_FOUND);
    }
    s_Ready = true;
    return true;
}

static void Describe(dma2d_descriptor_t* d, const void* buffer, uint32_t picW, uint32_t picH, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h, uint32_t pbyte)
{
    d->vb_size = h;
    d->hb_length = w;
    d->err_eof = 0;
    d->dma2d_en = 1;
    d->suc_eof = 1;
    d->owner = DMA2D_DESCRIPTOR_BUFFER_OWNER_DMA;
    d->va_size = picH;
    d->ha_length = picW;
    d->pbyte = pbyte;
    d->y = y;
    d->x = x;
    d->mode = DMA2D_DESCRIPTOR_BLOCK_RW_MODE_SINGLE;
    d->buffer = (void*)buffer;
    d->next = NULL;
}

// The bytes of a block's rows in a picture, out to whole cache lines of the
// memory it is in.
static void LinesOf(const void* buffer, uint32_t picW, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    uint32_t pixelBytes, uintptr_t* start, size_t* bytes)
{
    const size_t align = esp_ptr_external_ram(buffer) ? s_ExternalAlign : s_InternalAlign;
    const uintptr_t mask = align > 1 ? (uintptr_t)align - 1 : 0;
    const uintptr_t first = (uintptr_t)buffer + ((uintptr_t)y * picW + x) * pixelBytes;
    const uintptr_t last = (uintptr_t)buffer + ((uintptr_t)(y + h - 1) * picW + x + w) * pixelBytes;
    *start = first & ~mask;
    *bytes = (size_t)(((last + mask) & ~mask) - *start);
}

// Writes the rows of a block out of the cache to memory and, for the block
// the blender writes, drops them from the cache: the rows' whole span in one
// call. (A row at a time, for a block much narrower than its picture, was
// slower on the home demo: 2.5% of frames over 20 ms against 1.9%.)
static void SyncRows(const void* buffer, uint32_t picW, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                     uint32_t pixelBytes, bool invalidate)
{
    uintptr_t at = 0;
    size_t bytes = 0;
    LinesOf(buffer, picW, x, y, w, h, pixelBytes, &at, &bytes);
    esp_cache_msync((void*)at, bytes,
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M | (invalidate ? ESP_CACHE_MSYNC_FLAG_INVALIDATE : 0));
}

void DekiPpaFastSync(const void* pixels, uint32_t bytes)
{
    esp_cache_msync((void*)pixels, bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

bool DekiPpaFastBlend(const DekiPpaBlend* b)
{
    if (!s_Ready || s_Failed)
    {
        return false;
    }
    dma2d_dev_t* dma = DMA2D_LL_GET_HW(0);
    ppa_dev_t* ppa = PPA_LL_GET_HW;
    const ppa_blend_color_mode_t fgMode = b->sourceBytes == 4   ? PPA_BLEND_COLOR_MODE_ARGB8888
                                          : b->sourceBytes == 3 ? PPA_BLEND_COLOR_MODE_RGB888
                                                                : PPA_BLEND_COLOR_MODE_RGB565;
    const uint32_t fgBytes = b->sourceBytes;
    const uint32_t fgPbyte = b->sourceBytes == 4   ? DMA2D_DESCRIPTOR_PBYTE_4B0_PER_PIXEL
                             : b->sourceBytes == 3 ? DMA2D_DESCRIPTOR_PBYTE_3B0_PER_PIXEL
                                                   : DMA2D_DESCRIPTOR_PBYTE_2B0_PER_PIXEL;
    const ppa_blend_color_mode_t bgMode = b->rgb888 ? PPA_BLEND_COLOR_MODE_RGB888 : PPA_BLEND_COLOR_MODE_RGB565;
    const uint32_t bgBytes = b->rgb888 ? 3 : 2;
    const uint32_t bgPbyte = b->rgb888 ? DMA2D_DESCRIPTOR_PBYTE_3B0_PER_PIXEL : DMA2D_DESCRIPTOR_PBYTE_2B0_PER_PIXEL;

    dma2d_descriptor_t* bg = (dma2d_descriptor_t*)(s_Descs);
    dma2d_descriptor_t* fg = (dma2d_descriptor_t*)(s_Descs + DESC_SLOT);
    dma2d_descriptor_t* out = (dma2d_descriptor_t*)(s_Descs + 2 * DESC_SLOT);
    Describe(bg, b->target, b->targetWidth, b->targetHeight, b->x, b->y, b->width, b->height, bgPbyte);
    Describe(fg, b->source, b->sourceWidth, b->sourceHeight, b->sourceX, b->sourceY, b->width, b->height, fgPbyte);
    Describe(out, b->target, b->targetWidth, b->targetHeight, b->x, b->y, b->width, b->height, bgPbyte);
    esp_cache_msync(s_Descs, 3 * DESC_SLOT, ESP_CACHE_MSYNC_FLAG_DIR_C2M);

    // The blender reads and writes memory, not the cache: what the CPU drew
    // goes out to memory first, and the lines the blender writes are dropped
    // from the cache so they are read again from memory.
    if (!b->sourceInMemory)
    {
        SyncRows(b->source, b->sourceWidth, b->sourceX, b->sourceY, b->width, b->height, fgBytes, false);
    }
    SyncRows(b->target, b->targetWidth, b->x, b->y, b->width, b->height, bgBytes, true);

    // Each from a reset of the blender and of the channels, as the driver
    // starts each of its own: without the blender's, the first blend from
    // another pixel format than the one before never ended.
    ppa_ll_blend_reset(ppa);
    dma2d_ll_tx_stop(dma, s_TxBg);
    dma2d_ll_tx_stop(dma, s_TxFg);
    dma2d_ll_rx_stop(dma, s_Rx);
    dma2d_ll_tx_abort(dma, s_TxBg, true);
    dma2d_ll_tx_abort(dma, s_TxFg, true);
    dma2d_ll_rx_abort(dma, s_Rx, true);
    for (uint32_t spins = 0; spins < 100000u; spins++)
    {
        if (dma2d_ll_tx_is_reset_avail(dma, s_TxBg) && dma2d_ll_tx_is_reset_avail(dma, s_TxFg) &&
            dma2d_ll_rx_is_reset_avail(dma, s_Rx))
        {
            break;
        }
    }
    dma2d_ll_tx_reset_channel(dma, s_TxBg);
    dma2d_ll_tx_reset_channel(dma, s_TxFg);
    dma2d_ll_rx_reset_channel(dma, s_Rx);
    dma2d_ll_tx_abort(dma, s_TxBg, false);
    dma2d_ll_tx_abort(dma, s_TxFg, false);
    dma2d_ll_rx_abort(dma, s_Rx, false);

    dma2d_ll_rx_clear_interrupt_status(dma, s_Rx, UINT32_MAX);
    dma2d_ll_tx_clear_interrupt_status(dma, s_TxBg, UINT32_MAX);
    dma2d_ll_tx_clear_interrupt_status(dma, s_TxFg, UINT32_MAX);
    dma2d_ll_tx_set_desc_addr(dma, s_TxBg, (uint32_t)bg);
    dma2d_ll_tx_set_desc_addr(dma, s_TxFg, (uint32_t)fg);
    dma2d_ll_rx_set_desc_addr(dma, s_Rx, (uint32_t)out);
    dma2d_ll_tx_start(dma, s_TxBg);
    dma2d_ll_tx_start(dma, s_TxFg);
    dma2d_ll_rx_start(dma, s_Rx);

    // An RGB888 target has red first where the blender has blue. Every channel
    // is blended the same way, so it is left as it is, and the picture has red
    // first too: an RGB565 one, once it is swapped.
    ppa_ll_blend_set_rx_bg_color_mode(ppa, bgMode);
    ppa_ll_blend_enable_rx_bg_byte_swap(ppa, false);
    ppa_ll_blend_enable_rx_bg_rgb_swap(ppa, false);
    ppa_ll_blend_configure_rx_bg_alpha(ppa, PPA_ALPHA_FIX_VALUE, 255);
    ppa_ll_blend_set_rx_fg_color_mode(ppa, fgMode);
    ppa_ll_blend_enable_rx_fg_byte_swap(ppa, false);
    ppa_ll_blend_enable_rx_fg_rgb_swap(ppa, b->rgb888 && b->sourceBytes == 2);
    if (b->sourceAlpha)
    {
        // Each pixel's own alpha, times the fade's in 256ths when there is
        // one (at full strength the scale would be 256, one past its range).
        if (b->alpha == 255)
        {
            ppa_ll_blend_configure_rx_fg_alpha(ppa, PPA_ALPHA_NO_CHANGE, 0);
        }
        else
        {
            ppa_ll_blend_configure_rx_fg_alpha(ppa, PPA_ALPHA_SCALE, (b->alpha * 256u + 127u) / 255u);
        }
    }
    else
    {
        ppa_ll_blend_configure_rx_fg_alpha(ppa, PPA_ALPHA_FIX_VALUE, b->alpha);
    }
    ppa_ll_blend_set_tx_color_mode(ppa, bgMode);
    ppa_ll_blend_set_block_size(ppa, b->width, b->height);
    // No colour is keyed out: a range no colour is in.
    color_pixel_rgb888_data_t none = { .b = 0x00, .g = 0x00, .r = 0x00 };
    color_pixel_rgb888_data_t all = { .b = 0xFF, .g = 0xFF, .r = 0xFF };
    ppa_ll_blend_configure_rx_bg_ck_range(ppa, &all, &none);
    ppa_ll_blend_configure_rx_fg_ck_range(ppa, &all, &none);
    ppa_ll_blend_set_ck_default_rgb(ppa, &none);
    ppa_ll_blend_enable_ck_fg_bg_reverse(ppa, false);
    ppa_ll_blend_start(ppa, PPA_LL_BLEND_TRANS_MODE_BLEND);

    // Waited for here: a strip's worth is done in tens of microseconds, less
    // than a task switch and back.
    const int64_t deadline = esp_timer_get_time() + 100000;
    uint32_t ended = 0;
    for (uint32_t spins = 0;; spins++)
    {
        ended = dma->in_channel[s_Rx].in_int_raw.val & RX_ENDED;
        if (ended)
        {
            break;
        }
        if ((spins & 255u) == 255u && esp_timer_get_time() > deadline)
        {
            break;
        }
    }
    dma2d_ll_rx_clear_interrupt_status(dma, s_Rx, UINT32_MAX);
    if (!(ended & DMA2D_LL_EVENT_RX_SUC_EOF))
    {
        s_Failed = true;
        ppa_ll_blend_reset(ppa);
        ESP_LOGW(TAG, "a blend of %ux%u did not finish (after %u, status %x); fades stay on the CPU", (unsigned)b->width,
                 (unsigned)b->height, (unsigned)s_Done, (unsigned)ended);
        return false;
    }
    s_Done++;
    // The channels are idle again before they are started again.
    for (uint32_t spins = 0; spins < 100000u; spins++)
    {
        if (dma2d_ll_rx_is_fsm_idle(dma, s_Rx) && dma2d_ll_tx_is_fsm_idle(dma, s_TxBg) &&
            dma2d_ll_tx_is_fsm_idle(dma, s_TxFg))
        {
            break;
        }
    }
    return true;
}

#endif
