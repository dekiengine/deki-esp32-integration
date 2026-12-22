#include "ESPIDFCamera.h"

#if __has_include("IDekiCamera.h") && defined(ESP32)
#include <soc/soc_caps.h>
#if SOC_MIPI_CSI_SUPPORTED && SOC_ISP_SUPPORTED

#include "Sc2336.h"

#include <deki/LogSystem.h>

#include <driver/isp.h>
#include <driver/isp_ccm.h>
#include <esp_attr.h>
#include <esp_cache.h>
#include <esp_cam_ctlr.h>
#include <esp_cam_ctlr_csi.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace DekiEsp32
{

namespace
{
constexpr size_t kPixels = static_cast<size_t>(Sc2336::kWidth) * Sc2336::kHeight;
constexpr size_t kBytes = kPixels * sizeof(uint16_t);

// Three pictures: one the camera is filling, one full, one the game has. The
// camera's interrupt and Take pass them to each other.
struct Pictures
{
    std::array<uint16_t*, 3> pixels{};
    int filling = -1;
    int full = -1;
    int taken = -1;
    portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;

    Pictures() = default;
    Pictures(const Pictures&) = delete;
    Pictures& operator=(const Pictures&) = delete;
    ~Pictures()
    {
        for (uint16_t* p : pixels)
        {
            heap_caps_free(p);
        }
    }
};

// Where the next picture goes. The one before it is done by now, and
// OnFinished says so right after this.
bool IRAM_ATTR OnNext(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* next, void* user)
{
    auto& p = *static_cast<Pictures*>(user);
    portENTER_CRITICAL_ISR(&p.lock);
    int free = 0;
    while (free == p.filling || free == p.taken)
    {
        ++free;
    }
    if (free == p.full)
    {
        // Nobody took it, and a newer one is there
        p.full = -1;
    }
    next->buffer = p.pixels[free];
    next->buflen = kBytes;
    if (p.filling >= 0)
    {
        p.full = p.filling;
    }
    p.filling = free;
    portEXIT_CRITICAL_ISR(&p.lock);
    return false;
}

bool IRAM_ATTR OnFinished(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t*, void*)
{
    return false;
}

esp_isp_ccm_config_t WhiteBalance(float red, float blue)
{
    esp_isp_ccm_config_t config = {};
    config.matrix[0][0] = red;
    config.matrix[1][1] = 1.0f;
    config.matrix[2][2] = blue;
    config.saturation = true;
    return config;
}
}  // namespace

struct ESPIDFCamera::Running
{
    Pictures pictures;
    esp_cam_ctlr_handle_t receiver = nullptr;
    isp_proc_handle_t processor = nullptr;
    bool receiverOn = false;
    bool receiving = false;
    bool processorOn = false;
    bool balanceOn = false;
    // Pictures to let by before the light is looked at again: those on their
    // way were taken with the settings before
    int settling = 0;

    esp_err_t Begin(float red, float blue);

    // In internal RAM: the interrupt reads it, and where that runs with the
    // cache off (CONFIG_CAM_CTLR_MIPI_CSI_ISR_CACHE_SAFE) ESP-IDF refuses
    // anything else. Plain new gives PSRAM once internal RAM is low.
    static void* operator new(size_t size) noexcept
    {
        return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    static void operator delete(void* p) { heap_caps_free(p); }

    Running() = default;
    Running(const Running&) = delete;
    Running& operator=(const Running&) = delete;
    ~Running()
    {
        if (receiving)
        {
            esp_cam_ctlr_stop(receiver);
        }
        if (receiverOn)
        {
            esp_cam_ctlr_disable(receiver);
        }
        if (balanceOn)
        {
            esp_isp_ccm_disable(processor);
        }
        if (processorOn)
        {
            esp_isp_disable(processor);
        }
        if (processor)
        {
            esp_isp_del_processor(processor);
        }
        if (receiver)
        {
            esp_cam_ctlr_del(receiver);
        }
    }
};

esp_err_t ESPIDFCamera::Running::Begin(float red, float blue)
{
    for (uint16_t*& p : pictures.pixels)
    {
        // A whole cache line each side, as the camera writes past the cache
        constexpr size_t kLine = 128;
        p = static_cast<uint16_t*>(heap_caps_aligned_calloc(kLine, 1, kBytes, MALLOC_CAP_SPIRAM));
        if (!p)
        {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_cam_ctlr_csi_config_t csi = {};
    csi.h_res = Sc2336::kWidth;
    csi.v_res = Sc2336::kHeight;
    csi.data_lane_num = 2;
    csi.lane_bit_rate_mbps = Sc2336::kLaneMbps;
    // What comes out of the picture processor, which sits before this: it makes
    // the colours. This could convert too, but only from chip revision 3.0 on,
    // and refuses two different formats before that.
    csi.input_data_color_type = CAM_CTLR_COLOR_RGB565;
    csi.output_data_color_type = CAM_CTLR_COLOR_RGB565;
    csi.queue_items = 1;
    // OnNext always has one
    csi.bk_buffer_dis = true;
    esp_err_t err = esp_cam_new_csi_ctlr(&csi, &receiver);
    if (err != ESP_OK)
    {
        return err;
    }
    esp_cam_ctlr_evt_cbs_t events = {};
    events.on_get_new_trans = OnNext;
    events.on_trans_finished = OnFinished;
    err = esp_cam_ctlr_register_event_callbacks(receiver, &events, &pictures);
    if (err != ESP_OK)
    {
        return err;
    }
    err = esp_cam_ctlr_enable(receiver);
    receiverOn = err == ESP_OK;
    if (err != ESP_OK)
    {
        return err;
    }

    esp_isp_processor_cfg_t isp = {};
    isp.clk_hz = 80 * 1000 * 1000;
    isp.input_data_source = ISP_INPUT_DATA_SOURCE_CSI;
    isp.input_data_color_type = ISP_COLOR_RAW8;
    isp.output_data_color_type = ISP_COLOR_RGB565;
    isp.h_res = Sc2336::kWidth;
    isp.v_res = Sc2336::kHeight;
    isp.bayer_order = COLOR_RAW_ELEMENT_ORDER_BGGR;
    err = esp_isp_new_processor(&isp, &processor);
    if (err != ESP_OK)
    {
        return err;
    }
    err = esp_isp_enable(processor);
    processorOn = err == ESP_OK;
    if (err != ESP_OK)
    {
        return err;
    }
    const esp_isp_ccm_config_t balance = WhiteBalance(red, blue);
    err = esp_isp_ccm_configure(processor, &balance);
    if (err != ESP_OK)
    {
        return err;
    }
    err = esp_isp_ccm_enable(processor);
    balanceOn = err == ESP_OK;
    if (err != ESP_OK)
    {
        return err;
    }
    err = esp_cam_ctlr_start(receiver);
    receiving = err == ESP_OK;
    return err;
}

ESPIDFCamera::ESPIDFCamera(DekiI2c::IDekiI2C& bus)
    : m_Bus(bus)
{
}

ESPIDFCamera::~ESPIDFCamera()
{
    Stop();
}

int ESPIDFCamera::GetWidth() const
{
    return Sc2336::kWidth;
}

int ESPIDFCamera::GetHeight() const
{
    return Sc2336::kHeight;
}

bool ESPIDFCamera::Start()
{
    if (m_Running)
    {
        return true;
    }
    m_LastError.clear();
    auto running = std::make_unique<Running>();
    if (const esp_err_t err = running ? running->Begin(m_Red, m_Blue) : ESP_ERR_NO_MEM; err != ESP_OK)
    {
        m_LastError = std::string("the chip's camera input did not start: ") + esp_err_to_name(err);
    }
    else if (!Sc2336::Configure(m_Bus) || !Sc2336::SetExposure(m_Bus, Sc2336::ExposureFor(m_Brightness)) ||
             !Sc2336::SetSending(m_Bus, true))
    {
        m_LastError = "the sensor does not answer";
    }
    if (!m_LastError.empty())
    {
        DEKI_LOG_ERROR("ESPIDFCamera: %s", m_LastError.c_str());
        return false;
    }
    m_Running = std::move(running);
    return true;
}

void ESPIDFCamera::Stop()
{
    if (!m_Running)
    {
        return;
    }
    // Its last picture comes to an end before the receiver goes
    Sc2336::SetSending(m_Bus, false);
    vTaskDelay(pdMS_TO_TICKS(40));
    m_Running.reset();
}

std::span<const uint16_t> ESPIDFCamera::Take()
{
    if (!m_Running)
    {
        return {};
    }
    Pictures& p = m_Running->pictures;
    portENTER_CRITICAL(&p.lock);
    const int newest = std::exchange(p.full, -1);
    if (newest >= 0)
    {
        p.taken = newest;
    }
    portEXIT_CRITICAL(&p.lock);
    if (newest < 0)
    {
        return {};
    }
    // What the cache still has is from the picture before
    esp_cache_msync(p.pixels[newest], kBytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    const std::span<const uint16_t> picture(p.pixels[newest], kPixels);
    FollowLight(picture);
    return picture;
}

void ESPIDFCamera::FollowLight(std::span<const uint16_t> picture)
{
    if (m_Running->settling > 0)
    {
        --m_Running->settling;
        return;
    }
    // The middle half each way, where what one holds up to it is
    constexpr int kStep = 12;
    float red = 0.0f;
    float green = 0.0f;
    float blue = 0.0f;
    std::array<int, 64> greens{};
    float count = 0.0f;
    for (int y = Sc2336::kHeight / 4; y < Sc2336::kHeight * 3 / 4; y += kStep)
    {
        const uint16_t* row = picture.data() + static_cast<size_t>(y) * Sc2336::kWidth;
        for (int x = Sc2336::kWidth / 4; x < Sc2336::kWidth * 3 / 4; x += kStep)
        {
            const uint16_t pixel = row[x];
            red += static_cast<float>(pixel >> 11) / 31.0f;
            green += static_cast<float>(pixel >> 5 & 0x3F) / 63.0f;
            blue += static_cast<float>(pixel & 0x1F) / 31.0f;
            ++greens[pixel >> 5 & 0x3F];
            count += 1.0f;
        }
    }
    red /= count;
    green /= count;
    blue /= count;
    // Where the brightest of them begin
    int bright = 63;
    for (int more = greens[63]; bright > 0 && static_cast<float>(more) < count * Sc2336::kMostWhite;)
    {
        more += greens[--bright];
    }

    constexpr float kDark = 0.02f;
    bool changed = false;
    if (const float step = Sc2336::NextBrightness(green, static_cast<float>(bright) / 63.0f); step != 1.0f)
    {
        const float brightness = std::clamp(m_Brightness * step, Sc2336::kLeast, Sc2336::kMost);
        if (brightness != m_Brightness)
        {
            m_Brightness = brightness;
            changed = Sc2336::SetExposure(m_Bus, Sc2336::ExposureFor(m_Brightness));
        }
    }
    // Most rooms come to grey taken all together: what is not is the light's
    // colour. Slowly, as something colourful may be in front of it.
    if (green > 0.08f && green < 0.85f)
    {
        constexpr float kPart = 0.25f;
        constexpr float kMostBalance = 3.5f;
        const auto follow = [&](float& gain, float seen)
        {
            const float wanted = std::clamp(gain * green / std::max(seen, kDark), 0.8f, kMostBalance);
            const float next = gain + (wanted - gain) * kPart;
            const bool moves = std::abs(next - gain) > 0.02f;
            gain = moves ? next : gain;
            return moves;
        };
        const bool redMoves = follow(m_Red, red);
        const bool blueMoves = follow(m_Blue, blue);
        if (redMoves || blueMoves)
        {
            const esp_isp_ccm_config_t balance = WhiteBalance(m_Red, m_Blue);
            changed |= esp_isp_ccm_configure(m_Running->processor, &balance) == ESP_OK;
        }
    }
    m_Running->settling = changed ? 2 : 0;
}

}  // namespace DekiEsp32

#endif
#endif
