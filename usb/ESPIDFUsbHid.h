#pragma once

// USB keyboards and mice on the ESP32-P4's high-speed USB port, over
// Espressif's USB host library. The build brings that library in only for a
// game with a USB Keyboard and Mouse step (ESPIDFBuilder), and only then is
// there a driver.

#if defined(ESP32) && __has_include("UsbHidHost.h") && __has_include(<usb/hid_host.h>)
#include <sdkconfig.h>
#if defined(CONFIG_IDF_TARGET_ESP32P4)
#define DEKI_ESP32_HAS_USB_HID 1

// From deki-input.
#include "UsbHidHost.h"
#include "UsbMouseFormat.h"

namespace DekiEsp32
{

/// The one USB host of the chip. Never freed.
DekiInput::IUsbHidHost* ESPIDFUsbHid();

}  // namespace DekiEsp32

#endif
#endif
