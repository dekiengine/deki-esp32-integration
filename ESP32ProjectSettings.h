#pragma once

#include <cstddef>
#include <cstdint>
#include <deki/Engine.h>
#include <deki/reflection/Property.h>

namespace DekiEsp32
{

/// What an ESP32 build uses of its chip to draw, and how its Wi-Fi radio
/// rests, in the "ESP32" section of the editor's Project Settings panel. Read once on the board, when the
/// game starts; a board package gives its own values in its platform's
/// settings/packages/deki-esp32-hal.
DEKI_CATEGORY("Settings")
DEKI_SETTINGS_SECTION("ESP32")
class ESP32ProjectSettings : public Deki::Component
{
public:
    DEKI_TOOLTIP("Draw on both cores, on a chip that has two free for it (the ESP32-P4): large pictures and whole "
                 "strips are split between them, which suits a game that redraws most of the screen every frame. "
                 "Off, the game draws on one core and the other is left to Wi-Fi, sound and your own tasks. "
                 "The boot log says which a board uses.")
    DEKI_EXPORT
    bool drawOnBothCores = true;

    DEKI_TOOLTIP("Let the chip's pixel accelerator (the ESP32-P4's PPA) draw pictures that are partly see-through: "
                 "a fade costs about a fifth of what one core takes, and a third of what both do. On 24-bit screens "
                 "it also draws large 16-bit pictures. The colours are the same to within one step of a 16-bit "
                 "colour. It keeps two of the chip's three 2D-DMA send channels and one of its two "
                 "receive channels; turn it off if your own code needs them. Needs 8 MB of PSRAM or more.")
    DEKI_EXPORT
    bool hardwareFades = true;

    DEKI_TOOLTIP("PSRAM the hardware fades may use, in megabytes, for the copies of pictures that fade in a colour "
                 "or have see-through parts of their own (never more than a fifth of the PSRAM). A picture with "
                 "no room for its copy is faded by the processor. 0 keeps hardware fades to plain pictures.")
    DEKI_RANGE(0, 64)
    DEKI_EXPORT
    int32_t hardwareFadeMemoryMB = 6;

    DEKI_TOOLTIP("Let the Wi-Fi radio sleep between the router's beacons, which saves power on a battery. Off, the "
                 "radio stays awake: a reply comes about 100 ms sooner, and the device does not drop off the "
                 "network for seconds at a time when it misses beacons. Turn it off on a device that is plugged in.")
    DEKI_EXPORT
    bool wifiPowerSaving = true;

    DEKI_TOOLTIP("Restart the board by itself when it has been frozen for 10 seconds, as its reset button would. "
                 "Loading for longer than that is fine: only a board that has stopped altogether counts.")
    DEKI_EXPORT
    bool restartWhenFrozen = true;
};

/// ESP32ProjectSettings as this build has it.
struct DrawingChoices
{
    bool bothCores = true;
    bool hardwareFades = true;
    size_t fadeCopyBytes = 6u * 1024u * 1024u;
};

/// Reads them: the editor's from its panel, a board's from project_data.bin.
DrawingChoices ReadDrawingChoices();

/// Whether the Wi-Fi radio sleeps between beacons (Wi-Fi Power Saving). Read
/// when Wi-Fi starts.
bool ReadWifiPowerSaving();

/// Whether a frozen board restarts by itself (Restart When Frozen). Read when
/// the game starts.
bool ReadRestartWhenFrozen();

/// The bytes hardware fades get for copies: `wanted`, a fifth of `psram` at
/// most, and none (with no hardware fades at all, `fades` false) below 8 MB.
size_t FadeCopyBytes(size_t wanted, size_t psram, bool& fades);

/// On a board: gives QuadBlit the second core and the blender the settings
/// allow, and logs which. Called once the project's settings can be read.
void ApplyDrawingChoices();

}
