#ifndef TEXT_RING_H
#define TEXT_RING_H

#include <freertos/FreeRTOS.h>

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

/**
 * Ring buffer of text output that a page reads piece by piece: every Read
 * returns what was written since the position the previous one returned.
 * Used for the console log (LogBuffer) and RTT output (RttServer).
 * Thread-safe; Append only takes a short critical section.
 */
class TextRing {
public:
    // In PSRAM when present, else the smaller size in internal RAM. Call once,
    // before any other method; false if there is no memory for it (the other
    // methods then do nothing).
    bool Init(size_t psram_size, size_t internal_size);
    // Also keep when the output came in (GetTimes), for as many pieces as
    // given (PSRAM when present). After Init, before the first Append.
    void InitTimes(size_t psram_count, size_t internal_count);

    // time_us: when the data came in (esp_timer time), -1: now. Only kept
    // with InitTimes.
    void Append(const char* data, size_t length, int64_t time_us = -1);

    struct ReadResult {
        std::string text;  // Oldest first, ANSI color codes removed
        uint64_t start;    // Position of the first byte of text (raw_bytes)
        uint64_t next;     // Pass as "since" to get only what comes after
        bool reset;        // From the oldest line kept rather than from "since"
    };
    // Output written since position "since" (bytes written since Init). When
    // that part is gone or "since" is from another boot, everything kept.
    // raw_bytes: exactly the bytes written, without removing color codes or a
    // partly overwritten first line (binary data).
    ReadResult Read(uint64_t since, bool raw_bytes = false);
    // Bytes written since Init: changes whenever there is new output
    uint64_t GetPosition();
    // Random per boot and Clear: positions from before mean nothing
    uint32_t GetBootId() const { return boot_id_; }
    // Drop what was written so far: Read returns only what comes after.
    // Positions go on from where they are; the boot id changes, so that a
    // page reading from an earlier position starts over (reset) too.
    void Clear();

    // When the output came in: the bytes from "position" on, up to the next
    // one, at esp_timer time time_us (per Append, at most one per ms)
    struct Time {
        uint64_t position;
        int64_t time_us;
    };
    // The one the byte at "since" belongs to (none: no longer kept), then
    // those after it and before "until", oldest first
    std::vector<Time> GetTimes(uint64_t since, uint64_t until);

private:
    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    char* buffer_ = nullptr;
    size_t size_ = 0;
    uint64_t total_ = 0;  // Bytes written since Init; the next one goes to total_ % size_
    uint64_t floor_ = 0;  // Nothing before this position is returned (Clear)
    std::atomic<uint32_t> boot_id_ = 0;
    // Ring of times_size_ entries: times_count_ of them from times_head_ on.
    // Only Append (one task) writes them.
    std::mutex times_mutex_;
    Time* times_ = nullptr;
    size_t times_size_ = 0;
    size_t times_head_ = 0;
    size_t times_count_ = 0;
};

#endif // TEXT_RING_H
