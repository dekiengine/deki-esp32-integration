#pragma once

#include <cstdint>
#include <deki/SetupComponent.h>
#include <deki/reflection/Property.h>
#include "ESP32HALPackage.h"

namespace DekiEsp32
{

/// Looks for a MIPI-CSI camera at boot and makes it the game's
/// (`DekiCamera::Camera::GetCurrent()`). It stays off until the game starts
/// it.
///
/// For the ESP32-P4 with an SC2336 sensor, which the step finds over I2C: put
/// an I2C Bus step with the camera's pins before it, and one that turns on the
/// chip's 2.5 V for the MIPI lanes (ESP32 LDO, channel 3).
///
/// A board without one plugged in starts all the same: the game then finds no
/// camera. In the editor it does nothing.
DEKI_CATEGORY("ESP32 HAL")
DEKI_DESCRIPTION(
    "Looks for a MIPI-CSI camera (ESP32-P4, SC2336 sensor) at boot. The game turns it on when it needs it.")
class DEKI_ESP32_HAL_API ESP32CameraSetup : public Deki::SetupComponent
{
public:
    DEKI_EXPORT
    DEKI_TOOLTIP("The I2C bus the camera's sensor is on, as its I2C Bus step numbers it")
    DEKI_RANGE(0, 3)
    int32_t i2cPort = 1;

    void Setup(SetupCallback onComplete) override;
    const char* GetSetupName() const override { return "Camera"; }
};

}  // namespace DekiEsp32
