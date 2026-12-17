#include "ESP32CameraSetup.h"

#include <deki/LogSystem.h>

// deki-camera is optional: a board with a camera brings it.
#if defined(ESP32) && !defined(DEKI_EDITOR) && __has_include("Camera.h") && __has_include("IDekiCamera.h")
#include <soc/soc_caps.h>
#if SOC_MIPI_CSI_SUPPORTED && SOC_ISP_SUPPORTED
#define DEKI_ESP32_HAS_CAMERA 1
#include "camera/ESPIDFCamera.h"
#include "camera/Sc2336.h"
#include "Camera.h"   // from deki-camera
#include "DekiI2C.h"  // from deki-i2c
#endif
#endif

namespace DekiEsp32
{

void ESP32CameraSetup::Setup(SetupCallback onComplete)
{
#if defined(DEKI_ESP32_HAS_CAMERA)
    DekiI2c::IDekiI2C* bus = DekiI2c::DekiI2C::GetBus(i2cPort);
    if (!bus)
    {
        DEKI_LOG_ERROR("ESP32CameraSetup: no I2C bus %d: put its I2C Bus step before this one",
                       static_cast<int>(i2cPort));
    }
    else if (Sc2336::IsThere(*bus))
    {
        // Kept for the program's life, like the rest the boot scene starts
        static ESPIDFCamera s_Camera(*bus);
        DekiCamera::Camera::SetCurrent(&s_Camera);
        DEKI_LOG_INFO("ESP32CameraSetup: found an SC2336 camera");
    }
    else
    {
        DEKI_LOG_INFO("ESP32CameraSetup: no camera");
    }
#endif
    // A game without its camera runs all the same
    onComplete(true);
}

}  // namespace DekiEsp32
