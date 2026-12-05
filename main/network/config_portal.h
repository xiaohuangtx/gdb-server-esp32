#ifndef CONFIG_PORTAL_H
#define CONFIG_PORTAL_H

#include "dns_server.h"

#include <esp_http_server.h>

#include <cstdint>

/**
 * Captive portal of the provisioning hotspot: the Wi-Fi setup page
 * (/setup, config_portal.html, with its API under /api/setup/), plus a DNS
 * server that resolves every name to the hotspot.
 *
 * The page is served by the admin page's server (WebServer), which runs on
 * the provisioning hotspot too: "/" stays the admin page. While the hotspot
 * is open, WebServer sends every request for another host (e.g. the
 * connectivity checks of iOS / Android / Windows) to the setup page
 * (ShouldRedirect / Redirect), so phones pop it up on their own after joining
 * the hotspot. Outside of config mode the setup API answers 404: it has no
 * password, which is only fine on the device's own hotspot.
 */
class ConfigPortal {
public:
    static constexpr const char* kAddress = "192.168.4.1";
    static constexpr const char* kPath = "/setup";
    // Number of handlers RegisterHandlers() adds
    static constexpr int kHandlerCount = 6;

    ConfigPortal() = default;
    ~ConfigPortal();
    ConfigPortal(const ConfigPortal&) = delete;
    ConfigPortal& operator=(const ConfigPortal&) = delete;

    // The DNS server. ip: address of the hotspot, network byte order
    bool Start(uint32_t ip);
    void Stop();

    // Adds the setup page and its API to the admin page's server
    static void RegisterHandlers(httpd_handle_t server);
    // In config mode: whether the request is for another host than the
    // device, and should be sent to the setup page
    static bool ShouldRedirect(httpd_req_t* req);
    static esp_err_t Redirect(httpd_req_t* req);

private:
    static esp_err_t HandleIndex(httpd_req_t* req);
    static esp_err_t HandleStatus(httpd_req_t* req);
    static esp_err_t HandleScan(httpd_req_t* req);
    static esp_err_t HandleConnect(httpd_req_t* req);
    static esp_err_t HandleRemove(httpd_req_t* req);
    static esp_err_t HandleExit(httpd_req_t* req);
    // false (and a 404 sent) outside of config mode
    static bool CheckConfigMode(httpd_req_t* req);

    DnsServer dns_server_;
};

#endif // CONFIG_PORTAL_H
