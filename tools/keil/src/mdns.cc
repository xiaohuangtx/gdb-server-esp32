#include "mdns.h"
#include "tcp_socket.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

#ifdef _WIN32
#include <iphlpapi.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace mdns {
namespace {

constexpr uint16_t kTypeA = 1;
constexpr uint16_t kTypePtr = 12;
constexpr uint16_t kTypeSrv = 33;
constexpr uint16_t kClassInUnicast = 0x8001;  // IN, unicast reply wanted
constexpr int kTickMs = 250;                  // Follow-up queries at most this often

#ifdef _WIN32
constexpr SocketHandle kInvalid = INVALID_SOCKET;
void CloseSocket(SocketHandle fd) {
    closesocket(fd);
}
#else
constexpr SocketHandle kInvalid = -1;
void CloseSocket(SocketHandle fd) {
    close(fd);
}
#endif

using Clock = std::chrono::steady_clock;
using Labels = std::vector<std::string>;

std::string Lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}

std::string Join(const Labels& labels) {
    std::string out;
    for (const auto& label : labels) {
        if (!out.empty()) {
            out += '.';
        }
        out += label;
    }
    return out;
}

std::string Key(const std::string& name) {
    std::string key = Lower(name);
    while (!key.empty() && key.back() == '.') {
        key.pop_back();
    }
    return key;
}

//--- Packets ------------------------------------------------------------------

void Put16(std::string* out, uint16_t value) {
    out->push_back(static_cast<char>(value >> 8));
    out->push_back(static_cast<char>(value & 0xFF));
}

std::string BuildQuery(const std::string& name, uint16_t type) {
    std::string out;
    Put16(&out, 0);  // ID
    Put16(&out, 0);  // Flags: standard query
    Put16(&out, 1);  // Questions
    Put16(&out, 0);
    Put16(&out, 0);
    Put16(&out, 0);
    size_t start = 0;
    std::string trimmed = Key(name);
    while (start <= trimmed.size()) {
        size_t dot = trimmed.find('.', start);
        if (dot == std::string::npos) {
            dot = trimmed.size();
        }
        size_t length = std::min<size_t>(dot - start, 63);
        out.push_back(static_cast<char>(length));
        out.append(trimmed, start, length);
        start = dot + 1;
    }
    out.push_back('\0');
    Put16(&out, type);
    Put16(&out, kClassInUnicast);
    return out;
}

struct Record {
    Labels name;
    uint16_t type = 0;
    Labels target;  // PTR: instance; SRV: host
    uint16_t port = 0;
    std::string address;  // A
};

bool Get16(const uint8_t* data, size_t size, size_t offset, uint16_t* value) {
    if (offset + 2 > size) {
        return false;
    }
    *value = static_cast<uint16_t>((data[offset] << 8) | data[offset + 1]);
    return true;
}

// A name, following compression pointers
bool ReadName(const uint8_t* data, size_t size, size_t* offset, Labels* labels) {
    labels->clear();
    size_t pos = *offset;
    size_t end = 0;
    int jumps = 0;
    while (true) {
        if (pos >= size) {
            return false;
        }
        uint8_t length = data[pos];
        if ((length & 0xC0) == 0xC0) {
            if (pos + 1 >= size || ++jumps > 32) {
                return false;
            }
            if (end == 0) {
                end = pos + 2;
            }
            pos = static_cast<size_t>(((length & 0x3F) << 8) | data[pos + 1]);
            continue;
        }
        if (length == 0) {
            *offset = end != 0 ? end : pos + 1;
            return true;
        }
        if (pos + 1 + length > size) {
            return false;
        }
        labels->emplace_back(reinterpret_cast<const char*>(data + pos + 1), length);
        pos += 1 + length;
    }
}

bool ParseResponse(const uint8_t* data, size_t size, std::vector<Record>* records) {
    records->clear();
    uint16_t flags;
    uint16_t counts[4];
    if (!Get16(data, size, 2, &flags) || (flags & 0x8000) == 0) {
        return false;  // Not a response
    }
    for (int i = 0; i < 4; i++) {
        Get16(data, size, 4 + i * 2, &counts[i]);
    }
    size_t pos = 12;
    Labels name;
    for (int i = 0; i < counts[0]; i++) {
        if (!ReadName(data, size, &pos, &name)) {
            return false;
        }
        pos += 4;
    }
    int total = counts[1] + counts[2] + counts[3];
    for (int i = 0; i < total; i++) {
        Record record;
        uint16_t rdlength;
        if (!ReadName(data, size, &pos, &record.name) || !Get16(data, size, pos, &record.type) ||
            !Get16(data, size, pos + 8, &rdlength) || pos + 10 + rdlength > size) {
            return false;
        }
        pos += 10;
        size_t rdata = pos;
        if (record.type == kTypePtr) {
            if (!ReadName(data, size, &rdata, &record.target)) {
                return false;
            }
        } else if (record.type == kTypeSrv && rdlength >= 6) {
            Get16(data, size, rdata + 4, &record.port);
            rdata += 6;
            if (!ReadName(data, size, &rdata, &record.target)) {
                return false;
            }
        } else if (record.type == kTypeA && rdlength == 4) {
            char text[16];
            snprintf(text, sizeof(text), "%u.%u.%u.%u", data[pos], data[pos + 1], data[pos + 2], data[pos + 3]);
            record.address = text;
        }
        records->push_back(std::move(record));
        pos += rdlength;
    }
    return true;
}

//--- Sockets ------------------------------------------------------------------

// IPv4 addresses of the interfaces that are up (not loopback)
std::vector<in_addr> LocalAddresses() {
    std::vector<in_addr> out;
#ifdef _WIN32
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buffer;
    ULONG result;
    do {
        buffer.resize(size);
        result = GetAdaptersAddresses(AF_INET,
                                      GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                                      reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    } while (result == ERROR_BUFFER_OVERFLOW);
    if (result != NO_ERROR) {
        return out;
    }
    for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
            (adapter->Flags & IP_ADAPTER_NO_MULTICAST)) {
            continue;
        }
        for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
            if (unicast->Address.lpSockaddr->sa_family == AF_INET) {
                out.push_back(reinterpret_cast<sockaddr_in*>(unicast->Address.lpSockaddr)->sin_addr);
            }
        }
    }
#else
    struct ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) {
        return out;
    }
    for (struct ifaddrs* it = list; it != nullptr; it = it->ifa_next) {
        if (it->ifa_addr == nullptr || it->ifa_addr->sa_family != AF_INET || !(it->ifa_flags & IFF_UP) ||
            (it->ifa_flags & IFF_LOOPBACK) || !(it->ifa_flags & IFF_MULTICAST)) {
            continue;
        }
        out.push_back(reinterpret_cast<sockaddr_in*>(it->ifa_addr)->sin_addr);
    }
    freeifaddrs(list);
#endif
    return out;
}

class Querier {
public:
    explicit Querier(const Target& target) {
        EnsureNetworkStarted();
        memset(&target_, 0, sizeof(target_));
        target_.sin_family = AF_INET;
        target_.sin_port = htons(static_cast<uint16_t>(target.port));
        inet_pton(AF_INET, target.address.c_str(), &target_.sin_addr);
        if (target.all_interfaces) {
            for (const in_addr& local : LocalAddresses()) {
                Open(&local);
            }
        }
        if (sockets_.empty()) {
            Open(nullptr);  // The system's default interface
        }
    }

    ~Querier() {
        for (SocketHandle fd : sockets_) {
            CloseSocket(fd);
        }
    }

    Querier(const Querier&) = delete;
    Querier& operator=(const Querier&) = delete;

    void Send(const std::string& name, uint16_t type) {
        std::string packet = BuildQuery(name, type);
        for (SocketHandle fd : sockets_) {
            sendto(fd, packet.data(), static_cast<int>(packet.size()), 0, reinterpret_cast<sockaddr*>(&target_),
                   sizeof(target_));
        }
    }

    // One response (records and the address it came from); false on timeout
    bool Receive(int timeout_ms, std::vector<Record>* records, std::string* source) {
        std::vector<pollfd> fds(sockets_.size());
        for (size_t i = 0; i < sockets_.size(); i++) {
            fds[i].fd = sockets_[i];
            fds[i].events = POLLIN;
            fds[i].revents = 0;
        }
#ifdef _WIN32
        int ready = WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), timeout_ms);
#else
        int ready = poll(fds.data(), static_cast<nfds_t>(fds.size()), timeout_ms);
#endif
        if (ready <= 0) {
            return false;
        }
        for (const auto& pfd : fds) {
            if (!(pfd.revents & POLLIN)) {
                continue;
            }
            uint8_t buffer[9000];
            sockaddr_in from;
            socklen_t from_length = sizeof(from);
            int n = static_cast<int>(recvfrom(pfd.fd, reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                                              reinterpret_cast<sockaddr*>(&from), &from_length));
            if (n > 0 && ParseResponse(buffer, static_cast<size_t>(n), records)) {
                char text[INET_ADDRSTRLEN] = {};
                inet_ntop(AF_INET, &from.sin_addr, text, sizeof(text));
                *source = text;
                return true;
            }
        }
        records->clear();
        return true;  // Something arrived, but nothing usable
    }

private:
    void Open(const in_addr* local) {
        SocketHandle fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd == kInvalid) {
            return;
        }
        sockaddr_in bind_address;
        memset(&bind_address, 0, sizeof(bind_address));
        bind_address.sin_family = AF_INET;
        if (local != nullptr) {
            bind_address.sin_addr = *local;
        }
        int ttl = 255;
        if (bind(fd, reinterpret_cast<sockaddr*>(&bind_address), sizeof(bind_address)) != 0 ||
            setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl)) != 0 ||
            (local != nullptr && setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(local),
                                            sizeof(*local)) != 0)) {
            CloseSocket(fd);
            return;
        }
        sockets_.push_back(fd);
    }

    std::vector<SocketHandle> sockets_;
    sockaddr_in target_;
};

int Remaining(Clock::time_point deadline) {
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return left > 0 ? static_cast<int>(left) : 0;
}

} // namespace

Target DefaultTarget() {
    Target target;
    const char* override_target = getenv("GDBESP32_MDNS");
    if (override_target != nullptr) {
        std::string text = override_target;
        size_t colon = text.rfind(':');
        if (colon != std::string::npos) {
            target.address = text.substr(0, colon);
            target.port = atoi(text.c_str() + colon + 1);
            target.all_interfaces = false;
        }
    }
    return target;
}

std::vector<Device> Browse(const std::string& service, int timeout_ms, const Target& target) {
    struct Instance {
        std::string label;
        std::string host;
        int port = 0;
        std::string source;  // Address of a responder that named it
        int srv_queries = 0;
    };
    std::map<std::string, Instance> instances;  // Lower-case full instance name
    std::map<std::string, std::string> addresses;  // Lower-case host -> IPv4
    std::map<std::string, int> a_queries;
    const std::string service_key = Key(service);

    Querier querier(target);
    auto start = Clock::now();
    auto deadline = start + std::chrono::milliseconds(timeout_ms);
    auto next_tick = start;
    int ptr_queries = 0;
    while (Remaining(deadline) > 0) {
        if (Clock::now() >= next_tick) {
            next_tick = Clock::now() + std::chrono::milliseconds(kTickMs);
            // The browse query twice (a lost datagram), then what is missing
            if (ptr_queries < 2 && (ptr_queries == 0 || Clock::now() - start >= std::chrono::milliseconds(timeout_ms / 3))) {
                querier.Send(service, kTypePtr);
                ptr_queries++;
            }
            for (auto& [key, instance] : instances) {
                if (instance.host.empty() && instance.srv_queries < 2) {
                    querier.Send(key, kTypeSrv);
                    instance.srv_queries++;
                } else if (!instance.host.empty() && addresses.count(Key(instance.host)) == 0 &&
                           a_queries[Key(instance.host)] < 2) {
                    querier.Send(instance.host, kTypeA);
                    a_queries[Key(instance.host)]++;
                }
            }
        }
        int wait = std::min(Remaining(deadline), 50);
        std::vector<Record> records;
        std::string source;
        if (!querier.Receive(wait, &records, &source)) {
            continue;
        }
        for (const Record& record : records) {
            std::string name = Key(Join(record.name));
            if (record.type == kTypePtr && name == service_key && !record.target.empty()) {
                Instance& instance = instances[Key(Join(record.target))];
                instance.label = record.target[0];
                instance.source = source;
            } else if (record.type == kTypeSrv && name.size() > service_key.size() &&
                       name.compare(name.size() - service_key.size(), service_key.size(), service_key) == 0) {
                Instance& instance = instances[name];
                if (instance.label.empty() && !record.name.empty()) {
                    instance.label = record.name[0];
                }
                instance.host = Join(record.target);
                instance.port = record.port;
                instance.source = source;
            } else if (record.type == kTypeA && !record.address.empty()) {
                addresses[name] = record.address;
            }
        }
    }

    std::vector<Device> devices;
    for (const auto& [key, instance] : instances) {
        if (instance.host.empty() && instance.source.empty()) {
            continue;
        }
        Device device;
        device.instance = instance.label;
        device.host = instance.host;
        auto address = addresses.find(Key(instance.host));
        // Without an address record: the responder's own address
        device.address = address != addresses.end() ? address->second : instance.source;
        device.port = instance.port;
        devices.push_back(device);
    }
    std::sort(devices.begin(), devices.end(), [](const Device& a, const Device& b) {
        return Lower(a.host + a.instance) < Lower(b.host + b.instance);
    });
    return devices;
}

bool Resolve(const std::string& host, int timeout_ms, std::string* address, const Target& target) {
    const std::string key = Key(host);
    Querier querier(target);
    auto start = Clock::now();
    auto deadline = start + std::chrono::milliseconds(timeout_ms);
    bool repeated = false;
    querier.Send(host, kTypeA);
    while (Remaining(deadline) > 0) {
        if (!repeated && Clock::now() - start >= std::chrono::milliseconds(timeout_ms / 3)) {
            querier.Send(host, kTypeA);
            repeated = true;
        }
        std::vector<Record> records;
        std::string source;
        if (!querier.Receive(std::min(Remaining(deadline), 50), &records, &source)) {
            continue;
        }
        for (const Record& record : records) {
            if (record.type == kTypeA && !record.address.empty() && Key(Join(record.name)) == key) {
                *address = record.address;
                return true;
            }
        }
    }
    return false;
}

} // namespace mdns
