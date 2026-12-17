#pragma once

#include "IDekiI2C.h"  // from deki-i2c

#include <cstdint>

namespace DekiEsp32::Sc2336
{

/// The SmartSens SC2336, a 2 megapixel MIPI-CSI sensor, set to give 1024x600
/// at 30 pictures a second: raw, 8 bits a pixel, over two lanes.
inline constexpr int kWidth = 1024;
inline constexpr int kHeight = 600;
inline constexpr int kLaneMbps = 288;
inline constexpr uint8_t kAddress = 0x30;

/// Whether one answers on this bus.
bool IsThere(DekiI2c::IDekiI2C& bus);

/// Sets it up, not yet sending pictures.
bool Configure(DekiI2c::IDekiI2C& bus);

bool SetSending(DekiI2c::IDekiI2C& bus, bool sending);

/// How much light a picture gets: for how many of the sensor's lines it
/// gathers it, and by how much what came in is multiplied.
struct Exposure
{
    // Shown for 1 to kMostLines lines of 33 microseconds
    int lines = 0;
    uint8_t analogGain = 0;
    // 128 for one, up to 255
    uint8_t fineGain = 128;

    bool operator==(const Exposure&) const = default;
};
inline constexpr int kMostLines = 990;
/// Brightness as lines times gain
inline constexpr float kLeast = 4.0f;
inline constexpr float kMost = 900.0f * 48.0f;

/// The settings for `brightness`. Indoors whole hundredths of a second, so
/// that lamps on 50 Hz mains make no bands, and gain only past the longest.
Exposure ExposureFor(float brightness);

/// The part of a picture that may be as bright as can be: a lamp, a window.
inline constexpr float kMostWhite = 0.08f;

/// By how much to multiply the brightness for the next picture, after one that
/// is `average` bright and whose brightest pixels, kMostWhite of them, are
/// `bright` or more, both 0 to 1. What is bright stays readable, like a
/// phone's screen in a dark room, and the rest is as bright as that allows. 1
/// when the picture is good.
float NextBrightness(float average, float bright);

bool SetExposure(DekiI2c::IDekiI2C& bus, const Exposure& exposure);

}  // namespace DekiEsp32::Sc2336
