#ifndef ACCESS_CONTROL_H
#define ACCESS_CONTROL_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

/**
 * Who may connect to the debug services on the network (GDB, RTT, UART
 * bridge, elaphureLink), whose protocols have no password of their own.
 *
 * Each service can be switched off. Without an admin password every client
 * may connect to the services that are on. With one, only:
 * - clients in the whitelist (IPv4 / IPv6 addresses, subnets such as
 *   192.168.1.0/24, MAC addresses), and
 * - clients that logged in to the admin page in the last GetGrantHours()
 *   hours (Grant(), called for every authorized request).
 * A client is matched by its IP address or by the MAC address the IP
 * resolves to on the local network, so that a computer that opened the admin
 * page over IPv6 may also connect over IPv4, and the other way round.
 *
 * Servers call Admit() for every new connection, and IsAllowed() for their
 * connected clients whenever GetGeneration() changes (service switched off,
 * password set, whitelist changed, grant revoked). A grant that runs out
 * leaves connected clients alone: only new connections are refused.
 *
 * Settings in NVS (namespace "access"); grants are kept in RAM only.
 */
class AccessControl {
public:
    enum class Service { kGdb, kRtt, kUart, kElaphureLink, kCount };
    // e.g. "gdb", also the key in NVS and in the admin page API
    static const char* GetServiceKey(Service service);

    static AccessControl& GetInstance() {
        static AccessControl instance;
        return instance;
    }
    AccessControl(const AccessControl&) = delete;
    AccessControl& operator=(const AccessControl&) = delete;

    static constexpr int kDefaultGrantHours = 8;
    static constexpr int kMaxGrantHours = 24 * 30;
    static constexpr size_t kMaxWhitelist = 32;

    // Reads the settings and whether an admin password is set
    void Initialize();

    // A new connection: whether to keep it. Refusals are logged and listed.
    bool Admit(Service service, const std::string& client);
    // Whether a connected client may stay, see GetGeneration()
    bool IsAllowed(Service service, const std::string& client);
    // Changes whenever connected clients may have to go
    uint32_t GetGeneration() const { return generation_; }

    void SetPasswordSet(bool set);
    // An authorized admin page request from client
    void Grant(const std::string& client);
    // Ends the grant of the client with this IP address (or its MAC)
    void Revoke(const std::string& ip);

    // Every entry checked first; false (nothing changed) with the bad one in *error
    bool SetWhitelist(const std::vector<std::string>& entries, std::string* error);
    void SetGrantHours(int hours);
    void SetServiceEnabled(Service service, bool enabled);
    bool IsServiceEnabled(Service service);

    // MAC address of an IP address on the local network ("aa:bb:cc:dd:ee:ff"),
    // "" if not known (not on the same link, or not in the ARP / neighbor cache)
    static std::string LookupMac(const std::string& ip);

    struct GrantInfo {
        std::string ip;
        std::string mac;
        int64_t expires_us;
    };
    struct Refusal {
        std::string ip;
        std::string mac;
        Service service;
        int64_t time_us;  // Of the last attempt
        int count;        // Attempts
    };
    struct State {
        bool password_set = false;
        int grant_hours = kDefaultGrantHours;
        std::vector<std::string> whitelist;
        bool services[(int)Service::kCount] = {};
        std::vector<GrantInfo> grants;    // Not run out
        std::vector<Refusal> refusals;    // Newest first
    };
    State GetState();

private:
    AccessControl() = default;

    // Caller holds mutex_
    bool IsAllowedLocked(Service service, const std::string& ip, const std::string& mac, const char** reason);
    bool InWhitelistLocked(const std::string& ip, const std::string& mac);
    void SaveServices();

    std::mutex mutex_;
    bool password_set_ = false;
    int grant_hours_ = kDefaultGrantHours;
    std::vector<std::string> whitelist_;  // Normalized
    bool services_[(int)Service::kCount] = {true, true, true, true};
    std::vector<GrantInfo> grants_;
    std::vector<Refusal> refusals_;
    std::atomic<uint32_t> generation_ = 0;
};

#endif // ACCESS_CONTROL_H
