#include "ESPIDFWiFi.h"
#include "../ESP32ProjectSettings.h"
#include "../NvsFlash.h"
#include <deki/LogSystem.h>

#include <algorithm>
#include <cstring>

#if defined(ESP32)
#include <atomic>
#include <memory>
#include <string>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#endif

namespace DekiEsp32
{

using DekiWifi::WiFiStatus;

namespace
{

#if defined(ESP32)
// The WiFi events come on ESP-IDF's event task, so what they change is atomic.
bool s_StackInited = false;
// The steps of bringing it up, each done once (InitStackOnce).
bool s_NetifReady = false;
esp_netif_t* s_Station = nullptr;
// esp_wifi_init done, esp_wifi_deinit not since
bool s_DriverReady = false;
bool s_HandlersReady = false;
// esp_wifi_start done: a scan needs it too
bool s_Started = false;
// a connection asked for, Disconnect not since
std::atomic<bool> s_WantConnect = false;
std::atomic<bool> s_Connected = false;
// since the last BeginConnect
std::atomic<bool> s_EverConnected = false;
// tries turned down since the last BeginConnect
std::atomic<int> s_Failures = 0;
std::atomic<WiFiStatus> s_Status = WiFiStatus::Off;
std::atomic<bool> s_Scanning = false;
std::atomic<bool> s_ScanDone = false;
std::atomic<bool> s_TimeSynced = false;
bool s_TimeSyncStarted = false;
// SNTP keeps the pointer, not a copy
std::string s_TimeServer;

constexpr int kMaxFound = 32;
DekiWifi::DekiAP s_Found[kMaxFound];
int s_FoundCount = 0;

EventGroupHandle_t s_WifiEvents = nullptr;
constexpr int BIT_CONNECTED = BIT0;
constexpr int BIT_DISCONNECT = BIT1;
constexpr int BIT_GAVE_UP = BIT2;

// Tries at a network before a first connection gives up: one turned down can
// be a weak signal or a busy access point, three are the password or the name.
constexpr int kTries = 3;

// What a refusal says about the network: the password was wrong, or no
// network by that name is in range.
WiFiStatus FailureOf(uint8_t reason)
{
    switch (reason)
    {
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    // It is there, but not for what was given: no password, for one that has one
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return WiFiStatus::WrongPassword;
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return WiFiStatus::NotFound;
    default:
        return WiFiStatus::Failed;
    }
}

void OnDisconnected(const wifi_event_sta_disconnected_t& event)
{
    s_Connected = false;
    xEventGroupSetBits(s_WifiEvents, BIT_DISCONNECT);
    // Left on purpose: Disconnect, or BeginConnect moving to another network.
    if (!s_WantConnect || event.reason == WIFI_REASON_ASSOC_LEAVE)
    {
        return;
    }
    // A connection that worked and dropped is tried again for as long as it
    // is wanted; a first one that keeps being turned down stops.
    if (!s_EverConnected && ++s_Failures >= kTries)
    {
        s_WantConnect = false;
        s_Status = FailureOf(event.reason);
        DEKI_LOG_WARNING("[wifi] gave up connecting (reason %d)", static_cast<int>(event.reason));
        xEventGroupSetBits(s_WifiEvents, BIT_GAVE_UP);
        return;
    }
    s_Status = WiFiStatus::Connecting;
    esp_wifi_connect();
}

void WifiEventHandler(void* /*arg*/, esp_event_base_t base, int32_t id, void* data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START)
    {
        // Started for a scan, not to connect: a connection attempt would
        // make the scan fail.
        if (s_WantConnect)
        {
            esp_wifi_connect();
        }
    }
    else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED)
    {
        OnDisconnected(*static_cast<const wifi_event_sta_disconnected_t*>(data));
    }
    else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE)
    {
        s_ScanDone = true;
    }
    else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP)
    {
        s_Connected = true;
        s_EverConnected = true;
        s_Failures = 0;
        s_Status = WiFiStatus::Connected;
        xEventGroupSetBits(s_WifiEvents, BIT_CONNECTED);
    }
}

void StartSntp()
{
    if (s_TimeSyncStarted || s_TimeServer.empty() || !s_StackInited)
    {
        return;
    }
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(s_TimeServer.c_str());
    config.sync_cb = [](struct timeval*) { s_TimeSynced = true; };
    if (esp_netif_sntp_init(&config) != ESP_OK)
    {
        DEKI_LOG_ERROR("[wifi] esp_netif_sntp_init failed");
        return;
    }
    s_TimeSyncStarted = true;
}

// Brings the WiFi stack up a step at a time. A step that failed (no internal
// RAM for the driver yet) is tried again next time; the ones that worked are
// not repeated: a second default station interface asserts and restarts the
// board.
bool InitStackOnce()
{
    if (s_StackInited)
    {
        return true;
    }
    if (!s_NetifReady)
    {
        if (!EnsureNvsFlash())
        {
            return false;
        }
        if (esp_netif_init() != ESP_OK)
        {
            DEKI_LOG_ERROR("[wifi] esp_netif_init failed");
            return false;
        }
        const esp_err_t loop = esp_event_loop_create_default();
        if (loop != ESP_OK && loop != ESP_ERR_INVALID_STATE)
        {
            DEKI_LOG_ERROR("[wifi] esp_event_loop_create_default failed: %s", esp_err_to_name(loop));
            return false;
        }
        s_NetifReady = true;
    }
    if (!s_Station)
    {
        s_Station = esp_netif_create_default_wifi_sta();
        if (!s_Station)
        {
            DEKI_LOG_ERROR("[wifi] no station interface");
            return false;
        }
    }
    if (!s_DriverReady)
    {
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        const esp_err_t init = esp_wifi_init(&cfg);
        if (init != ESP_OK)
        {
            DEKI_LOG_ERROR("[wifi] esp_wifi_init failed: %s (internal RAM free: %u)", esp_err_to_name(init),
                           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
            return false;
        }
        s_DriverReady = true;
    }
    if (!s_HandlersReady)
    {
        s_WifiEvents = xEventGroupCreate();
        if (!s_WifiEvents)
        {
            return false;
        }
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &WifiEventHandler, nullptr);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &WifiEventHandler, nullptr);
        s_HandlersReady = true;
    }
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK)
    {
        DEKI_LOG_ERROR("[wifi] esp_wifi_set_mode(STA) failed");
        return false;
    }

    s_StackInited = true;
    // asked for before the stack was up
    StartSntp();
    return true;
}

bool StartOnce()
{
    if (s_Started)
    {
        return true;
    }
    const esp_err_t startErr = esp_wifi_start();
    if (startErr != ESP_OK)
    {
        DEKI_LOG_ERROR("[wifi] esp_wifi_start failed: %s", esp_err_to_name(startErr));
        return false;
    }
    // Wi-Fi Power Saving, in the project's settings. On, the radio sleeps
    // between the router's beacons, as ESP-IDF does by itself. Off, it stays
    // awake: asleep it can miss beacons, which left a device off the network
    // for 8 to 100 seconds at a time, and each reply waits ~100 ms for the
    // next wake-up.
    const bool saving = ReadWifiPowerSaving();
    if (const esp_err_t psErr = esp_wifi_set_ps(saving ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE); psErr != ESP_OK)
    {
        DEKI_LOG_WARNING("[wifi] could not set Wi-Fi power saving: %s", esp_err_to_name(psErr));
    }
    else
    {
        DEKI_LOG_INFO("[wifi] power saving %s", saving ? "on" : "off: the radio stays awake");
    }
    s_Started = true;
    return true;
}

bool IsSecured(wifi_auth_mode_t mode)
{
    return mode != WIFI_AUTH_OPEN && mode != WIFI_AUTH_OWE;
}

void ToAP(const wifi_ap_record_t& record, DekiWifi::DekiAP& a)
{
    a = {};
    std::memcpy(a.bssid, record.bssid, sizeof(a.bssid));
    const auto* name = reinterpret_cast<const char*>(record.ssid);
    // a is zeroed: it stays terminated
    std::memcpy(a.ssid, name, strnlen(name, sizeof(a.ssid) - 1));
    a.rssi = record.rssi;
    a.channel = record.primary;
    a.secured = IsSecured(record.authmode);
}

// The finished scan's records, read once on the caller's task: reading them
// frees them in the driver.
void CollectScan()
{
    if (!s_Scanning || !s_ScanDone)
    {
        return;
    }
    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    count = std::min<uint16_t>(count, kMaxFound);
    s_FoundCount = 0;
    if (count == 0)
    {
        esp_wifi_clear_ap_list();
    }
    else
    {
        auto records = std::make_unique<wifi_ap_record_t[]>(count);
        if (esp_wifi_scan_get_ap_records(&count, records.get()) == ESP_OK)
        {
            for (int i = 0; i < count; ++i)
            {
                ToAP(records[i], s_Found[s_FoundCount++]);
            }
        }
    }
    s_Scanning = false;
}
#endif  // ESP32

}  // namespace

bool ESPIDFWiFi::Initialize()
{
    m_State = Deki::PackageState::Initialized;
    return true;
}

void ESPIDFWiFi::Shutdown()
{
#if defined(ESP32)
    if (!s_StackInited)
    {
        return;
    }
    s_WantConnect = false;
    if (s_TimeSyncStarted)
    {
        esp_netif_sntp_deinit();
        s_TimeSyncStarted = false;
    }
    esp_wifi_stop();
    esp_wifi_deinit();
    s_DriverReady = false;
    s_StackInited = false;
    s_Started = false;
    s_Connected = false;
    s_Scanning = false;
    s_Status = WiFiStatus::Off;
#endif
    m_State = Deki::PackageState::Uninitialized;
}

void ESPIDFWiFi::BeginConnect(const char* ssid, const char* password)
{
#if defined(ESP32)
    const auto fail = [this](const std::string& why)
    {
        m_LastError = why;
        s_WantConnect = false;
        s_Status = WiFiStatus::Failed;
        DEKI_LOG_ERROR("[wifi] %s", why.c_str());
    };
    if (!ssid || ssid[0] == '\0')
    {
        fail("Connect: empty ssid");
        return;
    }
    if (!InitStackOnce())
    {
        fail("stack init failed");
        return;
    }

    // Off the network it is on, or trying: its leaving is not a failure of this one.
    if (s_Started && (s_WantConnect || s_Connected))
    {
        s_WantConnect = false;
        esp_wifi_disconnect();
    }
    if (s_Scanning)
    {
        esp_wifi_scan_stop();
        s_Scanning = false;
    }

    wifi_config_t wc = {};
    std::strncpy(reinterpret_cast<char*>(wc.sta.ssid), ssid, sizeof(wc.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char*>(wc.sta.password), password ? password : "", sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;  // accept whatever the AP advertises
    if (esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK)
    {
        fail("esp_wifi_set_config failed");
        return;
    }

    xEventGroupClearBits(s_WifiEvents, BIT_CONNECTED | BIT_DISCONNECT | BIT_GAVE_UP);
    s_EverConnected = false;
    s_Failures = 0;
    s_Status = WiFiStatus::Connecting;
    s_WantConnect = true;
    if (!s_Started)
    {
        // the start event connects
        if (!StartOnce())
        {
            fail("esp_wifi_start failed");
        }
        return;
    }
    // Started earlier (by a scan): no start event comes to connect on.
    const esp_err_t connectErr = esp_wifi_connect();
    if (connectErr != ESP_OK)
    {
        fail(std::string("esp_wifi_connect failed: ") + esp_err_to_name(connectErr));
    }
#else
    (void)ssid;
    (void)password;
    m_LastError = "Connect not supported on this platform";
#endif
}

bool ESPIDFWiFi::Connect(const char* ssid, const char* password, uint32_t timeoutMs)
{
#if defined(ESP32)
    BeginConnect(ssid, password);
    if (s_Status != WiFiStatus::Connecting)
    {
        return false;
    }
    const EventBits_t bits =
        xEventGroupWaitBits(s_WifiEvents, BIT_CONNECTED | BIT_GAVE_UP, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeoutMs));
    if (bits & BIT_CONNECTED)
    {
        DEKI_LOG_INFO("[wifi] connected to '%s'", ssid);
        return true;
    }
    m_LastError = (bits & BIT_GAVE_UP) ? "the network turned the connection down" : "connect timeout";
    DEKI_LOG_ERROR("[wifi] Connect to '%s' failed: %s (%lums)", ssid, m_LastError.c_str(),
                   static_cast<unsigned long>(timeoutMs));
    return false;
#else
    BeginConnect(ssid, password);
    (void)timeoutMs;
    return false;
#endif
}

void ESPIDFWiFi::Disconnect()
{
#if defined(ESP32)
    s_WantConnect = false;
    if (s_StackInited)
    {
        esp_wifi_disconnect();
    }
    s_Connected = false;
    s_Status = WiFiStatus::Off;
#endif
}

bool ESPIDFWiFi::IsConnected() const
{
#if defined(ESP32)
    return s_Connected;
#else
    return false;
#endif
}

WiFiStatus ESPIDFWiFi::GetStatus() const
{
#if defined(ESP32)
    return s_Status;
#else
    return WiFiStatus::Off;
#endif
}

bool ESPIDFWiFi::BeginScan()
{
#if defined(ESP32)
    if (s_Scanning)
    {
        return true;
    }
    // A scan fails while a connection is being made.
    if (s_WantConnect && !s_Connected)
    {
        return false;
    }
    if (!InitStackOnce() || !StartOnce())
    {
        return false;
    }
    wifi_scan_config_t config = {};
    config.show_hidden = false;
    s_ScanDone = false;
    const esp_err_t scanErr = esp_wifi_scan_start(&config, false);
    if (scanErr != ESP_OK)
    {
        DEKI_LOG_ERROR("[wifi] esp_wifi_scan_start failed: %s", esp_err_to_name(scanErr));
        return false;
    }
    s_Scanning = true;
    return true;
#else
    return false;
#endif
}

bool ESPIDFWiFi::IsScanning() const
{
#if defined(ESP32)
    CollectScan();
    return s_Scanning;
#else
    return false;
#endif
}

int ESPIDFWiFi::GetScanResults(DekiWifi::DekiAP* out, int maxCount)
{
#if defined(ESP32)
    CollectScan();
    if (!out || maxCount <= 0 || s_Scanning)
    {
        return 0;
    }
    const int count = std::min(maxCount, s_FoundCount);
    std::copy_n(s_Found, count, out);
    return count;
#else
    (void)out;
    (void)maxCount;
    return 0;
#endif
}

void ESPIDFWiFi::StartTimeSync(const char* server)
{
#if defined(ESP32)
    if (!server || server[0] == '\0' || s_TimeSyncStarted)
    {
        return;
    }
    s_TimeServer = server;
    // now, or once the stack is up
    StartSntp();
#else
    (void)server;
#endif
}

bool ESPIDFWiFi::IsTimeSynced() const
{
#if defined(ESP32)
    return s_TimeSynced;
#else
    return false;
#endif
}

int ESPIDFWiFi::ScanAPs(DekiWifi::DekiAP* out, int maxCount)
{
#if defined(ESP32)
    if (!out || maxCount <= 0)
    {
        return -1;
    }
    if (!InitStackOnce() || !StartOnce())
    {
        return -1;
    }

    wifi_scan_config_t scan_cfg = {};
    scan_cfg.show_hidden = false;
    const esp_err_t scanErr = esp_wifi_scan_start(&scan_cfg, true);
    if (scanErr != ESP_OK)
    {
        DEKI_LOG_ERROR("[wifi] esp_wifi_scan_start failed: %s", esp_err_to_name(scanErr));
        return -1;
    }

    uint16_t apCount = 0;
    esp_wifi_scan_get_ap_num(&apCount);
    apCount = std::min<uint16_t>(apCount, static_cast<uint16_t>(std::min(maxCount, 64)));
    if (apCount == 0)
    {
        esp_wifi_clear_ap_list();
        return 0;
    }

    auto records = std::make_unique<wifi_ap_record_t[]>(apCount);
    if (esp_wifi_scan_get_ap_records(&apCount, records.get()) != ESP_OK)
    {
        DEKI_LOG_ERROR("[wifi] esp_wifi_scan_get_ap_records failed");
        return -1;
    }
    for (int i = 0; i < apCount; ++i)
    {
        ToAP(records[i], out[i]);
    }
    return apCount;
#else
    (void)out;
    (void)maxCount;
    return -1;
#endif
}

}  // namespace DekiEsp32
