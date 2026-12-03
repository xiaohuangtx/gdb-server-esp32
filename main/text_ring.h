#ifndef TEXT_RING_H
#define TEXT_RING_H

#include <freertos/FreeRTOS.h>

#include <cstddef>
#include <cstdint>
#include <string>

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

    void Append(const char* data, size_t length);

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
    // Random per boot: positions from another boot mean nothing
    uint32_t GetBootId() const { return boot_id_; }

private:
    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    char* buffer_ = nullptr;
    size_t size_ = 0;
    uint64_t total_ = 0;  // Bytes written since Init; the next one goes to total_ % size_
    uint32_t boot_id_ = 0;
};

#endif // TEXT_RING_H
