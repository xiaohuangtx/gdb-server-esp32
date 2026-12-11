#include "config_portal.h"
#include "wifi_service.h"
#include "http_utils.h"

#include <esp_log.h>
#include <cJSON.h>

#include <algorithm>
#include <cctype>
#include <string>

#define TAG "ConfigPortal"

extern const char config_portal_html_start[] asm("_binary_config_portal_html_start");
extern const char config_portal_html_end[] asm("_binary_config_portal_html_end");

// Time for the browser to show the result before the hotspot goes away
static constexpr int kExitDelayMs = 3000;

ConfigPortal::~ConfigPortal() {
    Stop();
}

bool ConfigPortal::Start(uint32_t ip) {
    if (!dns_server_.Start(ip)) {
        return false;
    }
    ESP_LOGI(TAG, "Setup page: http://%s%s", kAddress, kPath);
    return true;
}

void ConfigPortal::Stop() {
    dns_server_.Stop();
}

void ConfigPortal::RegisterHandlers(httpd_handle_t server) {
    const httpd_uri_t uris[kHandlerCount] = {
        {kPath, HTTP_GET, HandleIndex, nullptr},
        {"/api/setup/status", HTTP_GET, HandleStatus, nullptr},
        {"/api/setup/scan", HTTP_GET, HandleScan, nullptr},
        {"/api/setup/connect", HTTP_POST, HandleConnect, nullptr},
        {"/api/setup/saved", HTTP_DELETE, HandleRemove, nullptr},
        {"/api/setup/exit", HTTP_POST, HandleExit, nullptr},
    };
    for (auto& uri : uris) {
        httpd_register_uri_handler(server, &uri);
    }
}

// The Host header without the port, lower case; "" if there is none
static std::string GetHost(httpd_req_t* req) {
    char host[128] = {};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return "";
    }
    std::string value = host;
    if (!value.empty() && value[0] == '[') {
        return value;  // IPv6 literal: the device's own address
    }
    auto colon = value.find(':');
    if (colon != std::string::npos) {
        value.resize(colon);
    }
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    return value;
}

bool ConfigPortal::ShouldRedirect(httpd_req_t* req) {
    auto& wifi = WifiService::GetInstance();
    if (!wifi.IsInWifiConfigMode()) {
        return false;
    }
    std::string host = GetHost(req);
    return !host.empty() && host[0] != '[' && host != kAddress && !wifi.IsLocalName(host);
}

esp_err_t ConfigPortal::Redirect(httpd_req_t* req) {
    static const std::string location = std::string("http://") + kAddress + kPath;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location.c_str());
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, nullptr, 0);
    return ESP_OK;
}

bool ConfigPortal::CheckConfigMode(httpd_req_t* req) {
    if (IsCrossSiteRequest(req)) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Cross-site request refused");
        return false;
    }
    if (WifiService::GetInstance().IsInWifiConfigMode()) {
        return true;
    }
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not in Wi-Fi config mode");
    return false;
}

esp_err_t ConfigPortal::HandleIndex(httpd_req_t* req) {
    // Outside of config mode the page would only show errors
    if (!WifiService::GetInstance().IsInWifiConfigMode()) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/wifi");
        return httpd_resp_send(req, nullptr, 0);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // EMBED_TXTFILES appends a NUL terminator
    return httpd_resp_send(req, config_portal_html_start, config_portal_html_end - config_portal_html_start - 1);
}

esp_err_t ConfigPortal::HandleStatus(httpd_req_t* req) {
    if (!CheckConfigMode(req)) {
        return ESP_OK;
    }
    auto& wifi = WifiService::GetInstance();
    cJSON* json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "device", wifi.GetDeviceName().c_str());
    cJSON_AddBoolToObject(json, "support_5g", WifiService::Supports5G());
    cJSON_AddNumberToObject(json, "max", WifiService::kMaxSavedNetworks);
    cJSON* saved = cJSON_AddArrayToObject(json, "saved");
    for (auto& network : wifi.GetSavedNetworks()) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", network.ssid.c_str());
        cJSON_AddBoolToObject(item, "has_password", network.has_password);
        cJSON_AddItemToArray(saved, item);
    }
    return SendJson(req, json);
}

esp_err_t ConfigPortal::HandleScan(httpd_req_t* req) {
    if (!CheckConfigMode(req)) {
        return ESP_OK;
    }
    cJSON* json = cJSON_CreateObject();
    cJSON* aps = cJSON_AddArrayToObject(json, "aps");
    for (auto& network : WifiService::GetInstance().GetScanResults()) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", network.ssid.c_str());
        cJSON_AddNumberToObject(item, "rssi", network.rssi);
        cJSON_AddBoolToObject(item, "secure", network.secure);
        cJSON_AddItemToArray(aps, item);
    }
    return SendJson(req, json);
}

// {"ssid", "password"}; an empty or missing password means an open network.
// On success the device leaves config mode shortly after answering.
// The credential test holds the admin page's server task for up to ~55 s;
// nothing else is going on while the device is being set up.
esp_err_t ConfigPortal::HandleConnect(httpd_req_t* req) {
    if (!CheckConfigMode(req)) {
        return ESP_OK;
    }
    cJSON* json = ReadJsonBody(req);
    const char* ssid = json ? GetJsonString(json, "ssid") : nullptr;
    if (ssid == nullptr) {
        cJSON_Delete(json);
        return SendError(req, "400 Bad Request", "请求格式错误");
    }
    const char* password = GetJsonString(json, "password");
    std::string ssid_str = ssid;
    std::string password_str = password ? password : "";
    cJSON_Delete(json);

    auto& wifi = WifiService::GetInstance();
    std::string ip;
    auto error = wifi.ProvisionNetwork(ssid_str, password_str, ip);
    if (!error.empty()) {
        return SendError(req, "400 Bad Request", error);
    }
    wifi.ExitWifiConfigMode(kExitDelayMs);

    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "success", true);
    cJSON_AddStringToObject(result, "ssid", ssid_str.c_str());
    cJSON_AddStringToObject(result, "ip", ip.c_str());
    return SendJson(req, result);
}

// {"ssid"}
esp_err_t ConfigPortal::HandleRemove(httpd_req_t* req) {
    if (!CheckConfigMode(req)) {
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

// Leave config mode and connect to the saved networks
esp_err_t ConfigPortal::HandleExit(httpd_req_t* req) {
    if (!CheckConfigMode(req)) {
        return ESP_OK;
    }
    auto& wifi = WifiService::GetInstance();
    if (wifi.GetSavedNetworks().empty()) {
        return SendError(req, "400 Bad Request", "还没有保存任何 Wi-Fi");
    }
    wifi.ExitWifiConfigMode(kExitDelayMs);
    return SendOk(req);
}
