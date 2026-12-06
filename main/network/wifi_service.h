#ifndef WIFI_SERVICE_H
#define WIFI_SERVICE_H

#include "wifi_store.h"
#include "config_portal.h"
#include "dns_server.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/event_groups.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_wifi_types.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

enum class NetworkEvent {
    Scanning,              // WiFi scanning
    Connecting,            // WiFi connecting (data: SSID)
    Connected,             // WiFi connected (data: SSID)
    Disconnected,          // WiFi disconnected
    WifiConfigModeEnter,   // The provisioning hotspot is up (data: hotspot hint)
    WifiConfigModeExit,    // The provisioning hotspot is about to close
    HotspotEnter,          // The fallback hotspot is up (data: its SSID)
    HotspotExit,           // The fallback hotspot is about to close
};

using NetworkEventCallback = std::function<void(NetworkEvent event, const std::string& data)>;

// A saved network as shown on the admin page; passwords are never handed out
struct SavedNetwork {
    std::string ssid;
    bool has_password = false;
    uint8_t channel = 0;  // 0 = unknown
};

// A network found by the scan of the provisioning hotspot
struct ScannedNetwork {
    std::string ssid;
    int rssi = 0;
    bool secure = false;
};

/**
 * Station connection, fallback hotspot and hotspot provisioning.
 *
 * The station scans and connects to the strongest saved network in range,
 * retrying it a few times before trying the next one, and rescans with a
 * growing interval (10 s up to 5 min) while none can be reached.
 *
 * Provisioning (config mode): if no network is saved, or on request
 * (EnterWifiConfigMode: BOOT button, admin page), the device opens an open
 * hotspot named after the device. Joining it pops up the setup page
 * (ConfigPortal, http://192.168.4.1/setup); the admin page (WifiConfigModeEnter
 * tells the application to start it), mDNS and the debug services work on it
 * too. It stays open until it is left from the setup page.
 *
 * Fallback hotspot: if networks are saved but none can be reached - two scans
 * in a row find none of them, or there is still no connection 60 s after
 * starting or after losing the connection - the device opens a hotspot of the
 * same name for debugging without a router: the admin page (HotspotEnter
 * tells the application to start it), mDNS and the debug services work as on
 * the router. It is WPA2 protected if a hotspot password is set, and open
 * otherwise. Its DHCP offers no gateway and its DNS only answers the device's
 * own names (SetLocalNameMatcher), so that a computer keeps using its other
 * connections for the internet. While anyone is on it the station does not
 * scan, which would take the radio off the channel for a while.
 *
 * The fallback hotspot closes again by itself once a saved network shows up
 * in its scans while nobody is on it, e.g. when the router comes up after the
 * device. If that network still cannot be connected, the next hotspot stays
 * open for at least 1 min, then 2, 4 ... up to 10 min before closing by
 * itself. It can also be left from the admin page (ExitWifiConfigMode).
 *
 * Both hotspots use the 2.4 GHz channel among 1 / 6 / 11 the last station
 * scan found the least busy.
 *
 * Power save: connected to a router, the station turns on modem sleep
 * (WIFI_PS_MIN_MODEM) once nothing has called NoteActivity() for the power
 * save timeout, and turns it off again on the next call. Modem sleep holds
 * packets to the device until the next DTIM beacon (~100-300 ms), so the
 * first packet after an idle spell is late, the following ones are not.
 * The hotspots never sleep.
 *
 * All Wi-Fi state changes run in one task: driver events, timers and the
 * public methods only post messages to it. The network event callback is
 * invoked from that task.
 */
class WifiService {
public:
    static WifiService& GetInstance() {
        static WifiService instance;
        return instance;
    }
    WifiService(const WifiService&) = delete;
    WifiService& operator=(const WifiService&) = delete;

    // device_name: hostname of the station and name of the provisioning hotspot
    void Start(const std::string& device_name);
    // Must be set before Start()
    void SetNetworkEventCallback(NetworkEventCallback callback);
    // The device's own names: the only ones the DNS server of the fallback
    // hotspot answers (see DnsServer), and those the provisioning hotspot
    // does not send to the setup page. Must be set before Start().
    void SetLocalNameMatcher(DnsServer::NameMatcher matcher);
    // Whether name (lower case) is one of the device's, see SetLocalNameMatcher
    bool IsLocalName(const std::string& name) const;
    // Stop the station or the fallback hotspot and open the provisioning
    // hotspot. Asynchronous.
    void EnterWifiConfigMode();
    // Close the provisioning or fallback hotspot and connect to the saved
    // networks (the provisioning hotspot opens again if there are none).
    // Asynchronous, after delay_ms.
    void ExitWifiConfigMode(int delay_ms = 0);

    bool IsConnected() const;
    // Provisioning hotspot
    bool IsInWifiConfigMode() const;
    // Fallback hotspot
    bool IsHotspotActive() const;
    // Station: the router's address ("" until connected); hotspots: the
    // hotspot's
    std::string GetIpAddress() const;
    std::string GetSsid() const;
    int GetRssi() const;
    const std::string& GetDeviceName() const { return device_name_; }

    // Provisioning page (config mode only)
    static bool Supports5G();
    // Strongest first, one entry per SSID; refreshed every 10 s
    std::vector<ScannedNetwork> GetScanResults() const;
    // Checks the credentials by connecting (blocks for up to ~35 s, ~55 s on
    // 5 GHz capable chips), then saves the network, or its new password.
    // Returns an error message, or "" and the IP address the router handed out.
    std::string ProvisionNetwork(const std::string& ssid, const std::string& password, std::string& ip);

    // Saved networks. The station picks the strongest one found by a scan, so
    // the order does not matter. Changes apply on the next (re)connect; the
    // current connection is kept. The setters return an error message, or ""
    // on success.
    static constexpr int kMaxSavedNetworks = WifiStore::kMaxNetworks;
    std::vector<SavedNetwork> GetSavedNetworks() const;
    std::string AddNetwork(const std::string& ssid, const std::string& password);
    // password == nullptr keeps the current one
    std::string UpdateNetwork(const std::string& ssid, const std::string& new_ssid, const std::string* password);
    std::string RemoveNetwork(const std::string& ssid);

    // Fallback hotspot: name, and its password ("" = open). A new password
    // applies the next time the hotspot opens. Returns an error message, or
    // "" on success.
    std::string GetHotspotSsid() const;
    bool HasHotspotPassword() const;
    std::string SetHotspotPassword(const std::string& password);

    // Power save. Debug traffic (GDB, ElaphureLink, RTT / UART data sent to
    // the target or read by a client) calls NoteActivity(); cheap and
    // callable from any task.
    void NoteActivity();
    // Idle time before power save in seconds, 0 = never. Stored.
    static constexpr int kMaxPowerSaveTimeoutSec = 86400;
    int GetPowerSaveTimeout() const { return power_save_timeout_sec_; }
    std::string SetPowerSaveTimeout(int seconds);
    bool IsPowerSaving() const { return power_save_; }

private:
    // Config: provisioning hotspot, Hotspot: fallback hotspot
    enum class Mode { Off, Station, Config, Hotspot };

    enum class MessageType : uint8_t {
        Begin,           // Start(): connect, or open the hotspot
        EnterConfig,
        ExitConfig,
        ConnectTimeout,  // The first connection took too long
        ScanTimer,
        StaStart,
        ScanDone,        // value: status, 0 = success
        Disconnected,    // value: reason
        GotIp,           // value: IPv4 address
        IdleCheck,       // Idle for the power save timeout
        Wake,            // Activity during power save
    };

    struct Message {
        MessageType type;
        uint32_t value;
    };

    WifiService();
    ~WifiService() = default;

    void Post(MessageType type, uint32_t value = 0);
    void Run();
    void HandleMessage(const Message& message);
    void OnNetworkEvent(NetworkEvent event, const std::string& data = "");

    // Station
    void Connect();
    void StartStation();
    void StopStation();
    void StartStationScan();
    void ScheduleStationScan();
    void OnStationScanDone();
    void ConnectNext();
    void OnStationDisconnected(int reason);
    void OnStationGotIp(uint32_t ip);
    void SetState(bool connected, const std::string& ssid, const std::string& ip);

    // Config mode
    void StartConfigMode();
    void StopConfigMode();
    void StartConfigScan();
    void OnConfigScanDone(bool success);

    // Fallback hotspot
    // No saved network can be reached
    void OpenHotspot();
    void StartHotspot();
    void StopHotspot();
    // Before the provisioning hotspot takes over the access point
    void StopHotspotServices();
    void StartHotspotScan();
    void OnHotspotScanDone(bool success);
    bool ShouldAutoExit(const std::vector<wifi_ap_record_t>& records) const;

    // Power save, in the Wi-Fi task
    void EnterPowerSave();
    void ExitPowerSave();

    // Access point, shared by both hotspots. password "" = open
    void ConfigureAccessPoint(const std::string& password);
    // Whether DHCP hands out the hotspot as gateway
    void SetOfferRouter(bool offer);
    void ScheduleScan(int seconds);
    std::string TestConnect(const std::string& ssid, const std::string& password,
                            std::string& ip, uint8_t& channel);

    static void EventHandler(void* arg, esp_event_base_t base, int32_t id, void* data);

    std::string device_name_;
    NetworkEventCallback network_event_callback_;
    DnsServer::NameMatcher local_name_matcher_;
    WifiStore store_;
    ConfigPortal portal_;
    DnsServer hotspot_dns_;

    QueueHandle_t queue_ = nullptr;
    esp_netif_t* sta_netif_ = nullptr;
    esp_netif_t* ap_netif_ = nullptr;
    esp_timer_handle_t scan_timer_ = nullptr;
    esp_timer_handle_t connect_timer_ = nullptr;
    esp_timer_handle_t exit_timer_ = nullptr;
    esp_timer_handle_t idle_timer_ = nullptr;
    std::atomic<Mode> mode_{Mode::Off};

    // Power save
    std::atomic<int64_t> last_activity_us_{0};
    std::atomic<int> power_save_timeout_sec_{0};
    // Serializes SetPowerSaveTimeout: the stored and the current value agree
    std::mutex power_save_mutex_;
    // Modem sleep is on, or about to go off (cleared by NoteActivity)
    std::atomic<bool> power_save_{false};
    // Modem sleep is on, only used by the Wi-Fi task
    bool modem_sleep_ = false;

    // Station state, only used by the Wi-Fi task
    std::vector<WifiCredential> candidates_;  // Saved networks in range, strongest first
    WifiCredential current_;
    bool scanning_ = false;
    bool connecting_ = false;
    int retries_ = 0;
    int scan_interval_sec_ = 0;
    // Scans in a row that found no saved network
    int empty_scans_ = 0;
    // Least busy channel found by the last station scan, for the hotspots
    uint8_t hotspot_channel_ = 1;

    // Hotspot state, only used by the Wi-Fi task
    int64_t config_start_us_ = 0;
    // The station was started by an auto exit and has not connected yet
    bool auto_exited_ = false;
    // Auto exits in a row that did not lead to a connection
    int auto_exit_failures_ = 0;

    // Read by the getters
    mutable std::mutex mutex_;
    bool connected_ = false;
    std::string ssid_;
    std::string ip_;
    std::vector<ScannedNetwork> scan_results_;
    std::string hotspot_password_;

    // Credential test from the provisioning page
    std::mutex test_mutex_;
    std::atomic<bool> testing_{false};
    EventGroupHandle_t test_events_ = nullptr;
    std::atomic<uint32_t> test_ip_{0};
    std::atomic<int> test_reason_{0};
};

#endif // WIFI_SERVICE_H
