#include "application.h"
#include "probe.h"
#include "fault_monitor.h"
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
#include "settings.h"
#if CONFIG_USB_DAP_ENABLE
#include "usb_dap.h"
#endif

#include <esp_log.h>
#include <esp_app_desc.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <mdns.h>
#include <esp_netif.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>

#define TAG "Application"

static constexpr int64_t kIdleCheckIntervalUs = 5 * 1000 * 1000;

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

static std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

std::string Application::GetDefaultMdnsName() const {
    return ToLower(device_name_);
}

std::string Application::GetCustomMdnsName() const {
    std::lock_guard<std::mutex> lock(mdns_mutex_);
    return mdns_name_;
}

std::string Application::GetMdnsHostname() const {
    std::lock_guard<std::mutex> lock(mdns_mutex_);
    return (mdns_name_.empty() ? GetDefaultMdnsName() : mdns_name_) + ".local";
}

bool Application::SetMdnsName(const std::string& name, std::string* error) {
    std::string host = ToLower(name);
    if (host.size() > 6 && host.compare(host.size() - 6, 6, ".local") == 0) {
        host.resize(host.size() - 6);
    }
    // One DNS label (RFC 1123)
    bool valid = host.size() <= 63 && (host.empty() || (host.front() != '-' && host.back() != '-')) &&
                 std::all_of(host.begin(), host.end(), [](char c) {
                     return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
                 });
    if (!valid) {
        if (error != nullptr) {
            *error = "mDNS 名称只能包含字母、数字和 -，不能以 - 开头或结尾，最多 63 个字符";
        }
        return false;
    }
    if (host == GetDefaultMdnsName()) {
        host.clear();
    }

    std::lock_guard<std::mutex> lock(mdns_mutex_);
    if (host == mdns_name_) {
        return true;
    }
    mdns_name_ = host;
    Settings settings("mdns", true);
    if (host.empty()) {
        settings.EraseKey("hostname");
    } else {
        settings.SetString("hostname", host);
    }
    std::string current = host.empty() ? GetDefaultMdnsName() : host;
    if (mdns_started_) {
        mdns_hostname_set(current.c_str());
        mdns_instance_name_set(host.empty() ? device_name_.c_str() : current.c_str());
    }
    ESP_LOGI(TAG, "mDNS name: %s.local%s", current.c_str(), host.empty() ? " (default)" : "");
    return true;
}

void Application::Initialize() {
    auto app_desc = esp_app_get_description();
    ESP_LOGI(TAG, "%s v%s starting", app_desc->project_name, app_desc->version);
    device_name_ = MakeDeviceName(CONFIG_WIFI_AP_SSID_PREFIX);
    mdns_name_ = Settings("mdns").GetString("hostname");

    Probe::GetInstance().Initialize();
    // Before any server takes connections
    AccessControl::GetInstance().Initialize();
    InitializeButtons();
#if CONFIG_USB_DAP_ENABLE
    UsbDap::Start();
#endif

    // Wi-Fi: connect to a stored network, or open a hotspot
    auto& wifi = WifiService::GetInstance();
    wifi.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        // Handled right here rather than in the main task, so that the admin
        // page is gone before the network it was on
        bool station = event == NetworkEvent::Connected;
        if (station || event == NetworkEvent::HotspotEnter || event == NetworkEvent::WifiConfigModeEnter) {
#if CONFIG_LWIP_IPV6
            // Without an IPv6 address mDNS leaves AAAA queries unanswered, and
            // resolvers asking for both (macOS) wait 5 s for it on every lookup
            esp_netif_create_ip6_linklocal(esp_netif_get_handle_from_ifkey(station ? "WIFI_STA_DEF" : "WIFI_AP_DEF"));
#endif
            WebServer::GetInstance().Start();
            Schedule([this]() {
                StartMdns();
            });
        } else if (event == NetworkEvent::Disconnected || event == NetworkEvent::HotspotExit ||
                   event == NetworkEvent::WifiConfigModeExit) {
            WebServer::GetInstance().Stop();
        }
    });
    // "<name>.local" (answered by the DNS of the fallback hotspot for
    // resolvers that do not use mDNS for it) and the plain "<name>"
    wifi.SetLocalNameMatcher([this](const std::string& name) {
        std::string host = GetMdnsHostname();
        return name == host || name == host.substr(0, host.size() - 6);
    });
    wifi.Start(device_name_);

    // Listen on any interface: also usable from the hotspots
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

    // The target is left as without a probe once nobody uses it: in the main
    // task, which may access the target for it
    esp_timer_create_args_t args = {};
    args.callback = [](void* arg) {
        static_cast<Application*>(arg)->Schedule([]() {
            // A GDB session and the fault monitor need the target set up
            // even while they do not touch it (target running)
            if (!GdbServer::GetInstance().GetStatus().connected && !FaultMonitor::GetInstance().IsArmed()) {
                Probe::GetInstance().ReleaseIfIdle();
            }
        });
    };
    args.arg = this;
    args.name = "probe_idle";
    esp_timer_handle_t timer = nullptr;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_periodic(timer, kIdleCheckIntervalUs);
    }

    // The fault monitor, while started: in the main task too (the analysis
    // reads a lot), at most one poll queued
    args.callback = [](void* arg) {
        static std::atomic<bool> queued = false;
        if (!FaultMonitor::GetInstance().IsArmed() || queued.exchange(true)) {
            return;
        }
        static_cast<Application*>(arg)->Schedule([]() {
            queued = false;
            if (FaultMonitor::GetInstance().Poll()) {
                WebServer::GetInstance().CheckSoon();
            }
        });
    };
    args.name = "fault_monitor";
    timer = nullptr;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_periodic(timer, FaultMonitor::kPollIntervalUs);
    }
}

void Application::StartMdns() {
    std::string host;
    {
        std::lock_guard<std::mutex> lock(mdns_mutex_);
        if (mdns_started_) {
            return;
        }
        if (mdns_init() != ESP_OK) {
            ESP_LOGW(TAG, "mDNS init failed");
            return;
        }
        host = mdns_name_.empty() ? GetDefaultMdnsName() : mdns_name_;
        mdns_hostname_set(host.c_str());
        mdns_instance_name_set(mdns_name_.empty() ? device_name_.c_str() : host.c_str());
        mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
        mdns_service_add(nullptr, "_gdbserver", "_tcp", CONFIG_GDB_SERVER_PORT, nullptr, 0);
        mdns_started_ = true;
    }
    host += ".local";
    ESP_LOGI(TAG, "mDNS: %s, GDB: target extended-remote %s:%d, RTT: nc %s %d", host.c_str(),
             host.c_str(), CONFIG_GDB_SERVER_PORT, host.c_str(), CONFIG_RTT_SERVER_PORT);
#if CONFIG_UART_BRIDGE_ENABLE
    ESP_LOGI(TAG, "UART: nc %s %d", host.c_str(), CONFIG_UART_BRIDGE_PORT);
#endif
#if CONFIG_ELAPHURELINK_ENABLE
    ESP_LOGI(TAG, "elaphureLink: %s:%d", host.c_str(), CONFIG_ELAPHURELINK_PORT);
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
