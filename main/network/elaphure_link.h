#ifndef ELAPHURE_LINK_H
#define ELAPHURE_LINK_H

#include <sdkconfig.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

/**
 * CMSIS-DAP over TCP with the elaphureLink protocol (CONFIG_ELAPHURELINK_PORT,
 * 3240 like other wireless DAP probes): Keil MDK through the elaphureLink
 * proxy, OpenOCD with the elaphureLink backend, pyOCD with an elaphureLink
 * plugin.
 *
 * The client first sends a 12-byte handshake (identifier 0x8a656c70, command
 * 0, proxy version; big endian), answered alike with the DAP version. Then
 * the connection carries CMSIS-DAP commands back to back, possibly several
 * per TCP segment or one across two: each complete command is processed by
 * CmsisDap::Network(), and the responses of what arrived together are sent
 * together.
 *
 * Like USB CMSIS-DAP it takes the probe from GDB and RTT (see
 * Probe::BeginExternal), from its first command that touches the target
 * until DAP_Disconnect or the end of the connection; while a USB host has
 * the probe its commands are refused, and the other way round. One client
 * at a time: a new connection replaces the current one.
 */
class ElaphureLink {
public:
    static ElaphureLink& GetInstance() {
        static ElaphureLink instance;
        return instance;
    }
    ElaphureLink(const ElaphureLink&) = delete;
    ElaphureLink& operator=(const ElaphureLink&) = delete;

    void Start();

    struct Status {
        bool connected = false;  // TCP client, handshake done
        std::string client;
    };
    Status GetStatus();

private:
    ElaphureLink() = default;

    void Run();
    void Connected(int fd, const std::string& client);
    void Disconnected(int& fd);
    // Sends and clears data; false if the client is gone or stopped reading
    bool SendAll(int fd, const std::string& client, std::vector<uint8_t>& data);

    int listen_fd_ = -1;
    std::mutex mutex_;  // Guards status_
    Status status_;
};

#endif // ELAPHURE_LINK_H
