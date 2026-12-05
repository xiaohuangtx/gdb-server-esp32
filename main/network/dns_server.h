#ifndef DNS_SERVER_H
#define DNS_SERVER_H

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

/**
 * DNS server of the hotspot, answering A queries with the hotspot's address.
 *
 * Without a name matcher it answers every name, so whatever a phone looks up
 * on the provisioning hotspot leads to the setup page. With one it only
 * answers the names the matcher accepts (the device's own), and every other
 * name gets "no such name" at once, so clients give up on the internet right
 * away instead of being led to the device.
 *
 * Other query types for an answered name get an empty answer, so clients fall
 * back to IPv4.
 */
class DnsServer {
public:
    // name: lower case, without the trailing dot, e.g. "gdb-a1b2c3.local".
    // Called from the server task.
    using NameMatcher = std::function<bool(const std::string& name)>;

    DnsServer();
    ~DnsServer();
    DnsServer(const DnsServer&) = delete;
    DnsServer& operator=(const DnsServer&) = delete;

    // ip in network byte order (esp_ip4_addr_t::addr); matcher == nullptr
    // answers every name
    bool Start(uint32_t ip, NameMatcher matcher = nullptr);
    // Blocks until the task has exited
    void Stop();

private:
    void Run();

    int fd_ = -1;
    uint32_t ip_ = 0;
    NameMatcher matcher_;
    std::atomic<bool> running_{false};
    SemaphoreHandle_t stopped_ = nullptr;
};

#endif // DNS_SERVER_H
