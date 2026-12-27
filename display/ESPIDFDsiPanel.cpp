#include "ESPIDFDsiPanel.h"

#if __has_include("MipiDsi.h")

#include <deki/LogSystem.h>

#include "blit/P4DmaCopy.h"

#if defined(ESP32)
#include <esp_attr.h>
#include <esp_clk_tree.h>
#include <esp_err.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <sdkconfig.h>
#include <soc/soc_caps.h>
#if SOC_MIPI_DSI_SUPPORTED
#include <driver/ledc.h>
#include <esp_async_color_convert.h>
#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#endif
#endif

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <vector>

namespace DekiEsp32
{

#if defined(ESP32) && SOC_MIPI_DSI_SUPPORTED

namespace
{

/// The panel on DSI bus 0. The driver streams frame buffer after frame
/// buffer by DMA; at the end of each it starts the next from the buffer last
/// given to esp_lcd_panel_draw_bitmap and calls on_frame_buf_complete. So
/// after Show, the first such call is the end of the refresh that may still
/// have read the buffer shown before.
///
/// A 24-bit panel's pixels are swapped into its frame buffers by the 2D-DMA
/// (StartSwappedCopy). DSI has no setting for the order of a pixel's bytes.
class ESPIDFDsiPanel : public DekiDisplay::IDsiPanel
{
public:
    ~ESPIDFDsiPanel() override
    {
        if (m_Panel)
        {
            esp_lcd_panel_del(m_Panel);
        }
        if (m_IO)
        {
            esp_lcd_panel_io_del(m_IO);
        }
        if (m_Bus)
        {
            esp_lcd_del_dsi_bus(m_Bus);
        }
        if (m_Refreshed)
        {
            vSemaphoreDelete(m_Refreshed);
        }
        // Not with a swap still under way (WaitSwap gave up on it): it ends
        // with this semaphore.
        if (m_Swapper && esp_async_color_convert_uninstall(m_Swapper) != ESP_OK)
        {
            return;
        }
        if (m_Swapped)
        {
            vSemaphoreDelete(m_Swapped);
        }
    }

    bool Open(const DekiDisplay::DsiPanelConfig& config)
    {
        m_Width = config.width;
        m_Height = config.height;
        m_24Bit = config.pixels24Bit;
        m_PixelBytes = m_24Bit ? 3 : 2;

        esp_lcd_dsi_bus_config_t bus = {};
        bus.bus_id = 0;
        bus.num_data_lanes = config.dataLanes;
#if CONFIG_ESP32P4_SELECTS_REV_LESS_V3
        bus.phy_clk_src = MIPI_DSI_PHY_PLLREF_CLK_SRC_DEFAULT_LEGACY;  // chips before revision 3
#else
        bus.phy_clk_src = MIPI_DSI_PHY_PLLREF_CLK_SRC_DEFAULT;
#endif
        bus.lane_bit_rate_mbps = static_cast<float>(config.laneMbps);
        esp_err_t err = esp_lcd_new_dsi_bus(&bus, &m_Bus);
        if (err != ESP_OK)
        {
            DEKI_LOG_ERROR("ESPIDFDsiPanel: the DSI bus did not start (%s); is the DSI PHY's supply (LDO 3, 2.5 V) on?",
                           esp_err_to_name(err));
            return false;
        }

        esp_lcd_dbi_io_config_t dbi = {};
        dbi.virtual_channel = 0;
        dbi.lcd_cmd_bits = 8;
        dbi.lcd_param_bits = 8;
        err = esp_lcd_new_panel_io_dbi(m_Bus, &dbi, &m_IO);
        if (err != ESP_OK)
        {
            DEKI_LOG_ERROR("ESPIDFDsiPanel: no command interface on the DSI bus (%s)", esp_err_to_name(err));
            return false;
        }

        esp_lcd_dpi_panel_config_t dpi = {};
        dpi.virtual_channel = 0;
        dpi.dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT;
        dpi.dpi_clock_freq_mhz = static_cast<float>(config.pixelClockHz) / 1000000.0f;
        // The same in memory and on the link: chips before revision 3 have one
        // setting for both.
        dpi.in_color_format = m_24Bit ? LCD_COLOR_FMT_RGB888 : LCD_COLOR_FMT_RGB565;
        dpi.out_color_format = dpi.in_color_format;
        dpi.flags.disable_lp = config.highSpeedBlanking;
        dpi.num_fbs = config.frameBuffers < 1 ? 1 : (config.frameBuffers > 3 ? 3 : config.frameBuffers);
        dpi.video_timing.h_size = static_cast<uint32_t>(config.width);
        dpi.video_timing.v_size = static_cast<uint32_t>(config.height);
        dpi.video_timing.hsync_pulse_width = config.hsyncPulse;
        dpi.video_timing.hsync_back_porch = config.hBackPorch;
        dpi.video_timing.hsync_front_porch = config.hFrontPorch;
        dpi.video_timing.vsync_pulse_width = config.vsyncPulse;
        dpi.video_timing.vsync_back_porch = config.vBackPorch;
        dpi.video_timing.vsync_front_porch = config.vFrontPorch;
        err = esp_lcd_new_panel_dpi(m_Bus, &dpi, &m_Panel);
        if (err != ESP_OK)
        {
            DEKI_LOG_ERROR("ESPIDFDsiPanel: the video stream could not be set up (%s); %d frame buffer%s of %u KB "
                           "need PSRAM",
                           esp_err_to_name(err), static_cast<int>(dpi.num_fbs), dpi.num_fbs == 1 ? "" : "s",
                           static_cast<unsigned>(config.width * config.height * m_PixelBytes / 1024));
            return false;
        }
        // The refresh is the one asked for, whatever clock the chip makes
        // for the pixels: ESP-IDF divides its source by a whole number (51
        // MHz from 240 MHz is 48 MHz) but times each line on the DSI lanes'
        // clock, from the pixel clock asked for. Measured on the Elecrow
        // 9": 17 885 us a refresh over 1160 of them, where 51 MHz gives
        // 17 883 and 48 MHz would give 19 000. So no other clock is
        // reported (m_PixelClockHz stays 0), and frames are paced to the
        // panel's timing as written.

        void* fbs[3] = { nullptr, nullptr, nullptr };
        err = dpi.num_fbs == 3   ? esp_lcd_dpi_panel_get_frame_buffer(m_Panel, 3, &fbs[0], &fbs[1], &fbs[2])
              : dpi.num_fbs == 2 ? esp_lcd_dpi_panel_get_frame_buffer(m_Panel, 2, &fbs[0], &fbs[1])
                                 : esp_lcd_dpi_panel_get_frame_buffer(m_Panel, 1, &fbs[0]);
        if (err != ESP_OK || !fbs[0])
        {
            DEKI_LOG_ERROR("ESPIDFDsiPanel: the driver gave no frame buffer (%s)", esp_err_to_name(err));
            return false;
        }
        m_Buffers[0] = static_cast<uint8_t*>(fbs[0]);
        m_Buffers[1] = static_cast<uint8_t*>(fbs[1]);
        m_Buffers[2] = static_cast<uint8_t*>(fbs[2]);
        m_BufferCount = dpi.num_fbs;

        m_Refreshed = xSemaphoreCreateBinary();
        if (!m_Refreshed)
        {
            return false;
        }
        esp_lcd_dpi_panel_event_callbacks_t callbacks = {};
        callbacks.on_frame_buf_complete = &OnFrameBufferComplete;
        err = esp_lcd_dpi_panel_register_event_callbacks(m_Panel, &callbacks, this);
        if (err != ESP_OK)
        {
            DEKI_LOG_ERROR("ESPIDFDsiPanel: the refresh callback was refused (%s)", esp_err_to_name(err));
            return false;
        }
        return true;
    }

    bool Command(uint8_t cmd, const uint8_t* params, size_t n) override
    {
        return esp_lcd_panel_io_tx_param(m_IO, cmd, n > 0 ? params : nullptr, n) == ESP_OK;
    }

    bool Start() override
    {
        const esp_err_t err = esp_lcd_panel_init(m_Panel);
        if (err != ESP_OK)
        {
            DEKI_LOG_ERROR("ESPIDFDsiPanel: the video stream did not start (%s)", esp_err_to_name(err));
            return false;
        }
        return true;
    }

    int32_t GetFrameBufferCount() const override { return m_BufferCount; }

    uint8_t* GetFrameBuffer(int32_t index) const override
    {
        return index >= 0 && index < m_BufferCount ? m_Buffers[index] : nullptr;
    }

    bool Show(int32_t index) override
    {
        if (index < 0 || index >= m_BufferCount)
        {
            return false;
        }
        // The driver sees the buffer is its own: it writes the CPU's cache
        // back to memory and streams this buffer from the next refresh. A
        // refresh may end while it does, and the next start from either
        // buffer: while m_InShow is set, the callback counts both as sent.
        m_Previous.store(m_Queued.load(std::memory_order_relaxed), std::memory_order_relaxed);
        m_InShow.store(true, std::memory_order_release);
        m_Queued.store(index, std::memory_order_release);
        const esp_err_t err = esp_lcd_panel_draw_bitmap(m_Panel, 0, 0, m_Width, m_Height, m_Buffers[index]);
        m_InShow.store(false, std::memory_order_release);
        return err == ESP_OK;
    }

    uint32_t GetBusyMask() const override
    {
        return m_Sending.load(std::memory_order_acquire) | (1u << m_Queued.load(std::memory_order_acquire));
    }

    bool WaitRefresh(uint32_t timeoutMs) override
    {
        // A refresh that ended before this call is not the one waited for.
        xSemaphoreTake(m_Refreshed, 0);
        return xSemaphoreTake(m_Refreshed, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
    }

    uint32_t GetPixelClockHz() const override { return m_PixelClockHz; }

    bool GetFramesShown(uint64_t* frames, uint64_t* lastUs) const override
    {
        portENTER_CRITICAL(&m_CountLock);
        const uint64_t shown = m_FramesShown;
        const uint64_t at = m_LastShownUs;
        portEXIT_CRITICAL(&m_CountLock);
        if (frames)
        {
            *frames = shown;
        }
        if (lastUs)
        {
            *lastUs = at;
        }
        return true;
    }

    // The backlight on LEDC timer 0, channel 0, as Elecrow's own firmware
    // drives its panels' backlights: low-speed mode, 11 bits of duty.
    bool StartBacklightPwm(int32_t pin, uint32_t hz, bool invert) override
    {
        ledc_timer_config_t timer = {};
        timer.speed_mode = LEDC_LOW_SPEED_MODE;
        timer.duty_resolution = kBacklightBits;
        timer.timer_num = LEDC_TIMER_0;
        timer.freq_hz = hz;
        timer.clk_cfg = LEDC_AUTO_CLK;
        esp_err_t err = ledc_timer_config(&timer);
        if (err != ESP_OK)
        {
            DEKI_LOG_ERROR("ESPIDFDsiPanel: no PWM at %u Hz for the backlight (%s); it is switched on and off instead",
                           static_cast<unsigned>(hz), esp_err_to_name(err));
            return false;
        }
        ledc_channel_config_t channel = {};
        channel.gpio_num = pin;
        channel.speed_mode = LEDC_LOW_SPEED_MODE;
        channel.channel = LEDC_CHANNEL_0;
        channel.timer_sel = LEDC_TIMER_0;
        channel.duty = 0;
        channel.flags.output_invert = invert ? 1 : 0;
        err = ledc_channel_config(&channel);
        if (err != ESP_OK)
        {
            DEKI_LOG_ERROR("ESPIDFDsiPanel: the backlight's PWM channel did not start (%s)", esp_err_to_name(err));
            return false;
        }
        m_BacklightPwm = true;
        return true;
    }

    bool SetBacklightLevel(float level) override
    {
        if (!m_BacklightPwm)
        {
            return false;
        }
        const float clamped = level < 0.0f ? 0.0f : (level > 1.0f ? 1.0f : level);
        // Full duty is 2^bits: the pin then stays high.
        const uint32_t duty = static_cast<uint32_t>(clamped * static_cast<float>(1u << kBacklightBits) + 0.5f);
        return ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty) == ESP_OK &&
               ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0) == ESP_OK;
    }

    bool StartRowsCopy(int32_t index, int32_t y, int32_t rows, const uint8_t* src, int32_t srcStridePixels) override
    {
        if (m_24Bit || index < 0 || index >= m_BufferCount || y < 0 || rows <= 0 || y + rows > m_Height)
        {
            return false;
        }
        const size_t rowBytes = static_cast<size_t>(m_Width) * 2;
        // Left running: whole rows of the frame buffer, on whole cache lines.
        return m_Rows.Copy(src, static_cast<size_t>(srcStridePixels) * 2, m_Buffers[index] + static_cast<size_t>(y) * rowBytes,
                           rowBytes, rowBytes, rows, true) != QuadBlit::RectCopyResult::Refused;
    }

    bool Is24Bit() const override { return m_24Bit; }

    bool StartSwappedCopy(int32_t index, int32_t x, int32_t y, int32_t pixels, int32_t rows, const uint8_t* src,
                          int32_t srcStridePixels) override
    {
        if (!m_24Bit || index < 0 || index >= m_BufferCount || x < 0 || y < 0 || pixels <= 0 || rows <= 0 ||
            x + pixels > m_Width || y + rows > m_Height || srcStridePixels < pixels)
        {
            return false;
        }
        async_color_convert_request_t r = {};
        r.src_buffer = src;
        r.src_stride = static_cast<uint32_t>(srcStridePixels);
        // The rows from this one on only: the driver writes back the cache
        // over the whole picture it is given.
        r.dst_buffer = m_Buffers[index] + static_cast<size_t>(y) * static_cast<size_t>(m_Width) * 3;
        r.dst_stride = static_cast<uint32_t>(m_Width);
        r.dst_x = static_cast<uint32_t>(x);
        r.copy_width = static_cast<uint32_t>(pixels);
        r.copy_height = static_cast<uint32_t>(rows);
        r.src_color_format = ESP_COLOR_FOURCC_RGB24;
        r.dst_color_format = ESP_COLOR_FOURCC_BGR24;
        return StartSwap(r);
    }

    void WaitRowsCopy() override
    {
        WaitSwap();
        m_Rows.Wait(INT32_MAX);
        if (m_Shared)
        {
            m_Shared = false;
            Blit::RectEngine().Wait(INT32_MAX);
        }
    }

    bool StartPartsCopy(int32_t index, const RowPart* parts, int32_t count) override
    {
        if (index < 0 || index >= m_BufferCount || count <= 0)
        {
            return false;
        }
        // A part longer than a descriptor carries goes as several pieces.
        const int32_t piecePixels = m_24Bit ? 1344 : 2016;
        m_Pieces.clear();
        size_t bytes = 0;
        for (int32_t i = 0; i < count; ++i)
        {
            const RowPart& p = parts[i];
            if (p.x < 0 || p.y < 0 || p.pixels <= 0 || p.y >= m_Height || p.x + p.pixels > m_Width)
            {
                return false;
            }
            uint8_t* to =
                m_Buffers[index] + (static_cast<size_t>(p.y) * m_Width + static_cast<size_t>(p.x)) * m_PixelBytes;
            for (int32_t at = 0; at < p.pixels; at += piecePixels)
            {
                const int32_t n = std::min(piecePixels, p.pixels - at);
                m_Pieces.push_back(Blit::DmaEngine::Piece{ p.src + static_cast<size_t>(at) * m_PixelBytes,
                                                           to + static_cast<size_t>(at) * m_PixelBytes,
                                                           static_cast<uint32_t>(n * m_PixelBytes) });
            }
            bytes += static_cast<size_t>(p.pixels) * m_PixelBytes;
        }
        // A few pixels are there sooner by the CPU than the copy is set up.
        if (bytes < kPartsMinBytes)
        {
            return false;
        }
        WaitRowsCopy();
        const int32_t pieces = static_cast<int32_t>(m_Pieces.size());
        // A large one in two halves, by both of Deki's engines at once.
        const int32_t half = bytes >= kShareBytes ? pieces / 2 : 0;
        if (half > 0 &&
            Blit::RectEngine().CopyPieces(m_Pieces.data() + (pieces - half), half) != QuadBlit::RectCopyResult::Refused)
        {
            m_Shared = true;
            if (m_Rows.CopyPieces(m_Pieces.data(), pieces - half) != QuadBlit::RectCopyResult::Refused)
            {
                return true;
            }
            WaitRowsCopy();
            return false;
        }
        return m_Rows.CopyPieces(m_Pieces.data(), pieces) != QuadBlit::RectCopyResult::Refused;
    }

    bool CopyRowsBetween(int32_t from, int32_t to, int32_t y, int32_t rows) override
    {
        if (from < 0 || from >= m_BufferCount || to < 0 || to >= m_BufferCount || y < 0 || rows <= 0 ||
            y + rows > m_Height)
        {
            return false;
        }
        const size_t rowBytes = static_cast<size_t>(m_Width) * m_PixelBytes;
        const size_t at = static_cast<size_t>(y) * rowBytes;
        if (m_Rows.Copy(m_Buffers[from] + at, rowBytes, m_Buffers[to] + at, rowBytes, rowBytes, rows, true) ==
            QuadBlit::RectCopyResult::Refused)
        {
            return false;
        }
        m_Rows.Wait(INT32_MAX);
        return true;
    }

    bool CopyOut(int32_t from, int32_t x, int32_t y, int32_t pixels, int32_t rows, uint8_t* dst,
                 size_t dstStride) override
    {
        if (from < 0 || from >= m_BufferCount || x < 0 || y < 0 || pixels <= 0 || rows <= 0 || x + pixels > m_Width ||
            y + rows > m_Height)
        {
            return false;
        }
        if (m_24Bit)
        {
            if (dstStride % 3 != 0 || dstStride < static_cast<size_t>(pixels) * 3)
            {
                return false;
            }
            WaitRowsCopy();
            async_color_convert_request_t r = {};
            r.src_buffer = m_Buffers[from] + static_cast<size_t>(y) * static_cast<size_t>(m_Width) * 3;
            r.src_stride = static_cast<uint32_t>(m_Width);
            r.src_x = static_cast<uint32_t>(x);
            r.dst_buffer = dst;
            r.dst_stride = static_cast<uint32_t>(dstStride / 3);
            r.copy_width = static_cast<uint32_t>(pixels);
            r.copy_height = static_cast<uint32_t>(rows);
            r.src_color_format = ESP_COLOR_FOURCC_BGR24;
            r.dst_color_format = ESP_COLOR_FOURCC_RGB24;
            return StartSwap(r) && WaitSwap();
        }
        const size_t rowBytes = static_cast<size_t>(m_Width) * 2;
        const uint8_t* src = m_Buffers[from] + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 2;
        if (m_Rows.Copy(src, rowBytes, dst, dstStride, static_cast<size_t>(pixels) * 2, rows, false) ==
            QuadBlit::RectCopyResult::Refused)
        {
            return false;
        }
        m_Rows.Wait(INT32_MAX);
        return true;
    }

private:
    // Starts `r`, once the copy before it has ended. Its pictures are as high
    // as what is copied. False, having started nothing, when it cannot.
    bool StartSwap(async_color_convert_request_t& r)
    {
        WaitRowsCopy();
        if (m_SwapFailed)
        {
            return false;
        }
        if (!m_Swapper)
        {
            async_color_convert_config_t config = {};
            // One at a time, and one spare: the driver takes a transfer back
            // just after it has said that it ended.
            config.backlog = 2;
            m_Swapped = m_Swapped ? m_Swapped : xSemaphoreCreateBinary();
            const esp_err_t err =
                m_Swapped ? esp_async_color_convert_install_dma2d(&config, &m_Swapper) : ESP_ERR_NO_MEM;
            if (err != ESP_OK)
            {
                m_Swapper = nullptr;
                m_SwapFailed = true;
                DEKI_LOG_WARNING("ESPIDFDsiPanel: no 2D-DMA to swap pixels with (%s); the CPU does, slowly",
                                 esp_err_to_name(err));
                return false;
            }
        }
        r.src_height = r.copy_height;
        r.dst_height = r.copy_height;
        const esp_err_t err = esp_async_color_convert(m_Swapper, &r, &OnSwapped, this);
        if (err != ESP_OK)
        {
            m_SwapFailed = true;
            DEKI_LOG_WARNING("ESPIDFDsiPanel: the 2D-DMA took no swap (%s); the CPU does them from now on, slowly",
                             esp_err_to_name(err));
            return false;
        }
        m_Swapping = true;
        return true;
    }

    // Waits for the swap under way, if there is one. False when it did not
    // end: no other is started then.
    bool WaitSwap()
    {
        if (!m_Swapping)
        {
            return true;
        }
        m_Swapping = false;
        // A whole frame from PSRAM to PSRAM takes 40 ms.
        if (xSemaphoreTake(m_Swapped, pdMS_TO_TICKS(500)) == pdTRUE)
        {
            return true;
        }
        m_SwapFailed = true;
        DEKI_LOG_ERROR("ESPIDFDsiPanel: a swap by the 2D-DMA did not end; the CPU does them from now on, slowly");
        return false;
    }

    static bool IRAM_ATTR OnSwapped(async_color_convert_handle_t, async_color_convert_event_data_t*, void* ctx)
    {
        BaseType_t woken = pdFALSE;
        xSemaphoreGiveFromISR(static_cast<ESPIDFDsiPanel*>(ctx)->m_Swapped, &woken);
        return woken == pdTRUE;
    }

    // Swapping pixels for a 24-bit panel (StartSwap), started on first use.
    async_color_convert_handle_t m_Swapper = nullptr;
    // given at the end of a swap
    SemaphoreHandle_t m_Swapped = nullptr;
    bool m_Swapping = false;
    bool m_SwapFailed = false;

    static constexpr ledc_timer_bit_t kBacklightBits = LEDC_TIMER_11_BIT;

    // Strips and kept rows into the frame buffers, by DMA where the chip has
    // it (the P4), on a channel of their own.
    Blit::DmaEngine m_Rows{ "frame rows" };
    // StartPartsCopy's, kept for their memory
    std::vector<Blit::DmaEngine::Piece> m_Pieces;
    static constexpr size_t kPartsMinBytes = 4096;
    // From here a copy of parts is shared between two engines (m_Shared: the
    // other one has half of the copy running).
    static constexpr size_t kShareBytes = 128 * 1024;
    bool m_Shared = false;

    static bool IRAM_ATTR OnFrameBufferComplete(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void* ctx)
    {
        // A refresh ended, and the next began from the buffer shown last.
        auto* self = static_cast<ESPIDFDsiPanel*>(ctx);
        const int32_t queued = self->m_Queued.load(std::memory_order_acquire);
        uint32_t sending = 1u << queued;
        if (self->m_InShow.load(std::memory_order_acquire))
        {
            sending |= 1u << self->m_Previous.load(std::memory_order_relaxed);
        }
        self->m_Sending.store(sending, std::memory_order_release);
        if (queued != self->m_LastSent)
        {
            self->m_LastSent = queued;
            const uint64_t now = static_cast<uint64_t>(esp_timer_get_time());
            portENTER_CRITICAL_ISR(&self->m_CountLock);
            ++self->m_FramesShown;
            self->m_LastShownUs = now;
            portEXIT_CRITICAL_ISR(&self->m_CountLock);
        }
        BaseType_t woken = pdFALSE;
        xSemaphoreGiveFromISR(self->m_Refreshed, &woken);
        return woken == pdTRUE;
    }

    esp_lcd_dsi_bus_handle_t m_Bus = nullptr;
    esp_lcd_panel_io_handle_t m_IO = nullptr;
    esp_lcd_panel_handle_t m_Panel = nullptr;
    int32_t m_Width = 0;
    int32_t m_Height = 0;
    // The frame buffers hold 24 bits a pixel, and what they take.
    bool m_24Bit = false;
    int32_t m_PixelBytes = 2;
    uint8_t* m_Buffers[3] = { nullptr, nullptr, nullptr };
    int32_t m_BufferCount = 0;
    bool m_BacklightPwm = false;
    SemaphoreHandle_t m_Refreshed = nullptr;  // given at the end of every refresh
    // The buffer shown last (the next refresh sends it), the one before it
    // while a Show is under way, the ones being sent now (a bit each; buffer
    // 0 at start), and the last one counted as having gone up.
    std::atomic<int32_t> m_Queued{ 0 };
    std::atomic<int32_t> m_Previous{ 0 };
    std::atomic<bool> m_InShow{ false };
    std::atomic<uint32_t> m_Sending{ 1u };
    int32_t m_LastSent = 0;  // the interrupt's own
    // 64-bit values, which a 32-bit core cannot store at once: read and
    // written under a lock, the interrupt's side included.
    mutable portMUX_TYPE m_CountLock = portMUX_INITIALIZER_UNLOCKED;
    uint64_t m_FramesShown = 0;
    uint64_t m_LastShownUs = 0;
    // as the chip makes it; 0 when unknown
    uint32_t m_PixelClockHz = 0;
};

}  // namespace

std::unique_ptr<DekiDisplay::IDsiPanel> CreateESPIDFDsiPanel(const DekiDisplay::DsiPanelConfig& config)
{
    auto panel = std::make_unique<ESPIDFDsiPanel>();
    if (!panel->Open(config))
    {
        return nullptr;
    }
    return panel;
}

#else

std::unique_ptr<DekiDisplay::IDsiPanel> CreateESPIDFDsiPanel(const DekiDisplay::DsiPanelConfig&)
{
    DEKI_LOG_ERROR("ESPIDFDsiPanel: this chip has no MIPI-DSI (the ESP32-P4 has)");
    return nullptr;
}

#endif

}  // namespace DekiEsp32

#endif  // __has_include("MipiDsi.h")
