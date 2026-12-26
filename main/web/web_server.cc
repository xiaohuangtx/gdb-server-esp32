#include "web_server.h"
#include "application.h"
#include "probe.h"
#include "fault_analyzer.h"
#include "fault_monitor.h"
#include "flm_store.h"
#include "flm_flash.h"
#include "flash_loader.h"
#include "flash_programmer.h"
#include "stm32_protect.h"
#include "gdb_server.h"
#include "rtt_server.h"
#if CONFIG_UART_BRIDGE_ENABLE
#include "uart_bridge.h"
#endif
#include "cmsis_dap.h"
#include "access_control.h"
#include "tcp_listener.h"
#if CONFIG_ELAPHURELINK_ENABLE
#include "elaphure_link.h"
#endif
#if CONFIG_USB_DAP_ENABLE
#include "usb_dap.h"
#endif
#include "wifi_service.h"
#include "config_portal.h"
#include "encoding.h"
#include "log_buffer.h"
#include "settings.h"
#include "http_utils.h"

#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_mac.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_rom_crc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>

#define TAG "WebServer"

extern const char admin_html_start[] asm("_binary_admin_html_start");
extern const char admin_html_end[] asm("_binary_admin_html_end");

static const char* ResetReasonName(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON: return "power_on";
        case ESP_RST_SW: return "software";
        case ESP_RST_PANIC: return "panic";
        case ESP_RST_INT_WDT: return "interrupt_watchdog";
        case ESP_RST_TASK_WDT: return "task_watchdog";
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_DEEPSLEEP: return "deep_sleep";
        case ESP_RST_EXT: return "external";
        default: return "other";
    }
}

// Leave sockets for the GDB, RTT and UART bridge servers. Every open admin page keeps one
// for /api/events.
static constexpr int kMaxOpenSockets = 5;
// How often CheckForChanges runs, i.e. how late a status or log signal can be
static constexpr int kCheckIntervalMs = 1000;
// CheckSoon: how late a signal can be then. Continuous output (RTT) is
// signaled at most this often.
static constexpr int kCheckSoonDelayMs = 100;
static constexpr size_t kOtaBufferSize = 4096;
// Image header + first segment header + app descriptor, enough to identify the image
static constexpr size_t kMinImageSize =
    sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);

static WebServer* Self(httpd_req_t* req) {
    return static_cast<WebServer*>(req->user_ctx);
}

// Run the callback on the esp_timer task after a delay, so the HTTP response
// reaches the browser first. The timer is created once and reused.
static void RunLater(esp_timer_handle_t& timer, esp_timer_cb_t callback, int delay_ms) {
    if (timer == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = callback;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "web_delayed";
        if (esp_timer_create(&args, &timer) != ESP_OK) {
            return;
        }
    }
    esp_timer_stop(timer);
    esp_timer_start_once(timer, delay_ms * 1000ULL);
}

static void ScheduleRestart() {
    static esp_timer_handle_t timer = nullptr;
    RunLater(timer, [](void*) {
        ESP_LOGI(TAG, "Restarting");
        esp_restart();
    }, 1000);
}

// A freshly updated firmware stays "pending verify" until confirmed here; if it
// crashes before getting this far, the bootloader rolls back on the next boot
static void MarkFirmwareValid() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "Marking firmware in %s as valid", running->label);
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

void WebServer::Start() {
    std::lock_guard<std::mutex> lock(server_mutex_);
    if (server_ != nullptr) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        Settings settings("web");
        password_ = settings.GetString("password", CONFIG_WEB_ADMIN_PASSWORD);
        RenewEventsToken();
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // Programming the target runs the flash drivers here, as the GDB server task does
    config.stack_size = 8192;
    config.max_uri_handlers = 53 + ConfigPortal::kHandlerCount;
    config.max_open_sockets = kMaxOpenSockets;
    // /api/uart and /api/rtt send up to 10 besides the content type (the
    // default 8 would drop the last ones)
    config.max_resp_headers = 12;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;

    esp_err_t err = httpd_start(&server_, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start server: %s", esp_err_to_name(err));
        server_ = nullptr;
        return;
    }

    const httpd_uri_t uris[] = {
        {"/", HTTP_GET, HandleIndex, this},
        {"/api/status", HTTP_GET, HandleStatus, this},
        {"/api/logs", HTTP_GET, HandleLogs, this},
        {"/api/rtt", HTTP_GET, HandleRtt, this},
        {"/api/rtt/send", HTTP_POST, HandleRttSend, this},
        {"/api/rtt/clear", HTTP_POST, HandleRttClear, this},
        {"/api/uart", HTTP_GET, HandleUart, this},
        {"/api/uart/send", HTTP_POST, HandleUartSend, this},
        {"/api/uart/clear", HTTP_POST, HandleUartClear, this},
        {"/api/access", HTTP_GET, HandleGetAccess, this},
        {"/api/access", HTTP_POST, HandleSetAccess, this},
        {"/api/access/revoke", HTTP_POST, HandleRevokeAccess, this},
        {"/api/events/token", HTTP_GET, HandleGetEventsToken, this},
        {.uri = "/api/events", .method = HTTP_GET, .handler = HandleEvents, .user_ctx = this,
         .is_websocket = true, .ws_pre_handshake_cb = HandleEventsHandshake},
        {"/api/config", HTTP_GET, HandleGetConfig, this},
        {"/api/config", HTTP_POST, HandleSetConfig, this},
        {"/api/target/connect", HTTP_POST, HandleTargetConnect, this},
        {"/api/target/release", HTTP_POST, HandleTargetRelease, this},
        {"/api/target/reset", HTTP_POST, HandleTargetReset, this},
        {"/api/fault", HTTP_GET, HandleGetFault, this},
        {"/api/fault", HTTP_POST, HandleAnalyzeFault, this},
        {"/api/fault/monitor/stop", HTTP_POST, HandleStopFaultMonitor, this},
        {"/api/ota", HTTP_POST, HandleOta, this},
        {"/api/reboot", HTTP_POST, HandleReboot, this},
        {"/api/wifi/config-mode", HTTP_POST, HandleWifiConfigMode, this},
        {"/api/wifi", HTTP_GET, HandleGetWifi, this},
        {"/api/wifi", HTTP_POST, HandleAddWifi, this},
        {"/api/wifi", HTTP_PUT, HandleUpdateWifi, this},
        {"/api/wifi", HTTP_DELETE, HandleRemoveWifi, this},
        {"/api/wifi/hotspot", HTTP_POST, HandleSetHotspot, this},
        {"/api/wifi/hotspot/exit", HTTP_POST, HandleExitHotspot, this},
        {"/api/wifi/power-save", HTTP_POST, HandleSetPowerSave, this},
        {"/api/target/read", HTTP_POST, HandleTargetRead, this},
        {"/api/target/program", HTTP_POST, HandleTargetProgram, this},
        {"/api/target/present", HTTP_POST, HandleTargetPresent, this},
        {"/api/target/verify", HTTP_POST, HandleTargetVerify, this},
        {"/api/target/protection", HTTP_GET, HandleGetProtection, this},
        {"/api/flm", HTTP_GET, HandleGetFlm, this},
        {"/api/flm", HTTP_POST, HandleAddFlm, this},
        {"/api/flm", HTTP_PUT, HandleUpdateFlm, this},
        {"/api/flm", HTTP_DELETE, HandleRemoveFlm, this},
        {"/api/flm/forced", HTTP_POST, HandleForceFlm, this},
        {"/api/flm/default", HTTP_POST, HandleDefaultFlm, this},
        {"/api/flm/bind", HTTP_POST, HandleBindFlm, this},
    };
    for (auto& uri : uris) {
        httpd_register_uri_handler(server_, &uri);
    }
    // The tabs of admin.html (nav a[data-tab]), opened by path; overview is "/"
    static const char* const kTabs[] = {
        "/rtt", "/uart", "/program", "/flm", "/settings", "/wifi", "/ota", "/system",
    };
    for (auto tab : kTabs) {
        httpd_uri_t uri = {tab, HTTP_GET, HandleIndex, this};
        httpd_register_uri_handler(server_, &uri);
    }
    // The setup page of the provisioning hotspot; answers 404 outside of it
    ConfigPortal::RegisterHandlers(server_);
    httpd_register_err_handler(server_, HTTPD_404_NOT_FOUND, HandleNotFound);
    // Before events_server_: CheckSoon uses it once that is set
    if (soon_timer_ == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = OnCheckTimer;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "web_check_soon";
        if (esp_timer_create(&args, &soon_timer_) != ESP_OK) {
            soon_timer_ = nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> lock(events_mutex_);
        events_server_ = server_;
        // A signal still queued when the server stopped was dropped with it
        check_queued_ = false;
    }
    checked_ = false;  // The server task is not running yet
    if (check_timer_ == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = OnCheckTimer;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "web_check";
        if (esp_timer_create(&args, &check_timer_) != ESP_OK) {
            check_timer_ = nullptr;
        }
    }
    if (check_timer_ != nullptr) {
        esp_timer_start_periodic(check_timer_, kCheckIntervalMs * 1000ULL);
    }

    ESP_LOGI(TAG, "Admin page: http://%s/%s", WifiService::GetInstance().GetIpAddress().c_str(),
             HasPassword() ? " (password protected)" : "");
    MarkFirmwareValid();
}

void WebServer::Stop() {
    std::lock_guard<std::mutex> lock(server_mutex_);
    if (server_ == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(events_mutex_);
        events_server_ = nullptr;
    }
    if (check_timer_ != nullptr) {
        esp_timer_stop(check_timer_);
    }
    if (soon_timer_ != nullptr) {
        esp_timer_stop(soon_timer_);
    }
    httpd_stop(server_);
    server_ = nullptr;
    ESP_LOGI(TAG, "Server stopped");
}

bool WebServer::HasPassword() {
    std::lock_guard<std::mutex> lock(mutex_);
    return !password_.empty();
}

void WebServer::SetPassword(const std::string& password) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        password_ = password;
        // Pages that knew the old password must not keep opening /api/events
        RenewEventsToken();
        Settings settings("web", true);
        settings.SetString("password", password);
    }
    AccessControl::GetInstance().SetPasswordSet(!password.empty());
}

void WebServer::RenewEventsToken() {
    uint8_t bytes[16];
    esp_fill_random(bytes, sizeof(bytes));
    char hex[sizeof(bytes) * 2 + 1];
    for (size_t i = 0; i < sizeof(bytes); i++) {
        snprintf(hex + i * 2, 3, "%02x", bytes[i]);
    }
    events_token_ = hex;
}

static constexpr size_t kMaxHeaderLength = 255;
// "Basic " + base64("admin:" + password) must fit
static_assert(6 + (6 + WebServer::kMaxPasswordLength + 2) / 3 * 4 <= kMaxHeaderLength,
              "kMaxPasswordLength too large for the Authorization header");

// "" if the header is missing or too long
static std::string GetHeader(httpd_req_t* req, const char* name) {
    size_t length = httpd_req_get_hdr_value_len(req, name);
    if (length == 0 || length > kMaxHeaderLength) {
        return "";
    }
    std::string value(length + 1, '\0');
    if (httpd_req_get_hdr_value_str(req, name, value.data(), value.size()) != ESP_OK) {
        return "";
    }
    value.resize(length);
    return value;
}

bool WebServer::IsAuthorized(httpd_req_t* req) {
    std::string expected;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (password_.empty()) {
            return true;
        }
        expected = "Basic " + Base64Encode("admin:" + password_);
    }
    return GetHeader(req, "Authorization") == expected;
}

bool WebServer::CheckAuth(httpd_req_t* req) {
    if (IsCrossSiteRequest(req)) {
        ESP_LOGW(TAG, "Refused a cross-site %s %s", http_method_str(static_cast<httpd_method_t>(req->method)), req->uri);
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Cross-site request refused");
        return false;
    }
    if (IsAuthorized(req)) {
        // An action (programming, OTA, settings ...) rather than the page's
        // polling: out of Wi-Fi power save before its body comes in
        if (req->method != HTTP_GET) {
            WifiService::GetInstance().NoteActivity();
        }
        // Logged in: the debug ports let this computer in for a while
        if (HasPassword()) {
            AccessControl::GetInstance().Grant(GetPeerAddress(httpd_req_to_sockfd(req)));
        }
        return true;
    }

    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"gdb-server-esp32\", charset=\"UTF-8\"");
    httpd_resp_sendstr(req, "Unauthorized");
    return false;
}

esp_err_t WebServer::HandleIndex(httpd_req_t* req) {
    // Provisioning hotspot: a phone's connectivity check, or a page of
    // another site, gets the setup page
    if (ConfigPortal::ShouldRedirect(req)) {
        return ConfigPortal::Redirect(req);
    }
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    // EMBED_TXTFILES appends a NUL terminator
    return httpd_resp_send(req, admin_html_start, admin_html_end - admin_html_start - 1);
}

// Any other page the browser opens gets the index too: an old link with the tab
// encoded into the path (/%23/rtt), which the page still finds, or a mistyped one
esp_err_t WebServer::HandleNotFound(httpd_req_t* req, httpd_err_code_t error) {
    if (ConfigPortal::ShouldRedirect(req)) {
        return ConfigPortal::Redirect(req);
    }
    char accept[128] = {};
    httpd_req_get_hdr_value_str(req, "Accept", accept, sizeof(accept));
    if (req->method != HTTP_GET || strncmp(req->uri, "/api/", 5) == 0 || strstr(accept, "text/html") == nullptr) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Nothing matches the given URI");
        return ESP_FAIL;
    }
    // No handler matched, so user_ctx is not ours
    req->user_ctx = &GetInstance();
    return HandleIndex(req);
}

static const char* CoreStateName(Probe::CoreState state) {
    switch (state) {
        case Probe::CoreState::kRunning: return "running";
        case Probe::CoreState::kHalted: return "halted";
        case Probe::CoreState::kSleeping: return "sleeping";
        case Probe::CoreState::kLockup: return "lockup";
        default: return "unknown";
    }
}

static void AddTargetStatus(cJSON* json) {
    auto& probe = Probe::GetInstance();
    cJSON* swd_json = cJSON_AddObjectToObject(json, "swd");
    cJSON_AddNumberToObject(swd_json, "swclk", CONFIG_SWD_SWCLK_GPIO);
    cJSON_AddNumberToObject(swd_json, "swdio", CONFIG_SWD_SWDIO_GPIO);
    cJSON_AddNumberToObject(swd_json, "nrst", CONFIG_SWD_NRST_GPIO);
    cJSON_AddNumberToObject(swd_json, "clock_khz", probe.GetClock());

    auto target = probe.GetStatus();
    cJSON* target_json = cJSON_AddObjectToObject(json, "target");
    cJSON_AddBoolToObject(target_json, "attached", target.attached);
    // "idle" / "manual" after Probe::Release, else ""
    cJSON_AddStringToObject(target_json, "released",
                            target.released == Probe::ReleaseReason::kIdle     ? "idle"
                            : target.released == Probe::ReleaseReason::kManual ? "manual"
                                                                                : "");
    cJSON_AddNumberToObject(target_json, "idcode", target.idcode);
    cJSON_AddStringToObject(target_json, "core", target.core.c_str());
    cJSON_AddStringToObject(target_json, "flash", target.flash.c_str());
    cJSON_AddNumberToObject(target_json, "flash_start", target.flash_start);
    cJSON_AddNumberToObject(target_json, "flash_size", target.flash_size);
    cJSON_AddNumberToObject(target_json, "flash_readable", target.flash_readable);
    cJSON_AddNumberToObject(target_json, "flm_id", target.flm_id);
    cJSON_AddStringToObject(target_json, "state", CoreStateName(target.state));
    cJSON_AddNumberToObject(target_json, "fault", target.attached ? target.fault : 0);
    cJSON_AddNumberToObject(target_json, "fault_seq", FaultAnalyzer::GetInstance().GetSequence());
    cJSON_AddStringToObject(target_json, "fault_monitor",
                            FaultMonitor::GetStateName(FaultMonitor::GetInstance().GetState()));
    cJSON_AddNumberToObject(target_json, "rdp_level", target.attached ? target.rdp_level : -1);
    cJSON_AddStringToObject(target_json, "error", target.last_error.c_str());
    cJSON_AddBoolToObject(target_json, "external", target.external);
    cJSON_AddStringToObject(target_json, "external_host", target.external_host.c_str());

    cJSON* usb_json = cJSON_AddObjectToObject(json, "usb");
#if CONFIG_USB_DAP_ENABLE
    cJSON_AddBoolToObject(usb_json, "enabled", true);
    cJSON_AddBoolToObject(usb_json, "mounted", UsbDap::IsMounted());
#else
    cJSON_AddBoolToObject(usb_json, "enabled", false);
    cJSON_AddBoolToObject(usb_json, "mounted", false);
#endif
    cJSON_AddBoolToObject(usb_json, "connected", CmsisDap::Usb().IsConnected());
    cJSON_AddNumberToObject(usb_json, "packets", CmsisDap::Usb().GetPacketCount());

    auto access = AccessControl::GetInstance().GetState();
    cJSON* access_json = cJSON_AddObjectToObject(json, "access");
    cJSON_AddBoolToObject(access_json, "password", access.password_set);
    cJSON_AddNumberToObject(access_json, "whitelist", access.whitelist.size());
    int64_t now = esp_timer_get_time();
    cJSON_AddNumberToObject(access_json, "grants", std::count_if(access.grants.begin(), access.grants.end(),
                                                                 [now](const auto& g) { return g.expires_us > now; }));
    cJSON* services_json = cJSON_AddObjectToObject(access_json, "services");
    for (int i = 0; i < (int)AccessControl::Service::kCount; i++) {
        cJSON_AddBoolToObject(services_json, AccessControl::GetServiceKey((AccessControl::Service)i), access.services[i]);
    }

    cJSON* el_json = cJSON_AddObjectToObject(json, "elaphurelink");
#if CONFIG_ELAPHURELINK_ENABLE
    auto el = ElaphureLink::GetInstance().GetStatus();
    cJSON_AddBoolToObject(el_json, "enabled", true);
    cJSON_AddNumberToObject(el_json, "port", CONFIG_ELAPHURELINK_PORT);
    cJSON_AddBoolToObject(el_json, "connected", el.connected);
    cJSON_AddStringToObject(el_json, "client", el.client.c_str());
    cJSON_AddBoolToObject(el_json, "dap_connected", CmsisDap::Network().IsConnected());
    cJSON_AddNumberToObject(el_json, "packets", CmsisDap::Network().GetPacketCount());
#else
    cJSON_AddBoolToObject(el_json, "enabled", false);
#endif

    auto gdb = GdbServer::GetInstance().GetStatus();
    cJSON* gdb_json = cJSON_AddObjectToObject(json, "gdb");
    cJSON_AddNumberToObject(gdb_json, "port", CONFIG_GDB_SERVER_PORT);
    cJSON_AddBoolToObject(gdb_json, "connected", gdb.connected);
    cJSON_AddStringToObject(gdb_json, "client", gdb.client.c_str());
    cJSON_AddBoolToObject(gdb_json, "running", gdb.running);
    cJSON_AddNumberToObject(gdb_json, "watchers", gdb.watchers);

    auto rtt = RttServer::GetInstance().GetStatus();
    cJSON* rtt_json = cJSON_AddObjectToObject(json, "rtt");
    cJSON_AddNumberToObject(rtt_json, "port", CONFIG_RTT_SERVER_PORT);
    cJSON_AddBoolToObject(rtt_json, "active", rtt.active);
    cJSON_AddBoolToObject(rtt_json, "connected", rtt.connected);
    cJSON_AddStringToObject(rtt_json, "client", rtt.client.c_str());
    cJSON_AddBoolToObject(rtt_json, "found", rtt.found);
    cJSON_AddNumberToObject(rtt_json, "address", rtt.address);
    cJSON_AddNumberToObject(rtt_json, "up_size", rtt.up_size);
    cJSON_AddNumberToObject(rtt_json, "down_size", rtt.down_size);
    cJSON_AddNumberToObject(rtt_json, "up_bytes", (double)rtt.up_bytes);
    cJSON_AddNumberToObject(rtt_json, "down_bytes", (double)rtt.down_bytes);
    cJSON_AddNumberToObject(rtt_json, "search_start", rtt.search_start);
    cJSON_AddNumberToObject(rtt_json, "search_size", rtt.search_size);

    cJSON* uart_json = cJSON_AddObjectToObject(json, "uart");
#if CONFIG_UART_BRIDGE_ENABLE
    auto uart = UartBridge::GetInstance().GetStatus();
    cJSON_AddBoolToObject(uart_json, "enabled", true);
    cJSON_AddBoolToObject(uart_json, "running", uart.running);
    cJSON_AddNumberToObject(uart_json, "port", CONFIG_UART_BRIDGE_PORT);
    cJSON_AddNumberToObject(uart_json, "tx", CONFIG_UART_BRIDGE_TX_GPIO);
    cJSON_AddNumberToObject(uart_json, "rx", CONFIG_UART_BRIDGE_RX_GPIO);
    cJSON_AddNumberToObject(uart_json, "baud", uart.baud);
    cJSON_AddStringToObject(uart_json, "format", uart.format.c_str());
    cJSON_AddNumberToObject(uart_json, "data_bits", uart.data_bits);
    char parity[2] = {uart.parity, '\0'};
    cJSON_AddStringToObject(uart_json, "parity", parity);
    cJSON_AddNumberToObject(uart_json, "stop_bits", uart.stop_bits / 10.0);
    cJSON_AddNumberToObject(uart_json, "break_ms", UartBridge::GetInstance().GetBreakMs());
#if CONFIG_USB_SERIAL_ENABLE
    cJSON_AddBoolToObject(uart_json, "usb", true);
#else
    cJSON_AddBoolToObject(uart_json, "usb", false);
#endif
    cJSON_AddBoolToObject(uart_json, "usb_open", uart.usb_open);
    cJSON_AddBoolToObject(uart_json, "connected", uart.connected);
    cJSON_AddStringToObject(uart_json, "client", uart.client.c_str());
    cJSON_AddNumberToObject(uart_json, "rx_bytes", (double)uart.rx_bytes);
    cJSON_AddNumberToObject(uart_json, "tx_bytes", (double)uart.tx_bytes);
#else
    cJSON_AddBoolToObject(uart_json, "enabled", false);
#endif
}

esp_err_t WebServer::HandleStatus(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    auto app_desc = esp_app_get_description();
    auto& wifi = WifiService::GetInstance();
    auto& app = Application::GetInstance();

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    cJSON* json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "project", app_desc->project_name);
    cJSON_AddStringToObject(json, "version", app_desc->version);
    cJSON_AddStringToObject(json, "idf_version", app_desc->idf_ver);
    std::string build_time = std::string(app_desc->date) + " " + app_desc->time;
    cJSON_AddStringToObject(json, "build_time", build_time.c_str());
    cJSON_AddStringToObject(json, "chip", CONFIG_IDF_TARGET);
    cJSON_AddStringToObject(json, "mac", mac_str);
    cJSON_AddStringToObject(json, "device", app.GetDeviceName().c_str());
    cJSON_AddStringToObject(json, "hostname", app.GetMdnsHostname().c_str());
    cJSON_AddNumberToObject(json, "uptime", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddStringToObject(json, "reset_reason", ResetReasonName(esp_reset_reason()));

    cJSON* wifi_json = cJSON_AddObjectToObject(json, "wifi");
    cJSON_AddStringToObject(wifi_json, "ssid", wifi.GetSsid().c_str());
    cJSON_AddStringToObject(wifi_json, "ip", wifi.GetIpAddress().c_str());
    cJSON_AddNumberToObject(wifi_json, "rssi", wifi.GetRssi());
    // The fallback / provisioning hotspot is up: ssid is empty, ip is the hotspot's
    cJSON_AddBoolToObject(wifi_json, "hotspot", wifi.IsHotspotActive());
    cJSON_AddBoolToObject(wifi_json, "setup", wifi.IsInWifiConfigMode());
    cJSON_AddStringToObject(wifi_json, "hotspot_ssid", wifi.GetHotspotSsid().c_str());
    cJSON_AddBoolToObject(wifi_json, "power_save", wifi.IsPowerSaving());

    AddTargetStatus(json);

    cJSON* heap_json = cJSON_AddObjectToObject(json, "heap");
    cJSON_AddNumberToObject(heap_json, "internal_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(heap_json, "internal_min", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(heap_json, "internal_total", heap_caps_get_total_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(heap_json, "psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(heap_json, "psram_total", heap_caps_get_total_size(MALLOC_CAP_SPIRAM));

    cJSON* ota_json = cJSON_AddObjectToObject(json, "ota");
    const esp_partition_t* running = esp_ota_get_running_partition();
    const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
    cJSON_AddStringToObject(ota_json, "running", running ? running->label : "");
    cJSON_AddStringToObject(ota_json, "next", next ? next->label : "");
    cJSON_AddNumberToObject(ota_json, "max_size", next ? next->size : 0);
    return SendJson(req, json);
}

// Where the page's previous read of a TextRing ended: ?boot=<X-Log-Boot>&since=<X-Log-Next>
// from the previous response; 0 (everything) without them or after a reboot
static uint64_t GetSince(httpd_req_t* req, TextRing& ring) {
    char query[64];
    char value[24];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "boot", value, sizeof(value)) == ESP_OK &&
        strtoul(value, nullptr, 10) == ring.GetBootId() &&
        httpd_query_key_value(query, "since", value, sizeof(value)) == ESP_OK) {
        return strtoull(value, nullptr, 10);
    }
    return 0;
}

// Text output read piece by piece, see TextRing and GetSince
static esp_err_t SendTextRing(httpd_req_t* req, TextRing& ring) {
    uint64_t since = GetSince(req, ring);
    auto result = ring.Read(since);
    // The header values must live until the response is sent
    std::string boot = std::to_string(ring.GetBootId());
    std::string next = std::to_string(result.next);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Log-Boot", boot.c_str());
    httpd_resp_set_hdr(req, "X-Log-Next", next.c_str());
    httpd_resp_set_hdr(req, "X-Log-Reset", since == 0 || result.reset ? "1" : "0");
    return httpd_resp_send(req, result.text.data(), result.text.size());
}

// At the end of the body of a raw read from "start" to "until" (after the
// other entries), both on the device's clock, so that neither depends on when
// the page read them; the page puts them on its own clock with X-Log-Now (ms
// since the device started):
// - When the bytes came in (TextRing::GetTimes): X-Log-Times entries of 8
//   bytes each, little endian: u32 offset in the bytes (0 for the one from
//   before them), u32 ms before X-Log-Now.
// - Then what was sent to the target meanwhile (SentLog::Get), X-Log-Sent
//   bytes: per piece u32 id, u32 offset in the bytes where the output was
//   then, u32 ms before X-Log-Now, u8 source (SentLog::Source), u8 flags (1:
//   sent as hex, 2: its start is no longer kept), u16 0, u32 length, then the
//   bytes. A piece may come again, longer, with the same id.
struct HistoryHeaders {
    std::string times;
    std::string now;
    std::string sent;
};
static HistoryHeaders AppendHistory(std::string& body, TextRing& ring, SentLog& sent, uint64_t start,
                                    uint64_t until) {
    auto times = ring.GetTimes(start, until);
    auto pieces = sent.Get(start, until);
    int64_t now = esp_timer_get_time();
    auto age = [now](int64_t time_us) {
        return (uint32_t)std::min<int64_t>(std::max<int64_t>(now - time_us, 0) / 1000, UINT32_MAX);
    };
    for (const auto& entry : times) {
        uint32_t item[2] = {(uint32_t)(entry.position > start ? entry.position - start : 0), age(entry.time_us)};
        body.append(reinterpret_cast<const char*>(item), sizeof(item));
    }
    size_t sent_start = body.size();
    for (const auto& piece : pieces) {
        uint32_t item[5] = {piece.id, (uint32_t)(piece.position - start), age(piece.time_us),
                            (uint32_t)piece.source | (piece.hex ? 1u << 8 : 0) | (piece.cut ? 2u << 8 : 0),
                            (uint32_t)piece.data.size()};
        body.append(reinterpret_cast<const char*>(item), sizeof(item));
        body += piece.data;
    }
    return {std::to_string(times.size()), std::to_string(now / 1000), std::to_string(body.size() - sent_start)};
}

static void SetHistoryHeaders(httpd_req_t* req, const HistoryHeaders& headers) {
    httpd_resp_set_hdr(req, "X-Log-Times", headers.times.c_str());
    httpd_resp_set_hdr(req, "X-Log-Now", headers.now.c_str());
    httpd_resp_set_hdr(req, "X-Log-Sent", headers.sent.c_str());
}

esp_err_t WebServer::HandleLogs(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    return SendTextRing(req, LogBuffer::GetInstance().GetRing());
}

// Polled by the page while it shows the RTT output, which keeps the RTT
// server reading the target. Read piece by piece like HandleUart: the body is
// exactly the bytes of up buffer 0 (without the virtual terminal switches),
// then X-Rtt-Terminals entries of 8 bytes each, little endian: u32 offset in
// the bytes, u32 terminal the bytes from there on go to. The first entry may
// be for the first byte (offset 0) from a switch before it; without one the
// bytes up to the first switch are terminal 0's. Then when they came in and
// what was sent, see AppendHistory. X-Rtt-Notes: where a control block was found, "<position>
// <text>" separated by ",".
esp_err_t WebServer::HandleRtt(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    auto& rtt = RttServer::GetInstance();
    rtt.Watch();
    TextRing& ring = rtt.GetLog();
    uint64_t since = GetSince(req, ring);
    auto result = ring.Read(since, true);
    // Reading new output is debugging; polling with nothing new is not
    if (!result.text.empty()) {
        WifiService::GetInstance().NoteActivity();
    }
    std::string notes;
    for (const auto& note : rtt.GetNotes()) {
        if (note.position >= result.start) {
            notes += (notes.empty() ? "" : ",") + std::to_string(note.position) + " " + note.text;
        }
    }
    auto switches = rtt.GetTerminalSwitches(result.start, result.next);
    std::string& body = result.text;
    body.reserve(body.size() + switches.size() * 8);
    for (const auto& entry : switches) {
        uint32_t item[2] = {(uint32_t)(entry.position > result.start ? entry.position - result.start : 0),
                            entry.terminal};
        body.append(reinterpret_cast<const char*>(item), sizeof(item));
    }
    HistoryHeaders history = AppendHistory(body, ring, rtt.GetSent(), result.start, result.next);
    // The header values must live until the response is sent
    std::string boot = std::to_string(ring.GetBootId());
    std::string next = std::to_string(result.next);
    std::string start = std::to_string(result.start);
    std::string count = std::to_string(switches.size());
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Log-Boot", boot.c_str());
    httpd_resp_set_hdr(req, "X-Log-Next", next.c_str());
    httpd_resp_set_hdr(req, "X-Log-Reset", since == 0 || result.reset ? "1" : "0");
    httpd_resp_set_hdr(req, "X-Log-Start", start.c_str());
    httpd_resp_set_hdr(req, "X-Rtt-Terminals", count.c_str());
    SetHistoryHeaders(req, history);
    if (!notes.empty()) {
        httpd_resp_set_hdr(req, "X-Rtt-Notes", notes.c_str());
    }
    return httpd_resp_send(req, body.data(), body.size());
}

// What the target sent on the bridged UART, read piece by piece like
// SendTextRing, for the page to show as text or hex. The body: exactly the
// bytes, then X-Uart-Gaps pauses before data (UartBridge::GetGaps) of 8 bytes
// each, little endian: u32 offset in the bytes, u32 ms the line was idle,
// then when the bytes came in and what was sent (AppendHistory). X-Log-Start: position of the
// first byte. X-Uart-Notes: where the line coding changed, "<position>
// <baud> <format>" separated by ",", e.g. "1024 115200 8N1,5000 9600 7E1".
esp_err_t WebServer::HandleUart(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
#if CONFIG_UART_BRIDGE_ENABLE
    auto& uart = UartBridge::GetInstance();
    TextRing& ring = uart.GetLog();
    uint64_t since = GetSince(req, ring);
    auto result = ring.Read(since, true);
    // Reading new output is debugging; polling with nothing new is not
    if (!result.text.empty()) {
        WifiService::GetInstance().NoteActivity();
    }
    std::string notes;
    for (const auto& note : uart.GetNotes()) {
        if (note.position >= result.start) {
            notes += (notes.empty() ? "" : ",") + std::to_string(note.position) + " " + note.text;
        }
    }
    auto gaps = uart.GetGaps(result.start);
    std::string& body = result.text;
    size_t length = body.size();
    body.reserve(length + gaps.size() * 8);
    size_t gap_count = 0;
    for (const auto& gap : gaps) {
        if (gap.position >= result.start + length) {
            break;  // Before data that came after the read
        }
        uint32_t entry[2] = {(uint32_t)(gap.position - result.start), gap.ms};
        body.append(reinterpret_cast<const char*>(entry), sizeof(entry));
        gap_count++;
    }
    HistoryHeaders history = AppendHistory(body, ring, uart.GetSent(), result.start, result.start + length);
    // The header values must live until the response is sent
    std::string boot = std::to_string(ring.GetBootId());
    std::string next = std::to_string(result.next);
    std::string start = std::to_string(result.start);
    std::string count = std::to_string(gap_count);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Log-Boot", boot.c_str());
    httpd_resp_set_hdr(req, "X-Log-Next", next.c_str());
    httpd_resp_set_hdr(req, "X-Log-Reset", since == 0 || result.reset ? "1" : "0");
    httpd_resp_set_hdr(req, "X-Log-Start", start.c_str());
    httpd_resp_set_hdr(req, "X-Uart-Gaps", count.c_str());
    SetHistoryHeaders(req, history);
    if (!notes.empty()) {
        httpd_resp_set_hdr(req, "X-Uart-Notes", notes.c_str());
    }
    return httpd_resp_send(req, body.data(), body.size());
#else
    return SendError(req, "404 Not Found", "固件没有启用串口透传");
#endif
}

// {"text": "..."} or {"hex": "0510"}: what the page sends to the target (UART,
// RTT). False with the reason, for a 400 response.
static bool ReadSendBody(httpd_req_t* req, std::string& data, bool& hex_sent, std::string& error) {
    cJSON* json = ReadJsonBody(req);
    if (json == nullptr) {
        error = "请求格式错误";
        return false;
    }
    hex_sent = false;
    if (const char* text = GetJsonString(json, "text")) {
        data = text;
    } else if (const char* hex = GetJsonString(json, "hex")) {
        hex_sent = true;
        // A group between separators with an odd digit count gets a leading
        // 0: "5 10" is 05 10, "510" is 0510
        std::string digits;
        size_t group = 0;
        for (const char* p = hex;; p++) {
            if (*p && HexDigit(*p) >= 0) {
                continue;
            }
            size_t len = p - hex - group;
            if (len % 2) {
                digits += '0';
            }
            digits.append(hex + group, len);
            if (*p == '\0') {
                break;
            }
            if (!strchr(" \t\r\n,:-", *p)) {
                error = "十六进制格式错误，例如 05 10 或 0510";
                break;
            }
            group = p - hex + 1;
        }
        data.resize(digits.size() / 2);
        HexDecode(digits.data(), digits.size(), reinterpret_cast<uint8_t*>(data.data()), data.size());
    } else {
        error = "缺少要发送的内容";
    }
    cJSON_Delete(json);
    if (error.empty() && data.empty()) {
        error = "缺少要发送的内容";
    }
    return error.empty();
}

// See ReadSendBody: sent to the target on the bridged UART
esp_err_t WebServer::HandleUartSend(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
#if CONFIG_UART_BRIDGE_ENABLE
    std::string data;
    bool hex;
    std::string error;
    if (!ReadSendBody(req, data, hex, error)) {
        return SendError(req, "400 Bad Request", error);
    }
    size_t sent = UartBridge::GetInstance().Send(reinterpret_cast<const uint8_t*>(data.data()), data.size(),
                                                 SentLog::kPage, hex);
    if (sent < data.size()) {
        return SendError(req, "503 Service Unavailable", "串口发送失败");
    }
    return SendOk(req);
#else
    return SendError(req, "404 Not Found", "固件没有启用串口透传");
#endif
}

// See ReadSendBody: written to the target's RTT down buffer 0
esp_err_t WebServer::HandleRttSend(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    std::string data;
    bool hex;
    std::string error;
    if (!ReadSendBody(req, data, hex, error)) {
        return SendError(req, "400 Bad Request", error);
    }
    if (!RttServer::GetInstance().Send(reinterpret_cast<const uint8_t*>(data.data()), data.size(), hex, error)) {
        return SendError(req, "503 Service Unavailable", error);
    }
    return SendOk(req);
}

// The clear button: the output and what was sent kept on the device go too,
// so that a reload (or another page) does not show them again
esp_err_t WebServer::HandleRttClear(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    RttServer::GetInstance().Clear();
    return SendOk(req);
}

// See HandleRttClear
esp_err_t WebServer::HandleUartClear(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
#if CONFIG_UART_BRIDGE_ENABLE
    UartBridge::GetInstance().Clear();
    return SendOk(req);
#else
    return SendError(req, "404 Not Found", "固件没有启用串口透传");
#endif
}

// Debug services on the network that AccessControl guards, with their ports
struct AccessService {
    AccessControl::Service service;
    int port;
};
static const AccessService kAccessServices[] = {
    {AccessControl::Service::kGdb, CONFIG_GDB_SERVER_PORT},
    {AccessControl::Service::kRtt, CONFIG_RTT_SERVER_PORT},
#if CONFIG_UART_BRIDGE_ENABLE
    {AccessControl::Service::kUart, CONFIG_UART_BRIDGE_PORT},
#endif
#if CONFIG_ELAPHURELINK_ENABLE
    {AccessControl::Service::kElaphureLink, CONFIG_ELAPHURELINK_PORT},
#endif
};

// {"password", "hours", "max_hours", "whitelist": [...],
//  "services": [{"key", "port", "enabled"}], "grants": [{"ip", "mac", "remaining" (s, <= 0: run out)}],
//  "refused": [{"ip", "mac", "service", "ago" (s), "count"}], "you": {"ip", "mac"}}
esp_err_t WebServer::HandleGetAccess(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    auto state = AccessControl::GetInstance().GetState();
    int64_t now = esp_timer_get_time();
    cJSON* json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "password", state.password_set);
    cJSON_AddNumberToObject(json, "hours", state.grant_hours);
    cJSON_AddNumberToObject(json, "max_hours", AccessControl::kMaxGrantHours);
    cJSON* whitelist = cJSON_AddArrayToObject(json, "whitelist");
    for (const auto& entry : state.whitelist) {
        cJSON_AddItemToArray(whitelist, cJSON_CreateString(entry.c_str()));
    }
    cJSON* services = cJSON_AddArrayToObject(json, "services");
    for (const auto& service : kAccessServices) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "key", AccessControl::GetServiceKey(service.service));
        cJSON_AddNumberToObject(item, "port", service.port);
        cJSON_AddBoolToObject(item, "enabled", state.services[(int)service.service]);
        cJSON_AddItemToArray(services, item);
    }
    cJSON* grants = cJSON_AddArrayToObject(json, "grants");
    for (const auto& grant : state.grants) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ip", grant.ip.c_str());
        cJSON_AddStringToObject(item, "mac", grant.mac.c_str());
        cJSON_AddNumberToObject(item, "remaining", (double)((grant.expires_us - now) / 1000000));
        cJSON_AddItemToArray(grants, item);
    }
    cJSON* refused = cJSON_AddArrayToObject(json, "refused");
    for (const auto& refusal : state.refusals) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ip", refusal.ip.c_str());
        cJSON_AddStringToObject(item, "mac", refusal.mac.c_str());
        cJSON_AddStringToObject(item, "service", AccessControl::GetServiceKey(refusal.service));
        cJSON_AddNumberToObject(item, "ago", (double)((now - refusal.time_us) / 1000000));
        cJSON_AddNumberToObject(item, "count", refusal.count);
        cJSON_AddItemToArray(refused, item);
    }
    std::string ip = GetPeerAddress(httpd_req_to_sockfd(req));
    cJSON* you = cJSON_AddObjectToObject(json, "you");
    cJSON_AddStringToObject(you, "ip", ip.c_str());
    cJSON_AddStringToObject(you, "mac", AccessControl::LookupMac(ip).c_str());
    return SendJson(req, json);
}

// Every field is optional: {"hours", "whitelist": [...], "services": {"gdb": true, ...}}
esp_err_t WebServer::HandleSetAccess(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    if (json == nullptr) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    auto& access = AccessControl::GetInstance();
    cJSON* hours = cJSON_GetObjectItem(json, "hours");
    cJSON* whitelist = cJSON_GetObjectItem(json, "whitelist");
    cJSON* services = cJSON_GetObjectItem(json, "services");
    // Taken out now: the JSON is freed before the settings are saved
    bool set_hours = hours != nullptr;
    int hours_value = cJSON_IsNumber(hours) ? hours->valueint : 0;

    // Validate everything before saving anything
    std::string error;
    if (hours != nullptr && (!cJSON_IsNumber(hours) || hours->valuedouble != hours->valueint || hours->valueint < 1 ||
                             hours->valueint > AccessControl::kMaxGrantHours)) {
        error = "放行时长必须是 1 到 " + std::to_string(AccessControl::kMaxGrantHours) + " 之间的整数（小时）";
    }
    std::vector<std::pair<AccessControl::Service, bool>> switches;
    if (services != nullptr) {
        if (!cJSON_IsObject(services)) {
            error = "服务开关格式错误";
        }
        cJSON* item = nullptr;
        cJSON* list = cJSON_IsObject(services) ? services : nullptr;
        cJSON_ArrayForEach(item, list) {
            const AccessService* found = nullptr;
            for (const auto& service : kAccessServices) {
                if (strcmp(item->string, AccessControl::GetServiceKey(service.service)) == 0) {
                    found = &service;
                }
            }
            if (found == nullptr || !cJSON_IsBool(item)) {
                error = std::string("未知的服务：") + item->string;
                break;
            }
            switches.emplace_back(found->service, cJSON_IsTrue(item));
        }
    }
    std::vector<std::string> entries;
    if (whitelist != nullptr) {
        cJSON* item = nullptr;
        if (!cJSON_IsArray(whitelist)) {
            error = "白名单格式错误";
        }
        cJSON* list = cJSON_IsArray(whitelist) ? whitelist : nullptr;
        cJSON_ArrayForEach(item, list) {
            if (!cJSON_IsString(item)) {
                error = "白名单格式错误";
                break;
            }
            entries.push_back(item->valuestring);
        }
    }
    if (error.empty() && whitelist != nullptr) {
        // Checks every entry before changing anything
        std::string bad;
        if (!access.SetWhitelist(entries, &bad)) {
            error = bad.empty() ? "白名单最多 " + std::to_string(AccessControl::kMaxWhitelist) + " 条"
                                : "白名单这一条格式不对：" + bad + "（应为 IP、网段如 192.168.1.0/24、IPv6 或 MAC 地址）";
        }
    }
    cJSON_Delete(json);
    if (!error.empty()) {
        return SendError(req, "400 Bad Request", error);
    }
    if (set_hours) {
        access.SetGrantHours(hours_value);
    }
    for (const auto& [service, enabled] : switches) {
        access.SetServiceEnabled(service, enabled);
    }
    Self(req)->CheckSoon();
    return SendOk(req);
}

// {"ip"}: ends that computer's grant (it gets a new one by logging in again)
esp_err_t WebServer::HandleRevokeAccess(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    if (json == nullptr) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    const char* ip = GetJsonString(json, "ip");
    if (ip == nullptr) {
        cJSON_Delete(json);
        return SendError(req, "400 Bad Request", "缺少 IP 地址");
    }
    AccessControl::GetInstance().Revoke(ip);
    cJSON_Delete(json);
    return SendOk(req);
}

// Before the WebSocket upgrade. Any site can open a WebSocket to the device
// (there is no CORS for them), so check that the admin page itself asks.
// Browsers do not reliably attach the cached Basic credentials to a WebSocket
// handshake, and answering it with a challenge makes them ask for the password
// a second time. The page therefore fetches a token (with Basic auth) first and
// passes it as ?token=.
esp_err_t WebServer::HandleGetEventsToken(httpd_req_t* req) {
    auto* self = Self(req);
    if (!self->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = cJSON_CreateObject();
    {
        std::lock_guard<std::mutex> lock(self->mutex_);
        cJSON_AddStringToObject(json, "token", self->events_token_.c_str());
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return SendJson(req, json);
}

bool WebServer::HasEventsToken(httpd_req_t* req) {
    char query[64];
    char token[40];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "token", token, sizeof(token)) != ESP_OK) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return token == events_token_;
}

esp_err_t WebServer::HandleEventsHandshake(httpd_req_t* req) {
    auto* self = Self(req);
    if (!self->IsAuthorized(req) && !self->HasEventsToken(req)) {
        // No WWW-Authenticate, which would bring up the login dialog again
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_sendstr(req, "Unauthorized");
        return ESP_FAIL;
    }
    std::string origin = GetHeader(req, "Origin");
    size_t scheme_end = origin.find("://");
    if (scheme_end == std::string::npos || origin.substr(scheme_end + 3) != GetHeader(req, "Host")) {
        ESP_LOGW(TAG, "Rejected WebSocket from origin \"%s\"", origin.c_str());
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Forbidden");
        return ESP_FAIL;
    }
    return ESP_OK;
}

// Frames from the page: only keepalives, which also keep this socket from
// being closed as the least recently used one
esp_err_t WebServer::HandleEvents(httpd_req_t* req) {
    if (req->method == HTTP_GET) {
        return ESP_OK;  // Handshake, on ESP-IDF versions that pass it here
    }
    httpd_ws_frame_t frame = {};
    esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);
    if (err != ESP_OK || frame.len == 0) {
        return err;
    }
    uint8_t payload[16];
    if (frame.len > sizeof(payload)) {
        return ESP_FAIL;
    }
    frame.payload = payload;
    return httpd_ws_recv_frame(req, &frame, frame.len);
}

// Sockets of the open admin pages. Runs in the server task.
static size_t GetEventClients(httpd_handle_t server, int (&clients)[kMaxOpenSockets]) {
    int fds[kMaxOpenSockets];
    size_t count = kMaxOpenSockets;
    if (httpd_get_client_list(server, &count, fds) != ESP_OK) {
        return 0;
    }
    size_t found = 0;
    for (size_t i = 0; i < count; i++) {
        if (httpd_ws_get_fd_info(server, fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET) {
            clients[found++] = fds[i];
        }
    }
    return found;
}

// Runs in the server task. False if it failed: the socket is closed then, the
// page reconnects.
static bool SendEvent(httpd_handle_t server, int client, const char* message) {
    httpd_ws_frame_t frame = {};
    frame.final = true;
    frame.type = HTTPD_WS_TYPE_TEXT;
    frame.payload = (uint8_t*)message;
    frame.len = strlen(message);
    if (httpd_ws_send_frame_async(server, client, &frame) != ESP_OK) {
        httpd_sess_trigger_close(server, client);
        return false;
    }
    return true;
}

static void Broadcast(httpd_handle_t server, const int* clients, size_t count, const char* message) {
    for (size_t i = 0; i < count; i++) {
        SendEvent(server, clients[i], message);
    }
}

// The parts of /api/status (HandleStatus) that change by events. Uptime, heap,
// RSSI and the RTT byte counters change all the time; the page refreshes them
// itself.
static size_t StatusFingerprint() {
    auto& wifi = WifiService::GetInstance();
    auto target = Probe::GetInstance().GetStatus();
    auto gdb = GdbServer::GetInstance().GetStatus();
    auto rtt = RttServer::GetInstance().GetStatus();
    std::string key;
#if CONFIG_ELAPHURELINK_ENABLE
    auto el = ElaphureLink::GetInstance().GetStatus();
    key += el.client;
    key += '\0';
#endif
#if CONFIG_UART_BRIDGE_ENABLE
    auto uart = UartBridge::GetInstance().GetStatus();
    key += uart.client;
    key += '\0';
    key += uart.format;
    key += '\0';
#endif
    for (const std::string* field :
         {&target.core, &target.flash, &target.last_error, &target.external_host, &gdb.client, &rtt.client}) {
        key += *field;
        key += '\0';
    }
    key += wifi.GetSsid();
    key += '\0';
    key += wifi.GetIpAddress();
    key += '\0';
    key += Application::GetInstance().GetMdnsHostname();
    double values[] = {
        (double)target.attached, (double)target.released, (double)target.idcode, (double)target.state, (double)target.external,
        (double)target.flm_id, (double)target.rdp_level, (double)target.fault,
        (double)FaultAnalyzer::GetInstance().GetSequence(), (double)FaultMonitor::GetInstance().GetState(),
        (double)CmsisDap::Usb().IsConnected(), (double)CmsisDap::Network().IsConnected(),
#if CONFIG_USB_DAP_ENABLE
        (double)UsbDap::IsMounted(),
#endif
        (double)gdb.connected, (double)gdb.running, (double)gdb.watchers,
        (double)rtt.active, (double)rtt.connected, (double)rtt.found, (double)rtt.address,
        (double)rtt.search_start, (double)rtt.search_size,
        (double)Probe::GetInstance().GetClock(),
        (double)AccessControl::GetInstance().GetGeneration(),
        (double)wifi.IsPowerSaving(),
#if CONFIG_UART_BRIDGE_ENABLE
        (double)uart.running, (double)uart.connected, (double)uart.baud, (double)uart.usb_open,
#endif
    };
    for (double value : values) {
        key += '\0';
        key += std::to_string(value);
    }
    return std::hash<std::string>{}(key);
}

void WebServer::CheckSoon() {
    std::lock_guard<std::mutex> lock(events_mutex_);
    // soon_timer_ is set before events_server_, under this mutex
    if (events_server_ == nullptr || soon_timer_ == nullptr || esp_timer_is_active(soon_timer_)) {
        return;
    }
    esp_timer_start_once(soon_timer_, kCheckSoonDelayMs * 1000ULL);
}

// On the esp_timer task
void WebServer::OnCheckTimer(void*) {
    auto& self = GetInstance();
    std::lock_guard<std::mutex> lock(self.events_mutex_);
    if (self.events_server_ == nullptr || self.check_queued_.exchange(true)) {
        return;
    }
    if (httpd_queue_work(self.events_server_, CheckForChanges, self.events_server_) != ESP_OK) {
        self.check_queued_ = false;
    }
}

// Runs in the server task. Must not log: that would be new log output, sent
// as a signal on the next check.
void WebServer::CheckForChanges(void* arg) {
    auto server = static_cast<httpd_handle_t>(arg);
    auto& self = GetInstance();
    self.check_queued_ = false;

    int clients[kMaxOpenSockets];
    size_t count = GetEventClients(server, clients);
    if (count == 0) {
        self.checked_ = false;
        return;
    }
    size_t status = StatusFingerprint();
    uint64_t log_position = LogBuffer::GetInstance().GetRing().GetPosition();
    // Output or something sent: both only grow
    auto& rtt = RttServer::GetInstance();
    uint64_t rtt_position = rtt.GetLog().GetPosition() + rtt.GetSent().GetGeneration();
#if CONFIG_UART_BRIDGE_ENABLE
    auto& uart = UartBridge::GetInstance();
    uint64_t uart_position = uart.GetLog().GetPosition() + uart.GetSent().GetGeneration();
#else
    uint64_t uart_position = 0;
#endif
    if (self.checked_) {
        if (status != self.last_status_) {
            Broadcast(server, clients, count, "{\"type\":\"status\"}");
        }
        if (log_position != self.last_log_position_) {
            Broadcast(server, clients, count, "{\"type\":\"logs\"}");
        }
        if (rtt_position != self.last_rtt_position_) {
            Broadcast(server, clients, count, "{\"type\":\"rtt\"}");
        }
        if (uart_position != self.last_uart_position_) {
            Broadcast(server, clients, count, "{\"type\":\"uart\"}");
        }
    }
    self.checked_ = true;
    self.last_status_ = status;
    self.last_log_position_ = log_position;
    self.last_rtt_position_ = rtt_position;
    self.last_uart_position_ = uart_position;
}

esp_err_t WebServer::HandleGetConfig(httpd_req_t* req) {
    auto* self = Self(req);
    if (!self->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = cJSON_CreateObject();
    cJSON_AddNumberToObject(json, "swd_clock_khz", Probe::GetInstance().GetClock());
    cJSON_AddNumberToObject(json, "swd_clock_default", CONFIG_SWD_CLOCK_KHZ);
    auto rtt = RttServer::GetInstance().GetStatus();
    cJSON_AddNumberToObject(json, "rtt_search_start", rtt.search_start);
    cJSON_AddNumberToObject(json, "rtt_search_size", rtt.search_size);
#if CONFIG_UART_BRIDGE_ENABLE
    auto uart = UartBridge::GetInstance().GetStatus();
    cJSON_AddNumberToObject(json, "uart_baud", uart.baud);
    cJSON_AddNumberToObject(json, "uart_data_bits", uart.data_bits);
    char parity[2] = {uart.parity, '\0'};
    cJSON_AddStringToObject(json, "uart_parity", parity);
    cJSON_AddNumberToObject(json, "uart_stop_bits", uart.stop_bits / 10.0);
    cJSON_AddNumberToObject(json, "uart_break_ms", UartBridge::GetInstance().GetBreakMs());
#endif
    cJSON_AddBoolToObject(json, "has_password", self->HasPassword());
    auto& app = Application::GetInstance();
    cJSON_AddStringToObject(json, "mdns_name", app.GetCustomMdnsName().c_str());
    cJSON_AddStringToObject(json, "mdns_default", app.GetDefaultMdnsName().c_str());
    return SendJson(req, json);
}

// Every field is optional: {"swd_clock_khz", "rtt_search_start",
// "rtt_search_size", "uart_baud", "uart_data_bits" (5-8), "uart_parity"
// ("N", "O", "E"), "uart_stop_bits" (1, 1.5, 2), "uart_break_ms" (the serial
// page starts a new line after a pause this long, 0: never), "password",
// "mdns_name" (without ".local", empty for the default)}. UART fields left out
// keep their current value; the UART settings and the mDNS name are stored.
esp_err_t WebServer::HandleSetConfig(httpd_req_t* req) {
    auto* self = Self(req);
    if (!self->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    if (json == nullptr) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }

    cJSON* clock = cJSON_GetObjectItem(json, "swd_clock_khz");
    cJSON* rtt_start = cJSON_GetObjectItem(json, "rtt_search_start");
    cJSON* rtt_size = cJSON_GetObjectItem(json, "rtt_search_size");
    cJSON* password = cJSON_GetObjectItem(json, "password");
    cJSON* uart_baud = cJSON_GetObjectItem(json, "uart_baud");
    cJSON* uart_data_bits = cJSON_GetObjectItem(json, "uart_data_bits");
    cJSON* uart_parity = cJSON_GetObjectItem(json, "uart_parity");
    cJSON* uart_stop_bits = cJSON_GetObjectItem(json, "uart_stop_bits");
    cJSON* uart_break_ms = cJSON_GetObjectItem(json, "uart_break_ms");
    cJSON* mdns_name = cJSON_GetObjectItem(json, "mdns_name");
    bool uart_set = uart_baud != nullptr || uart_data_bits != nullptr || uart_parity != nullptr || uart_stop_bits != nullptr;

    // Validate everything before saving anything
    std::string error;
    if (clock != nullptr && (!cJSON_IsNumber(clock) || clock->valuedouble < 0 || clock->valuedouble > 20000)) {
        error = "SWD 时钟必须在 0 到 20000 kHz 之间";
    }
    if ((rtt_start != nullptr) != (rtt_size != nullptr) ||
        (rtt_start != nullptr && (!cJSON_IsNumber(rtt_start) || !cJSON_IsNumber(rtt_size) ||
                                  rtt_start->valuedouble < 0 || rtt_start->valuedouble > 0xFFFFFFFF ||
                                  rtt_size->valuedouble < 16 || rtt_size->valuedouble > 0x1000000))) {
        error = "RTT 搜索范围格式错误";
    }
#if CONFIG_UART_BRIDGE_ENABLE
    // Fields left out: as they are now
    auto uart = UartBridge::GetInstance().GetStatus();
    uint32_t baud = uart.baud;
    int data_bits = uart.data_bits;
    char parity = uart.parity;
    int stop_bits = uart.stop_bits;
    if (uart_baud != nullptr) {
        if (!cJSON_IsNumber(uart_baud) || uart_baud->valuedouble < UartBridge::kMinBaudRate ||
            uart_baud->valuedouble > UartBridge::kMaxBaudRate) {
            error = "波特率必须在 " + std::to_string(UartBridge::kMinBaudRate) + " 到 " +
                    std::to_string(UartBridge::kMaxBaudRate) + " 之间";
        } else {
            baud = (uint32_t)uart_baud->valuedouble;
        }
    }
    if (uart_data_bits != nullptr) {
        if (!cJSON_IsNumber(uart_data_bits) || uart_data_bits->valueint < 5 || uart_data_bits->valueint > 8 ||
            uart_data_bits->valuedouble != uart_data_bits->valueint) {
            error = "数据位只能是 5、6、7、8";
        } else {
            data_bits = uart_data_bits->valueint;
        }
    }
    if (uart_parity != nullptr) {
        const char* p = cJSON_IsString(uart_parity) ? uart_parity->valuestring : "";
        if (strcmp(p, "N") != 0 && strcmp(p, "O") != 0 && strcmp(p, "E") != 0) {
            error = "校验只能是 N（无）、O（奇）、E（偶）";
        } else {
            parity = p[0];
        }
    }
    if (uart_stop_bits != nullptr) {
        double v = cJSON_IsNumber(uart_stop_bits) ? uart_stop_bits->valuedouble : 0;
        if (v != 1 && v != 1.5 && v != 2) {
            error = "停止位只能是 1、1.5、2";
        } else {
            stop_bits = (int)(v * 10 + 0.5);
        }
    }
    if (uart_break_ms != nullptr &&
        (!cJSON_IsNumber(uart_break_ms) || uart_break_ms->valuedouble != uart_break_ms->valueint ||
         (uart_break_ms->valueint != 0 && (uart_break_ms->valueint < (int)UartBridge::kMinGapMs ||
                                           uart_break_ms->valueint > (int)UartBridge::kMaxBreakMs)))) {
        error = "超时换行必须是 0（不换行）或 " + std::to_string(UartBridge::kMinGapMs) + " 到 " +
                std::to_string(UartBridge::kMaxBreakMs) + " 之间的整数（毫秒）";
    }
#else
    if (uart_set || uart_break_ms != nullptr) {
        error = "固件没有启用串口透传";
    }
#endif
    if (password != nullptr && !cJSON_IsString(password)) {
        error = "密码格式错误";
    } else if (password != nullptr && strlen(password->valuestring) > kMaxPasswordLength) {
        error = "密码最多 " + std::to_string(kMaxPasswordLength) + " 字节（一个汉字占 3 字节）";
    }
    if (mdns_name != nullptr && !cJSON_IsString(mdns_name)) {
        error = "mDNS 名称格式错误";
    }
    if (!error.empty()) {
        cJSON_Delete(json);
        return SendError(req, "400 Bad Request", error);
    }

    // SetMdnsName checks the name itself and saves nothing if it is not
    // valid: first, so that nothing else is saved either
    if (mdns_name != nullptr && !Application::GetInstance().SetMdnsName(mdns_name->valuestring, &error)) {
        cJSON_Delete(json);
        return SendError(req, "400 Bad Request", error);
    }
    if (clock != nullptr) {
        auto& probe = Probe::GetInstance();
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        probe.SetClock((uint32_t)clock->valuedouble, true);
    }
    if (rtt_start != nullptr) {
        RttServer::GetInstance().SetSearchRange((uint32_t)rtt_start->valuedouble, (uint32_t)rtt_size->valuedouble);
    }
#if CONFIG_UART_BRIDGE_ENABLE
    if (uart_set) {
        UartBridge::GetInstance().SetLineCoding(baud, data_bits, parity, stop_bits, true);
    }
    if (uart_break_ms != nullptr) {
        UartBridge::GetInstance().SetBreakMs(uart_break_ms->valueint);
    }
#endif
    if (password != nullptr) {
        // Whoever sets the password keeps the debug ports
        if (password->valuestring[0]) {
            AccessControl::GetInstance().Grant(GetPeerAddress(httpd_req_to_sockfd(req)));
        }
        self->SetPassword(password->valuestring);
        ESP_LOGI(TAG, "Admin password %s", password->valuestring[0] ? "changed" : "removed");
    }
    cJSON_Delete(json);
    return SendOk(req);
}

esp_err_t WebServer::HandleTargetConnect(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    probe.Disconnect();  // Connect again even if connected
    if (!probe.Attach()) {
        return SendError(req, "409 Conflict", probe.GetStatus().last_error);
    }
    return SendOk(req);
}

// Leaves the target as without a probe (Probe::Release), a halted core
// resumed
esp_err_t WebServer::HandleTargetRelease(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    if (GdbServer::GetInstance().GetStatus().connected) {
        return SendError(req, "409 Conflict", "GDB 已连接，请先在 GDB 中断开（detach）");
    }
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    FaultMonitor::GetInstance().Stop();
    if (!probe.Release(Probe::ReleaseReason::kManual)) {
        return SendError(req, "409 Conflict", "断开失败");
    }
    return SendOk(req);
}

// {"halt": bool}
esp_err_t WebServer::HandleTargetReset(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    bool halt = json != nullptr && cJSON_IsTrue(cJSON_GetObjectItem(json, "halt"));
    cJSON_Delete(json);
    if (GdbServer::GetInstance().GetStatus().connected) {
        return SendError(req, "409 Conflict", "GDB 已连接，请在 GDB 中用 monitor reset 复位");
    }
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    if (!probe.Reset(halt)) {
        auto status = probe.GetStatus();
        return SendError(req, "409 Conflict", status.last_error.empty() ? "复位失败" : status.last_error);
    }
    return SendOk(req);
}

static cJSON* FaultReportJson(const FaultReport& report) {
    cJSON* json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "fault", report.fault);
    cJSON_AddNumberToObject(json, "exception", report.exception);
    cJSON_AddStringToObject(json, "exception_name", FaultAnalyzer::GetExceptionName(report.exception).c_str());
    cJSON_AddBoolToObject(json, "lockup", report.lockup);
    cJSON_AddBoolToObject(json, "at_entry", report.at_entry);
    cJSON_AddStringToObject(json, "source", report.source.c_str());
    cJSON_AddNumberToObject(json, "age", (double)((esp_timer_get_time() - report.time_us) / 1000000));
    if (report.frame) {
        static const char* const kNames[] = {"r0", "r1", "r2", "r3", "r12", "lr", "pc", "xpsr"};
        cJSON* frame = cJSON_AddObjectToObject(json, "frame");
        for (int i = 0; i < 8; i++) {
            cJSON_AddNumberToObject(frame, kNames[i], report.stacked[i]);
        }
        cJSON_AddNumberToObject(frame, "sp", report.sp);
        cJSON_AddBoolToObject(frame, "psp", report.psp);
        cJSON_AddNumberToObject(frame, "exception", report.stacked[7] & 0x1FF);
        cJSON_AddStringToObject(frame, "exception_name",
                                FaultAnalyzer::GetExceptionName(report.stacked[7] & 0x1FF).c_str());
    }
    if (report.has_status) {
        cJSON* status = cJSON_AddObjectToObject(json, "status");
        cJSON_AddNumberToObject(status, "cfsr", report.cfsr);
        cJSON_AddNumberToObject(status, "hfsr", report.hfsr);
        cJSON_AddNumberToObject(status, "mmfar", report.mmfar);
        cJSON_AddNumberToObject(status, "bfar", report.bfar);
    }
    cJSON_AddStringToObject(json, "instruction", report.instruction.c_str());
    cJSON* findings = cJSON_AddArrayToObject(json, "findings");
    for (const auto& finding : report.findings) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "code", FaultAnalyzer::GetFindingKey(finding.code));
        if (finding.has_address) {
            cJSON_AddNumberToObject(item, "address", finding.address);
        }
        cJSON_AddNumberToObject(item, "extra", finding.extra);
        cJSON_AddItemToArray(findings, item);
    }
    return json;
}

// {"report": the last fault analyzed (by GDB or this page), or null}
esp_err_t WebServer::HandleGetFault(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    FaultReport report;
    cJSON* json = cJSON_CreateObject();
    if (FaultAnalyzer::GetInstance().GetLast(&report)) {
        cJSON_AddItemToObject(json, "report", FaultReportJson(report));
    } else {
        cJSON_AddNullToObject(json, "report");
    }
    return SendJson(req, json);
}

// Analyzes the target now: {"report": ..., "monitor": FaultMonitor state}. A
// core in a fault handler is halted for it and resumed after. Without a
// fault and without GDB, starts the fault monitor.
esp_err_t WebServer::HandleAnalyzeFault(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    if (!HasContentType(req, "application/json")) {
        return SendError(req, "400 Bad Request", "Content-Type 必须为 application/json");
    }
    auto& probe = Probe::GetInstance();
    FaultReport report;
    {
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        if (!probe.Attach()) {
            auto status = probe.GetStatus();
            return SendError(req, "409 Conflict", status.last_error.empty() ? "目标未连接" : status.last_error);
        }
        if (!FaultAnalyzer::GetInstance().AnalyzeNow("web", &report)) {
            probe.OnError();
            return SendError(req, "409 Conflict", "读取目标失败");
        }
        // GDB's own fault catch setting applies while it is connected
        if (!report.fault && !GdbServer::GetInstance().GetStatus().connected &&
            !FaultMonitor::GetInstance().Start()) {
            return SendError(req, "409 Conflict", "开启故障监测失败");
        }
    }
    Self(req)->CheckSoon();
    cJSON* json = cJSON_CreateObject();
    cJSON_AddItemToObject(json, "report", FaultReportJson(report));
    cJSON_AddStringToObject(json, "monitor", FaultMonitor::GetStateName(FaultMonitor::GetInstance().GetState()));
    return SendJson(req, json);
}

// Stops the fault monitor (FaultMonitor::Stop)
esp_err_t WebServer::HandleStopFaultMonitor(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    {
        auto& probe = Probe::GetInstance();
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        FaultMonitor::GetInstance().Stop();
    }
    Self(req)->CheckSoon();
    return SendOk(req);
}

esp_err_t WebServer::HandleReboot(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    ScheduleRestart();
    return SendOk(req);
}

esp_err_t WebServer::HandleWifiConfigMode(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    // Entering config mode stops this server, which cannot be done from one of
    // its own handlers: let the main task do it once the response is out
    static esp_timer_handle_t timer = nullptr;
    RunLater(timer, [](void*) {
        Application::GetInstance().Schedule([]() {
            WifiService::GetInstance().EnterWifiConfigMode();
        });
    }, 500);
    return SendOk(req);
}

// Passwords are never sent back, only whether one is set
esp_err_t WebServer::HandleGetWifi(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    auto& wifi = WifiService::GetInstance();
    cJSON* json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "connected", wifi.IsConnected() ? wifi.GetSsid().c_str() : "");
    cJSON_AddNumberToObject(json, "max", WifiService::kMaxSavedNetworks);
    cJSON* hotspot = cJSON_AddObjectToObject(json, "hotspot");
    cJSON_AddStringToObject(hotspot, "ssid", wifi.GetHotspotSsid().c_str());
    cJSON_AddBoolToObject(hotspot, "has_password", wifi.HasHotspotPassword());
    cJSON_AddBoolToObject(hotspot, "active", wifi.IsHotspotActive());
    cJSON* power_save = cJSON_AddObjectToObject(json, "power_save");
    cJSON_AddNumberToObject(power_save, "timeout", wifi.GetPowerSaveTimeout());
    cJSON_AddNumberToObject(power_save, "default", CONFIG_WIFI_POWER_SAVE_TIMEOUT);
    cJSON_AddBoolToObject(power_save, "active", wifi.IsPowerSaving());
    cJSON* items = cJSON_AddArrayToObject(json, "items");
    for (auto& network : wifi.GetSavedNetworks()) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", network.ssid.c_str());
        cJSON_AddBoolToObject(item, "has_password", network.has_password);
        cJSON_AddNumberToObject(item, "channel", network.channel);
        cJSON_AddItemToArray(items, item);
    }
    return SendJson(req, json);
}

// {"ssid", "password"}; an empty or missing password means an open network
esp_err_t WebServer::HandleAddWifi(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    const char* ssid = json ? GetJsonString(json, "ssid") : nullptr;
    if (ssid == nullptr) {
        cJSON_Delete(json);
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    const char* password = GetJsonString(json, "password");
    auto error = WifiService::GetInstance().AddNetwork(ssid, password ? password : "");
    cJSON_Delete(json);
    return SendResult(req, error);
}

// {"ssid", "new_ssid", "password"}; a missing new_ssid / password keeps the current one
esp_err_t WebServer::HandleUpdateWifi(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    const char* ssid = json ? GetJsonString(json, "ssid") : nullptr;
    if (ssid == nullptr) {
        cJSON_Delete(json);
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    const char* new_ssid = GetJsonString(json, "new_ssid");
    const char* password = GetJsonString(json, "password");
    std::string password_str = password ? password : "";
    auto error = WifiService::GetInstance().UpdateNetwork(ssid, new_ssid ? new_ssid : ssid,
                                                          password ? &password_str : nullptr);
    cJSON_Delete(json);
    return SendResult(req, error);
}

// {"ssid"}
esp_err_t WebServer::HandleRemoveWifi(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    const char* ssid = json ? GetJsonString(json, "ssid") : nullptr;
    if (ssid == nullptr) {
        cJSON_Delete(json);
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    auto error = WifiService::GetInstance().RemoveNetwork(ssid);
    cJSON_Delete(json);
    return SendResult(req, error);
}

// {"password"}: of the fallback hotspot, "" for an open one. Applies the next
// time it opens, so that a client on it now is not cut off.
esp_err_t WebServer::HandleSetHotspot(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    const char* password = json ? GetJsonString(json, "password") : nullptr;
    if (password == nullptr) {
        cJSON_Delete(json);
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    auto error = WifiService::GetInstance().SetHotspotPassword(password);
    cJSON_Delete(json);
    return SendResult(req, error);
}

// {"timeout"}: seconds without debug traffic before Wi-Fi power save, 0 = never
esp_err_t WebServer::HandleSetPowerSave(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    cJSON* timeout = json ? cJSON_GetObjectItem(json, "timeout") : nullptr;
    if (!cJSON_IsNumber(timeout) || timeout->valuedouble != timeout->valueint) {
        cJSON_Delete(json);
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    auto error = WifiService::GetInstance().SetPowerSaveTimeout(timeout->valueint);
    cJSON_Delete(json);
    return SendResult(req, error);
}

// Close the fallback hotspot and connect to the saved networks. It opens again
// if none of them can be reached.
esp_err_t WebServer::HandleExitHotspot(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    auto& wifi = WifiService::GetInstance();
    if (!wifi.IsHotspotActive()) {
        return SendError(req, "409 Conflict", "设备没有开着热点");
    }
    if (wifi.GetSavedNetworks().empty()) {
        return SendError(req, "400 Bad Request", "还没有保存任何 Wi-Fi");
    }
    // Closing the hotspot stops this server: after the response is out
    wifi.ExitWifiConfigMode(1000);
    return SendOk(req);
}

// {"addr"}: reads a word of the target, e.g. an ID register for the rule of a
// flash algorithm
esp_err_t WebServer::HandleTargetRead(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    cJSON* addr = json ? cJSON_GetObjectItem(json, "addr") : nullptr;
    bool valid = cJSON_IsNumber(addr) && addr->valuedouble >= 0 && addr->valuedouble <= 0xFFFFFFFC &&
                 (uint32_t)addr->valuedouble % 4 == 0;
    uint32_t address = valid ? (uint32_t)addr->valuedouble : 0;
    cJSON_Delete(json);
    if (!valid) {
        return SendError(req, "400 Bad Request", "地址必须是 4 字节对齐的数字");
    }
    auto& probe = Probe::GetInstance();
    uint32_t value = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        if (!probe.Attach()) {
            std::string error = probe.GetStatus().last_error;
            return SendError(req, "409 Conflict", error.empty() ? "目标未连接" : error);
        }
        if (!probe.GetDap().Read32(address, &value)) {
            probe.OnError();
            return SendError(req, "409 Conflict", "读取失败（该地址不可访问？）");
        }
    }
    cJSON* result = cJSON_CreateObject();
    cJSON_AddNumberToObject(result, "value", value);
    return SendJson(req, result);
}

/*
 * Body of /api/target/program, little endian: this header, the segments,
 * then the data of the segments one after the other. The page takes the
 * .hex / .bin file apart into the segments: in ascending address order, not
 * overlapping.
 */
struct ProgramHeader {
    uint32_t magic;
    int32_t algorithm;  // FlmStore id, -1: the flash driver of the target
    uint32_t flags;
    uint32_t segment_count;
};
struct ProgramSegment {
    uint32_t addr;
    uint32_t size;
};
static constexpr uint32_t kProgramMagic = 0x4D475250;  // "PRGM"
static constexpr uint32_t kProgramChipErase = 1 << 0;  // Else only the sectors with data
static constexpr uint32_t kProgramReset = 1 << 1;      // Reset and run afterwards (not with kProgramProtect)
static constexpr uint32_t kProgramUnlock = 1 << 2;     // Remove read protection first (erases the whole flash)
static constexpr uint32_t kProgramProtect = 1 << 3;    // Read protection Level 1 afterwards
// Leave sectors that already hold the data alone (not with kProgramChipErase)
static constexpr uint32_t kProgramIncremental = 1 << 4;
static constexpr uint32_t kMaxProgramSegments = 256;
static constexpr size_t kProgramChunkSize = 4096;
static constexpr int kProgressIntervalMs = 200;

/**
 * Tells the open admin pages how far the programming is, on /api/events (see
 * WebServer). Programming keeps the server task busy, so they could not ask.
 * Lives in the handler, i.e. runs in the server task.
 */
class ProgramProgress {
public:
    // job: ?job= of the request, "" if none
    ProgramProgress(httpd_handle_t server, const std::string& job)
        : server_(server), job_(job), count_(GetEventClients(server, clients_)) {}

    // At most every kProgressIntervalMs, except for a new stage and its end
    void Report(const char* stage, size_t done, size_t total, size_t skipped = 0) {
        int64_t now = esp_timer_get_time();
        if (stage == stage_ && done != total && now - last_us_ < kProgressIntervalMs * 1000LL) {
            return;
        }
        stage_ = stage;
        last_us_ = now;
        char message[160];
        snprintf(message, sizeof(message),
                 "{\"type\":\"program\",\"job\":\"%s\",\"stage\":\"%s\",\"done\":%u,\"total\":%u,\"skipped\":%u}",
                 job_.c_str(), stage, (unsigned)done, (unsigned)total, (unsigned)skipped);
        for (size_t i = 0; i < count_;) {
            // A page that went away without closing its socket must not hold
            // up the programming: skipped while its send buffer is full, and
            // left out once sending failed (it is closed only afterwards)
            if (IsWritable(clients_[i]) && !SendEvent(server_, clients_[i], message)) {
                clients_[i] = clients_[--count_];
            } else {
                i++;
            }
        }
    }

private:
    static bool IsWritable(int fd) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        timeval tv = {};
        return select(fd + 1, nullptr, &fds, nullptr, &tv) > 0;
    }

    httpd_handle_t server_;
    std::string job_;
    int clients_[kMaxOpenSockets];
    size_t count_;
    const char* stage_ = nullptr;  // A literal, compared by address
    int64_t last_us_ = 0;
};

// ?job= of the request: sent back in the progress messages, so that a page
// knows its own. "" if missing or not just letters and digits.
static std::string GetProgramJob(httpd_req_t* req) {
    char query[64];
    char job[24];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "job", job, sizeof(job)) != ESP_OK ||
        !std::all_of(job, job + strlen(job), [](unsigned char c) { return isalnum(c); })) {
        return "";
    }
    return job;
}

struct ProgramResult {
    std::string flash;  // Name of the driver
    int ms = 0;
    bool reset = false;
    bool unlocked = false;     // The read protection was removed first
    bool protect = false;      // Level 1 written afterwards
    bool power_cycle = false;  // It takes a power cycle to take effect (F1)
    bool incremental = false;
    FlashLoader::Stats stats;  // Incremental only
};

// Connects again after the option bytes were reloaded (target reset);
// level: read protection then, -1 if not connected
static int Reconnect() {
    auto& probe = Probe::GetInstance();
    probe.Disconnect();
    for (int i = 0; i < 10 && !probe.Attach(); i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!probe.IsAttached()) {
        return -1;
    }
    return Stm32Protection::Read(probe.GetDap(), probe.GetCore().GetCpuid(), probe.GetChip().rom_id).level;
}

// Removes the read protection (Level 1), which erases the whole flash.
// Compatibles differ in the "no protection" value: if the likely one does
// not take, the other one. Probe locked.
static std::string UnlockTarget(Stm32Protection::Info info, ProgramResult* result) {
    auto& probe = Probe::GetInstance();
    const uint8_t values[2] = {info.unlock_value, (uint8_t)(info.unlock_value == 0xAA ? 0xA5 : 0xAA)};
    for (uint8_t value : values) {
        ESP_LOGW(TAG, "Removing the read protection of %s with 0x%02x (erases the flash)", info.family.c_str(), value);
        bool reloaded = false;
        std::string error = Stm32Protection::Unlock(probe.GetDap(), probe.GetCore(), info, value, &reloaded);
        if (!error.empty()) {
            probe.Disconnect();
            return "解除读保护失败：" + error;
        }
        if (!reloaded) {
            probe.Disconnect();
            result->power_cycle = true;
            char text[128];
            snprintf(text, sizeof(text), "已解除读保护（写入 0x%02x），这个芯片要重新上电才生效：给目标重新上电后再烧录",
                     value);
            return text;
        }
        int level = Reconnect();
        if (level == 0) {
            result->unlocked = true;
            return "";
        }
        ESP_LOGW(TAG, "Read protection Level %d after writing 0x%02x", level, value);
        if (level < 0) {
            return "解除读保护后连不上目标，请给目标重新上电后再试";
        }
        info = Stm32Protection::Read(probe.GetDap(), probe.GetCore().GetCpuid(), probe.GetChip().rom_id);
    }
    return "写入 0xAA 和 0xA5 后芯片仍有读保护，请给目标重新上电后再试";
}

// Read protection Level 1 after programming. Probe locked.
static std::string ProtectTarget(ProgramResult* result) {
    auto& probe = Probe::GetInstance();
    auto info = Stm32Protection::Read(probe.GetDap(), probe.GetCore().GetCpuid(), probe.GetChip().rom_id);
    bool reloaded = false;
    std::string error = Stm32Protection::Protect(probe.GetDap(), probe.GetCore(), info, &reloaded);
    if (!error.empty()) {
        probe.Disconnect();
        return "已烧录，但开启读保护失败：" + error;
    }
    result->protect = true;
    if (!reloaded) {
        probe.Disconnect();
        result->power_cycle = true;
        return "";
    }
    int level = Reconnect();
    if (level != 1) {
        char text[96];
        snprintf(text, sizeof(text), "已烧录并写入读保护，但芯片报告%s", level < 0 ? "连不上" : level == 0 ? " Level 0" : " Level 2");
        return text;
    }
    ESP_LOGI(TAG, "Read protection Level 1 on");
    return "";
}

// Receives the data of the segments and programs it as it comes in. The
// probe stays locked meanwhile (GDB watchers and RTT wait).
static std::string ProgramTarget(httpd_req_t* req, const ProgramHeader& header,
                                 const std::vector<ProgramSegment>& segments, ProgramProgress& progress,
                                 ProgramResult* result) {
    std::unique_ptr<uint8_t[]> buffer(new (std::nothrow) uint8_t[kProgramChunkSize]);
    if (!buffer) {
        return "内存不足";
    }
    std::vector<uint8_t> record;
    if (header.algorithm >= 0 && !FlmStore::GetInstance().Read(header.algorithm, &record)) {
        return "找不到选择的 Flash 算法，可能已被删除";
    }

    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    if (!probe.Attach()) {
        std::string error = probe.GetStatus().last_error;
        return "目标未连接" + (error.empty() ? "" : "：" + error);
    }
    auto protection = Stm32Protection::Read(probe.GetDap(), probe.GetCore().GetCpuid(), probe.GetChip().rom_id);
    if ((header.flags & kProgramProtect) && !protection.supported) {
        return "这个芯片不能开启读保护：只支持 STM32F0 / F1 / F3 及兼容芯片";
    }
    if (protection.level == 2) {
        return "芯片是读保护 Level 2（永久锁死），无法烧录";
    }
    if (protection.level == 1) {
        if (!(header.flags & kProgramUnlock)) {
            return "芯片开启了读保护（Level 1），不能烧录；勾选「烧录前解除读保护」可以先解除（会擦除整片 Flash）";
        }
        std::string error = UnlockTarget(protection, result);
        if (!error.empty()) {
            return error;
        }
    }
    std::unique_ptr<FlashDriver> chosen;
    FlashDriver* flash = probe.GetFlash();
    if (!record.empty()) {
        auto flm = std::make_unique<FlmFlash>(probe.GetDap(), probe.GetCore(), std::move(record));
        // As for the detected driver: a chip erase stops at the end of this chip
        flm->ProbeReadableSize();
        chosen = std::move(flm);
        flash = chosen.get();
    } else if (flash == nullptr) {
        return "当前目标没有烧录驱动，请选择一个 Flash 算法";
    }
    result->flash = flash->GetName();

    FlashProgrammer programmer(*flash);
    std::vector<FlashSpan> spans;
    size_t total = 0;
    for (const auto& segment : segments) {
        if (!programmer.Contains(segment.addr, segment.size)) {
            char text[160];
            snprintf(text, sizeof(text), "0x%08lx 起 %lu 字节的数据超出 Flash 范围（0x%08lx - 0x%08lx）",
                     (unsigned long)segment.addr, (unsigned long)segment.size, (unsigned long)flash->GetStart(),
                     (unsigned long)(flash->GetStart() + flash->GetSize() - 1));
            return text;
        }
        spans.push_back({segment.addr, segment.size});
        total += segment.size;
    }
    // Nothing may run from the flash meanwhile: start from reset, as with
    // "monitor reset halt" before "load". Keeps the flash driver (only
    // Attach() after a failure replaces it).
    if (!probe.Reset(true)) {
        std::string error = probe.GetStatus().last_error;
        return "复位并暂停目标失败" + (error.empty() ? "" : "：" + error);
    }
    ESP_LOGI(TAG, "Programming %u bytes in %u segments with %s", (unsigned)total, (unsigned)segments.size(),
             result->flash.c_str());

    int64_t start = esp_timer_get_time();
    static const char* const kStageErase = "erase";
    static const char* const kStageWrite = "write";
    // Incremental: the loader erases each sector when it gets to it, if at all.
    // On the heap: it holds a buffer.
    std::unique_ptr<FlashLoader> loader;
    if ((header.flags & kProgramIncremental) && !(header.flags & kProgramChipErase)) {
        loader = std::make_unique<FlashLoader>(*flash, probe.GetDap(), true);
        loader->SetProgressCallback([&]() {
            progress.Report(kStageWrite, loader->GetHandled(), total, loader->GetStats().skipped);
        });
        result->incremental = true;
    }
    auto abort = [&]() { loader ? loader->Abort() : programmer.Abort(); };
    bool erased = true;
    if (loader) {
        for (const auto& span : spans) {
            erased = erased && loader->Erase(span.addr, span.length);
        }
    } else {
        auto report = [&](size_t done, size_t sectors) { progress.Report(kStageErase, done, sectors); };
        erased = header.flags & kProgramChipErase ? programmer.EraseAll(report) : programmer.Erase(spans, report);
    }
    if (!erased) {
        abort();
        probe.OnError();
        return "擦除失败（写保护？算法的 RAM 设置不对？），详见「系统」页的运行日志";
    }
    size_t done = 0;
    int last_percent = 0;
    progress.Report(kStageWrite, 0, total);
    for (const auto& segment : segments) {
        for (uint32_t offset = 0; offset < segment.size;) {
            size_t length = std::min<size_t>(kProgramChunkSize, segment.size - offset);
            if (!RecvExact(req, reinterpret_cast<char*>(buffer.get()), length)) {
                abort();
                return "接收数据失败";
            }
            bool written = loader ? loader->Write(segment.addr + offset, buffer.get(), length)
                                  : programmer.Write(segment.addr + offset, buffer.get(), length);
            if (!written) {
                abort();
                probe.OnError();
                char text[128];
                snprintf(text, sizeof(text), "烧录 0x%08lx 附近失败，详见「系统」页的运行日志",
                         (unsigned long)(segment.addr + offset));
                return text;
            }
            offset += length;
            done += length;
            if (!loader) {
                progress.Report(kStageWrite, done - std::min(done, programmer.GetBuffered()), total);
            }
            int percent = done * 100 / total;
            if (percent / 10 != last_percent / 10) {
                ESP_LOGI(TAG, "Programming %d%%", percent);
            }
            last_percent = percent;
        }
    }
    if (!(loader ? loader->Finish() : programmer.Finish())) {
        probe.OnError();
        return "烧录失败，详见「系统」页的运行日志";
    }
    progress.Report(kStageWrite, total, total, loader ? loader->GetStats().skipped : 0);
    result->ms = (esp_timer_get_time() - start) / 1000;
    if (loader) {
        result->stats = loader->GetStats();
        ESP_LOGI(TAG, "%d of %d sectors unchanged, left alone", result->stats.unchanged, result->stats.sectors);
    }
    ESP_LOGI(TAG, "Programmed %u bytes in %d ms (%d KB/s)", (unsigned)total, result->ms,
             result->ms > 0 ? (int)(total * 1000ULL / 1024 / result->ms) : 0);
    if (header.flags & kProgramProtect) {
        // A protected chip does not run while the debugger is connected: no reset
        return ProtectTarget(result);
    }
    if (header.flags & kProgramReset) {
        result->reset = probe.Reset(false);
    }
    return "";
}

// Programs a .hex / .bin file into the flash of the target, see ProgramHeader
esp_err_t WebServer::HandleTargetProgram(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    if (!HasContentType(req, "application/octet-stream")) {
        return SendError(req, "400 Bad Request", "Content-Type 必须为 application/octet-stream");
    }
    if (GdbServer::GetInstance().GetStatus().connected) {
        return SendError(req, "409 Conflict", "GDB 已连接：请先断开 GDB，或在 GDB 中用 load 烧录");
    }
    const size_t total = req->content_len;
    ProgramHeader header = {};
    if (total < sizeof(header) || !RecvExact(req, reinterpret_cast<char*>(&header), sizeof(header)) ||
        header.magic != kProgramMagic || header.algorithm < -1 || header.segment_count == 0 ||
        header.segment_count > kMaxProgramSegments) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    std::vector<ProgramSegment> segments(header.segment_count);
    size_t table_size = segments.size() * sizeof(ProgramSegment);
    if (total < sizeof(header) + table_size ||
        !RecvExact(req, reinterpret_cast<char*>(segments.data()), table_size)) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    uint64_t data_size = 0;
    uint64_t previous_end = 0;
    for (const auto& segment : segments) {
        uint64_t end = (uint64_t)segment.addr + segment.size;
        if (segment.size == 0 || end > 0x100000000ULL || segment.addr < previous_end) {
            return SendError(req, "400 Bad Request", "数据段必须按地址升序排列且不重叠");
        }
        previous_end = end;
        data_size += segment.size;
    }
    if (sizeof(header) + table_size + data_size != total) {
        return SendError(req, "400 Bad Request", "数据长度与数据段不符");
    }

    ProgramResult result;
    ProgramProgress progress(req->handle, GetProgramJob(req));
    std::string error = ProgramTarget(req, header, segments, progress, &result);
    Self(req)->CheckSoon();
    if (!error.empty()) {
        ESP_LOGE(TAG, "Programming failed: %s", error.c_str());
        return SendError(req, "409 Conflict", error);
    }
    cJSON* json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "success", true);
    cJSON_AddNumberToObject(json, "bytes", (double)data_size);
    cJSON_AddNumberToObject(json, "ms", result.ms);
    cJSON_AddStringToObject(json, "flash", result.flash.c_str());
    cJSON_AddBoolToObject(json, "reset", result.reset);
    cJSON_AddBoolToObject(json, "unlocked", result.unlocked);
    cJSON_AddBoolToObject(json, "protect", result.protect);
    cJSON_AddBoolToObject(json, "power_cycle", result.power_cycle);
    cJSON_AddBoolToObject(json, "incremental", result.incremental);
    if (result.incremental) {
        cJSON_AddNumberToObject(json, "sectors", result.stats.sectors);
        cJSON_AddNumberToObject(json, "unchanged", result.stats.unchanged);
        cJSON_AddNumberToObject(json, "programmed", (double)result.stats.programmed);
    }
    return SendJson(req, json);
}

// {"present": bool, "error"}: whether a target answers, see
// Probe::CheckPresent. Polled by the page while it waits for a board to be
// taken away or put on.
esp_err_t WebServer::HandleTargetPresent(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    auto& probe = Probe::GetInstance();
    bool present = false;
    Probe::Host external = Probe::Host::kNone;
    {
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        present = probe.CheckPresent();
        external = present ? Probe::Host::kNone : probe.GetExternalHost();
    }
    std::string error = present                           ? ""
                        : external != Probe::Host::kNone ? std::string(Probe::GetHostName(external)) + " 正在使用"
                                                          : "目标无响应";
    cJSON* json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "present", present);
    cJSON_AddStringToObject(json, "error", error.c_str());
    return SendJson(req, json);
}

// Body: blocks of {u32 addr, u32 size, u32 crc} (little endian), crc as
// zlib's crc32 of what the block should hold. {"match": bool, "addr"}: whether
// the target memory holds it; addr: the first block that differs. Stops there,
// so a different (e.g. blank) chip is told quickly.
struct VerifyBlock {
    uint32_t addr;
    uint32_t size;
    uint32_t crc;
};
static constexpr size_t kMaxVerifyBlockSize = 4096;
static constexpr size_t kMaxVerifyBlocks = 1024;

esp_err_t WebServer::HandleTargetVerify(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    if (!HasContentType(req, "application/octet-stream")) {
        return SendError(req, "400 Bad Request", "Content-Type 必须为 application/octet-stream");
    }
    size_t length = req->content_len;
    if (length == 0 || length % sizeof(VerifyBlock) != 0 || length / sizeof(VerifyBlock) > kMaxVerifyBlocks) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    std::vector<VerifyBlock> blocks(length / sizeof(VerifyBlock));
    if (!RecvExact(req, reinterpret_cast<char*>(blocks.data()), length)) {
        return SendError(req, "400 Bad Request", "接收数据失败");
    }
    for (const auto& block : blocks) {
        if (block.size == 0 || block.size > kMaxVerifyBlockSize || (uint64_t)block.addr + block.size > 0x100000000ULL) {
            return SendError(req, "400 Bad Request", "请求格式错误");
        }
    }
    std::unique_ptr<uint8_t[]> buffer(new (std::nothrow) uint8_t[kMaxVerifyBlockSize]);
    if (!buffer) {
        return SendError(req, "500 Internal Server Error", "内存不足");
    }
    bool match = true;
    uint32_t mismatch = 0;
    {
        auto& probe = Probe::GetInstance();
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        if (!probe.Attach()) {
            std::string error = probe.GetStatus().last_error;
            return SendError(req, "409 Conflict", error.empty() ? "目标未连接" : error);
        }
        for (const auto& block : blocks) {
            if (!probe.GetDap().ReadMemory(block.addr, buffer.get(), block.size)) {
                probe.OnError();
                char text[96];
                snprintf(text, sizeof(text), "读取 0x%08lx 失败（读保护？）", (unsigned long)block.addr);
                return SendError(req, "409 Conflict", text);
            }
            if (esp_rom_crc32_le(0, buffer.get(), block.size) != block.crc) {
                match = false;
                mismatch = block.addr;
                break;
            }
        }
    }
    cJSON* json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "match", match);
    cJSON_AddNumberToObject(json, "addr", mismatch);
    return SendJson(req, json);
}

static cJSON* ProtectionToJson(const Stm32Protection::Info& info) {
    cJSON* json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "supported", info.supported);
    cJSON_AddStringToObject(json, "family", info.family.c_str());
    cJSON_AddBoolToObject(json, "genuine_st", info.genuine_st);
    cJSON_AddBoolToObject(json, "f1", info.f1);
    cJSON_AddNumberToObject(json, "level", info.level);
    cJSON_AddNumberToObject(json, "unlock_value", info.unlock_value);
    cJSON_AddStringToObject(json, "uid", info.uid.c_str());
    return json;
}

// Connects and reads the read protection and unique ID, see
// Stm32Protection::Info
esp_err_t WebServer::HandleGetProtection(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    auto& probe = Probe::GetInstance();
    Stm32Protection::Info info;
    {
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        if (!probe.Attach()) {
            std::string error = probe.GetStatus().last_error;
            return SendError(req, "409 Conflict", error.empty() ? "目标未连接" : error);
        }
        info = Stm32Protection::Read(probe.GetDap(), probe.GetCore().GetCpuid(), probe.GetChip().rom_id);
    }
    return SendJson(req, ProtectionToJson(info));
}

// The uploaded algorithms changed: the target may need another one
static void ReselectFlash() {
    auto& probe = Probe::GetInstance();
    {
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        probe.RedetectFlash();
    }
    WebServer::GetInstance().CheckSoon();
}

static cJSON* RuleToJson(const FlmRule& rule) {
    cJSON* json = cJSON_CreateObject();
    cJSON_AddNumberToObject(json, "cpuid", rule.cpuid);
    cJSON_AddNumberToObject(json, "rom_id", rule.rom_id);
    cJSON_AddNumberToObject(json, "addr", rule.addr);
    cJSON_AddNumberToObject(json, "mask", rule.mask);
    cJSON_AddNumberToObject(json, "value", rule.value);
    return json;
}

static bool GetJsonU32(cJSON* json, const char* key, uint32_t* value) {
    cJSON* item = cJSON_GetObjectItem(json, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 || item->valuedouble > 0xFFFFFFFF ||
        item->valuedouble != (double)(uint32_t)item->valuedouble) {
        return false;
    }
    *value = (uint32_t)item->valuedouble;
    return true;
}

// {"id": n}, n >= -1
static bool GetJsonId(cJSON* json, int* value) {
    cJSON* id = json ? cJSON_GetObjectItem(json, "id") : nullptr;
    if (!cJSON_IsNumber(id) || id->valuedouble < -1 || id->valuedouble >= 1024 ||
        id->valuedouble != (int)id->valuedouble) {
        return false;
    }
    *value = (int)id->valuedouble;
    return true;
}

// Reads the connected chip and binds it to the algorithm, see FlmStore::Bind
static std::string BindConnectedChip(int id, std::vector<std::string>* moved_from) {
    auto& probe = Probe::GetInstance();
    FlmRule chip;
    {
        std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
        if (!probe.Attach()) {
            std::string error = probe.GetStatus().last_error;
            return "目标未连接" + (error.empty() ? "" : "：" + error);
        }
        chip = FlmStore::ReadSignature(probe.GetDap(), probe.GetCore().GetCpuid());
    }
    return FlmStore::GetInstance().Bind(id, chip, moved_from);
}

static void AddMovedFrom(cJSON* json, const std::vector<std::string>& moved_from) {
    cJSON* array = cJSON_AddArrayToObject(json, "moved_from");
    for (const auto& name : moved_from) {
        cJSON_AddItemToArray(array, cJSON_CreateString(name.c_str()));
    }
}

esp_err_t WebServer::HandleGetFlm(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    auto& store = FlmStore::GetInstance();
    auto& probe = Probe::GetInstance();
    {
        // The page shows the chip connected now, and keeps it connected while
        // it does. Not waiting while another task uses the target (flashing).
        std::unique_lock<std::recursive_mutex> lock(probe.GetMutex(), std::try_to_lock);
        if (lock.owns_lock()) {
            probe.Attach();
        }
    }
    auto target = probe.GetStatus();
    cJSON* json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "available", store.IsAvailable());
    cJSON_AddNumberToObject(json, "capacity", store.GetCapacity());
    cJSON_AddNumberToObject(json, "max_size", FlmStore::kMaxRecordSize);
    cJSON_AddNumberToObject(json, "max_rules", kFlmMaxRules);
    cJSON_AddNumberToObject(json, "forced", store.GetForced());
    cJSON_AddNumberToObject(json, "default", store.GetDefault());
    cJSON_AddNumberToObject(json, "active", target.attached ? target.flm_id : -1);
    // The connected chip, null if none
    cJSON_AddItemToObject(json, "chip", target.attached ? RuleToJson(target.chip) : cJSON_CreateNull());
    cJSON* items = cJSON_AddArrayToObject(json, "items");
    for (auto& info : store.List()) {
        const auto& s = info.settings;
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", info.id);
        cJSON_AddStringToObject(item, "name", s.name.c_str());
        cJSON_AddStringToObject(item, "device", info.device.c_str());
        cJSON_AddNumberToObject(item, "flash_start", info.flash_start);
        cJSON_AddNumberToObject(item, "flash_size", info.flash_size);
        cJSON_AddNumberToObject(item, "page_size", info.page_size);
        cJSON_AddStringToObject(item, "sectors", DescribeSectors(info.regions).c_str());
        cJSON_AddNumberToObject(item, "image_size", info.image_size);
        cJSON_AddNumberToObject(item, "image_crc", info.image_crc);
        cJSON_AddNumberToObject(item, "algo_crc", info.algo_crc);
        cJSON_AddNumberToObject(item, "required_ram", info.required_ram);
        cJSON_AddNumberToObject(item, "ram_start", s.ram_start);
        cJSON_AddNumberToObject(item, "ram_size", s.ram_size);
        cJSON* rules = cJSON_AddArrayToObject(item, "rules");
        for (const auto& rule : s.rules) {
            cJSON_AddItemToArray(rules, RuleToJson(rule));
        }
        cJSON_AddItemToArray(items, item);
    }
    return SendJson(req, json);
}

// The body is the record the page built from the .FLM, see FlmRecordHeader.
// ?bind=1: also bind the connected chip to it; the upload succeeds without.
esp_err_t WebServer::HandleAddFlm(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    if (!HasContentType(req, "application/octet-stream")) {
        return SendError(req, "400 Bad Request", "Content-Type 必须为 application/octet-stream");
    }
    size_t length = req->content_len;
    if (length == 0 || length > FlmStore::kMaxRecordSize) {
        return SendError(req, "400 Bad Request",
                         "算法太大（最大 " + std::to_string(FlmStore::kMaxRecordSize / 1024) + " KB）");
    }
    char query[32];
    char value[8];
    bool bind = httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
                httpd_query_key_value(query, "bind", value, sizeof(value)) == ESP_OK && strcmp(value, "1") == 0;
    std::unique_ptr<uint8_t[]> record(new (std::nothrow) uint8_t[length]);
    if (!record) {
        return SendError(req, "500 Internal Server Error", "内存不足");
    }
    if (!RecvExact(req, reinterpret_cast<char*>(record.get()), length)) {
        return SendError(req, "400 Bad Request", "接收数据失败");
    }
    int id = -1;
    std::string error = FlmStore::GetInstance().Add(record.get(), length, &id);
    if (!error.empty()) {
        return SendError(req, "400 Bad Request", error);
    }
    std::vector<std::string> moved_from;
    std::string bind_error = bind ? BindConnectedChip(id, &moved_from) : "";
    ReselectFlash();
    cJSON* json = cJSON_CreateObject();
    cJSON_AddBoolToObject(json, "success", true);
    cJSON_AddNumberToObject(json, "id", id);
    cJSON_AddBoolToObject(json, "bound", bind && bind_error.empty());
    cJSON_AddStringToObject(json, "bind_error", bind_error.c_str());
    AddMovedFrom(json, moved_from);
    return SendJson(req, json);
}

// {"id", "name", "ram_start", "ram_size", "rules": [{"cpuid", "rom_id", "addr",
// "mask", "value"}]}; a missing rule field is 0 (any)
esp_err_t WebServer::HandleUpdateFlm(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    uint32_t id = 0;
    FlmSettings settings;
    const char* name = json ? GetJsonString(json, "name") : nullptr;
    cJSON* rules = json ? cJSON_GetObjectItem(json, "rules") : nullptr;
    bool valid = name != nullptr && GetJsonU32(json, "id", &id) && GetJsonU32(json, "ram_start", &settings.ram_start) &&
                 GetJsonU32(json, "ram_size", &settings.ram_size) && cJSON_IsArray(rules) &&
                 cJSON_GetArraySize(rules) <= (int)kFlmMaxRules;
    cJSON* list = valid ? rules : nullptr;  // The macro needs a plain expression
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, list) {
        FlmRule rule = {};
        for (auto [key, field] : {std::pair{"cpuid", &rule.cpuid}, {"rom_id", &rule.rom_id}, {"addr", &rule.addr},
                                  {"mask", &rule.mask}, {"value", &rule.value}}) {
            if (cJSON_GetObjectItem(item, key) != nullptr && !GetJsonU32(item, key, field)) {
                valid = false;
            }
        }
        settings.rules.push_back(rule);
    }
    if (valid) {
        settings.name = name;
    }
    cJSON_Delete(json);
    if (!valid) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    std::string error = FlmStore::GetInstance().Update(id, settings);
    if (error.empty()) {
        ReselectFlash();
    }
    return SendResult(req, error);
}

// {"id"}: the connected chip uses this algorithm from now on
esp_err_t WebServer::HandleBindFlm(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    int id = -1;
    bool valid = GetJsonId(json, &id) && id >= 0;
    cJSON_Delete(json);
    if (!valid) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    std::vector<std::string> moved_from;
    std::string error = BindConnectedChip(id, &moved_from);
    if (!error.empty()) {
        return SendError(req, "409 Conflict", error);
    }
    ReselectFlash();
    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "success", true);
    AddMovedFrom(result, moved_from);
    return SendJson(req, result);
}

// {"id"}
esp_err_t WebServer::HandleRemoveFlm(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    int id = -1;
    bool valid = GetJsonId(json, &id) && id >= 0;
    cJSON_Delete(json);
    if (!valid) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    std::string error = FlmStore::GetInstance().Remove(id);
    if (error.empty()) {
        ReselectFlash();
    }
    return SendResult(req, error);
}

// {"id"}: use this algorithm for every target; -1 to choose by the rules again
esp_err_t WebServer::HandleForceFlm(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    int id = -1;
    bool valid = GetJsonId(json, &id);
    cJSON_Delete(json);
    if (!valid) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    std::string error = FlmStore::GetInstance().SetForced(id);
    if (error.empty()) {
        ReselectFlash();
    }
    return SendResult(req, error);
}

// {"id"}: the algorithm for chips nothing else is for; -1: the first one
// without rules
esp_err_t WebServer::HandleDefaultFlm(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    int id = -1;
    bool valid = GetJsonId(json, &id);
    cJSON_Delete(json);
    if (!valid) {
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    std::string error = FlmStore::GetInstance().SetDefault(id);
    if (error.empty()) {
        ReselectFlash();
    }
    return SendResult(req, error);
}

// The request body is the raw application image (build/gdb-server-esp32.bin)
esp_err_t WebServer::HandleOta(httpd_req_t* req) {
    if (!Self(req)->CheckAuth(req)) {
        return ESP_OK;
    }
    if (!HasContentType(req, "application/octet-stream")) {
        return SendError(req, "400 Bad Request", "Content-Type 必须为 application/octet-stream");
    }
    std::string error;
    if (!Self(req)->ReceiveFirmware(req, error)) {
        ESP_LOGE(TAG, "Firmware update failed: %s", error.c_str());
        return SendError(req, "400 Bad Request", error);
    }
    ScheduleRestart();
    return SendOk(req);
}

static bool CheckImageHeader(const char* data, std::string& error) {
    auto* header = reinterpret_cast<const esp_image_header_t*>(data);
    if (header->magic != ESP_IMAGE_HEADER_MAGIC) {
        error = "不是有效的固件文件";
        return false;
    }
    if (header->chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        error = "固件的芯片型号与本设备 (" CONFIG_IDF_TARGET ") 不一致";
        return false;
    }
    auto* desc = reinterpret_cast<const esp_app_desc_t*>(
        data + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    if (desc->magic_word != ESP_APP_DESC_MAGIC_WORD) {
        // e.g. bootloader.bin, which has the same image header
        error = "不是应用程序固件，请上传 build/" + std::string(esp_app_get_description()->project_name) + ".bin";
        return false;
    }
    auto* running = esp_app_get_description();
    if (strncmp(desc->project_name, running->project_name, sizeof(desc->project_name)) != 0) {
        error = "固件项目名 \"" + std::string(desc->project_name, strnlen(desc->project_name, sizeof(desc->project_name))) +
                "\" 与本设备 \"" + running->project_name + "\" 不一致";
        return false;
    }
    ESP_LOGI(TAG, "New firmware: %s v%.32s (running v%s)", desc->project_name, desc->version, running->version);
    return true;
}

bool WebServer::ReceiveFirmware(httpd_req_t* req, std::string& error) {
    const size_t total = req->content_len;
    const esp_partition_t* partition = esp_ota_get_next_update_partition(nullptr);
    if (partition == nullptr) {
        error = "分区表中没有 OTA 分区";
        return false;
    }
    if (total < kMinImageSize) {
        error = "文件太小，不是有效的固件";
        return false;
    }
    if (total > partition->size) {
        error = "固件大小超过 OTA 分区 (" + std::to_string(partition->size / 1024) + " KB)";
        return false;
    }
    ESP_LOGI(TAG, "Receiving %u bytes into partition %s", (unsigned)total, partition->label);

    std::unique_ptr<char[]> buffer(new (std::nothrow) char[kOtaBufferSize]);
    if (!buffer) {
        error = "内存不足";
        return false;
    }

    esp_ota_handle_t handle = 0;
    bool begun = false;
    size_t received = 0;
    int last_percent = 0;
    esp_err_t err = ESP_OK;
    while (received < total) {
        size_t length = std::min(kOtaBufferSize, total - received);
        if (!RecvExact(req, buffer.get(), length)) {
            error = "接收数据失败";
            break;
        }

        // The first block always holds the whole header (kOtaBufferSize > kMinImageSize)
        if (!begun) {
            if (!CheckImageHeader(buffer.get(), error)) {
                break;
            }
            // Sectors are erased as they are written instead of all up front
            err = esp_ota_begin(partition, OTA_WITH_SEQUENTIAL_WRITES, &handle);
            if (err != ESP_OK) {
                error = std::string("esp_ota_begin 失败: ") + esp_err_to_name(err);
                break;
            }
            begun = true;
        }

        err = esp_ota_write(handle, buffer.get(), length);
        if (err != ESP_OK) {
            error = std::string("写入 Flash 失败: ") + esp_err_to_name(err);
            break;
        }
        received += length;

        int percent = received * 100 / total;
        if (percent / 10 != last_percent / 10) {
            ESP_LOGI(TAG, "Firmware upload %d%%", percent);
        }
        last_percent = percent;
    }

    if (received < total) {
        if (begun) {
            esp_ota_abort(handle);
        }
        return false;
    }

    // Verifies the image (checksum / SHA-256)
    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        error = err == ESP_ERR_OTA_VALIDATE_FAILED ? "固件校验失败，文件可能已损坏"
                                                   : std::string("esp_ota_end 失败: ") + esp_err_to_name(err);
        return false;
    }
    err = esp_ota_set_boot_partition(partition);
    if (err != ESP_OK) {
        error = std::string("设置启动分区失败: ") + esp_err_to_name(err);
        return false;
    }
    ESP_LOGI(TAG, "Firmware written to %s, restarting", partition->label);
    return true;
}
