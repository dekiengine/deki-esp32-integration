#if defined(ESP32)

#include "FrozenRestart.h"

#include <esp_timer.h>
#include <hal/wdt_hal.h>
#include <soc/rtc.h>

namespace DekiEsp32
{

namespace
{

esp_timer_handle_t s_Feeder = nullptr;

void Feed(void*)
{
    wdt_hal_context_t watchdog = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&watchdog);
    wdt_hal_feed(&watchdog);
    wdt_hal_write_protect_enable(&watchdog);
}

}

bool StartFrozenRestart()
{
    if (s_Feeder)
    {
        return true;
    }
    esp_timer_create_args_t args = {};
    args.callback = &Feed;
    args.name = "frozen";
    if (esp_timer_create(&args, &s_Feeder) != ESP_OK)
    {
        s_Feeder = nullptr;
        return false;
    }
    if (esp_timer_start_periodic(s_Feeder, 1000000) != ESP_OK)
    {
        esp_timer_delete(s_Feeder);
        s_Feeder = nullptr;
        return false;
    }

    wdt_hal_context_t watchdog = RWDT_HAL_CONTEXT_DEFAULT();
    // It pauses while the chip sleeps.
    wdt_hal_init(&watchdog, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&watchdog);
    wdt_hal_config_stage(&watchdog, WDT_STAGE0, static_cast<uint32_t>(kFrozenSeconds) * rtc_clk_slow_freq_get_hz(),
                         WDT_STAGE_ACTION_RESET_RTC);
    wdt_hal_enable(&watchdog);
    wdt_hal_write_protect_enable(&watchdog);
    return true;
}

void StopFrozenRestart()
{
    if (!s_Feeder)
    {
        return;
    }
    wdt_hal_context_t watchdog = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&watchdog);
    wdt_hal_disable(&watchdog);
    wdt_hal_write_protect_enable(&watchdog);
    esp_timer_stop(s_Feeder);
    esp_timer_delete(s_Feeder);
    s_Feeder = nullptr;
}

}

#endif
