#include "ESPIDFEthernet.h"

#if defined(DEKI_ESP32_HAS_ETHERNET)

#include <atomic>
#include <cstdio>
#include <string>

#include <esp_eth.h>
#include <esp_eth_mac_esp.h>
#include <esp_event.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>

#include <deki/LogSystem.h>
// From deki-wifi.
#include "DekiWiFi.h"

namespace DekiEsp32
{

namespace
{

using DekiEthernet::EthernetSettings;
using DekiEthernet::EthernetStatus;

class EthernetDriver : public DekiEthernet::IEthernetPort
{
public:
    bool Start(const EthernetSettings& settings) override
    {
        if (m_Eth)
        {
            return true;
        }
        m_LastError.clear();
        if (!Open(settings))
        {
            Close();
            m_Status = EthernetStatus::Failed;
            return false;
        }
        return true;
    }

    void Stop() override
    {
        Close();
        m_Status = EthernetStatus::Off;
    }

    EthernetStatus GetStatus() const override { return m_Status; }

    std::string GetAddress() const override
    {
        if (!IsConnected())
        {
            return {};
        }
        esp_ip4_addr_t address = {};
        address.addr = m_Address;
        char text[16];
        std::snprintf(text, sizeof(text), IPSTR, IP2STR(&address));
        return text;
    }

    int GetSpeed() const override { return m_Speed; }

    std::array<uint8_t, 6> GetMacAddress() const override { return m_Mac; }

    void StartTimeSync(const char* server) override
    {
        if (!server || server[0] == '\0' || m_TimeSyncStarted)
        {
            return;
        }
        m_TimeServer = server;
        StartSntp();
    }

    bool IsTimeSynced() const override
    {
        // The chip has one clock and one time client: with WiFi in the game
        // too, whichever asked first has it.
        const DekiWifi::IDekiWiFi* wifi = DekiWifi::DekiWiFi::GetCurrent();
        return s_TimeSet || (wifi && wifi->IsTimeSynced());
    }

    const char* GetLastError() const override { return m_LastError.c_str(); }

private:
    // Keeps the first error, for GetLastError.
    bool Ok(esp_err_t result, const char* what)
    {
        if (result == ESP_OK)
        {
            return true;
        }
        m_LastError = std::string(what) + ": " + esp_err_to_name(result);
        return false;
    }

    bool Open(const EthernetSettings& settings)
    {
        // The network stack and its events are the whole chip's: WiFi may
        // have started them already.
        if (!Ok(esp_netif_init(), "network stack"))
        {
            return false;
        }
        const esp_err_t loop = esp_event_loop_create_default();
        if (loop != ESP_ERR_INVALID_STATE && !Ok(loop, "event loop"))
        {
            return false;
        }
        m_StackReady = true;

        eth_mac_config_t macConfig = ETH_MAC_DEFAULT_CONFIG();
        eth_esp32_emac_config_t emac = ETH_ESP32_EMAC_DEFAULT_CONFIG();
        emac.smi_gpio.mdc_num = settings.mdcPin;
        emac.smi_gpio.mdio_num = settings.mdioPin;
        emac.interface = EMAC_DATA_INTERFACE_RMII;
        emac.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
        emac.clock_config.rmii.clock_gpio = settings.clockPin;
        emac.emac_dataif_gpio.rmii.tx_en_num = settings.txEnablePin;
        emac.emac_dataif_gpio.rmii.txd0_num = settings.txData0Pin;
        emac.emac_dataif_gpio.rmii.txd1_num = settings.txData1Pin;
        emac.emac_dataif_gpio.rmii.crs_dv_num = settings.rxValidPin;
        emac.emac_dataif_gpio.rmii.rxd0_num = settings.rxData0Pin;
        emac.emac_dataif_gpio.rmii.rxd1_num = settings.rxData1Pin;
        m_MacLayer = esp_eth_mac_new_esp32(&emac, &macConfig);
        if (!m_MacLayer)
        {
            m_LastError = "the pins, or no memory for the controller";
            return false;
        }

        // The standard registers do for any chip: none of what the boards'
        // chips have on top of them is needed for a link.
        eth_phy_config_t phyConfig = ETH_PHY_DEFAULT_CONFIG();
        phyConfig.phy_addr = settings.phyAddress;
        phyConfig.reset_gpio_num = settings.resetPin;
        // The boot waits for it: ESP-IDF's own 500 would be seen.
        phyConfig.post_hw_reset_delay_ms = 150;
        // Nor does it wait for the two ends to agree on a speed, 4 seconds
        // with no cable in: the link is looked at every 2 seconds anyway.
        phyConfig.autonego_timeout_ms = 0;
        m_Phy = esp_eth_phy_new_generic(&phyConfig);
        if (!m_Phy)
        {
            m_LastError = "no memory for the Ethernet chip's driver";
            return false;
        }

        esp_eth_config_t config = ETH_DEFAULT_CONFIG(m_MacLayer, m_Phy);
        if (!Ok(esp_eth_driver_install(&config, &m_Eth), "the Ethernet chip or its clock"))
        {
            m_Eth = nullptr;
            return false;
        }
        esp_eth_ioctl(m_Eth, ETH_CMD_G_MAC_ADDR, m_Mac.data());

        const esp_netif_config_t netif = ESP_NETIF_DEFAULT_ETH();
        m_Netif = esp_netif_new(&netif);
        m_Glue = m_Netif ? esp_eth_new_netif_glue(m_Eth) : nullptr;
        if (!m_Glue)
        {
            m_LastError = "no memory for the network interface";
            return false;
        }
        if (!Ok(esp_netif_attach(m_Netif, m_Glue), "network interface"))
        {
            return false;
        }
        if (!settings.hostName.empty() && esp_netif_set_hostname(m_Netif, settings.hostName.c_str()) != ESP_OK)
        {
            DEKI_LOG_WARNING("[ethernet] '%s' cannot be a host name", settings.hostName.c_str());
        }
        if (!Ok(esp_event_handler_instance_register(ETH_EVENT, ESP_EVENT_ANY_ID, &OnEvent, this, &m_LinkEvents),
                "link events") ||
            !Ok(esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, &OnEvent, this, &m_AddressEvents),
                "address events"))
        {
            return false;
        }

        // Before the start: the first event may come at once.
        m_Status = EthernetStatus::NoCable;
        if (!Ok(esp_eth_start(m_Eth), "start"))
        {
            return false;
        }
        StartSntp();
        return true;
    }

    // Undoes as much of Open as was done.
    void Close()
    {
        if (m_TimeSyncStarted)
        {
            esp_netif_sntp_deinit();
            m_TimeSyncStarted = false;
        }
        if (m_Eth)
        {
            // Not started yet is no error here.
            esp_eth_stop(m_Eth);
        }
        if (m_LinkEvents)
        {
            esp_event_handler_instance_unregister(ETH_EVENT, ESP_EVENT_ANY_ID, m_LinkEvents);
            m_LinkEvents = nullptr;
        }
        if (m_AddressEvents)
        {
            esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, m_AddressEvents);
            m_AddressEvents = nullptr;
        }
        if (m_Glue)
        {
            esp_eth_del_netif_glue(m_Glue);
            m_Glue = nullptr;
        }
        if (m_Netif)
        {
            esp_netif_destroy(m_Netif);
            m_Netif = nullptr;
        }
        if (m_Eth)
        {
            esp_eth_driver_uninstall(m_Eth);
            m_Eth = nullptr;
        }
        if (m_Phy)
        {
            m_Phy->del(m_Phy);
            m_Phy = nullptr;
        }
        if (m_MacLayer)
        {
            m_MacLayer->del(m_MacLayer);
            m_MacLayer = nullptr;
        }
        m_Speed = 0;
    }

    void StartSntp()
    {
        if (m_TimeSyncStarted || m_TimeServer.empty() || !m_StackReady)
        {
            return;
        }
        // It keeps the pointer, not a copy.
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(m_TimeServer.c_str());
        config.sync_cb = [](struct timeval*) { s_TimeSet = true; };
        const esp_err_t started = esp_netif_sntp_init(&config);
        if (started == ESP_OK)
        {
            m_TimeSyncStarted = true;
        }
        // WiFi's: the clock is kept set all the same.
        else if (started != ESP_ERR_INVALID_STATE)
        {
            DEKI_LOG_ERROR("[ethernet] time sync: %s", esp_err_to_name(started));
        }
    }

    // On the event task.
    static void OnEvent(void* self, esp_event_base_t base, int32_t id, void* data)
    {
        auto* port = static_cast<EthernetDriver*>(self);
        if (base == ETH_EVENT)
        {
            port->OnLink(id);
        }
        else if (base == IP_EVENT)
        {
            port->OnAddress(id, data);
        }
    }

    void OnLink(int32_t id)
    {
        if (id == ETHERNET_EVENT_CONNECTED)
        {
            eth_speed_t speed = ETH_SPEED_10M;
            esp_eth_ioctl(m_Eth, ETH_CMD_G_SPEED, &speed);
            m_Speed = speed == ETH_SPEED_100M ? 100 : 10;
            m_Status = EthernetStatus::GettingAddress;
            DEKI_LOG_INFO("[ethernet] cable in, %d Mbit/s", m_Speed.load());
        }
        else if (id == ETHERNET_EVENT_DISCONNECTED)
        {
            m_Speed = 0;
            m_Status = EthernetStatus::NoCable;
            DEKI_LOG_INFO("[ethernet] cable out");
        }
    }

    void OnAddress(int32_t id, void* data)
    {
        if (id == IP_EVENT_ETH_GOT_IP)
        {
            const esp_ip4_addr_t address = static_cast<ip_event_got_ip_t*>(data)->ip_info.ip;
            m_Address = address.addr;
            m_Status = EthernetStatus::Connected;
            DEKI_LOG_INFO("[ethernet] connected, address " IPSTR, IP2STR(&address));
        }
        // Also comes some time after a cable is pulled.
        else if (id == IP_EVENT_ETH_LOST_IP && m_Status == EthernetStatus::Connected)
        {
            m_Status = EthernetStatus::GettingAddress;
            DEKI_LOG_INFO("[ethernet] address lost");
        }
    }

    esp_eth_handle_t m_Eth = nullptr;
    esp_eth_mac_t* m_MacLayer = nullptr;
    esp_eth_phy_t* m_Phy = nullptr;
    esp_netif_t* m_Netif = nullptr;
    esp_eth_netif_glue_handle_t m_Glue = nullptr;
    esp_event_handler_instance_t m_LinkEvents = nullptr;
    esp_event_handler_instance_t m_AddressEvents = nullptr;

    // Written on the event task, read by the game.
    std::atomic<EthernetStatus> m_Status = EthernetStatus::Off;
    std::atomic<uint32_t> m_Address = 0;
    std::atomic<int> m_Speed = 0;

    std::array<uint8_t, 6> m_Mac = {};
    std::string m_LastError;
    std::string m_TimeServer;
    bool m_StackReady = false;
    bool m_TimeSyncStarted = false;
    static inline std::atomic<bool> s_TimeSet = false;
};

}  // namespace

DekiEthernet::IEthernetPort* ESPIDFEthernet()
{
    static EthernetDriver s_Port;
    return &s_Port;
}

}  // namespace DekiEsp32

#endif
