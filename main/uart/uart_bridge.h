#ifndef UART_BRIDGE_H
#define UART_BRIDGE_H

#include "sent_log.h"
#include "text_ring.h"

#include <sdkconfig.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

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
 *
 * Nothing waits for the network: what the client has not taken yet is
 * queued (64 KB with PSRAM, else 8 KB); what does not fit is dropped for the
 * client only, so a slow client never holds up the UART, the USB serial port
 * or the page. A client that takes nothing for 5 s is dropped.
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
    // To the target (thread-safe), kept in GetSent(). Bytes queued: fewer if
    // the UART cannot keep up. hex: the page sent it as hex.
    size_t Send(const uint8_t* data, size_t length, SentLog::Source source, bool hex = false);

    // What the target sent, exactly the bytes
    TextRing& GetLog() { return log_; }
    // What was sent to it, at positions in GetLog(). Pieces from the TCP
    // client or the USB serial port are joined within GetBreakMs().
    SentLog& GetSent() { return sent_; }
    // Drop the output and what was sent kept so far (the page's clear button)
    void Clear();
    // Line coding changes, for the page to mark where output with the new
    // settings starts: position in GetLog(), e.g. "115200 8N1". The latest
    // kMaxNotes, oldest first.
    struct Note {
        uint64_t position;
        std::string text;
    };
    static constexpr size_t kMaxNotes = 16;
    std::vector<Note> GetNotes();
    // Pauses on the line of at least kMinGapMs before data from the target,
    // so that the page can start a new line there (output without line
    // ends, binary frames): position in GetLog() of the data after the pause,
    // and how long the line was idle. Those at "since" or later, oldest first.
    struct Gap {
        uint64_t position;
        uint32_t ms;
    };
    static constexpr uint32_t kMinGapMs = 10;
    std::vector<Gap> GetGaps(uint64_t since);
    // The page starts a new line after a pause this long (ms, 0: never),
    // kept in NVS. Only the page uses it; the device records every pause.
    static constexpr uint32_t kMaxBreakMs = 60000;
    static constexpr uint32_t kDefaultBreakMs = 100;
    uint32_t GetBreakMs();
    void SetBreakMs(uint32_t ms);
    // Called whenever GetLog() has new output or GetSent() a new piece (in
    // the task that sent it). Set before Start().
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
    // Sends data from the target to the client, the USB serial port and the
    // page. time_us: when its first byte came in (esp_timer time).
    void Forward(int& fd, const std::string& client, const uint8_t* data, size_t length, int64_t time_us);
    // Queues data for the client; drops what does not fit
    void Queue(const uint8_t* data, size_t length);
    // Sends what the client takes without waiting; drops the client if it
    // took nothing for 5 s
    void Flush(int& fd, const std::string& client);
    void Connected(int fd, const std::string& client);
    void Disconnected(int& fd);
    // Appends to log_ (time_us: see Forward), then signals the page
    void Log(const char* data, size_t length, int64_t time_us);
    // Notes the pause on the line before the data from the target that is
    // waiting now (length bytes, all of it), if there was one. Returns when
    // the first of these bytes came in (esp_timer time), estimated from the
    // character time.
    int64_t NoteGap(size_t length);

    int listen_fd_ = -1;
    TextRing log_;
    SentLog sent_;
    std::function<void()> output_callback_;
    // For the client, in the bridge task only: ring of queue_size_ bytes
    uint8_t* queue_ = nullptr;
    size_t queue_size_ = 0;
    size_t queue_head_ = 0;    // Oldest byte
    size_t queue_length_ = 0;
    int64_t stalled_since_ = 0;  // esp_timer time the client stopped taking data, 0: it takes it
    uint64_t dropped_ = 0;       // Bytes dropped for the client, not logged yet
    int64_t drop_logged_ = 0;
    int64_t last_rx_us_ = 0;     // When data from the target came last, 0: not yet
    int64_t char_ns_ = 0;        // Time of one character with the current line coding
    std::mutex mutex_;  // Guards the fields below
    LineCoding coding_;   // Current
    std::vector<Note> notes_;
    // Ring of gaps_size_ pauses: gaps_count_ of them from gaps_head_ on
    Gap* gaps_ = nullptr;
    size_t gaps_size_ = 0;
    size_t gaps_head_ = 0;
    size_t gaps_count_ = 0;
    uint32_t break_ms_ = kDefaultBreakMs;
    // Set by SetLineCoding, applied by the bridge task
    LineCoding pending_coding_;
    bool coding_pending_ = false;
    Status status_;
};

#endif // UART_BRIDGE_H
