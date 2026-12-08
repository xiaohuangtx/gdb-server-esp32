#ifndef RTT_SERVER_H
#define RTT_SERVER_H

#include "sent_log.h"
#include "text_ring.h"

#include <sdkconfig.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

/**
 * SEGGER RTT channel 0 on TCP (CONFIG_RTT_SERVER_PORT): what the target
 * writes to up buffer 0 goes to the client, what the client sends goes to
 * down buffer 0. Works while the target runs, and alongside GDB. Up buffer 0
 * is also kept in RAM for the admin page (GetLog).
 *
 * The target is only touched while a client is connected or the admin page
 * shows the RTT output (Watch): the RAM search range is scanned for the
 * control block, which is then polled every CONFIG_RTT_POLL_INTERVAL_MS. If
 * its ID disappears (target reset into other firmware) it is searched for
 * again. One client at a time; a new connection replaces the current one.
 *
 * Virtual terminals (SEGGER_RTT_SetTerminal / SEGGER_RTT_TerminalOut): in up
 * buffer 0 the target switches terminal with 0xFF followed by '0'..'9' /
 * 'A'..'F'. The client gets them as they are, like from a J-Link; GetLog()
 * holds the output without them, and the switches are kept separately
 * (GetTerminalSwitches) so that the page can show each terminal on its own.
 */
class RttServer {
public:
    static RttServer& GetInstance() {
        static RttServer instance;
        return instance;
    }
    RttServer(const RttServer&) = delete;
    RttServer& operator=(const RttServer&) = delete;

    void Start();
    // Takes effect with the next search
    void SetSearchRange(uint32_t start, uint32_t size);

    // The admin page shows the RTT output: poll the target for a while even
    // without a client. Call on every request of the page.
    void Watch();
    // Up buffer 0 output received so far (by a client or for the page),
    // without the terminal switches
    TextRing& GetLog() { return log_; }
    // What was written to down buffer 0 (from the page, or the client: its
    // pieces joined within kSentJoinMs), at positions in GetLog()
    SentLog& GetSent() { return sent_; }
    static constexpr uint32_t kSentJoinMs = 100;
    // Drop the output and what was sent kept so far (the page's clear button)
    void Clear();

    // Virtual terminal of the bytes in GetLog() from "position" on, up to the
    // next switch
    struct TerminalSwitch {
        uint64_t position;
        uint32_t terminal;  // 0..15
    };
    // The switch the byte at "since" belongs to (none: terminal 0, or the
    // switch is no longer kept), then those after it and before "until",
    // oldest first
    std::vector<TerminalSwitch> GetTerminalSwitches(uint64_t since, uint64_t until);

    // Where the output of a control block starts in GetLog() (found for the
    // first time, at another address, or again after a target reset), at
    // most kMaxNotes, oldest first. Not in GetLog() itself: that holds the
    // target's output only.
    struct Note {
        uint64_t position;
        std::string text;
    };
    static constexpr size_t kMaxNotes = 16;
    std::vector<Note> GetNotes();
    // Called whenever GetLog() has new output or GetSent() a new piece (in
    // the task that sent it). Set before Start().
    void SetOutputCallback(std::function<void()> callback) { output_callback_ = std::move(callback); }
    // From the admin page: written to down buffer 0 like what a client sends.
    // False with the reason when the control block is not found (yet), the
    // target has no down buffer, or it does not read what is already queued.
    // hex: the page sent it as hex (for GetSent()).
    bool Send(const uint8_t* data, size_t length, bool hex, std::string& error);

    struct Status {
        bool active = false;     // The target is being polled (client or page)
        bool connected = false;  // TCP client
        std::string client;
        bool found = false;
        uint32_t address = 0;  // Control block
        uint32_t up_size = 0;
        uint32_t down_size = 0;
        uint64_t up_bytes = 0;    // Target to client
        uint64_t down_bytes = 0;  // Client to target
        uint32_t search_start = 0;
        uint32_t search_size = 0;
    };
    Status GetStatus();

private:
    // Up / down buffer descriptor in the control block
    struct Channel {
        uint32_t descriptor = 0;  // Address of the descriptor
        uint32_t buffer = 0;
        uint32_t size = 0;
    };

    RttServer() = default;

    void Run();
    // Polls the target while there is a client (fd >= 0) or the page watches
    void Serve(int fd, std::string client);
    void Connected(int fd, const std::string& client);
    void Disconnected(int& fd);
    bool IsWatched() const;
    // Up buffer 0 output to log_, the terminal switches taken out
    void Log(const char* data, size_t length);
    void SwitchTerminal(uint32_t terminal);
    // Where the output of the control block at address_ starts
    void AddNote();

    // Scans part of the search range per call, so the probe is not held for
    // long; returns true once the control block is found
    bool Search();
    bool ReadControlBlock(uint32_t address);
    // Whether the control block still has its ID
    bool CheckControlBlock();
    // Moves new data of up buffer 0 to "data". False on a target access error.
    bool PollUp(std::string& data);
    // Writes what fits of down_pending_ to down buffer 0
    bool PollDown();
    void Lost();

    int listen_fd_ = -1;
    uint32_t access_generation_ = 0;  // AccessControl::GetGeneration() last checked
    std::atomic<int64_t> watch_until_us_ = 0;
    TextRing log_;
    SentLog sent_;
    std::function<void()> output_callback_;
    // Of the output in log_: only used by the server task
    uint32_t terminal_ = 0;
    bool escape_ = false;  // The last byte was 0xFF: a terminal switch follows

    // Only used by the server task
    uint32_t search_pos_ = 0;
    int64_t next_search_us_ = 0;  // A whole pass found nothing: pause until then
    bool found_ = false;
    uint32_t address_ = 0;
    uint32_t noted_address_ = 0;  // Of the last note (AddNote)
    Channel up_;
    Channel down_;
    std::vector<uint8_t> down_pending_;  // From the client, not written yet

    std::mutex mutex_;  // Guards the fields below
    uint32_t search_start_ = CONFIG_RTT_SEARCH_START;
    uint32_t search_size_ = CONFIG_RTT_SEARCH_SIZE;
    bool search_changed_ = false;
    Status status_;
    std::vector<uint8_t> page_pending_;  // From Send(), not moved to down_pending_ yet
    std::vector<Note> notes_;
    // Ring of the terminal switches, as many as log_ can need
    TerminalSwitch* switches_ = nullptr;
    size_t switches_size_ = 0;
    size_t switches_head_ = 0;  // Oldest
    size_t switches_count_ = 0;
};

#endif // RTT_SERVER_H
