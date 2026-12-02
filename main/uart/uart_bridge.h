#ifndef UART_BRIDGE_H
#define UART_BRIDGE_H

#include "text_ring.h"

#include <sdkconfig.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

/**
 * A UART of the target on TCP (CONFIG_UART_BRIDGE_PORT), like a serial
 * adapter: what the target sends to CONFIG_UART_BRIDGE_RX_GPIO goes to the
 * client, what the client sends goes out on CONFIG_UART_BRIDGE_TX_GPIO.
 * With CONFIG_USB_SERIAL_ENABLE also on the USB serial port (UsbDap), both
 * at the same time.
 *
 * Starts with the line coding stored in NVS (namespace "uart", keys "baud",
 * "data_bits", "parity", "stop_bits"; CONFIG_UART_BRIDGE_BAUD 8N1 by
 * default). The admin page (stored) and the host's terminal settings on the
 * USB serial port (not stored) change it; whichever comes last applies.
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
    // Takes effect within a few ms. store: also after a restart (the admin
    // page); the host's terminal settings on the USB serial port are not
    // stored. data_bits 5-8; parity 'N', 'O', 'E' ('M', 'S' are not
    // supported: none); stop_bits in tenths (10, 15, 20). Values out of range
    // are replaced by the nearest supported ones.
    void SetLineCoding(uint32_t baud, int data_bits, char parity, int stop_bits, bool store);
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
        int data_bits = 8;
        char parity = 'N';
        int stop_bits = 10;     // Tenths
        std::string format;     // e.g. "8N1"
        bool usb_open = false;  // A terminal has the USB serial port open
        uint64_t rx_bytes = 0;  // From the target
        uint64_t tx_bytes = 0;  // To the target
    };
    Status GetStatus();

private:
    struct LineCoding {
        uint32_t baud = 0;
        int data_bits = 8;
        char parity = 'N';
        int stop_bits = 10;  // Tenths
        bool operator==(const LineCoding& other) const {
            return baud == other.baud && data_bits == other.data_bits && parity == other.parity &&
                   stop_bits == other.stop_bits;
        }
    };

    UartBridge() = default;

    // Supported values for the requested ones
    static LineCoding Normalize(uint32_t baud, int data_bits, char parity, int stop_bits);
    void SetStatus(const LineCoding& coding);  // Caller holds mutex_
    void Run();
    // Sets the UART to the pending line coding, if any
    void ApplyLineCoding();
    // Sends data from the target to the client, the USB serial port and the page
    void Forward(int& fd, const std::string& client, const uint8_t* data, size_t length);
    void Connected(int fd, const std::string& client);
    void Disconnected(int& fd);
    // Appends to log_, then signals the page
    void Log(const char* data, size_t length);

    int listen_fd_ = -1;
    TextRing log_;
    std::function<void()> output_callback_;
    bool log_line_start_ = true;  // The last byte in log_ ends a line
    std::mutex mutex_;  // Guards the fields below
    LineCoding coding_;   // Current
    // Set by SetLineCoding, applied by the bridge task
    LineCoding pending_coding_;
    bool coding_pending_ = false;
    Status status_;
};

#endif // UART_BRIDGE_H
