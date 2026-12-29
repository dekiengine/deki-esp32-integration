// Package entry point of the deki-esp32-hal DLL: exports the standard Deki
// plugin interface so the editor can load it and find its ESP32 HAL
// components.

#include "ESP32HALPackage.h"
#include <deki/interop/Plugin.h>
#include "ESP32SerialSetup.h"
#include <deki/reflection/ComponentRegistry.h>
#include <deki/reflection/ComponentFactory.h>

#if defined(ESP32)
#include "ESP32MemoryProvider.h"
#include "ESP32FileSystem.h"
#include "ESP32TimeProvider.h"
#include <deki/providers/Memory.h>
#if defined(ESP32)
#include <esp_heap_caps.h>
#endif
#include <deki/providers/FileSystem.h>
#include <deki/Time.h>
#include "sd/ESPIDFSDCard.h"
#include "DekiSDCard.h"  // from deki-sdcard
#include "i2c/ESPIDFI2C.h"
#include "DekiI2C.h"  // from deki-i2c
// deki-spi and deki-display are optional: the board that uses them brings
// them (deki-lilygo-boards does for the T-Deck Plus).
#if __has_include("DekiSPI.h")
#define DEKI_ESP32_HAS_SPI 1
#include "spi/ESPIDFSPI.h"
#include "DekiSPI.h"  // from deki-spi
#endif
#if __has_include("PanelDisplay.h")
#define DEKI_ESP32_HAS_DISPLAY 1
#include "display/ESPIDFParallelBus.h"
#include "display/ESPIDFPresentWorker.h"
#endif
// An older deki-display has no DSI panel.
#if __has_include("MipiDsi.h")
#include <soc/soc_caps.h>
#if SOC_MIPI_DSI_SUPPORTED
#define DEKI_ESP32_HAS_DSI 1
#include "display/ESPIDFDsiPanel.h"
#endif
#endif
#include "gpio/ESPIDFGPIO.h"
#include "DekiGPIO.h"  // from deki-gpio
#include "uart/ESPIDFUART.h"
#include "DekiUART.h"  // from deki-uart
#include "i2s/ESPIDFI2S.h"
#include "DekiI2S.h"  // from deki-i2s
#include "blit/P4FetchRows.h"
#include "blit/P4IndexedRow.h"
#include "blit/P4UpscaleLoops.h"
#include "deki-rendering/Upscale.h"
#include "blit/S3PIEBlitKernels.h"
#include "blit/DualCoreRows.h"
#include "blit/P4DmaCopy.h"
#include "wifi/ESPIDFWiFi.h"
#include "DekiWiFi.h"  // from deki-wifi
#include "ble/ESPIDFBLE.h"
#include "DekiBLE.h"  // from deki-ble
#include "http/ESPIDFHttpClient.h"
#include "DekiHttp.h"  // from deki-http
#include "power/ESPIDFPower.h"
#include "usb/ESPIDFUsbHid.h"
#include "ethernet/ESPIDFEthernet.h"
#include <deki/providers/Power.h>
#endif

#if defined(ESP32)
#include <deki/Main.h>
#endif

extern void DekiESP32HALRegisterComponents();
extern int DekiESP32HALGetAutoComponentCount();
extern const Deki::ComponentMeta* DekiESP32HALGetAutoComponentMeta(int index);

namespace DekiEsp32
{

// Registers the ESP32 hardware backends at static-init time.
#if defined(ESP32)

namespace
{
struct ESP32BackendInit
{
    ESP32BackendInit()
    {
        Deki::Memory::SetBackend(new Deki::ESP32MemoryProvider());
        Deki::FileSystem::SetFileSystem(new Deki::ESP32FileSystem());
        Deki::Time::SetTimeProvider(std::make_unique<Deki::ESP32TimeProvider>());
        DekiSdCard::DekiSDCard::SetFactory([]() -> DekiSdCard::IDekiSDCard* { return new ESPIDFSDCard(); });
        DekiI2c::DekiI2C::SetFactory([]() -> DekiI2c::IDekiI2C* { return new ESPIDFI2C(); });
#if defined(DEKI_ESP32_HAS_SPI)
        DekiSpi::DekiSPI::SetFactory([]() -> DekiSpi::IDekiSPIBus* { return new ESPIDFSPIBus(); });
#endif
#if defined(DEKI_ESP32_HAS_DISPLAY)
        DekiDisplay::PanelDisplay::SetWorkerBackend(&ESPIDFPresentWorker());
        DekiDisplay::ParallelBus::SetFactory(&CreateESPIDFParallelBus);
#endif
#if defined(DEKI_ESP32_HAS_DSI)
        // Only on a chip with DSI: elsewhere a DSI Panel step finds no
        // factory and starts nothing, as in the editor.
        DekiDisplay::MipiDsi::SetFactory(&CreateESPIDFDsiPanel);
#endif
        DekiUart::DekiUART::SetFactory([]() -> DekiUart::IDekiUART* { return new ESPIDFUART(); });
        DekiI2s::DekiI2S::SetFactory([]() -> DekiI2s::IDekiI2S* { return new ESPIDFI2S(); });

        // Pins: one for the whole chip, like WiFi below.
        static ESPIDFGPIO s_Gpio;
        s_Gpio.Initialize();
        DekiGpio::DekiGPIO::SetCurrent(&s_Gpio);

#if defined(DEKI_ESP32_HAS_USB_HID)
        // USB keyboards and mice. Started by their boot step.
        DekiInput::UsbHidHost::SetCurrent(ESPIDFUsbHid());
#endif

#if defined(DEKI_ESP32_HAS_ETHERNET)
        // Wired network. Started by its boot step.
        DekiEthernet::EthernetPort::SetCurrent(ESPIDFEthernet());
#endif

        // WiFi: one active driver. Like the rest of this block, it is never
        // freed.
        static ESPIDFWiFi s_WiFi;
        s_WiFi.Initialize();
        DekiWifi::DekiWiFi::SetCurrent(&s_WiFi);

        // BLE: one active driver, on NimBLE. Never freed, like WiFi.
        static ESPIDFBLE s_BLE;
        s_BLE.Initialize();
        DekiBle::DekiBLE::SetCurrent(&s_BLE);

        // HTTP: the ESP-IDF client behind deki-http's facade. Consumers
        // (location and weather providers) reach it through DekiHttp::Get /
        // PostJson, never through the concrete type.
        static ESPIDFHttpClient s_Http;
        DekiHttp::SetCurrent(&s_Http);

        // Power: the light-sleep driver. The app sets idle timeout and wake
        // GPIO at run time through Deki::Power::GetCurrent()->Set*.
        static ESPIDFPower s_Power;
        s_Power.Initialize();
        Deki::Power::SetCurrent(&s_Power);

#if defined(CONFIG_IDF_TARGET_ESP32S3)
        // S3 PIE SIMD blit kernels. See blit/S3PIEBlitKernels.cpp. (A PIE
        // blend kernel was tried and dropped: in the demo's menu on a
        // T-Display S3 AMOLED it was slower than QuadBlit's scalar loop,
        // which reads a clear pixel's alpha and moves on, where the kernel
        // first gathers eight 3-byte pixels.)
        QuadBlit::RegisterKernel(QuadBlit::KernelOp::RGB565CopyRow, &DekiEsp32::Blit::S3PIERGB565CopyRow);
#endif
#if defined(CONFIG_IDF_TARGET_ESP32P4)
        // A picture made from some of its pixels, eight at a time
        // (blit/P4UpscaleLoops.cpp).
        DekiRendering::SetUpscaleLoops(
            { &DekiEsp32::Blit::P4UpscaleRow, &DekiEsp32::Blit::P4UpscaleQuarter,
              &DekiEsp32::Blit::P4UpscalePack, &DekiEsp32::Blit::P4UpscaleFill,
              &DekiEsp32::Blit::P4UpscaleRepeat });
#endif
#if defined(CONFIG_IDF_TARGET_ESP32P4)
        // Pictures with a palette, sixteen pixels at a time
        // (blit/P4IndexedRow.cpp).
        QuadBlit::RegisterIndexedRow(&DekiEsp32::Blit::P4IndexedRow);
        // A large picture's next rows come by DMA (blit/P4FetchRows.cpp).
        QuadBlit::RegisterFetchRows(&DekiEsp32::Blit::FetchRows, &DekiEsp32::Blit::FetchWait,
                                    DekiEsp32::Blit::kFetchMinBytes);
#endif
        // The second core and the blender are the project's to choose:
        // ApplyDrawingChoices, once its settings can be read (ESP32Init.cpp).
        // ESP32-P4: large plain copies by DMA (blit/P4DmaCopy.cpp).
        if (DekiEsp32::Blit::HasDmaRectCopy())
        {
            QuadBlit::RegisterRectCopy(&DekiEsp32::Blit::DmaCopyRect, &DekiEsp32::Blit::DmaCopyWait,
                                       DekiEsp32::Blit::kDmaCopyMinPixels);
            // With PSRAM to spare, sprites keep a scaled copy of every frame
            // they are drawn in: drawn 1:1 from it, a 2x sprite costs a
            // third of drawing it scaled (the Elecrow 9", 32 MB: Tiny Farm
            // from 52 to 56.5 fps in strips). A quarter of the PSRAM, so a
            // copy (at most a quarter of that) can be a whole screen: a
            // full-screen gradient on the 9" went from 42 to 56 fps.
#if defined(ESP32)
            const size_t psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);  // deki-alloc-ok: asks the size, allocates nothing
            if (psram >= 8u * 1024u * 1024u)
            {
                QuadBlit::SetScaledCacheLimits(psram / 4u, 256);
            }
#endif
        }
    }
};
static ESP32BackendInit s_Esp32Init;
}  // namespace

// The exports below are C symbols at global scope; the package's own
// registration helpers and statics live in its namespace.
using namespace DekiEsp32;

extern "C" void app_main(void)
{
    Deki::Main();
}

#endif  // ESP32
}  // namespace DekiEsp32

#ifdef DEKI_EDITOR

// Set once registered, so a second call does not register twice.
static bool s_ESP32HALRegistered = false;

extern "C"
{
    /// Registers the package's components once and returns how many there are.
    DEKI_ESP32_HAL_API int DekiESP32HALEnsureRegistered(void)
    {
        if (s_ESP32HALRegistered)
        {
            return ::DekiESP32HALGetAutoComponentCount();
        }
        s_ESP32HALRegistered = true;

        // Generated: registers every ESP32 HAL component with ComponentRegistry and ComponentFactory.
        ::DekiESP32HALRegisterComponents();

        return ::DekiESP32HALGetAutoComponentCount();
    }

    // =============================================================================
    // Plugin metadata, for loading as a DLL
    // =============================================================================

    DEKI_PLUGIN_API const char* DekiPluginGetName(void)
    {
        return "Deki ESP32 HAL Package";
    }

    DEKI_PLUGIN_API const char* DekiPluginGetVersion(void)
    {
#ifdef DEKI_PACKAGE_VERSION
        return DEKI_PACKAGE_VERSION;
#else
        return "0.0.0-dev";
#endif
    }

    DEKI_PLUGIN_API int DekiPluginInit(void)
    {
        return 0;
    }

    DEKI_PLUGIN_API void DekiPluginShutdown(void)
    {
        s_ESP32HALRegistered = false;
    }

    DEKI_PLUGIN_API int DekiPluginGetComponentCount(void)
    {
        return ::DekiESP32HALGetAutoComponentCount();
    }

    DEKI_PLUGIN_API const Deki::ComponentMeta* DekiPluginGetComponentMeta(int index)
    {
        return ::DekiESP32HALGetAutoComponentMeta(index);
    }

    DEKI_PLUGIN_API void DekiPluginRegisterComponents(void)
    {
        DekiESP32HALEnsureRegistered();
    }

    // =============================================================================
    // Package-specific API, named so linked DLLs do not clash
    // =============================================================================

    DEKI_ESP32_HAL_API const char* DekiESP32HALGetName(void)
    {
        return "ESP32 HAL";
    }

}  // extern "C"

#else  // !DEKI_EDITOR

// Runtime builds register components through static initializers or explicit
// calls from the application.

#endif  // DEKI_EDITOR
