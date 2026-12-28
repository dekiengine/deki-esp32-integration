#pragma once

// The ESP32-P4's own Ethernet controller, over ESP-IDF's esp_eth. The build
// brings esp_eth in only for a game with an Ethernet step (ESPIDFBuilder), and
// only then is there a driver.

#if defined(ESP32) && __has_include("IEthernetPort.h") && __has_include(<esp_eth.h>)
#include <sdkconfig.h>
#if defined(CONFIG_IDF_TARGET_ESP32P4)
#define DEKI_ESP32_HAS_ETHERNET 1

// From deki-ethernet.
#include "EthernetPort.h"

namespace DekiEsp32
{

/// The one Ethernet port of the chip. Never freed.
DekiEthernet::IEthernetPort* ESPIDFEthernet();

}  // namespace DekiEsp32

#endif
#endif
