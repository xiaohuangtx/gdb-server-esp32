#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include <esp_http_server.h>
#include <esp_timer.h>

#include <cstddef>
#include <cstdint>

#include <string>
#include <mutex>
#include <atomic>

/**
 * Admin web page on port 80, served while the station is connected or
 * either hotspot is up (see WifiService):
 * device and target status, GDB / RTT connections, SWD clock, saved Wi-Fi
 * networks, flash algorithms (.FLM) for the target, programming .hex / .bin
 * files into the target, firmware upload (OTA),
 * logs, RTT output, the target's UART (UartBridge), who may connect to the
 * debug ports (AccessControl), reboot.
 *
 * Every authorized request lets the client's computer connect to the debug
 * ports for a while (AccessControl::Grant) when a password is set.
 *
 * If an admin password is set (NVS namespace "web", key "password", falling
 * back to CONFIG_WEB_ADMIN_PASSWORD), every request needs HTTP Basic auth
 * with user "admin".
 *
 * The page keeps a WebSocket open on /api/events. It only carries change
 * signals, the page then fetches the data itself over HTTP:
 *   {"type": "status"}  something in /api/status changed, other than what
 *                       changes with time (uptime, heap, RSSI, RTT counters)
 *   {"type": "logs"}    new output for /api/logs
 *   {"type": "rtt"}     new output for /api/rtt (RTT up buffer 0)
 *   {"type": "uart"}    new output for /api/uart (bridged UART)
 * and while /api/target/program runs, how far it is (see ProgramProgress):
 *   {"type": "program", "job", "stage": "erase" | "write", "done", "total",
 *    "skipped"}       sectors (erase) or bytes (write)
 * Without the WebSocket the page polls the same endpoints instead.
 * The handshake is authorized by a token from /api/events/token instead of
 * Basic auth, which browsers do not reliably send on WebSockets.
 *
 * It also serves the setup page of the provisioning hotspot (ConfigPortal),
 * and while that is open sends requests for other hosts to it.
 */
class WebServer {
public:
    static WebServer& GetInstance() {
        static WebServer instance;
        return instance;
    }
    WebServer(const WebServer&) = delete;
    WebServer& operator=(const WebServer&) = delete;

    // Thread-safe, but must not be called from a request handler
    void Start();
    void Stop();

    // In bytes (UTF-8). Longer passwords would not fit in the Authorization
    // header CheckAuth accepts, which would lock the admin out.
    static constexpr size_t kMaxPasswordLength = 64;

    // Something the page shows changed: check for changes shortly instead of
    // on the next periodic check. Calls within the delay share one check.
    // Thread-safe.
    void CheckSoon();

private:
    WebServer() = default;

    // Whether the request has the right Basic credentials (or no password is set)
    bool IsAuthorized(httpd_req_t* req);
    // Sends the 401 response and returns false if the password is wrong
    bool CheckAuth(httpd_req_t* req);
    // Whether the query has ?token= matching events_token_
    bool HasEventsToken(httpd_req_t* req);
    // Caller holds mutex_
    void RenewEventsToken();
    void SetPassword(const std::string& password);
    bool HasPassword();
    bool ReceiveFirmware(httpd_req_t* req, std::string& error);

    static esp_err_t HandleIndex(httpd_req_t* req);
    static esp_err_t HandleNotFound(httpd_req_t* req, httpd_err_code_t error);
    static esp_err_t HandleStatus(httpd_req_t* req);
    static esp_err_t HandleLogs(httpd_req_t* req);
    static esp_err_t HandleRtt(httpd_req_t* req);
    static esp_err_t HandleRttSend(httpd_req_t* req);
    static esp_err_t HandleRttClear(httpd_req_t* req);
    static esp_err_t HandleUart(httpd_req_t* req);
    static esp_err_t HandleUartSend(httpd_req_t* req);
    static esp_err_t HandleUartClear(httpd_req_t* req);
    static esp_err_t HandleGetAccess(httpd_req_t* req);
    static esp_err_t HandleSetAccess(httpd_req_t* req);
    static esp_err_t HandleRevokeAccess(httpd_req_t* req);
    static esp_err_t HandleGetEventsToken(httpd_req_t* req);
    static esp_err_t HandleEventsHandshake(httpd_req_t* req);
    static esp_err_t HandleEvents(httpd_req_t* req);
    // Every second, and shortly after CheckSoon: queues CheckForChanges, which
    // compares status, log and RTT position with the last check and signals
    // what differs
    static void OnCheckTimer(void* arg);
    static void CheckForChanges(void* arg);
    static esp_err_t HandleGetConfig(httpd_req_t* req);
    static esp_err_t HandleSetConfig(httpd_req_t* req);
    static esp_err_t HandleTargetConnect(httpd_req_t* req);
    static esp_err_t HandleTargetRelease(httpd_req_t* req);
    static esp_err_t HandleTargetReset(httpd_req_t* req);
    static esp_err_t HandleGetFault(httpd_req_t* req);
    static esp_err_t HandleAnalyzeFault(httpd_req_t* req);
    static esp_err_t HandleStopFaultMonitor(httpd_req_t* req);
    static esp_err_t HandleOta(httpd_req_t* req);
    static esp_err_t HandleReboot(httpd_req_t* req);
    static esp_err_t HandleWifiConfigMode(httpd_req_t* req);
    static esp_err_t HandleGetWifi(httpd_req_t* req);
    static esp_err_t HandleAddWifi(httpd_req_t* req);
    static esp_err_t HandleUpdateWifi(httpd_req_t* req);
    static esp_err_t HandleRemoveWifi(httpd_req_t* req);
    static esp_err_t HandleSetHotspot(httpd_req_t* req);
    static esp_err_t HandleExitHotspot(httpd_req_t* req);
    static esp_err_t HandleSetPowerSave(httpd_req_t* req);
    static esp_err_t HandleTargetRead(httpd_req_t* req);
    static esp_err_t HandleTargetProgram(httpd_req_t* req);
    static esp_err_t HandleTargetPresent(httpd_req_t* req);
    static esp_err_t HandleTargetVerify(httpd_req_t* req);
    static esp_err_t HandleGetProtection(httpd_req_t* req);
    static esp_err_t HandleGetFlm(httpd_req_t* req);
    static esp_err_t HandleAddFlm(httpd_req_t* req);
    static esp_err_t HandleUpdateFlm(httpd_req_t* req);
    static esp_err_t HandleRemoveFlm(httpd_req_t* req);
    static esp_err_t HandleForceFlm(httpd_req_t* req);
    static esp_err_t HandleDefaultFlm(httpd_req_t* req);
    static esp_err_t HandleBindFlm(httpd_req_t* req);

    std::mutex server_mutex_;   // Guards server_ (Start / Stop)
    httpd_handle_t server_ = nullptr;

    std::mutex mutex_;          // Guards password_ and events_token_ (used by handlers)
    std::string password_;
    // Lets the page open /api/events without Basic auth, see HandleGetEventsToken.
    // Random, renewed on every start and password change.
    std::string events_token_;

    // Separate from server_mutex_: Stop() holds that one while waiting for the
    // server task, which may be in a handler
    std::mutex events_mutex_;   // Guards events_server_
    httpd_handle_t events_server_ = nullptr;
    std::atomic<bool> check_queued_ = false;
    esp_timer_handle_t check_timer_ = nullptr;
    esp_timer_handle_t soon_timer_ = nullptr;   // One-shot, for CheckSoon

    // Only used in the server task, by CheckForChanges. Not valid while no
    // page is connected: a page fetches everything itself when it connects.
    bool checked_ = false;
    size_t last_status_ = 0;
    uint64_t last_log_position_ = 0;
    uint64_t last_rtt_position_ = 0;
    uint64_t last_uart_position_ = 0;
};

#endif // WEB_SERVER_H
