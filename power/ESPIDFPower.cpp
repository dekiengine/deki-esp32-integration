#include "ESPIDFPower.h"

#if defined(ESP32)
#include <deki/Engine.h>
#include <deki/LogSystem.h>
#include <deki/providers/IDisplay.h>
#include "FrozenRestart.h"
#include <esp_sleep.h>
#include <esp_timer.h>
#include <driver/gpio.h>
#include <soc/soc_caps.h>
#endif

namespace DekiEsp32
{

#if defined(ESP32)

namespace
{
void SetBacklight(bool on)
{
    if (auto* d = Deki::Engine::GetInstance().GetDisplay())
    {
        d->SetBacklight(on);
    }
}
}  // namespace

bool ESPIDFPower::Initialize()
{
    m_LastActivityUs = esp_timer_get_time();

    // Built-in handlers: keep the backlight in step with sleep. App callbacks
    // are appended to the same vectors and fire after these.
    m_OnBeforeSleep.push_back([](SleepInfo) { SetBacklight(false); });
    m_OnScreenOn.push_back([](SleepInfo) { SetBacklight(true); });

    return true;
}

void ESPIDFPower::Shutdown()
{
    m_OnScreenOn.clear();
    m_OnBeforeSleep.clear();
}

bool ESPIDFPower::SupportsMode(SleepMode mode) const
{
    // Light only: deep sleep needs NVS persistence and reboot-as-wake handling.
    return mode == SleepMode::Light;
}

void ESPIDFPower::NotifyActivity()
{
    m_LastActivityUs = esp_timer_get_time();
}

void ESPIDFPower::SetWakeGpio(int gpioNum, int level)
{
    m_WakeGpio = gpioNum;
    m_WakeLevel = level ? 1 : 0;
}

void ESPIDFPower::RequestSleep(SleepMode mode)
{
    if (!SupportsMode(mode))
    {
        DEKI_LOG_WARNING("ESPIDFPower: RequestSleep mode=%d not supported, ignoring", static_cast<int>(mode));
        return;
    }
    EnterSleep(mode);
}

void ESPIDFPower::Tick()
{
    // The first Tick after boot fires OnScreenOn, so app code that runs on
    // every wake covers the cold boot with the same callback.
    if (!m_BootScreenOnFired)
    {
        m_BootScreenOnFired = true;
        FireScreenOn({ SleepMode::Light, "boot" });
    }

    if (m_IdleTimeoutSec <= 0)
    {
        return;
    }
    if (m_State != State::Awake)
    {
        return;
    }

    const int64_t nowUs = esp_timer_get_time();
    const int64_t timeoutUs = static_cast<int64_t>(m_IdleTimeoutSec) * 1000000;
    if (nowUs - m_LastActivityUs < timeoutUs)
    {
        return;
    }

    EnterSleep(m_IdleSleepMode);
}

void ESPIDFPower::EnterSleep(SleepMode mode)
{
    const SleepInfo info = {
        mode,
        mode == SleepMode::Light ? "esp_light_sleep" : "esp_deep_sleep",
    };
    m_LastSleepInfo = info;

    FireBeforeSleep(info);

    if (m_WakeGpio >= 0)
    {
        const auto pin = static_cast<gpio_num_t>(m_WakeGpio);
#if SOC_PM_SUPPORT_EXT0_WAKEUP
        esp_sleep_enable_ext0_wakeup(pin, m_WakeLevel);
#else
        // Chips without ext0 (the ESP32-P4) wake from light sleep on a GPIO
        // level instead, the only sleep this provider enters.
        gpio_wakeup_enable(pin, m_WakeLevel ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL);
        esp_sleep_enable_gpio_wakeup();
#endif
    }

    m_State = State::Sleeping;

    if (mode == SleepMode::Light)
    {
        // Blocks until a wake source fires.
        esp_light_sleep_start();
    }
    else
    {
        // Never returns; the device reboots on wake.
        DekiEsp32::StopFrozenRestart();
        esp_deep_sleep_start();
    }

    m_State = State::Awake;
    m_LastActivityUs = esp_timer_get_time();

    FireScreenOn(info);
}

void ESPIDFPower::FireScreenOn(const SleepInfo& info)
{
    for (auto& cb : m_OnScreenOn)
    {
        if (cb)
        {
            cb(info);
        }
    }
}

void ESPIDFPower::FireBeforeSleep(const SleepInfo& info)
{
    for (auto& cb : m_OnBeforeSleep)
    {
        if (cb)
        {
            cb(info);
        }
    }
}

#else  // !ESP32

bool ESPIDFPower::Initialize()
{
    return false;
}
void ESPIDFPower::Shutdown()
{
}
bool ESPIDFPower::SupportsMode(SleepMode) const
{
    return false;
}
void ESPIDFPower::NotifyActivity()
{
}
void ESPIDFPower::SetWakeGpio(int, int)
{
}
void ESPIDFPower::RequestSleep(SleepMode)
{
}
void ESPIDFPower::Tick()
{
}
void ESPIDFPower::EnterSleep(SleepMode)
{
}
void ESPIDFPower::FireScreenOn(const SleepInfo&)
{
}
void ESPIDFPower::FireBeforeSleep(const SleepInfo&)
{
}

#endif  // ESP32

}  // namespace DekiEsp32
