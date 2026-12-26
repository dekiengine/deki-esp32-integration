#include "ESPIDFSDCard.h"
#include "ESPIDFSDFileSystem.h"

#if defined(ESP32)
#include "driver/sdspi_host.h"
#include "sdkconfig.h"
#include "driver/sdmmc_host.h"
#include "driver/spi_common.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "sd_protocol_types.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#endif  // ESP32

#if defined(ESP32)
#include "esp_log.h"
#endif

namespace DekiEsp32
{

#if defined(ESP32)
static const char* TAG = "ESPIDFSD";
#endif

// ============================================================================
// ESPIDFSDCard
// ============================================================================

ESPIDFSDCard::ESPIDFSDCard()
{
}

ESPIDFSDCard::~ESPIDFSDCard()
{
    Shutdown();
}

void ESPIDFSDCard::Configure(const Deki::PackageConfig& config)
{
    m_PinCLK = config.GetPin("CLK", -1);
    m_PinCD = config.GetPin("CD", -1);

    m_AutoMount = config.GetBool("auto_mount", true);
    m_MountPoint = config.GetString("mount_point", "/sdcard");

    std::string modeStr = config.GetString("mode", "SPI");
    if (modeStr == "SDMMC4Bit")
    {
        m_Mode = DekiSdCard::SDCardMode::SDMMC4Bit;
        m_PinCMD = config.GetPin("CMD", -1);
        m_PinD0 = config.GetPin("D0", -1);
        m_PinD1 = config.GetPin("D1", -1);
        m_PinD2 = config.GetPin("D2", -1);
        m_PinD3 = config.GetPin("D3", -1);
        // Hertz, as the field name says, like deki-i2c.
        m_SdmmcFrequency = static_cast<uint32_t>(config.GetInt("sdmmcHz", 20000000));
    }
    else if (modeStr == "SDMMC1Bit")
    {
        m_Mode = DekiSdCard::SDCardMode::SDMMC1Bit;
        m_PinCMD = config.GetPin("CMD", -1);
        m_PinD0 = config.GetPin("D0", -1);
        m_SdmmcFrequency = static_cast<uint32_t>(config.GetInt("sdmmcHz", 20000000));
    }
    else
    {
        m_Mode = DekiSdCard::SDCardMode::SPI;
        m_PinMOSI = config.GetPin("MOSI", -1);
        m_PinMISO = config.GetPin("MISO", -1);
        m_PinCS = config.GetPin("CS", -1);

        m_SpiFrequency = static_cast<uint32_t>(config.GetInt("spiHz", 20000000));
    }
}

bool ESPIDFSDCard::Initialize()
{
    m_State = Deki::PackageState::Uninitialized;
    m_LastError.clear();

#if defined(ESP32)
    if (m_Mode == DekiSdCard::SDCardMode::SDMMC4Bit)
    {
        ESP_LOGI(TAG, "Initialize SDMMC 4-bit: CLK=%d, CMD=%d, D0=%d, D1=%d, D2=%d, D3=%d, CD=%d", m_PinCLK, m_PinCMD,
                 m_PinD0, m_PinD1, m_PinD2, m_PinD3, m_PinCD);

        if (m_PinCLK < 0 || m_PinCMD < 0 || m_PinD0 < 0 || m_PinD1 < 0 || m_PinD2 < 0 || m_PinD3 < 0)
        {
            m_LastError = "SDMMC 4-bit requires CLK, CMD, D0, D1, D2, and D3 pins";
            m_State = Deki::PackageState::Error;
            return false;
        }
    }
    else if (m_Mode == DekiSdCard::SDCardMode::SDMMC1Bit)
    {
        ESP_LOGI(TAG, "Initialize SDMMC 1-bit: CLK=%d, CMD=%d, D0=%d, CD=%d", m_PinCLK, m_PinCMD, m_PinD0, m_PinCD);

        if (m_PinCLK < 0 || m_PinCMD < 0 || m_PinD0 < 0)
        {
            m_LastError = "SDMMC 1-bit requires CLK, CMD, and D0 pins";
            m_State = Deki::PackageState::Error;
            return false;
        }
    }
    else
    {
        ESP_LOGI(TAG, "Initialize SPI: MOSI=%d, MISO=%d, CLK=%d, CS=%d, CD=%d, SPI=%d MHz", m_PinMOSI, m_PinMISO,
                 m_PinCLK, m_PinCS, m_PinCD, static_cast<int>(m_SpiFrequency / 1000000));

        if (m_PinCS < 0)
        {
            m_LastError = "CS pin not configured";
            m_State = Deki::PackageState::Error;
            return false;
        }

        if (m_PinMOSI >= 0 && m_PinMISO >= 0 && m_PinCLK >= 0)
        {
            spi_bus_config_t bus_cfg = {};
            bus_cfg.mosi_io_num = m_PinMOSI;
            bus_cfg.miso_io_num = m_PinMISO;
            bus_cfg.sclk_io_num = m_PinCLK;
            bus_cfg.quadwp_io_num = -1;
            bus_cfg.quadhd_io_num = -1;
            bus_cfg.max_transfer_sz = 4000;

            // The bus may already be up: on a handheld the card shares the
            // display's SPI bus, and the display driver set it up first. The
            // card is then one more device on it, and the driver arbitrates.
            // Only a bus this code owns is pre-conditioned below (which
            // bit-bangs the pins as GPIO and would cut the display off) and
            // freed on shutdown.
            esp_err_t ret = spi_bus_initialize(SPI2_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
            if (ret == ESP_ERR_INVALID_STATE)
            {
                ESP_LOGI(TAG, "SPI2 is already up (shared with another device); joining it");
                m_SpiHostSlot = SPI2_HOST;
                m_OwnsSpiBus = false;
            }
            else if (ret != ESP_OK)
            {
                m_LastError = "SPI bus initialization failed";
                m_State = Deki::PackageState::Error;
                ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(ret));
                return false;
            }
            else
            {
                // Ours. Free it for a moment: the pre-conditioning needs the
                // pins as plain GPIO.
                spi_bus_free(SPI2_HOST);
                m_OwnsSpiBus = true;
            }
        }

        if (m_PinMOSI >= 0 && m_PinMISO >= 0 && m_PinCLK >= 0 && m_OwnsSpiBus)
        {
            // SPI pre-conditioning: bit-bang 80+ clock pulses with CS HIGH, as
            // the SD Physical Layer Spec requires to reset the card's SPI state
            // machine. A card caught mid-transaction by an MCU reset can be
            // stuck waiting for clocks, and ESP-IDF's sdspi driver may not send
            // them (Arduino's SD.begin() does, in card.init()).
            {
                gpio_num_t cs = static_cast<gpio_num_t>(m_PinCS);
                gpio_num_t clk = static_cast<gpio_num_t>(m_PinCLK);
                gpio_num_t mosi = static_cast<gpio_num_t>(m_PinMOSI);

                gpio_set_direction(cs, GPIO_MODE_OUTPUT);
                gpio_set_direction(clk, GPIO_MODE_OUTPUT);
                gpio_set_direction(mosi, GPIO_MODE_OUTPUT);

                gpio_set_level(cs, 1);    // CS HIGH (deselected)
                gpio_set_level(mosi, 1);  // MOSI HIGH (0xFF)
                gpio_set_level(clk, 0);   // CLK idle low (SPI mode 0)

                vTaskDelay(pdMS_TO_TICKS(10));  // let the card's power settle

                // 80 full clock cycles at ~100 kHz
                for (int i = 0; i < 80; i++)
                {
                    gpio_set_level(clk, 1);
                    esp_rom_delay_us(5);
                    gpio_set_level(clk, 0);
                    esp_rom_delay_us(5);
                }

                ESP_LOGI(TAG, "SD card pre-conditioning complete (80 clocks with CS HIGH)");
            }
            // spi_bus_initialize gives these pins back to the SPI peripheral.

            spi_bus_config_t bus_cfg = {};
            bus_cfg.mosi_io_num = m_PinMOSI;
            bus_cfg.miso_io_num = m_PinMISO;
            bus_cfg.sclk_io_num = m_PinCLK;
            bus_cfg.quadwp_io_num = -1;
            bus_cfg.quadhd_io_num = -1;
            bus_cfg.max_transfer_sz = 4000;

            esp_err_t ret = spi_bus_initialize(SPI2_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
            if (ret != ESP_OK)
            {
                m_LastError = "SPI bus initialization failed";
                m_State = Deki::PackageState::Error;
                ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(ret));
                return false;
            }
            m_SpiHostSlot = SPI2_HOST;
        }
    }

    // Card detect pin, if any: input with pull-up
    if (m_PinCD >= 0)
    {
        gpio_set_direction(static_cast<gpio_num_t>(m_PinCD), GPIO_MODE_INPUT);
        gpio_set_pull_mode(static_cast<gpio_num_t>(m_PinCD), GPIO_PULLUP_ONLY);
    }
#endif

    m_Initialized = true;
    m_State = Deki::PackageState::Initialized;

    m_FileSystem = std::make_unique<ESPIDFSDFileSystem>(this);

    if (m_AutoMount)
    {
        if (!Mount())
        {
            // The package still counts as initialised: the card may not be
            // inserted yet.
        }
    }

    return true;
}

void ESPIDFSDCard::Shutdown()
{
    if (m_Initialized)
    {
        Unmount();
        m_FileSystem.reset();

#if defined(ESP32)
        if (m_Mode == DekiSdCard::SDCardMode::SPI && m_SpiHostSlot >= 0)
        {
            if (m_OwnsSpiBus)
            {
                spi_bus_free(static_cast<spi_host_device_t>(m_SpiHostSlot));
            }
            m_SpiHostSlot = -1;
            m_OwnsSpiBus = false;
        }
#endif

        m_Initialized = false;
    }
    m_State = Deki::PackageState::Disabled;
}

void ESPIDFSDCard::Update(float deltaTime)
{
    (void)deltaTime;

    // Card inserted or removed, by the card detect pin
    if (m_PinCD >= 0 && m_Initialized)
    {
        bool inserted = CheckCardDetect();

        if (inserted && m_CardState == DekiSdCard::SDCardState::NotMounted && m_AutoMount)
        {
            Mount();
        }
        else if (!inserted && m_CardState == DekiSdCard::SDCardState::Mounted)
        {
            Unmount();
        }
    }
}

bool ESPIDFSDCard::Mount()
{
    if (m_CardState == DekiSdCard::SDCardState::Mounted)
    {
        return true;
    }

    m_CardState = DekiSdCard::SDCardState::Mounting;
    m_LastError.clear();

#if defined(ESP32)
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed = false;
    mount_config.max_files = 5;
    mount_config.allocation_unit_size = 16 * 1024;

    esp_err_t ret;

    if (m_Mode == DekiSdCard::SDCardMode::SDMMC1Bit || m_Mode == DekiSdCard::SDCardMode::SDMMC4Bit)
    {
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        host.max_freq_khz = static_cast<int>(m_SdmmcFrequency / 1000);

        sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
        slot_config.clk = static_cast<gpio_num_t>(m_PinCLK);
        slot_config.cmd = static_cast<gpio_num_t>(m_PinCMD);
        slot_config.d0 = static_cast<gpio_num_t>(m_PinD0);
        // The card's lines need pull-ups; a board without its own gets the
        // chip's.
        slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
#if defined(CONFIG_IDF_TARGET_ESP32P4)
        // The ESP32-P4's first slot is wired to fixed pins (CLK 43, CMD 44,
        // D0 39); a card on them is on that slot. Its second, which takes
        // any pins, is where a board's Wi-Fi chip sits.
        if (m_PinCLK == 43 && m_PinCMD == 44 && m_PinD0 == 39)
        {
            host.slot = SDMMC_HOST_SLOT_0;
        }
#endif

        if (m_Mode == DekiSdCard::SDCardMode::SDMMC4Bit)
        {
            slot_config.width = 4;
            slot_config.d1 = static_cast<gpio_num_t>(m_PinD1);
            slot_config.d2 = static_cast<gpio_num_t>(m_PinD2);
            slot_config.d3 = static_cast<gpio_num_t>(m_PinD3);
            ESP_LOGI(TAG, "Mounting SD card SDMMC 4-bit (CLK=%d, CMD=%d, D0=%d, D1=%d, D2=%d, D3=%d)...", m_PinCLK,
                     m_PinCMD, m_PinD0, m_PinD1, m_PinD2, m_PinD3);
        }
        else
        {
            // With DEINIT_ARG a card that fails takes away its own slot alone.
            // Without it the Wi-Fi chip on the other one goes too.
            host.flags = SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_DEINIT_ARG;
            slot_config.width = 1;
            ESP_LOGI(TAG, "Mounting SD card SDMMC 1-bit (CLK=%d, CMD=%d, D0=%d)...", m_PinCLK, m_PinCMD, m_PinD0);
        }

        if (m_PinCD >= 0)
        {
            slot_config.cd = static_cast<gpio_num_t>(m_PinCD);
        }

        ret = esp_vfs_fat_sdmmc_mount(m_MountPoint.c_str(), &host, &slot_config, &mount_config, &m_Card);
    }
    else
    {
        sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
        slot_config.gpio_cs = static_cast<gpio_num_t>(m_PinCS);
        slot_config.host_id = static_cast<spi_host_device_t>(m_SpiHostSlot >= 0 ? m_SpiHostSlot : SPI2_HOST);

        if (m_PinCD >= 0)
        {
            slot_config.gpio_cd = static_cast<gpio_num_t>(m_PinCD);
        }

        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.max_freq_khz = static_cast<int>(m_SpiFrequency / 1000);

        ESP_LOGI(TAG, "Mounting SD card SPI (max %d KHz)...", host.max_freq_khz);
        ret = esp_vfs_fat_sdspi_mount(m_MountPoint.c_str(), &host, &slot_config, &mount_config, &m_Card);
    }

    if (ret == ESP_OK)
    {
        ESP_LOGI(TAG, "SD card mounted at %s", m_MountPoint.c_str());
        sdmmc_card_print_info(stdout, m_Card);
        m_CardState = DekiSdCard::SDCardState::Mounted;
        return true;
    }

    ESP_LOGE(TAG, "Mount failed: %s", esp_err_to_name(ret));
    m_Card = nullptr;
    m_CardState = DekiSdCard::SDCardState::Error;
    m_LastError = "Mount failed";
    return false;
#else
    // Not an ESP32: report success, for simulation in the editor.
    m_CardState = DekiSdCard::SDCardState::Mounted;
    return true;
#endif
}

void ESPIDFSDCard::Unmount()
{
    if (m_CardState != DekiSdCard::SDCardState::Mounted)
    {
        return;
    }

#if defined(ESP32)
    if (m_Card)
    {
        esp_vfs_fat_sdcard_unmount(m_MountPoint.c_str(), m_Card);
        ESP_LOGI(TAG, "SD card unmounted");
        m_Card = nullptr;
    }
#endif

    m_CardState = DekiSdCard::SDCardState::NotMounted;
}

bool ESPIDFSDCard::IsCardInserted() const
{
    if (m_PinCD >= 0)
    {
        return CheckCardDetect();
    }

    // No card detect pin: inserted if mounted
    return m_CardState == DekiSdCard::SDCardState::Mounted;
}

bool ESPIDFSDCard::CheckCardDetect() const
{
#if defined(ESP32)
    if (m_PinCD >= 0)
    {
        // Card detect pins are usually active LOW (pulled low with a card in).
        return gpio_get_level(static_cast<gpio_num_t>(m_PinCD)) == 0;
    }
#endif
    return true;  // no CD pin: assume a card
}

uint64_t ESPIDFSDCard::GetTotalBytes() const
{
    if (m_CardState != DekiSdCard::SDCardState::Mounted)
    {
        return 0;
    }

#if defined(ESP32)
    if (m_Card)
    {
        return static_cast<uint64_t>(m_Card->csd.capacity) * m_Card->csd.sector_size;
    }
#endif
    return 0;
}

uint64_t ESPIDFSDCard::GetFreeBytes() const
{
    if (m_CardState != DekiSdCard::SDCardState::Mounted)
    {
        return 0;
    }

#if defined(ESP32)
    uint64_t totalBytes = 0, freeBytes = 0;
    if (esp_vfs_fat_info(m_MountPoint.c_str(), &totalBytes, &freeBytes) == ESP_OK)
    {
        return freeBytes;
    }
#endif
    return 0;
}

Deki::IFileSystem* ESPIDFSDCard::GetFileSystem()
{
    if (m_CardState != DekiSdCard::SDCardState::Mounted)
    {
        return nullptr;
    }

    return m_FileSystem.get();
}

}  // namespace DekiEsp32
