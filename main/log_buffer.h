#ifndef LOG_BUFFER_H
#define LOG_BUFFER_H

#include "text_ring.h"

#include <cstdio>
#include <cstddef>
#include <cstdint>

/**
 * Keeps the latest console output in RAM (PSRAM when present) so it can be
 * read on the admin page of a device without a serial console.
 *
 * stdout / stderr are replaced by streams that write to the console as before
 * and copy every byte here, so ESP_LOGx and printf() show up exactly as on the
 * serial port. Not captured: output before Start() (ROM, bootloader, system
 * startup) and raw printf() from tasks created before Start() (esp_timer, ipc).
 * Thread-safe.
 */
class LogBuffer {
public:
    static LogBuffer& GetInstance() {
        static LogBuffer instance;
        return instance;
    }
    LogBuffer(const LogBuffer&) = delete;
    LogBuffer& operator=(const LogBuffer&) = delete;

    // Call once, first thing in app_main
    void Start();

    // The output kept since Start()
    TextRing& GetRing() { return ring_; }

private:
    LogBuffer() = default;

    static int Write(void* cookie, const char* data, int length);
    static int Vprintf(const char* format, va_list args);

    TextRing ring_;
    int console_fd_ = -1;
    FILE* stdout_ = nullptr;
};

#endif // LOG_BUFFER_H
