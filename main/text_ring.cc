#include "text_ring.h"

#include <esp_heap_caps.h>
#include <esp_random.h>

#include <algorithm>

bool TextRing::Init(size_t psram_size, size_t internal_size) {
    if (buffer_ != nullptr) {
        return true;
    }
    boot_id_ = esp_random();
    char* buffer = static_cast<char*>(heap_caps_malloc(psram_size, MALLOC_CAP_SPIRAM));
    size_t size = psram_size;
    if (buffer == nullptr) {
        buffer = static_cast<char*>(heap_caps_malloc(internal_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        size = internal_size;
    }
    if (buffer == nullptr) {
        return false;
    }
    taskENTER_CRITICAL(&lock_);
    size_ = size;
    buffer_ = buffer;
    taskEXIT_CRITICAL(&lock_);
    return true;
}

void TextRing::Append(const char* data, size_t length) {
    taskENTER_CRITICAL(&lock_);
    if (buffer_ != nullptr) {
        for (size_t i = 0; i < length; i++) {
            buffer_[total_++ % size_] = data[i];
        }
    }
    taskEXIT_CRITICAL(&lock_);
}

uint64_t TextRing::GetPosition() {
    taskENTER_CRITICAL(&lock_);
    uint64_t total = total_;
    taskEXIT_CRITICAL(&lock_);
    return total;
}

TextRing::ReadResult TextRing::Read(uint64_t since) {
    ReadResult result = {{}, since, false};
    taskENTER_CRITICAL(&lock_);
    bool ready = buffer_ != nullptr;
    uint64_t total = total_;
    taskEXIT_CRITICAL(&lock_);
    if (!ready) {
        return result;
    }
    uint64_t oldest = total > size_ ? total - size_ : 0;
    result.reset = since < oldest || since > total;
    uint64_t start = result.reset ? oldest : since;
    result.next = total;

    std::string raw;
    raw.reserve(total - start);
    // Copy out in chunks so the critical section stays short
    static constexpr size_t kChunk = 512;
    char chunk[kChunk];
    for (uint64_t pos = start; pos < total; pos += kChunk) {
        size_t n = std::min<uint64_t>(kChunk, total - pos);
        taskENTER_CRITICAL(&lock_);
        for (size_t i = 0; i < n; i++) {
            chunk[i] = buffer_[(pos + i) % size_];
        }
        taskEXIT_CRITICAL(&lock_);
        raw.append(chunk, n);
    }
    // Output written meanwhile may have overwritten the start of the copy
    taskENTER_CRITICAL(&lock_);
    uint64_t now_oldest = total_ > size_ ? total_ - size_ : 0;
    taskEXIT_CRITICAL(&lock_);
    if (now_oldest > start) {
        raw.erase(0, std::min<uint64_t>(now_oldest - start, raw.size()));
        start = now_oldest;
        result.reset = true;
    }
    if (result.reset && start > 0) {
        // The first line was partly overwritten
        size_t newline = raw.find('\n');
        raw.erase(0, newline == std::string::npos ? raw.size() : newline + 1);
    }

    // Strip "\033[0;32m" style color codes
    result.text.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); i++) {
        if (raw[i] == '\033') {
            while (i < raw.size() && raw[i] != 'm') {
                i++;
            }
            continue;
        }
        result.text += raw[i];
    }
    return result;
}
