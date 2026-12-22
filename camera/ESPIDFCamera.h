#pragma once

// deki-camera is optional: a board with a camera brings it.
#if __has_include("IDekiCamera.h")

#include "IDekiCamera.h"  // from deki-camera
#include "IDekiI2C.h"     // from deki-i2c

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace DekiEsp32
{

/// A MIPI-CSI camera on the ESP32-P4: the sensor's raw picture goes through
/// the chip's own picture processor, which makes it RGB565 in PSRAM with no
/// work for the processor. How bright and which white are kept here, from a
/// few of each picture's pixels.
///
/// Its three pictures take 3.5 MB of PSRAM while it is on.
///
/// Beside a MIPI-DSI display, call Start on the core that started the display:
/// the two share a DMA interrupt, and ESP-IDF gives it to one core only.
class ESPIDFCamera : public DekiCamera::IDekiCamera
{
public:
    /// `bus` is the one the sensor listens on.
    explicit ESPIDFCamera(DekiI2c::IDekiI2C& bus);
    ~ESPIDFCamera() override;

    const char* GetPackageId() const override { return "esp32-camera"; }
    const char* GetPackageName() const override { return "Camera (ESP-IDF)"; }
    void Configure(const Deki::PackageConfig&) override {}
    bool Initialize() override { return true; }
    void Shutdown() override { Stop(); }
    void Update(float) override {}
    Deki::PackageState GetState() const override { return Deki::PackageState::Initialized; }
    const char* GetLastError() const override { return m_LastError.c_str(); }

    bool Start() override;
    void Stop() override;
    bool IsRunning() const override { return m_Running != nullptr; }
    int GetWidth() const override;
    int GetHeight() const override;
    std::span<const uint16_t> Take() override;

private:
    // What is there only while it is on, with ESP-IDF's types
    struct Running;

    void FollowLight(std::span<const uint16_t> picture);

    DekiI2c::IDekiI2C& m_Bus;
    std::unique_ptr<Running> m_Running;
    std::string m_LastError;
    // Kept while it is off: the light is likely the same next time
    float m_Brightness = 900.0f;
    float m_Red = 1.6f;
    float m_Blue = 1.6f;
};

}  // namespace DekiEsp32

#endif
