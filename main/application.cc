#include "application.h"
#include "probe.h"
#include "gdb_server.h"
#include "rtt_server.h"
#include "access_control.h"
#if CONFIG_UART_BRIDGE_ENABLE
#include "uart_bridge.h"
#endif
#if CONFIG_ELAPHURELINK_ENABLE
#include "elaphure_link.h"
#endif
#include "wifi_service.h"
#include "web_server.h"
#if CONFIG_USB_DAP_ENABLE
#include "usb_dap.h"
#endif

#include <esp_log.h>
#include <esp_app_desc.h>
#include <esp_mac.h>
#include <mdns.h>
#include <esp_netif.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#define TAG "Application"

// "<prefix>-XXXXXX" with the last 3 bytes of the base MAC
static std::string MakeDeviceName(const char* prefix) {
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    char name[33];
    snprintf(name, sizeof(name), "%s-%02X%02X%02X", prefix, mac[3], mac[4], mac[5]);
    return name;
}

Application::Application() {
    event_group_ = xEventGroupCreate();
}

Application::~Application() {
    vEventGroupDelete(event_group_);
}

std::string Application::GetMdnsHostname() const {
    std::string host = device_name_;
    std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return std::tolower(c); });
    return host + ".local";
}

void Application::Initialize() {
    auto app_desc = esp_app_get_description();
    ESP_LOGI(TAG, "%s v%s starting", app_desc->project_name, app_desc->version);
    device_name_ = MakeDeviceName(CONFIG_WIFI_AP_SSID_PREFIX);

    Probe::GetInstance().Initialize();
    // Before any server takes connections
    AccessControl::GetInstance().Initialize();
    InitializeButtons();
#if CONFIG_USB_DAP_ENABLE
    UsbDap::Start();
#endif

    // Wi-Fi: connect to a stored network, or open the provisioning hotspot
    auto& wifi = WifiService::GetInstance();
    wifi.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        // Handled right here rather than in the main task. Entering config mode
        // emits Disconnected just before the hotspot starts its own server on
        // port 80, so ours must be gone by then.
        if (event == NetworkEvent::Connected) {
#if CONFIG_LWIP_IPV6
            // Without an IPv6 address mDNS leaves AAAA queries unanswered, and
            // resolvers asking for both (macOS) wait 5 s for it on every lookup
            esp_netif_create_ip6_linklocal(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"));
#endif
            WebServer::GetInstance().Start();
            Schedule([this]() {
                StartMdns();
            });
        } else if (event == NetworkEvent::Disconnected) {
            WebServer::GetInstance().Stop();
        }
    });
    wifi.Start(device_name_);

    // Listen on any interface: also usable from the provisioning hotspot
    GdbServer::GetInstance().Start();
    // The page shows new RTT output without waiting for the periodic check
    RttServer::GetInstance().SetOutputCallback([]() {
        WebServer::GetInstance().CheckSoon();
    });
    RttServer::GetInstance().Start();
#if CONFIG_ELAPHURELINK_ENABLE
    ElaphureLink::GetInstance().Start();
#endif
#if CONFIG_UART_BRIDGE_ENABLE
    UartBridge::GetInstance().SetOutputCallback([]() {
        WebServer::GetInstance().CheckSoon();
    });
    UartBridge::GetInstance().Start();
#endif
}

void Application::StartMdns() {
    if (mdns_started_) {
        return;
    }
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed");
        return;
    }
    std::string host = GetMdnsHostname();
    host.resize(host.size() - strlen(".local"));
    mdns_hostname_set(host.c_str());
    mdns_instance_name_set(device_name_.c_str());
    mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
    mdns_service_add(nullptr, "_gdbserver", "_tcp", CONFIG_GDB_SERVER_PORT, nullptr, 0);
    mdns_started_ = true;
    ESP_LOGI(TAG, "mDNS: %s, GDB: target extended-remote %s:%d, RTT: nc %s %d", GetMdnsHostname().c_str(),
             GetMdnsHostname().c_str(), CONFIG_GDB_SERVER_PORT, GetMdnsHostname().c_str(), CONFIG_RTT_SERVER_PORT);
#if CONFIG_UART_BRIDGE_ENABLE
    ESP_LOGI(TAG, "UART: nc %s %d", GetMdnsHostname().c_str(), CONFIG_UART_BRIDGE_PORT);
#endif
#if CONFIG_ELAPHURELINK_ENABLE
    ESP_LOGI(TAG, "elaphureLink: %s:%d", GetMdnsHostname().c_str(), CONFIG_ELAPHURELINK_PORT);
#endif
}

void Application::InitializeButtons() {
#if CONFIG_BOOT_BUTTON_GPIO >= 0
    boot_button_ = std::make_unique<Button>(static_cast<gpio_num_t>(CONFIG_BOOT_BUTTON_GPIO));
    boot_button_->OnLongPress([this]() {
        Schedule([]() {
            WifiService::GetInstance().EnterWifiConfigMode();
        });
    });
#endif
}

void Application::Run() {
    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }
    }
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}
