#include "ESP32Init.h"
#include "ESP32ProjectSettings.h"
#include "ESP32ScreenCapture.h"
#if defined(ESP32)
#include "power/FrozenRestart.h"
#include <deki/LogSystem.h>
#endif

// Global scope, matching ESP32Init.h - see the comment there.
void DekiESP32HALInitSystem()
{
    DekiEsp32::ApplyDrawingChoices();
    DekiEsp32::StartScreenCapture();
#if defined(ESP32)
    if (DekiEsp32::ReadRestartWhenFrozen())
    {
        if (DekiEsp32::StartFrozenRestart())
        {
            DEKI_LOG_INFO("[ESP32] Restarts by itself when frozen for %d s", DekiEsp32::kFrozenSeconds);
        }
        else
        {
            DEKI_LOG_WARNING("[ESP32] No timer left: the board will not restart by itself when frozen");
        }
    }
#endif
}

void DekiESP32HALShutdownSystem()
{
}
