#ifndef SENT_LOG_H
#define SENT_LOG_H

#include "text_ring.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

/**
 * What was sent to the target (UART bridge, RTT down buffer 0), kept for the
 * admin page next to the target's output so that a reload of the page still
 * shows the whole exchange: each piece with where the output was then (its
 * TextRing position), when, and who sent it. A TCP client or the USB serial
 * port may send a few bytes at a time (a terminal: each key); those pieces
 * are joined while they follow each other closely with no output in between.
 * Thread-safe.
 */
class SentLog {
public:
    enum Source : uint8_t {
        kPage = 0,  // The admin page
        kTcp = 1,   // The TCP client of the bridge
        kUsb = 2,   // The USB serial port
    };

    // Bytes and pieces kept, in PSRAM when present, else the smaller
    // numbers in internal RAM. Call once, before the other methods.
    void Init(size_t psram_bytes, size_t internal_bytes, size_t psram_count, size_t internal_count);

    // position: of the output now. hex: the page sent it as hex. Joined to
    // the piece before when that is from the same source (not the page),
    // with no output since and its last byte at most join_ms ago (0: no limit).
    void Add(uint64_t position, Source source, bool hex, const uint8_t* data, size_t length, uint32_t join_ms);
    // Drop all pieces kept so far (ids go on)
    void Clear();
    // Changes with every Add and Clear
    uint32_t GetGeneration() const { return generation_; }

    struct Entry {
        uint32_t id;      // Per boot, from 1; stays as more is joined
        uint64_t position;
        int64_t time_us;  // When its first byte was sent (esp_timer time)
        Source source;
        bool hex;
        bool cut;         // Its start is no longer kept
        std::string data;
    };
    // Those at output positions "since" to "until" (both included), oldest first
    std::vector<Entry> Get(uint64_t since, uint64_t until);

private:
    struct Piece {
        uint32_t id;
        uint64_t position;
        int64_t time_us;
        int64_t last_us;      // When the last byte joined it
        uint64_t data_start;  // In bytes_
        size_t length;
        Source source;
        bool hex;
    };

    std::mutex mutex_;
    TextRing bytes_;
    // Ring of size_ pieces: count_ of them from head_ on
    Piece* pieces_ = nullptr;
    size_t size_ = 0;
    size_t head_ = 0;
    size_t count_ = 0;
    uint32_t next_id_ = 1;
    std::atomic<uint32_t> generation_ = 0;
};

#endif // SENT_LOG_H
