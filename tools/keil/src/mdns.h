#ifndef MDNS_H
#define MDNS_H

#include <string>
#include <vector>

/**
 * A small mDNS client (RFC 6762 one-shot queries): finds the debuggers on
 * the local network and resolves ".local" names where the system cannot.
 *
 * Queries go out on every IPv4 interface (VPN and virtual adapters would
 * otherwise swallow them); responders answer to our port directly.
 */
namespace mdns {

// The service the debugger's firmware announces
constexpr char kGdbService[] = "_gdbserver._tcp.local";

struct Device {
    std::string instance;  // Instance name, e.g. "GDB-1A2B3C"
    std::string host;      // e.g. "gdb-1a2b3c.local"
    std::string address;   // IPv4
    int port = 0;
};

// Where queries go: the mDNS group, or (tests) a fake responder
struct Target {
    std::string address = "224.0.0.251";
    int port = 5353;
    bool all_interfaces = true;
};
// The mDNS group; GDBESP32_MDNS=<ip>:<port> points it elsewhere (tests)
Target DefaultTarget();

// Instances of the service that answer within timeout_ms, sorted by host
std::vector<Device> Browse(const std::string& service, int timeout_ms, const Target& target = DefaultTarget());
// IPv4 address of a ".local" host
bool Resolve(const std::string& host, int timeout_ms, std::string* address, const Target& target = DefaultTarget());

} // namespace mdns

#endif // MDNS_H
