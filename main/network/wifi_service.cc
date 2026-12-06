#include "wifi_service.h"
#include "settings.h"

#include <freertos/task.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_wifi.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <utility>

static const char* TAG = "WifiService";

// For the first connection after boot / leaving a hotspot, and for getting
// a lost connection back, before the fallback hotspot opens
static constexpr int kConnectTimeoutSec = 60;
// Scans in a row without any saved network that open the fallback hotspot
// before kConnectTimeoutSec (the second one comes kMinScanIntervalSec later)
static constexpr int kEmptyScansBeforeHotspot = 2;
// The station rescans while no saved network can be reached, doubling the wait
static constexpr int kMinScanIntervalSec = 10;
static constexpr int kMaxScanIntervalSec = 300;
// Reconnects to the same network before trying the next one
static constexpr int kMaxRetries = 5;
// Refreshes the network list of the setup page, and looks for the saved
// networks from the fallback hotspot
static constexpr int kConfigScanIntervalSec = 10;
// Minimum time in an automatically opened config mode before it is left by
// itself, after an auto exit failed to connect; doubles on each failure
static constexpr int kMinAutoExitHoldSec = 60;
static constexpr int kMaxAutoExitHoldSec = 600;
static constexpr int kQueueSize = 16;
static constexpr int kTaskStackSize = 4096;
static constexpr int kMaxHotspotClients = 4;
// WPA2 passphrase
static constexpr size_t kMinHotspotPasswordLength = 8;
static constexpr size_t kMaxHotspotPasswordLength = 63;
// How often the idle time is checked for power save
static constexpr int kIdleCheckIntervalMs = 1000;

// Credential test from the setup page
static constexpr int kTestAttempts = 2;
static constexpr int kTestRetryDelayMs = 3000;
#if CONFIG_SOC_WIFI_SUPPORT_5G
static constexpr int kTestTimeoutMs = 25000;  // Scanning both bands takes longer
#else
static constexpr int kTestTimeoutMs = 15000;
#endif
static constexpr EventBits_t kTestConnected = BIT0;
static constexpr EventBits_t kTestFailed = BIT1;

static std::string IpToString(uint32_t ip) {
    esp_ip4_addr_t addr = {.addr = ip};
    char str[16];
    esp_ip4addr_ntoa(&addr, str, sizeof(str));
    return str;
}

static void SetStaCredential(wifi_config_t& config, const std::string& ssid, const std::string& password) {
    memcpy(config.sta.ssid, ssid.data(), std::min(ssid.size(), sizeof(config.sta.ssid)));
    memcpy(config.sta.password, password.data(), std::min(password.size(), sizeof(config.sta.password)));
    // A WPA passphrase is at least 8 chars. Set the threshold to WPA2 here,
    // otherwise the driver raises it from OPEN on its own and logs a warning.
    // Shorter passwords keep OPEN so open and WEP networks still connect.
    if (password.size() >= 8) {
        config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    }
    // Some WPA3 routers only accept hash-to-element
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
}

// Strongest first. Also frees the driver's copy of the results.
static std::vector<wifi_ap_record_t> FetchScanRecords() {
    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    std::vector<wifi_ap_record_t> records(count);
    if (count == 0 || esp_wifi_scan_get_ap_records(&count, records.data()) != ESP_OK) {
        esp_wifi_clear_ap_list();
        count = 0;
    }
    records.resize(count);
    std::sort(records.begin(), records.end(), [](const wifi_ap_record_t& a, const wifi_ap_record_t& b) {
        return a.rssi > b.rssi;
    });
    return records;
}

// The 2.4 GHz channel among 1 / 6 / 11 with the least traffic nearby: the
// networks on it and the overlapping ones, weighted by signal strength
static uint8_t PickQuietChannel(const std::vector<wifi_ap_record_t>& records) {
    static constexpr uint8_t kChannels[] = {1, 6, 11};
    uint8_t best = kChannels[0];
    int best_load = INT_MAX;
    for (uint8_t channel : kChannels) {
        int load = 0;
        for (auto& record : records) {
            if (record.primary >= 1 && record.primary <= 14 && std::abs(record.primary - channel) < 5) {
                load += std::max(record.rssi + 100, 1);
            }
        }
        if (load < best_load) {
            best = channel;
            best_load = load;
        }
    }
    return best;
}

static std::string ValidateHotspotPassword(const std::string& password) {
    if (password.empty()) {
        return "";
    }
    if (password.size() < kMinHotspotPasswordLength || password.size() > kMaxHotspotPasswordLength) {
        return "热点密码需要 8 到 63 个字符";
    }
    bool printable = std::all_of(password.begin(), password.end(), [](char c) {
        return c >= 0x20 && c <= 0x7E;
    });
    if (!printable) {
        return "热点密码只能包含英文字母、数字和英文符号";
    }
    return "";
}

static std::string DescribeTestFailure(int reason) {
    switch (reason) {
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return WifiService::Supports5G() ? "找不到该 Wi-Fi" : "找不到该 Wi-Fi（本设备只支持 2.4 GHz）";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            return "加密方式不匹配，请确认该 Wi-Fi 是否需要密码";
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
            return "连接失败，请检查密码";
        default:
            return "连接失败（原因 " + std::to_string(reason) + "）";
    }
}

WifiService::WifiService() {
    test_events_ = xEventGroupCreate();
}

void WifiService::Start(const std::string& device_name) {
    device_name_ = device_name;
    queue_ = xQueueCreate(kQueueSize, sizeof(Message));

    std::string password = Settings("hotspot").GetString("password", CONFIG_WIFI_HOTSPOT_PASSWORD);
    auto error = ValidateHotspotPassword(password);
    if (!error.empty()) {
        ESP_LOGW(TAG, "Hotspot password ignored: %s", error.c_str());
        password.clear();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        hotspot_password_ = password;
    }
    int timeout = Settings("wifi_ps").GetInt("timeout", CONFIG_WIFI_POWER_SAVE_TIMEOUT);
    power_save_timeout_sec_ = std::clamp(timeout, 0, kMaxPowerSaveTimeoutSec);
    last_activity_us_ = esp_timer_get_time();

    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }

    sta_netif_ = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(sta_netif_, device_name_.c_str());

    ap_netif_ = esp_netif_create_default_wifi_ap();
    esp_netif_ip_info_t ip_info = {};
    esp_netif_str_to_ip4(ConfigPortal::kAddress, &ip_info.ip);
    ip_info.gw = ip_info.ip;
    esp_netif_set_ip4_addr(&ip_info.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(ap_netif_);
    esp_netif_set_ip_info(ap_netif_, &ip_info);
    esp_netif_dhcps_start(ap_netif_);

    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    // Credentials are kept in WifiStore, not by the driver
    config.nvs_enable = false;
    ESP_ERROR_CHECK(esp_wifi_init(&config));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &EventHandler, this, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &EventHandler, this, nullptr));

    esp_timer_create_args_t timer_args = {};
    timer_args.arg = this;
    timer_args.dispatch_method = ESP_TIMER_TASK;
    timer_args.name = "wifi_scan";
    timer_args.callback = [](void* arg) {
        static_cast<WifiService*>(arg)->Post(MessageType::ScanTimer);
    };
    esp_timer_create(&timer_args, &scan_timer_);
    timer_args.name = "wifi_connect";
    timer_args.callback = [](void* arg) {
        static_cast<WifiService*>(arg)->Post(MessageType::ConnectTimeout);
    };
    esp_timer_create(&timer_args, &connect_timer_);
    timer_args.name = "wifi_exit_config";
    timer_args.callback = [](void* arg) {
        static_cast<WifiService*>(arg)->Post(MessageType::ExitConfig);
    };
    esp_timer_create(&timer_args, &exit_timer_);
    // Only posts once the station has been idle long enough
    timer_args.name = "wifi_idle";
    timer_args.callback = [](void* arg) {
        auto* self = static_cast<WifiService*>(arg);
        int timeout = self->power_save_timeout_sec_;
        if (timeout > 0 && !self->power_save_ && self->mode_ == Mode::Station && self->IsConnected() &&
            esp_timer_get_time() - self->last_activity_us_ >= timeout * 1000000LL) {
            self->Post(MessageType::IdleCheck);
        }
    };
    esp_timer_create(&timer_args, &idle_timer_);
    esp_timer_start_periodic(idle_timer_, kIdleCheckIntervalMs * 1000ULL);

    xTaskCreate([](void* arg) {
        static_cast<WifiService*>(arg)->Run();
    }, "wifi", kTaskStackSize, this, 5, nullptr);
    Post(MessageType::Begin);
}

void WifiService::SetNetworkEventCallback(NetworkEventCallback callback) {
    network_event_callback_ = std::move(callback);
}

void WifiService::SetLocalNameMatcher(DnsServer::NameMatcher matcher) {
    local_name_matcher_ = std::move(matcher);
}

bool WifiService::IsLocalName(const std::string& name) const {
    return local_name_matcher_ && local_name_matcher_(name);
}

void WifiService::EnterWifiConfigMode() {
    ESP_LOGI(TAG, "Entering config mode");
    Post(MessageType::EnterConfig);
}

void WifiService::ExitWifiConfigMode(int delay_ms) {
    if (delay_ms <= 0) {
        Post(MessageType::ExitConfig);
        return;
    }
    esp_timer_stop(exit_timer_);
    esp_timer_start_once(exit_timer_, delay_ms * 1000ULL);
}

void WifiService::Post(MessageType type, uint32_t value) {
    if (queue_ == nullptr) {
        return;
    }
    Message message = {type, value};
    if (xQueueSend(queue_, &message, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGE(TAG, "Queue full, message %d dropped", (int)type);
    }
}

void WifiService::Run() {
    Message message;
    while (true) {
        if (xQueueReceive(queue_, &message, portMAX_DELAY) == pdTRUE) {
            HandleMessage(message);
        }
    }
}

// Runs in the event loop task: hand everything over to the Wi-Fi task
void WifiService::EventHandler(void* arg, esp_event_base_t base, int32_t id, void* data) {
    auto* self = static_cast<WifiService*>(arg);
    if (base == IP_EVENT) {
        self->Post(MessageType::GotIp, static_cast<ip_event_got_ip_t*>(data)->ip_info.ip.addr);
        return;
    }
    switch (id) {
        case WIFI_EVENT_STA_START:
            self->Post(MessageType::StaStart);
            break;
        case WIFI_EVENT_SCAN_DONE:
            self->Post(MessageType::ScanDone, static_cast<wifi_event_sta_scan_done_t*>(data)->status);
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
            self->Post(MessageType::Disconnected, static_cast<wifi_event_sta_disconnected_t*>(data)->reason);
            break;
        case WIFI_EVENT_AP_STACONNECTED:
            ESP_LOGI(TAG, "Client " MACSTR " joined the hotspot",
                     MAC2STR(static_cast<wifi_event_ap_staconnected_t*>(data)->mac));
            break;
        case WIFI_EVENT_AP_STADISCONNECTED:
            ESP_LOGI(TAG, "Client " MACSTR " left the hotspot",
                     MAC2STR(static_cast<wifi_event_ap_stadisconnected_t*>(data)->mac));
            break;
        default:
            break;
    }
}

// Driver events are interpreted according to the current mode. Events left
// over from the previous mode are harmless: the station ignores them unless
// it is scanning / connecting, and the credential test clears them first.
void WifiService::HandleMessage(const Message& message) {
    Mode mode = mode_;
    switch (message.type) {
        case MessageType::Begin:
            Connect();
            break;
        case MessageType::EnterConfig:
            StartConfigMode();
            break;
        case MessageType::ExitConfig:
            if (mode == Mode::Config) {
                StopConfigMode();
            } else if (mode == Mode::Hotspot) {
                StopHotspot();
            }
            break;
        case MessageType::ConnectTimeout:
            if (mode == Mode::Station && !IsConnected()) {
                ESP_LOGW(TAG, "Not connected after %d s", kConnectTimeoutSec);
                OpenHotspot();
            }
            break;
        case MessageType::StaStart:
        case MessageType::ScanTimer:
            if (mode == Mode::Station) {
                StartStationScan();
            } else if (mode == Mode::Config) {
                StartConfigScan();
            } else if (mode == Mode::Hotspot) {
                StartHotspotScan();
            }
            break;
        case MessageType::ScanDone:
            if (mode == Mode::Station) {
                OnStationScanDone();
            } else if (mode == Mode::Config) {
                OnConfigScanDone(message.value == 0);
            } else if (mode == Mode::Hotspot) {
                OnHotspotScanDone(message.value == 0);
            } else {
                esp_wifi_clear_ap_list();
            }
            break;
        case MessageType::Disconnected:
            if (mode == Mode::Station) {
                OnStationDisconnected(message.value);
            } else if (mode == Mode::Config) {
                test_reason_ = message.value;
                xEventGroupSetBits(test_events_, kTestFailed);
            }
            break;
        case MessageType::GotIp:
            if (mode == Mode::Station) {
                OnStationGotIp(message.value);
            } else if (mode == Mode::Config) {
                test_ip_ = message.value;
                xEventGroupSetBits(test_events_, kTestConnected);
            }
            break;
        case MessageType::IdleCheck:
            EnterPowerSave();
            break;
        case MessageType::Wake:
            ExitPowerSave();
            break;
    }
}

void WifiService::OnNetworkEvent(NetworkEvent event, const std::string& data) {
    if (network_event_callback_) {
        network_event_callback_(event, data);
    }
}

void WifiService::SetState(bool connected, const std::string& ssid, const std::string& ip) {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = connected;
    ssid_ = ssid;
    ip_ = ip;
}

// ==================== Station ====================

// Connect to the saved networks, or open the hotspot if there are none
void WifiService::Connect() {
    if (store_.IsEmpty()) {
        ESP_LOGI(TAG, "No saved network");
        StartConfigMode();
    } else {
        StartStation();
    }
}

void WifiService::StartStation() {
    ESP_LOGI(TAG, "Starting station");
    mode_ = Mode::Station;
    candidates_.clear();
    scanning_ = false;
    connecting_ = false;
    scan_interval_sec_ = kMinScanIntervalSec;
    empty_scans_ = 0;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    // WIFI_EVENT_STA_START starts the first scan
    ESP_ERROR_CHECK(esp_wifi_start());
#if CONFIG_SOC_WIFI_SUPPORT_5G
    esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
#endif
    // Modem sleep holds every packet until the next DTIM beacon (~100 ms);
    // GDB waits for each reply before sending the next request
    esp_wifi_set_ps(WIFI_PS_NONE);

    esp_timer_stop(connect_timer_);
    esp_timer_start_once(connect_timer_, kConnectTimeoutSec * 1000000ULL);
}

void WifiService::StopStation() {
    ExitPowerSave();
    esp_timer_stop(scan_timer_);
    esp_timer_stop(connect_timer_);
    mode_ = Mode::Off;
    candidates_.clear();
    scanning_ = false;
    connecting_ = false;
    esp_wifi_stop();
    SetState(false, "", "");
    ESP_LOGI(TAG, "Station stopped");
}

void WifiService::StartStationScan() {
    if (scanning_ || connecting_ || IsConnected()) {
        return;
    }
    esp_err_t err = esp_wifi_scan_start(nullptr, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to start scan: %s", esp_err_to_name(err));
        ScheduleStationScan();
        return;
    }
    scanning_ = true;
    OnNetworkEvent(NetworkEvent::Scanning);
}

void WifiService::ScheduleStationScan() {
    ESP_LOGI(TAG, "Next scan in %d s", scan_interval_sec_);
    esp_timer_stop(scan_timer_);
    esp_timer_start_once(scan_timer_, scan_interval_sec_ * 1000000ULL);
    scan_interval_sec_ = std::min(scan_interval_sec_ * 2, kMaxScanIntervalSec);
}

void WifiService::OnStationScanDone() {
    auto records = FetchScanRecords();
    if (!scanning_) {
        return;
    }
    scanning_ = false;

    if (!records.empty()) {
        hotspot_channel_ = PickQuietChannel(records);
    }

    // One candidate per saved network in range, strongest first
    candidates_.clear();
    auto saved = store_.GetAll();
    for (auto& record : records) {
        std::string ssid(reinterpret_cast<const char*>(record.ssid));
        auto it = std::find_if(saved.begin(), saved.end(), [&](const WifiCredential& network) {
            return network.ssid == ssid;
        });
        if (it == saved.end()) {
            continue;
        }
        ESP_LOGI(TAG, "Found %s, RSSI %d, channel %d", ssid.c_str(), record.rssi, record.primary);
        candidates_.push_back({it->ssid, it->password, record.primary});
        saved.erase(it);
    }

    if (candidates_.empty()) {
        ESP_LOGI(TAG, "No saved network in range (%u networks found)", (unsigned)records.size());
        empty_scans_++;
        // Still waiting for a connection: no point in waiting for the timeout
        if (empty_scans_ >= kEmptyScansBeforeHotspot && esp_timer_is_active(connect_timer_)) {
            OpenHotspot();
            return;
        }
        ScheduleStationScan();
        return;
    }
    empty_scans_ = 0;
    ConnectNext();
}

void WifiService::ConnectNext() {
    current_ = candidates_.front();
    candidates_.erase(candidates_.begin());
    connecting_ = true;
    retries_ = 0;
    SetState(false, current_.ssid, "");
    ESP_LOGI(TAG, "Connecting to %s", current_.ssid.c_str());
    OnNetworkEvent(NetworkEvent::Connecting, current_.ssid);

    wifi_config_t config = {};
    SetStaCredential(config, current_.ssid, current_.password);
    // The scan has just found it there
    config.sta.channel = current_.channel;
    config.sta.scan_method = WIFI_FAST_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to connect to %s: %s", current_.ssid.c_str(), esp_err_to_name(err));
        connecting_ = false;
        ScheduleStationScan();
    }
}

void WifiService::OnStationDisconnected(int reason) {
    if (IsConnected()) {
        ESP_LOGW(TAG, "Disconnected from %s, reason %d", current_.ssid.c_str(), reason);
        ExitPowerSave();
        SetState(false, current_.ssid, "");
        OnNetworkEvent(NetworkEvent::Disconnected);
        connecting_ = true;
        retries_ = 0;
        empty_scans_ = 0;
        // Not back within the timeout: open the fallback hotspot
        esp_timer_stop(connect_timer_);
        esp_timer_start_once(connect_timer_, kConnectTimeoutSec * 1000000ULL);
        esp_wifi_connect();
        return;
    }
    if (!connecting_) {
        return;
    }

    if (retries_ < kMaxRetries) {
        retries_++;
        ESP_LOGW(TAG, "Failed to connect to %s, reason %d, retrying (%d/%d)", current_.ssid.c_str(), reason,
                 retries_, kMaxRetries);
        esp_wifi_connect();
        return;
    }
    ESP_LOGW(TAG, "Giving up on %s, reason %d", current_.ssid.c_str(), reason);
    if (!candidates_.empty()) {
        ConnectNext();
        return;
    }
    connecting_ = false;
    SetState(false, "", "");
    ScheduleStationScan();
}

void WifiService::OnStationGotIp(uint32_t ip) {
    bool was_connected = IsConnected();
    std::string ip_str = IpToString(ip);
    SetState(true, current_.ssid, ip_str);
    if (was_connected) {
        ESP_LOGI(TAG, "IP address changed to %s", ip_str.c_str());
        return;
    }

    esp_timer_stop(connect_timer_);
    connecting_ = false;
    retries_ = 0;
    candidates_.clear();
    scan_interval_sec_ = kMinScanIntervalSec;
    auto_exited_ = false;
    auto_exit_failures_ = 0;

    wifi_ap_record_t info;
    if (esp_wifi_sta_get_ap_info(&info) == ESP_OK) {
        store_.SetChannel(current_.ssid, info.primary);
    }
    ESP_LOGI(TAG, "Connected to %s, IP %s", current_.ssid.c_str(), ip_str.c_str());
    OnNetworkEvent(NetworkEvent::Connected, current_.ssid);
}

// ==================== Access point ====================

void WifiService::ConfigureAccessPoint(const std::string& password) {
    wifi_config_t config = {};
    size_t length = std::min(device_name_.size(), sizeof(config.ap.ssid));
    memcpy(config.ap.ssid, device_name_.data(), length);
    config.ap.ssid_len = length;
    config.ap.channel = hotspot_channel_;
    config.ap.max_connection = kMaxHotspotClients;
    if (password.empty()) {
        config.ap.authmode = WIFI_AUTH_OPEN;
    } else {
        memcpy(config.ap.password, password.data(), std::min(password.size(), sizeof(config.ap.password)));
        config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
}

// The DHCP server only takes options while it is stopped
void WifiService::SetOfferRouter(bool offer) {
    esp_netif_dhcp_status_t status = ESP_NETIF_DHCP_INIT;
    esp_netif_dhcps_get_status(ap_netif_, &status);
    bool running = status == ESP_NETIF_DHCP_STARTED;
    if (running) {
        esp_netif_dhcps_stop(ap_netif_);
    }
    uint8_t value = offer ? 1 : 0;
    esp_err_t err = esp_netif_dhcps_option(ap_netif_, ESP_NETIF_OP_SET, ESP_NETIF_ROUTER_SOLICITATION_ADDRESS,
                                           &value, sizeof(value));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to set the DHCP gateway option: %s", esp_err_to_name(err));
    }
    if (running) {
        esp_netif_dhcps_start(ap_netif_);
    }
}

void WifiService::ScheduleScan(int seconds) {
    esp_timer_stop(scan_timer_);
    esp_timer_start_once(scan_timer_, seconds * 1000000ULL);
}

// ==================== Config mode ====================

void WifiService::StartConfigMode() {
    if (mode_ == Mode::Config) {
        return;
    }
    // From the fallback hotspot the access point keeps running and its
    // clients only have to reconnect if it was password protected
    bool ap_running = mode_ == Mode::Hotspot;
    if (mode_ == Mode::Station) {
        StopStation();
        // Stops the admin page on the station; WifiConfigModeEnter starts it again
        OnNetworkEvent(NetworkEvent::Disconnected);
    } else if (ap_running) {
        StopHotspotServices();
    }

    mode_ = Mode::Config;
    config_start_us_ = esp_timer_get_time();
    auto_exited_ = false;
    SetState(false, "", "");
    {
        std::lock_guard<std::mutex> lock(mutex_);
        scan_results_.clear();
    }

    // Phones only look for a captive portal on networks with a gateway
    SetOfferRouter(true);
    if (!ap_running) {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    }
    ConfigureAccessPoint("");
    if (ap_running) {
        StartConfigScan();
    } else {
        // WIFI_EVENT_STA_START starts the first scan
        ESP_ERROR_CHECK(esp_wifi_start());
#if CONFIG_SOC_WIFI_SUPPORT_5G
        esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
#endif
    }

    esp_netif_ip_info_t ip_info;
    esp_netif_get_ip_info(ap_netif_, &ip_info);
    portal_.Start(ip_info.ip.addr);

    SetState(false, "", IpToString(ip_info.ip.addr));
    ESP_LOGW(TAG, "Config mode: join hotspot %s and open http://%s%s", device_name_.c_str(), ConfigPortal::kAddress,
             ConfigPortal::kPath);
    OnNetworkEvent(NetworkEvent::WifiConfigModeEnter,
                   device_name_ + " http://" + ConfigPortal::kAddress + ConfigPortal::kPath);
}

void WifiService::StopConfigMode() {
    if (mode_ != Mode::Config) {
        return;
    }
    ESP_LOGI(TAG, "Leaving config mode");
    esp_timer_stop(scan_timer_);
    // Before the hotspot goes: the admin page closes its connections
    OnNetworkEvent(NetworkEvent::WifiConfigModeExit);
    portal_.Stop();
    mode_ = Mode::Off;
    esp_wifi_stop();
    SetState(false, "", "");
    {
        std::lock_guard<std::mutex> lock(mutex_);
        scan_results_.clear();
    }
    Connect();
}

void WifiService::StartConfigScan() {
    // While a credential test runs, try again later
    if (testing_ || esp_wifi_scan_start(nullptr, false) != ESP_OK) {
        ScheduleScan(kConfigScanIntervalSec);
    }
}

void WifiService::OnConfigScanDone(bool success) {
    auto records = FetchScanRecords();
    // A scan cut short by the credential test keeps the previous list
    if (success && !testing_) {
        std::vector<ScannedNetwork> networks;
        for (auto& record : records) {
            std::string ssid(reinterpret_cast<const char*>(record.ssid));
            if (ssid.empty()) {
                continue;  // Hidden network
            }
            bool listed = std::any_of(networks.begin(), networks.end(), [&](const ScannedNetwork& network) {
                return network.ssid == ssid;
            });
            if (listed) {
                continue;  // Another, weaker AP of the same network
            }
            bool secure = record.authmode != WIFI_AUTH_OPEN && record.authmode != WIFI_AUTH_OWE;
            networks.push_back({ssid, record.rssi, secure});
        }
        std::lock_guard<std::mutex> lock(mutex_);
        scan_results_ = std::move(networks);
    }
    ScheduleScan(kConfigScanIntervalSec);
}

// ==================== Fallback hotspot ====================

void WifiService::OpenHotspot() {
    if (auto_exited_) {
        auto_exit_failures_++;
    }
    StartHotspot();
}

void WifiService::StartHotspot() {
    if (mode_ != Mode::Station) {
        return;
    }
    StopStation();
    // Stops the admin page on the station; HotspotEnter starts it again
    OnNetworkEvent(NetworkEvent::Disconnected);

    mode_ = Mode::Hotspot;
    config_start_us_ = esp_timer_get_time();
    auto_exited_ = false;
    std::string password;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        password = hotspot_password_;
        scan_results_.clear();
    }

    // Without a gateway a computer keeps using its other connections for the
    // internet, and phones do not look for a captive portal
    SetOfferRouter(false);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ConfigureAccessPoint(password);
    // WIFI_EVENT_STA_START starts the first scan
    ESP_ERROR_CHECK(esp_wifi_start());
#if CONFIG_SOC_WIFI_SUPPORT_5G
    esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
#endif
    esp_wifi_set_ps(WIFI_PS_NONE);

    esp_netif_ip_info_t ip_info;
    esp_netif_get_ip_info(ap_netif_, &ip_info);
    SetState(false, "", IpToString(ip_info.ip.addr));
    hotspot_dns_.Start(ip_info.ip.addr, local_name_matcher_ ? local_name_matcher_ : [](const std::string&) {
        return false;
    });

    ESP_LOGW(TAG, "No saved network can be reached: opened %s hotspot %s on channel %u, device at %s",
             password.empty() ? "open" : "WPA2", device_name_.c_str(), hotspot_channel_, ConfigPortal::kAddress);
    OnNetworkEvent(NetworkEvent::HotspotEnter, device_name_);
}

void WifiService::StopHotspotServices() {
    esp_timer_stop(scan_timer_);
    // Before the hotspot goes: the admin page closes its connections
    OnNetworkEvent(NetworkEvent::HotspotExit);
    hotspot_dns_.Stop();
}

void WifiService::StopHotspot() {
    if (mode_ != Mode::Hotspot) {
        return;
    }
    ESP_LOGI(TAG, "Closing the hotspot");
    StopHotspotServices();
    mode_ = Mode::Off;
    esp_wifi_stop();
    SetState(false, "", "");
    Connect();
}

void WifiService::StartHotspotScan() {
    // Scanning takes the radio off the hotspot's channel for a while, which
    // stalls a debug session on it. Nothing to do on the hotspot then anyway:
    // it only closes by itself while nobody is on it.
    wifi_sta_list_t clients;
    bool idle = esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num == 0;
    if (!idle || esp_wifi_scan_start(nullptr, false) != ESP_OK) {
        ScheduleScan(kConfigScanIntervalSec);
    }
}

void WifiService::OnHotspotScanDone(bool success) {
    auto records = FetchScanRecords();
    if (success && ShouldAutoExit(records)) {
        auto_exited_ = true;
        StopHotspot();
        return;
    }
    ScheduleScan(kConfigScanIntervalSec);
}

bool WifiService::ShouldAutoExit(const std::vector<wifi_ap_record_t>& records) const {
    int hold_sec = 0;
    if (auto_exit_failures_ > 0) {
        hold_sec = std::min(kMinAutoExitHoldSec << std::min(auto_exit_failures_ - 1, 4), kMaxAutoExitHoldSec);
    }
    if (esp_timer_get_time() - config_start_us_ < hold_sec * 1000000LL) {
        return false;
    }
    // Someone may be debugging over it
    wifi_sta_list_t clients;
    if (esp_wifi_ap_get_sta_list(&clients) != ESP_OK || clients.num > 0) {
        return false;
    }
    auto saved = store_.GetAll();
    for (auto& record : records) {
        std::string ssid(reinterpret_cast<const char*>(record.ssid));
        bool known = std::any_of(saved.begin(), saved.end(), [&](const WifiCredential& network) {
            return network.ssid == ssid;
        });
        if (known) {
            ESP_LOGI(TAG, "Saved network %s is in range, closing the hotspot", ssid.c_str());
            return true;
        }
    }
    return false;
}

// Runs in the HTTP server task of the portal. The station is otherwise idle
// in config mode, so it can be driven from here; the Wi-Fi task only reports
// the outcome through test_events_.
std::string WifiService::TestConnect(const std::string& ssid, const std::string& password,
                                     std::string& ip, uint8_t& channel) {
    std::lock_guard<std::mutex> lock(test_mutex_);
    if (mode_ != Mode::Config) {
        return "设备已退出配网模式";
    }
    testing_ = true;
    esp_wifi_scan_stop();

    wifi_config_t config = {};
    SetStaCredential(config, ssid, password);
    // Channel unknown: scan them all and pick the strongest AP of the network
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    config.sta.failure_retry_cnt = 1;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err != ESP_OK) {
        testing_ = false;
        return std::string("设置 Wi-Fi 失败: ") + esp_err_to_name(err);
    }

    bool connected = false;
    bool timed_out = false;
    for (int attempt = 1; attempt <= kTestAttempts && !connected; attempt++) {
        if (attempt > 1) {
            // The hotspot has just followed the router to its channel, and the
            // router often refuses the first association with "try again later"
            // (status 30), which the driver's quick retries do not get past
            vTaskDelay(pdMS_TO_TICKS(kTestRetryDelayMs));
        }
        xEventGroupClearBits(test_events_, kTestConnected | kTestFailed);
        ESP_LOGI(TAG, "Testing %s (attempt %d/%d)", ssid.c_str(), attempt, kTestAttempts);
        if (esp_wifi_connect() != ESP_OK) {
            continue;
        }
        EventBits_t bits = xEventGroupWaitBits(test_events_, kTestConnected | kTestFailed, pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(kTestTimeoutMs));
        connected = (bits & kTestConnected) != 0;
        timed_out = bits == 0;
        if (timed_out) {
            // Still connecting: cancel, or the next esp_wifi_connect() fails
            esp_wifi_disconnect();
        }
    }

    std::string error;
    if (connected) {
        wifi_ap_record_t info;
        channel = esp_wifi_sta_get_ap_info(&info) == ESP_OK ? info.primary : 0;
        ip = IpToString(test_ip_);
        ESP_LOGI(TAG, "Test of %s passed, channel %u, IP %s", ssid.c_str(), channel, ip.c_str());
        esp_wifi_disconnect();
    } else {
        error = timed_out ? "连接超时，请确认 Wi-Fi 信号足够强" : DescribeTestFailure(test_reason_);
        ESP_LOGW(TAG, "Test of %s failed: %s", ssid.c_str(), error.c_str());
    }
    testing_ = false;
    // The scan stopped above may not report back; keep the list refreshing
    ScheduleScan(kConfigScanIntervalSec);
    return error;
}

std::string WifiService::ProvisionNetwork(const std::string& ssid, const std::string& password, std::string& ip) {
    auto error = store_.CheckPut(ssid, password);
    if (!error.empty()) {
        return error;
    }
    uint8_t channel = 0;
    error = TestConnect(ssid, password, ip, channel);
    if (!error.empty()) {
        return error;
    }
    return store_.Put(ssid, password, channel);
}

bool WifiService::Supports5G() {
#if CONFIG_SOC_WIFI_SUPPORT_5G
    return true;
#else
    return false;
#endif
}

std::vector<ScannedNetwork> WifiService::GetScanResults() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return scan_results_;
}

// ==================== Power save ====================

void WifiService::NoteActivity() {
    last_activity_us_ = esp_timer_get_time();
    if (power_save_.exchange(false)) {
        Post(MessageType::Wake);
    }
}

std::string WifiService::SetPowerSaveTimeout(int seconds) {
    if (seconds < 0 || seconds > kMaxPowerSaveTimeoutSec) {
        return "省电等待时间需要在 0 到 " + std::to_string(kMaxPowerSaveTimeoutSec) + " 秒之间";
    }
    {
        // Not mutex_: the idle check in the esp_timer task takes that one
        // (IsConnected) and must not wait for the NVS write
        std::lock_guard<std::mutex> lock(power_save_mutex_);
        if (seconds == power_save_timeout_sec_) {
            return "";
        }
        Settings("wifi_ps", true).SetInt("timeout", seconds);
        power_save_timeout_sec_ = seconds;
    }
    ESP_LOGI(TAG, "Power save timeout %d s", seconds);
    // Sleeps again within a second if still idle for the new timeout
    if (power_save_.exchange(false)) {
        Post(MessageType::Wake);
    }
    return "";
}

void WifiService::EnterPowerSave() {
    int timeout = power_save_timeout_sec_;
    if (modem_sleep_ || timeout <= 0 || mode_ != Mode::Station || !IsConnected()) {
        return;
    }
    int64_t last = last_activity_us_;
    if (esp_timer_get_time() - last < timeout * 1000000LL) {
        return;
    }
    power_save_ = true;
    esp_err_t err = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to turn on power save: %s", esp_err_to_name(err));
        power_save_ = false;
        return;
    }
    modem_sleep_ = true;
    ESP_LOGI(TAG, "Power save on, idle for %d s", timeout);
    // Activity that came before power_save_ was set did not post a wake
    if (last_activity_us_ != last) {
        ExitPowerSave();
    }
}

void WifiService::ExitPowerSave() {
    power_save_ = false;
    if (!modem_sleep_) {
        return;
    }
    modem_sleep_ = false;
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "Power save off");
}

// ==================== Getters / saved networks ====================

bool WifiService::IsConnected() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_;
}

bool WifiService::IsInWifiConfigMode() const {
    return mode_ == Mode::Config;
}

bool WifiService::IsHotspotActive() const {
    return mode_ == Mode::Hotspot;
}

std::string WifiService::GetIpAddress() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ip_;
}

std::string WifiService::GetSsid() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ssid_;
}

int WifiService::GetRssi() const {
    if (!IsConnected()) {
        return 0;
    }
    wifi_ap_record_t info;
    return esp_wifi_sta_get_ap_info(&info) == ESP_OK ? info.rssi : 0;
}

std::vector<SavedNetwork> WifiService::GetSavedNetworks() const {
    std::vector<SavedNetwork> networks;
    for (auto& network : store_.GetAll()) {
        networks.push_back({network.ssid, !network.password.empty(), network.channel});
    }
    return networks;
}

std::string WifiService::AddNetwork(const std::string& ssid, const std::string& password) {
    return store_.Add(ssid, password);
}

std::string WifiService::UpdateNetwork(const std::string& ssid, const std::string& new_ssid,
                                       const std::string* password) {
    return store_.Update(ssid, new_ssid, password);
}

std::string WifiService::RemoveNetwork(const std::string& ssid) {
    return store_.Remove(ssid);
}

std::string WifiService::GetHotspotSsid() const {
    return device_name_.substr(0, sizeof(wifi_ap_config_t::ssid));
}

bool WifiService::HasHotspotPassword() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !hotspot_password_.empty();
}

std::string WifiService::SetHotspotPassword(const std::string& password) {
    auto error = ValidateHotspotPassword(password);
    if (!error.empty()) {
        return error;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (password != hotspot_password_) {
        Settings("hotspot", true).SetString("password", password);
        hotspot_password_ = password;
        ESP_LOGI(TAG, "Hotspot password %s", password.empty() ? "removed" : "set");
    }
    return "";
}
