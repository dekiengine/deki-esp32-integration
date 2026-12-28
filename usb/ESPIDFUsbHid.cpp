#include "ESPIDFUsbHid.h"

#if defined(DEKI_ESP32_HAS_USB_HID)

#include <deki/LogSystem.h>

#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <hal/usb_dwc_hal.h>
#include <hal/usb_dwc_ll.h>
#include <soc/usb_utmi_struct.h>
#include <usb/hid_host.h>
#include <usb/hid_usage_keyboard.h>
#include <usb/usb_host.h>

#include <algorithm>
#include <memory>

namespace DekiEsp32
{

namespace
{

using DekiInput::UsbHidReport;

// A 1000 Hz mouse sends 17 reports in a frame at 60.
constexpr UBaseType_t kReportQueue = 64;
constexpr UBaseType_t kTaskPriority = 5;
constexpr uint32_t kTaskStack = 4096;

// No keyboard or mouse sends longer reports.
constexpr size_t kLongestReport = 64;

class UsbHid;

// A keyboard or mouse that was opened: what its callback is given.
struct OpenedDevice
{
    UsbHid* host;
    DekiInput::UsbMouseFormat mouse;
};

// What the driver's own task is asked to do with a device: opening one waits
// for its answers, which the driver's callbacks must not do.
struct Request
{
    hid_host_device_handle_t handle;
    enum class What : uint8_t
    {
        Open,
        Restart,
        Close
    } what;
    // The one to close.
    OpenedDevice* device = nullptr;
};

#if !defined(USB_DWC_HAL_INIT_HAS_CONFIG)
// What usb_host_config_t::fsls_only does. ESP-IDF 6.1.0 has no way for the
// library to ask for it, and the library then refuses to start with it.
void KeepToFullSpeed()
{
    if (!USB_DWC_HS.hcfg_reg.fslssupp)
    {
        usb_dwc_ll_hcfg_set_fsls_supp_only(&USB_DWC_HS);
    }
}
#endif

class UsbHid : public DekiInput::IUsbHidHost
{
public:
    bool Start(const DekiInput::UsbHostSettings& settings) override;
    bool TakeReport(UsbHidReport& out) override { return m_Reports && xQueueReceive(m_Reports, &out, 0) == pdTRUE; }

private:
    static void LibraryTask(void*);
    static void DeviceTask(void* self);
    static void OnDevice(hid_host_device_handle_t handle, hid_host_driver_event_t event, void* self);
    static void OnReport(hid_host_device_handle_t handle, hid_host_interface_event_t event, void* device);

    void Open(hid_host_device_handle_t handle);
    void Post(const UsbHidReport& report);

    QueueHandle_t m_Reports = nullptr;
    QueueHandle_t m_Requests = nullptr;
    bool m_Started = false;
};

// Which device and which of its interfaces: a wireless receiver is a keyboard
// and a mouse in one.
UsbHidReport ReportFrom(const hid_host_dev_params_t& params)
{
    UsbHidReport report;
    report.device = static_cast<uint16_t>((params.addr << 8) | params.iface_num);
    report.kind = params.proto == HID_PROTOCOL_KEYBOARD ? UsbHidReport::Kind::Keyboard : UsbHidReport::Kind::Mouse;
    return report;
}

bool UsbHid::Start(const DekiInput::UsbHostSettings& settings)
{
    if (m_Started)
    {
        return true;
    }

    if (settings.hubResetPin >= 0)
    {
        const auto pin = static_cast<gpio_num_t>(settings.hubResetPin);
        if (!GPIO_IS_VALID_OUTPUT_GPIO(pin))
        {
            DEKI_LOG_ERROR("USB: GPIO %d cannot reset the hub", settings.hubResetPin);
            return false;
        }
        gpio_reset_pin(pin);
        gpio_set_level(pin, 0);
        gpio_set_direction(pin, GPIO_MODE_OUTPUT);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(pin, 1);
    }

    m_Reports = xQueueCreate(kReportQueue, sizeof(UsbHidReport));
    m_Requests = xQueueCreate(16, sizeof(Request));
    if (!m_Reports || !m_Requests)
    {
        DEKI_LOG_ERROR("USB: no memory for the host");
        return false;
    }

    // Keyboards and mice are low and full speed. The library cannot reach
    // them through a hub that runs at high speed (that takes split
    // transactions), so the port, and a hub on it, run at full speed.
    usb_host_config_t host = {};
#if defined(USB_DWC_HAL_INIT_HAS_CONFIG)
    host.fsls_only = true;
#else
    host.root_port_unpowered = true;
#endif
    esp_err_t error = usb_host_install(&host);
    if (error != ESP_OK)
    {
        DEKI_LOG_ERROR("USB: the host library did not start: %s", esp_err_to_name(error));
        return false;
    }
    // A low-speed device behind a full-speed hub is spoken to with a preamble
    // before each packet. The port's PHY sends it only with this on, which
    // ESP-IDF 6.1 leaves off, and most keyboards and mice are low speed
    // (github.com/espressif/esp-usb/issues/689).
    USB_UTMI.fc_06.pre_hphy_lsie = 1;
#if !defined(USB_DWC_HAL_INIT_HAS_CONFIG)
    KeepToFullSpeed();
    usb_host_lib_set_root_port_power(true);
#endif

    if (xTaskCreate(LibraryTask, "usb_host", kTaskStack, nullptr, kTaskPriority, nullptr) != pdPASS ||
        xTaskCreate(DeviceTask, "usb_hid_open", kTaskStack, this, kTaskPriority - 1, nullptr) != pdPASS)
    {
        DEKI_LOG_ERROR("USB: no memory for the host's tasks");
        return false;
    }

    hid_host_driver_config_t hid = {};
    hid.create_background_task = true;
    hid.task_priority = kTaskPriority;
    hid.stack_size = kTaskStack;
    hid.core_id = tskNO_AFFINITY;
    hid.callback = OnDevice;
    hid.callback_arg = this;
    error = hid_host_install(&hid);
    if (error != ESP_OK)
    {
        DEKI_LOG_ERROR("USB: the keyboard and mouse driver did not start: %s", esp_err_to_name(error));
        return false;
    }
    m_Started = true;
    return true;
}

void UsbHid::LibraryTask(void*)
{
    for (;;)
    {
#if !defined(USB_DWC_HAL_INIT_HAS_CONFIG)
        // Again after each round of events: unplugging the port resets the
        // controller, and this with it, before the next device is seen.
        KeepToFullSpeed();
#endif
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

void UsbHid::DeviceTask(void* self)
{
    auto& me = *static_cast<UsbHid*>(self);
    Request request;
    for (;;)
    {
        if (xQueueReceive(me.m_Requests, &request, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }
        switch (request.what)
        {
            case Request::What::Open: me.Open(request.handle); break;
            case Request::What::Restart:
                // Not at once: one being pulled out fails again and again
                // until the hub says it is gone.
                vTaskDelay(pdMS_TO_TICKS(100));
                hid_host_device_stop(request.handle);
                hid_host_device_start(request.handle);
                break;
            case Request::What::Close:
                hid_host_device_close(request.handle);
                delete request.device;
                break;
        }
    }
}

void UsbHid::OnDevice(hid_host_device_handle_t handle, hid_host_driver_event_t event, void* self)
{
    if (event == HID_HOST_DRIVER_EVENT_CONNECTED)
    {
        const Request request{ handle, Request::What::Open };
        xQueueSend(static_cast<UsbHid*>(self)->m_Requests, &request, 0);
    }
}

void UsbHid::Open(hid_host_device_handle_t handle)
{
    hid_host_dev_params_t params = {};
    if (hid_host_device_get_params(handle, &params) != ESP_OK)
    {
        return;
    }
    // The ones that speak the boot protocol: every keyboard and mouse. A
    // device's other interfaces (media keys, a vendor's own) are left alone.
    if (params.sub_class != HID_SUBCLASS_BOOT_INTERFACE ||
        (params.proto != HID_PROTOCOL_KEYBOARD && params.proto != HID_PROTOCOL_MOUSE))
    {
        return;
    }
    const char* what = params.proto == HID_PROTOCOL_KEYBOARD ? "keyboard" : "mouse";

    auto device = std::make_unique<OpenedDevice>(OpenedDevice{ this, {} });
    hid_host_device_config_t config = {};
    config.callback = OnReport;
    config.callback_arg = device.get();
    esp_err_t error = hid_host_device_open(handle, &config);
    if (error == ESP_OK)
    {
        // Its callback's from here on, until it is unplugged.
        OpenedDevice& opened = *device.release();
        // A keyboard speaks the boot protocol. A mouse has no wheel in that
        // one, so it speaks its own when its description can be followed.
        hid_report_protocol_t protocol = HID_REPORT_PROTOCOL_BOOT;
        if (params.proto == HID_PROTOCOL_MOUSE)
        {
            size_t length = 0;
            const uint8_t* description = hid_host_get_report_descriptor(handle, &length);
            if (description && opened.mouse.Read(description, length))
            {
                protocol = HID_REPORT_PROTOCOL_REPORT;
            }
            DEKI_LOG_INFO("USB: the mouse has %s", opened.mouse.HasWheel() ? "a wheel" : "no wheel that can be read");
        }
        error = hid_class_request_set_protocol(handle, protocol);
        if (error == ESP_OK && params.proto == HID_PROTOCOL_KEYBOARD)
        {
            // Reports only when a key changes. One that cannot sends the
            // same report again and again, which changes nothing.
            hid_class_request_set_idle(handle, 0, 0);
        }
        if (error == ESP_OK)
        {
            error = hid_host_device_start(handle);
        }
    }
    if (error != ESP_OK)
    {
        DEKI_LOG_ERROR("USB: a %s was plugged in but did not start: %s", what, esp_err_to_name(error));
        return;
    }
    DEKI_LOG_INFO("USB: %s plugged in", what);

    // Known from now on, not from the first key or movement.
    UsbHidReport first = ReportFrom(params);
    first.length = sizeof(first.bytes);
    Post(first);
}

void UsbHid::OnReport(hid_host_device_handle_t handle, hid_host_interface_event_t event, void* device)
{
    auto& opened = *static_cast<OpenedDevice*>(device);
    UsbHid& me = *opened.host;
    hid_host_dev_params_t params = {};
    if (hid_host_device_get_params(handle, &params) != ESP_OK)
    {
        return;
    }
    UsbHidReport report = ReportFrom(params);
    switch (event)
    {
        case HID_HOST_INTERFACE_EVENT_INPUT_REPORT:
        {
            uint8_t data[kLongestReport];
            size_t length = 0;
            if (hid_host_device_get_raw_input_report_data(handle, data, sizeof(data), &length) != ESP_OK)
            {
                break;
            }
            if (report.kind == UsbHidReport::Kind::Keyboard)
            {
                report.length = static_cast<uint8_t>(std::min(length, sizeof(report.bytes)));
                std::copy(data, data + report.length, report.bytes);
                me.Post(report);
            }
            else if (opened.mouse.Translate(data, length, report))
            {
                me.Post(report);
            }
            break;
        }
        case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
        {
            const Request request{ handle, Request::What::Restart };
            xQueueSend(me.m_Requests, &request, 0);
            break;
        }
        case HID_HOST_INTERFACE_EVENT_DISCONNECTED:
        {
            report.kind = UsbHidReport::Kind::Gone;
            me.Post(report);
            const Request request{ handle, Request::What::Close, &opened };
            xQueueSend(me.m_Requests, &request, 0);
            DEKI_LOG_INFO("USB: %s unplugged", params.proto == HID_PROTOCOL_KEYBOARD ? "keyboard" : "mouse");
            break;
        }
        default: break;
    }
}

void UsbHid::Post(const UsbHidReport& report)
{
    // Full while the game does not read (a scene loading): the oldest goes.
    // A report says everything held, so what is held now stays right.
    while (xQueueSend(m_Reports, &report, 0) != pdTRUE)
    {
        UsbHidReport oldest;
        xQueueReceive(m_Reports, &oldest, 0);
    }
}

}  // namespace

DekiInput::IUsbHidHost* ESPIDFUsbHid()
{
    static UsbHid s_Usb;
    return &s_Usb;
}

}  // namespace DekiEsp32

#endif
