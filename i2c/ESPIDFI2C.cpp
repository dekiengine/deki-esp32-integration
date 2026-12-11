#include "ESPIDFI2C.h"
#include <deki/LogSystem.h>
#include <vector>

#if defined(ESP32)
// The new ("driver_ng") I2C driver, not the legacy driver/i2c.h.
//
// ESP-IDF refuses to have both in one application and aborts during startup
// with "CONFLICT! driver_ng is not allowed to be used with this old driver".
// LovyanGFX uses the new one, so a board with a display and this package
// needs it too. The legacy driver is deprecated anyway.
//
// The new driver hands out a handle per device instead of taking the target
// address in each transaction, so a small cache below turns an address back
// into a handle and DekiI2c::IDekiI2C keeps its address-per-call interface.
#include "driver/i2c_master.h"
#endif

namespace DekiEsp32
{

void ESPIDFI2C::Configure(const Deki::PackageConfig& config)
{
    m_PinSDA = config.GetPin("SDA", -1);
    m_PinSCL = config.GetPin("SCL", -1);
    m_Port = config.GetInt("i2cPort", 0);
    m_FreqHz = static_cast<uint32_t>(config.GetInt("i2cHz", 400000));
}

#if defined(ESP32)
// A device handle for `addr`, created on first use and kept for the life of
// the bus. Devices are few and long-lived (a touch panel, an IMU, an RTC), so
// a linear scan over a small vector beats a map here.
void* ESPIDFI2C::DeviceFor(uint8_t addr)
{
    for (const auto& d : m_Devices)
    {
        if (d.addr == addr)
        {
            return d.handle;
        }
    }

    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = addr;
    cfg.scl_speed_hz = m_FreqHz;

    i2c_master_dev_handle_t handle = nullptr;
    if (i2c_master_bus_add_device(static_cast<i2c_master_bus_handle_t>(m_Bus), &cfg, &handle) != ESP_OK)
    {
        m_LastError = "ESPIDFI2C: could not add device at that address";
        return nullptr;
    }

    m_Devices.push_back({ addr, static_cast<void*>(handle) });
    return handle;
}
#endif

bool ESPIDFI2C::Initialize()
{
#if defined(ESP32)
    if (m_PinSDA < 0 || m_PinSCL < 0)
    {
        m_LastError = "ESPIDFI2C: SDA/SCL pins not configured";
        m_State = Deki::PackageState::Error;
        return false;
    }

    i2c_master_bus_config_t cfg = {};
    cfg.i2c_port = m_Port;
    cfg.sda_io_num = static_cast<gpio_num_t>(m_PinSDA);
    cfg.scl_io_num = static_cast<gpio_num_t>(m_PinSCL);
    cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    cfg.glitch_ignore_cnt = 7;
    cfg.flags.enable_internal_pullup = true;

    i2c_master_bus_handle_t bus = nullptr;
    if (i2c_new_master_bus(&cfg, &bus) != ESP_OK)
    {
        m_LastError = "ESPIDFI2C: i2c master bus creation failed";
        m_State = Deki::PackageState::Error;
        return false;
    }

    m_Bus = bus;
    m_State = Deki::PackageState::Initialized;
    return true;
#else
    m_LastError = "ESPIDFI2C: hardware path only built for ESP32";
    m_State = Deki::PackageState::Error;
    return false;
#endif
}

void ESPIDFI2C::Shutdown()
{
#if defined(ESP32)
    // Devices before the bus: deleting the bus under live device handles
    // leaves them dangling.
    for (const auto& d : m_Devices)
    {
        i2c_master_bus_rm_device(static_cast<i2c_master_dev_handle_t>(d.handle));
    }
    m_Devices.clear();

    if (m_Bus)
    {
        i2c_del_master_bus(static_cast<i2c_master_bus_handle_t>(m_Bus));
        m_Bus = nullptr;
    }
#endif
    m_State = Deki::PackageState::Uninitialized;
}

bool ESPIDFI2C::Probe([[maybe_unused]] uint8_t addr)
{
#if defined(ESP32)
    if (!m_Bus)
    {
        return false;
    }
    // The bus probes directly, so a device that is not there costs no handle.
    return i2c_master_probe(static_cast<i2c_master_bus_handle_t>(m_Bus), addr, 50) == ESP_OK;
#else
    return false;
#endif
}

bool ESPIDFI2C::Read([[maybe_unused]] uint8_t addr, [[maybe_unused]] uint8_t reg, [[maybe_unused]] uint8_t* dst,
                     [[maybe_unused]] size_t len)
{
#if defined(ESP32)
    if (!dst || len == 0 || !m_Bus)
    {
        return false;
    }
    auto dev = static_cast<i2c_master_dev_handle_t>(DeviceFor(addr));
    if (!dev)
    {
        return false;
    }

    // Write the register then read, as one transaction with a repeated start.
    return i2c_master_transmit_receive(dev, &reg, 1, dst, len, 50) == ESP_OK;
#else
    return false;
#endif
}

bool ESPIDFI2C::WriteRead([[maybe_unused]] uint8_t addr, [[maybe_unused]] const uint8_t* tx,
                          [[maybe_unused]] size_t txLen, [[maybe_unused]] uint8_t* rx, [[maybe_unused]] size_t rxLen)
{
#if defined(ESP32)
    if (!tx || txLen == 0 || !rx || rxLen == 0 || !m_Bus)
    {
        return false;
    }
    auto dev = static_cast<i2c_master_dev_handle_t>(DeviceFor(addr));
    if (!dev)
    {
        return false;
    }
    return i2c_master_transmit_receive(dev, tx, txLen, rx, rxLen, 50) == ESP_OK;
#else
    return false;
#endif
}

bool ESPIDFI2C::WriteRaw([[maybe_unused]] uint8_t addr, [[maybe_unused]] const uint8_t* tx, [[maybe_unused]] size_t len)
{
#if defined(ESP32)
    if (!tx || len == 0 || !m_Bus)
    {
        return false;
    }
    auto dev = static_cast<i2c_master_dev_handle_t>(DeviceFor(addr));
    if (!dev)
    {
        return false;
    }
    return i2c_master_transmit(dev, tx, len, 50) == ESP_OK;
#else
    return false;
#endif
}

bool ESPIDFI2C::ReadRaw([[maybe_unused]] uint8_t addr, [[maybe_unused]] uint8_t* dst, [[maybe_unused]] size_t len)
{
#if defined(ESP32)
    if (!dst || len == 0 || !m_Bus)
    {
        return false;
    }
    auto dev = static_cast<i2c_master_dev_handle_t>(DeviceFor(addr));
    if (!dev)
    {
        return false;
    }

    return i2c_master_receive(dev, dst, len, 50) == ESP_OK;
#else
    return false;
#endif
}

bool ESPIDFI2C::Write([[maybe_unused]] uint8_t addr, [[maybe_unused]] uint8_t reg, [[maybe_unused]] const uint8_t* src,
                      [[maybe_unused]] size_t len)
{
#if defined(ESP32)
    if (!src || len == 0 || !m_Bus)
    {
        return false;
    }
    auto dev = static_cast<i2c_master_dev_handle_t>(DeviceFor(addr));
    if (!dev)
    {
        return false;
    }

    // One transmission carrying the register and the payload; the new driver
    // has no scatter form, so they are joined first. Small by construction:
    // these are device registers, not bulk transfers.
    std::vector<uint8_t> buffer;
    buffer.reserve(len + 1);
    buffer.push_back(reg);
    buffer.insert(buffer.end(), src, src + len);

    return i2c_master_transmit(dev, buffer.data(), buffer.size(), 50) == ESP_OK;
#else
    return false;
#endif
}

}  // namespace DekiEsp32
