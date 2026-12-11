#include "ESPIDFUART.h"
#include <deki/LogSystem.h>

#if defined(ESP32)
#include "driver/uart.h"
#endif

namespace DekiEsp32
{

void ESPIDFUART::Configure(const Deki::PackageConfig& config)
{
    m_PinTX = config.GetPin("TX", -1);
    m_PinRX = config.GetPin("RX", -1);
    m_Port = config.GetInt("uartPort", 1);
    // "baudRate", as deki-gps and the components name it; "baud" was read
    // alone, so every UART ran at 9600 whatever was configured.
    m_Baud = static_cast<uint32_t>(config.GetInt("baudRate", config.GetInt("baud", 9600)));
    m_RxBufSize = static_cast<size_t>(config.GetInt("rx_buf_size", 1024));
}

bool ESPIDFUART::Initialize()
{
#if defined(ESP32)
    if (m_PinRX < 0)
    {
        m_LastError = "ESPIDFUART: RX pin not configured";
        m_State = Deki::PackageState::Error;
        return false;
    }

    uart_config_t cfg = {};
    cfg.baud_rate = static_cast<int>(m_Baud);
    cfg.data_bits = UART_DATA_8_BITS;
    cfg.parity = UART_PARITY_DISABLE;
    cfg.stop_bits = UART_STOP_BITS_1;
    cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_DEFAULT;

    if (uart_param_config(static_cast<uart_port_t>(m_Port), &cfg) != ESP_OK ||
        uart_set_pin(static_cast<uart_port_t>(m_Port), m_PinTX, m_PinRX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) !=
            ESP_OK ||
        uart_driver_install(static_cast<uart_port_t>(m_Port), static_cast<int>(m_RxBufSize), 0, 0, nullptr, 0) !=
            ESP_OK)
    {
        m_LastError = "ESPIDFUART: uart driver install failed";
        m_State = Deki::PackageState::Error;
        return false;
    }

    m_State = Deki::PackageState::Running;
    return true;
#else
    m_LastError = "ESPIDFUART: hardware path only built for ESP32";
    m_State = Deki::PackageState::Error;
    return false;
#endif
}

void ESPIDFUART::Shutdown()
{
#if defined(ESP32)
    uart_driver_delete(static_cast<uart_port_t>(m_Port));
#endif
    m_State = Deki::PackageState::Uninitialized;
}

int ESPIDFUART::Read([[maybe_unused]] uint8_t* dst, [[maybe_unused]] size_t maxLen, [[maybe_unused]] uint32_t timeoutMs)
{
#if defined(ESP32)
    if (!dst || maxLen == 0)
    {
        return 0;
    }
    return uart_read_bytes(static_cast<uart_port_t>(m_Port), dst, maxLen, pdMS_TO_TICKS(timeoutMs));
#else
    return 0;
#endif
}

int ESPIDFUART::Write([[maybe_unused]] const uint8_t* src, [[maybe_unused]] size_t len)
{
#if defined(ESP32)
    if (!src || len == 0)
    {
        return 0;
    }
    return uart_write_bytes(static_cast<uart_port_t>(m_Port), reinterpret_cast<const char*>(src), len);
#else
    return 0;
#endif
}

}  // namespace DekiEsp32
