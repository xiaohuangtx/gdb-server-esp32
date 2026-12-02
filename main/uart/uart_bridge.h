#ifndef UART_BRIDGE_H
#define UART_BRIDGE_H

#include "text_ring.h"

#include <sdkconfig.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

/**
 * A UART of the target on TCP (CONFIG_UART_BRIDGE_PORT), like a serial
 * adapter: what the target sends to CONFIG_UART_BRIDGE_RX_GPIO goes to the
 * client, what the client sends goes out on CONFIG_UART_BRIDGE_TX_GPIO.
 * 8N1; the baud rate is stored in NVS (namespace "uart", key "baud",
 * CONFIG_UART_BRIDGE_BAUD by default).
 *
 * What the target sends is always kept in RAM for the admin page (GetLog),
 * client or not: unlike RTT, reading it does not touch the target. One
 * client at a time; a new connection replaces the current one.
 */
class UartBridge {
public:
    static UartBridge& GetInstance() {
        static UartBridge instance;
        return instance;
    }
    UartBridge(const UartBridge&) = delete;
    UartBridge& operator=(const UartBridge&) = delete;

    static constexpr uint32_t kMinBaudRate = 300;
    static constexpr uint32_t kMaxBaudRate = 5000000;

    void Start();
    // Takes effect within a few ms, and is stored in NVS
    void SetBaudRate(uint32_t baud);
    // To the target (thread-safe). Bytes queued: fewer if the UART cannot
    // keep up.
    size_t Send(const uint8_t* data, size_t length);

    // What the target sent
    TextRing& GetLog() { return log_; }
    // Called in the bridge task whenever GetLog() has new output. Set before Start().
    void SetOutputCallback(std::function<void()> callback) { output_callback_ = std::move(callback); }

    struct Status {
        bool running = false;  // UART and TCP port set up
        bool connected = false;
        std::string client;
        uint32_t baud = 0;
        uint64_t rx_bytes = 0;  // Target to client / page
        uint64_t tx_bytes = 0;  // To the target
    };
    Status GetStatus();

private:
    UartBridge() = default;

    void Run();
    void ApplyBaudRate();
    void Connected(int fd, const std::string& client);
    void Disconnected(int& fd);
    // Appends to log_, then signals the page
    void Log(const char* data, size_t length);

    int listen_fd_ = -1;
    TextRing log_;
    std::function<void()> output_callback_;
    bool log_line_start_ = true;  // The last byte in log_ ends a line
    // Set by SetBaudRate, applied by the bridge task; 0 if none
    std::atomic<uint32_t> pending_baud_ = 0;

    std::mutex mutex_;  // Guards status_
    Status status_;
};

#endif // UART_BRIDGE_H
