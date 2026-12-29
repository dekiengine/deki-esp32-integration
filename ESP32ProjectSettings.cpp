#include "ESP32ProjectSettings.h"

#include <deki/LogSystem.h>
#include <deki/ProjectSettings.h>
#include <deki/reflection/SettingsRegistry.h>

#include <algorithm>

#if defined(ESP32)
#include "blit/DualCoreRows.h"
#include "blit/P4PpaBlend.h"
#include "deki-rendering/QuadBlit.h"
#include <esp_heap_caps.h>
#endif

namespace DekiEsp32
{

DrawingChoices ReadDrawingChoices()
{
    DrawingChoices choices;
    int32_t megabytes = 6;
    if (const auto* settings = Deki::SettingsRegistry::Instance().Get<ESP32ProjectSettings>())
    {
        choices.bothCores = settings->drawOnBothCores;
        choices.hardwareFades = settings->hardwareFades;
        megabytes = settings->hardwareFadeMemoryMB;
    }
    else
    {
        // "ESP32" is the settings' section.
        bool on = true;
        if (Deki::ProjectSettings::ReadPackageSettingBool("ESP32", "drawOnBothCores", on))
        {
            choices.bothCores = on;
        }
        if (Deki::ProjectSettings::ReadPackageSettingBool("ESP32", "hardwareFades", on))
        {
            choices.hardwareFades = on;
        }
        Deki::ProjectSettings::ReadPackageSettingInt32("ESP32", "hardwareFadeMemoryMB", megabytes);
    }
    choices.fadeCopyBytes = static_cast<size_t>(std::clamp<int32_t>(megabytes, 0, 64)) * 1024u * 1024u;
    return choices;
}

bool ReadWifiPowerSaving()
{
    bool saving = true;
    if (const auto* settings = Deki::SettingsRegistry::Instance().Get<ESP32ProjectSettings>())
    {
        saving = settings->wifiPowerSaving;
    }
    else
    {
        Deki::ProjectSettings::ReadPackageSettingBool("ESP32", "wifiPowerSaving", saving);
    }
    return saving;
}

bool ReadRestartWhenFrozen()
{
    bool restart = true;
    if (const auto* settings = Deki::SettingsRegistry::Instance().Get<ESP32ProjectSettings>())
    {
        restart = settings->restartWhenFrozen;
    }
    else
    {
        Deki::ProjectSettings::ReadPackageSettingBool("ESP32", "restartWhenFrozen", restart);
    }
    return restart;
}

size_t FadeCopyBytes(size_t wanted, size_t psram, bool& fades)
{
    fades = psram >= 8u * 1024u * 1024u;
    return fades ? std::min(wanted, psram / 5u) : 0;
}

void ApplyDrawingChoices()
{
#if defined(ESP32)
    const DrawingChoices choices = ReadDrawingChoices();

    // ESP32-P4: large blits draw their lower rows on the other core
    // (blit/DualCoreRows.cpp).
    const bool bothCores = choices.bothCores && Blit::HasDualCoreRows();
    if (bothCores)
    {
        QuadBlit::RegisterParallelRows(&Blit::DualCoreRows, Blit::kDualCoreMinPixels);
        QuadBlit::RegisterSharedRows(&Blit::SharedCoreRows);
    }

    // ESP32-P4: faded pictures by its blender (blit/P4PpaBlend.cpp). A
    // picture faded in a colour, or with an alpha of its own, is blended
    // from a copy in PSRAM.
    bool fades = false;
    size_t copies = 0;
    if (choices.hardwareFades && Blit::HasPpaBlend())
    {
        // deki-alloc-ok: asks the size, allocates nothing
        const size_t psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
        copies = FadeCopyBytes(choices.fadeCopyBytes, psram, fades);
        if (fades)
        {
            QuadBlit::RegisterRectBlend(&Blit::PpaBlendRect, Blit::kPpaBlendMinPixels, copies, true);
        }
    }
    if (Blit::HasDualCoreRows() || Blit::HasPpaBlend())
    {
        DEKI_LOG_INFO("[ESP32] Drawing on %s; hardware fades %s (%u KB for copies)", bothCores ? "both cores" : "one core",
                      fades ? "on" : "off", static_cast<unsigned>(copies / 1024u));
    }
#endif
}

}
