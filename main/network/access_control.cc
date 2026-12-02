#include "access_control.h"
#include "settings.h"

#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <lwip/etharp.h>
#include <lwip/ip_addr.h>
#include <lwip/netif.h>
#if LWIP_IPV6
#include <lwip/priv/nd6_priv.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstring>

#define TAG "AccessControl"

static constexpr size_t kMaxGrants = 16;
static constexpr size_t kMaxRefusals = 16;
// Repeated attempts from the same client are logged at most this often
static constexpr int64_t kRefusalLogIntervalUs = 10 * 1000 * 1000;
static constexpr int64_t kHourUs = 3600LL * 1000 * 1000;

const char* AccessControl::GetServiceKey(Service service) {
    switch (service) {
        case Service::kGdb: return "gdb";
        case Service::kRtt: return "rtt";
        case Service::kUart: return "uart";
        case Service::kElaphureLink: return "elaphurelink";
        default: return "";
    }
}

// "aa:bb:cc:dd:ee:ff" (also upper case, or '-' between the bytes)
static bool ParseMac(const std::string& text, uint8_t mac[6]) {
    if (text.size() != 17) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (i > 0 && text[i * 3 - 1] != ':' && text[i * 3 - 1] != '-') {
            return false;
        }
        char hex[3] = {text[i * 3], text[i * 3 + 1], 0};
        if (!isxdigit((unsigned char)hex[0]) || !isxdigit((unsigned char)hex[1])) {
            return false;
        }
        mac[i] = strtoul(hex, nullptr, 16);
    }
    return true;
}

static std::string MacText(const uint8_t mac[6]) {
    char text[18];
    snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return text;
}

// Address bytes in network order; returns their count (4 or 16)
static int AddressBytes(const ip_addr_t& addr, uint8_t bytes[16]) {
#if LWIP_IPV6
    if (IP_IS_V6_VAL(addr)) {
        memcpy(bytes, ip_2_ip6(&addr)->addr, 16);
        return 16;
    }
#endif
    memcpy(bytes, &ip_2_ip4(&addr)->addr, 4);
    return 4;
}

// Whitelist entry: a MAC address, or an IP address with a prefix length
struct WhitelistEntry {
    bool is_mac = false;
    uint8_t mac[6] = {};
    uint8_t addr[16] = {};
    int addr_bytes = 0;
    int prefix = 0;
};

// The normalized text in *normalized
static bool ParseEntry(const std::string& raw, WhitelistEntry* entry, std::string* normalized) {
    std::string text = raw;
    text.erase(0, text.find_first_not_of(" \t\r"));
    text.erase(text.find_last_not_of(" \t\r") + 1);
    *entry = WhitelistEntry();
    if (ParseMac(text, entry->mac)) {
        entry->is_mac = true;
        *normalized = MacText(entry->mac);
        return true;
    }
    std::string address = text;
    int prefix = -1;
    size_t slash = text.find('/');
    if (slash != std::string::npos) {
        address = text.substr(0, slash);
        char* end = nullptr;
        std::string digits = text.substr(slash + 1);
        prefix = strtol(digits.c_str(), &end, 10);
        if (digits.empty() || *end != '\0') {
            return false;
        }
    }
    ip_addr_t addr;
    if (address.empty() || !ipaddr_aton(address.c_str(), &addr)) {
        return false;
    }
    entry->addr_bytes = AddressBytes(addr, entry->addr);
    int bits = entry->addr_bytes * 8;
    if (prefix < 0) {
        prefix = bits;
    }
    if (prefix > bits) {
        return false;
    }
    entry->prefix = prefix;
    char text_addr[IPADDR_STRLEN_MAX];
    ipaddr_ntoa_r(&addr, text_addr, sizeof(text_addr));
    *normalized = text_addr;
    if (prefix != bits) {
        *normalized += "/" + std::to_string(prefix);
    }
    return true;
}

static bool EntryMatches(const WhitelistEntry& entry, const std::string& ip, const std::string& mac) {
    if (entry.is_mac) {
        return !mac.empty() && mac == MacText(entry.mac);
    }
    ip_addr_t addr;
    if (!ipaddr_aton(ip.c_str(), &addr)) {
        return false;
    }
    uint8_t bytes[16];
    if (AddressBytes(addr, bytes) != entry.addr_bytes) {
        return false;
    }
    int full = entry.prefix / 8;
    if (memcmp(bytes, entry.addr, full) != 0) {
        return false;
    }
    int rest = entry.prefix % 8;
    if (rest == 0) {
        return true;
    }
    uint8_t mask = 0xFF << (8 - rest);
    return (bytes[full] & mask) == (entry.addr[full] & mask);
}

void AccessControl::Initialize() {
    std::string password = Settings("web").GetString("password", CONFIG_WEB_ADMIN_PASSWORD);
    Settings settings("access");
    std::lock_guard<std::mutex> lock(mutex_);
    password_set_ = !password.empty();
    grant_hours_ = std::clamp<int>(settings.GetInt("hours", kDefaultGrantHours), 1, kMaxGrantHours);
    for (int i = 0; i < (int)Service::kCount; i++) {
        services_[i] = settings.GetBool(GetServiceKey((Service)i), true);
    }
    std::string list = settings.GetString("whitelist", "");
    size_t start = 0;
    while (start < list.size()) {
        size_t end = list.find('\n', start);
        if (end == std::string::npos) {
            end = list.size();
        }
        WhitelistEntry entry;
        std::string normalized;
        if (ParseEntry(list.substr(start, end - start), &entry, &normalized)) {
            whitelist_.push_back(normalized);
        }
        start = end + 1;
    }
    ESP_LOGI(TAG, "%s, %u whitelist entries", password_set_ ? "Admin password set: debug ports restricted"
                                                             : "No admin password: debug ports open to all",
             (unsigned)whitelist_.size());
}

bool AccessControl::InWhitelistLocked(const std::string& ip, const std::string& mac) {
    for (const auto& text : whitelist_) {
        WhitelistEntry entry;
        std::string normalized;
        if (ParseEntry(text, &entry, &normalized) && EntryMatches(entry, ip, mac)) {
            return true;
        }
    }
    return false;
}

bool AccessControl::IsAllowedLocked(Service service, const std::string& ip, const std::string& mac,
                                    const char** reason) {
    if (!services_[(int)service]) {
        *reason = "service switched off";
        return false;
    }
    if (!password_set_ || InWhitelistLocked(ip, mac)) {
        return true;
    }
    int64_t now = esp_timer_get_time();
    for (const auto& grant : grants_) {
        if (grant.expires_us > now && (grant.ip == ip || (!mac.empty() && grant.mac == mac))) {
            return true;
        }
    }
    *reason = "not in the whitelist, and has not logged in to the admin page";
    return false;
}

bool AccessControl::Admit(Service service, const std::string& client) {
    std::string mac = LookupMac(client);
    std::lock_guard<std::mutex> lock(mutex_);
    const char* reason = "";
    if (IsAllowedLocked(service, client, mac, &reason)) {
        return true;
    }
    int64_t now = esp_timer_get_time();
    auto it = std::find_if(refusals_.begin(), refusals_.end(), [&](const Refusal& r) {
        return r.ip == client && r.service == service;
    });
    bool log = true;
    if (it != refusals_.end()) {
        log = now - it->time_us > kRefusalLogIntervalUs;
        Refusal refusal = *it;
        refusal.time_us = now;
        refusal.count++;
        refusal.mac = mac.empty() ? refusal.mac : mac;
        refusals_.erase(it);
        refusals_.insert(refusals_.begin(), refusal);
    } else {
        refusals_.insert(refusals_.begin(), Refusal{client, mac, service, now, 1});
        if (refusals_.size() > kMaxRefusals) {
            refusals_.pop_back();
        }
    }
    if (log) {
        ESP_LOGW(TAG, "%s: refused %s%s%s (%s)", GetServiceKey(service), client.c_str(), mac.empty() ? "" : " ",
                 mac.c_str(), reason);
    }
    return false;
}

bool AccessControl::IsAllowed(Service service, const std::string& client) {
    std::string mac = LookupMac(client);
    std::lock_guard<std::mutex> lock(mutex_);
    if (!services_[(int)service]) {
        return false;
    }
    if (!password_set_ || InWhitelistLocked(client, mac)) {
        return true;
    }
    // Run out or not: only new connections need a grant that has not
    for (const auto& grant : grants_) {
        if (grant.ip == client || (!mac.empty() && grant.mac == mac)) {
            return true;
        }
    }
    return false;
}

void AccessControl::SetPasswordSet(bool set) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (password_set_ != set) {
        password_set_ = set;
        generation_++;
        ESP_LOGI(TAG, "%s", set ? "Admin password set: debug ports restricted" : "No admin password: debug ports open");
    }
}

void AccessControl::Grant(const std::string& client) {
    if (client.empty()) {
        return;
    }
    int64_t now = esp_timer_get_time();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        int64_t expires = now + grant_hours_ * kHourUs;
        for (auto& grant : grants_) {
            // Renewed at most once a minute: the page asks every few seconds
            if (grant.ip == client) {
                if (expires - grant.expires_us < 60LL * 1000 * 1000) {
                    return;
                }
                break;
            }
        }
    }
    std::string mac = LookupMac(client);
    std::lock_guard<std::mutex> lock(mutex_);
    int64_t expires = now + grant_hours_ * kHourUs;
    for (auto& grant : grants_) {
        if (grant.ip == client || (!mac.empty() && grant.mac == mac)) {
            grant.ip = client;
            grant.mac = mac.empty() ? grant.mac : mac;
            grant.expires_us = expires;
            return;
        }
    }
    if (grants_.size() >= kMaxGrants) {
        // The one that runs out first
        grants_.erase(std::min_element(grants_.begin(), grants_.end(), [](const GrantInfo& a, const GrantInfo& b) {
            return a.expires_us < b.expires_us;
        }));
    }
    grants_.push_back({client, mac, expires});
    ESP_LOGI(TAG, "%s%s%s logged in to the admin page: debug ports open to it for %d h", client.c_str(),
             mac.empty() ? "" : " ", mac.c_str(), grant_hours_);
}

void AccessControl::Revoke(const std::string& ip) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(grants_.begin(), grants_.end(), [&](const GrantInfo& g) {
        return g.ip == ip;
    });
    if (it != grants_.end()) {
        ESP_LOGI(TAG, "Grant of %s revoked", ip.c_str());
        grants_.erase(it);
        generation_++;
    }
}

bool AccessControl::SetWhitelist(const std::vector<std::string>& entries, std::string* error) {
    std::vector<std::string> normalized_list;
    for (const auto& raw : entries) {
        if (raw.find_first_not_of(" \t\r") == std::string::npos) {
            continue;  // Empty line
        }
        WhitelistEntry entry;
        std::string normalized;
        if (!ParseEntry(raw, &entry, &normalized)) {
            *error = raw;
            return false;
        }
        if (std::find(normalized_list.begin(), normalized_list.end(), normalized) == normalized_list.end()) {
            normalized_list.push_back(normalized);
        }
    }
    if (normalized_list.size() > kMaxWhitelist) {
        *error = "";
        return false;
    }
    std::string stored;
    for (const auto& entry : normalized_list) {
        stored += entry + "\n";
    }
    Settings("access", true).SetString("whitelist", stored);
    std::lock_guard<std::mutex> lock(mutex_);
    whitelist_ = normalized_list;
    generation_++;
    return true;
}

void AccessControl::SetGrantHours(int hours) {
    hours = std::clamp(hours, 1, kMaxGrantHours);
    Settings("access", true).SetInt("hours", hours);
    std::lock_guard<std::mutex> lock(mutex_);
    grant_hours_ = hours;
}

void AccessControl::SetServiceEnabled(Service service, bool enabled) {
    Settings("access", true).SetBool(GetServiceKey(service), enabled);
    std::lock_guard<std::mutex> lock(mutex_);
    if (services_[(int)service] != enabled) {
        services_[(int)service] = enabled;
        generation_++;
        ESP_LOGI(TAG, "%s switched %s", GetServiceKey(service), enabled ? "on" : "off");
    }
}

bool AccessControl::IsServiceEnabled(Service service) {
    std::lock_guard<std::mutex> lock(mutex_);
    return services_[(int)service];
}

AccessControl::State AccessControl::GetState() {
    std::lock_guard<std::mutex> lock(mutex_);
    State state;
    state.password_set = password_set_;
    state.grant_hours = grant_hours_;
    state.whitelist = whitelist_;
    std::copy(std::begin(services_), std::end(services_), state.services);
    state.grants = grants_;
    state.refusals = refusals_;
    return state;
}

namespace {
struct MacLookup {
    ip_addr_t addr;
    uint8_t mac[6];
    bool found;
};
}  // namespace

// In the TCP/IP task, which owns the ARP and neighbor caches
static esp_err_t LookupMacInTcpip(void* ctx) {
    auto* lookup = static_cast<MacLookup*>(ctx);
    if (IP_IS_V4_VAL(lookup->addr)) {
        struct netif* netif;
        NETIF_FOREACH(netif) {
            struct eth_addr* eth = nullptr;
            const ip4_addr_t* found_ip = nullptr;
            if (etharp_find_addr(netif, ip_2_ip4(&lookup->addr), &eth, &found_ip) >= 0 && eth != nullptr) {
                memcpy(lookup->mac, eth->addr, 6);
                lookup->found = true;
                break;
            }
        }
    }
#if LWIP_IPV6
    else {
        for (int i = 0; i < LWIP_ND6_NUM_NEIGHBORS; i++) {
            const auto& entry = neighbor_cache[i];
            if (entry.state > ND6_INCOMPLETE && ip6_addr_zoneless_eq(&entry.next_hop_address, ip_2_ip6(&lookup->addr))) {
                memcpy(lookup->mac, entry.lladdr, 6);
                lookup->found = true;
                break;
            }
        }
    }
#endif
    return ESP_OK;
}

std::string AccessControl::LookupMac(const std::string& ip) {
    MacLookup lookup = {};
    if (ip.empty() || !ipaddr_aton(ip.c_str(), &lookup.addr)) {
        return "";
    }
    if (esp_netif_tcpip_exec(LookupMacInTcpip, &lookup) != ESP_OK || !lookup.found) {
        return "";
    }
    return MacText(lookup.mac);
}
