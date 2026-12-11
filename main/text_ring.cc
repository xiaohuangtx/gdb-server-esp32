#include "text_ring.h"

#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>

#include <algorithm>
#include <cctype>
#include <cstring>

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

void TextRing::InitTimes(size_t psram_count, size_t internal_count) {
    if (times_ != nullptr) {
        return;
    }
    Time* times = static_cast<Time*>(heap_caps_malloc(psram_count * sizeof(Time), MALLOC_CAP_SPIRAM));
    size_t size = psram_count;
    if (times == nullptr) {
        times = static_cast<Time*>(heap_caps_malloc(internal_count * sizeof(Time), MALLOC_CAP_INTERNAL));
        size = internal_count;
    }
    std::lock_guard<std::mutex> lock(times_mutex_);
    times_ = times;
    times_size_ = times != nullptr ? size : 0;
}

void TextRing::Append(const char* data, size_t length, int64_t time_us) {
    if (length == 0) {
        return;
    }
    if (times_size_ > 0) {
        // Before the bytes: a Read that gets them also gets their time
        if (time_us < 0) {
            time_us = esp_timer_get_time();
        }
        std::lock_guard<std::mutex> lock(times_mutex_);
        Time* last = times_count_ > 0 ? &times_[(times_head_ + times_count_ - 1) % times_size_] : nullptr;
        // Within a ms of the one before (or earlier: an estimate) the bytes
        // go with that one; the page shows ms
        if (last == nullptr || time_us - last->time_us >= 1000) {
            if (times_count_ == times_size_) {
                times_head_ = (times_head_ + 1) % times_size_;
                times_count_--;
            }
            times_[(times_head_ + times_count_) % times_size_] = {GetPosition(), time_us};
            times_count_++;
        }
    }
    taskENTER_CRITICAL(&lock_);
    if (buffer_ != nullptr) {
        // At most two copies: this runs with interrupts off (UART at
        // Mbaud), a 64-bit division per byte would keep them off too long
        size_t skip = length > size_ ? length - size_ : 0;  // Overwritten anyway
        size_t n = length - skip;
        size_t pos = (total_ + skip) % size_;
        size_t first = std::min(n, size_ - pos);
        memcpy(buffer_ + pos, data + skip, first);
        memcpy(buffer_, data + skip + first, n - first);
        total_ += length;
    }
    taskEXIT_CRITICAL(&lock_);
}

std::vector<TextRing::Time> TextRing::GetTimes(uint64_t since, uint64_t until) {
    std::lock_guard<std::mutex> lock(times_mutex_);
    std::vector<Time> result;
    // Ascending positions: from the last at or before "since" on
    size_t lo = 0;
    size_t hi = times_count_;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (times_[(times_head_ + mid) % times_size_].position <= since) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    for (size_t i = lo > 0 ? lo - 1 : 0; i < times_count_; i++) {
        const Time& entry = times_[(times_head_ + i) % times_size_];
        if (entry.position >= until) {
            break;
        }
        result.push_back(entry);
    }
    return result;
}

void TextRing::Clear() {
    taskENTER_CRITICAL(&lock_);
    floor_ = total_;
    taskEXIT_CRITICAL(&lock_);
    uint32_t boot_id = esp_random();
    boot_id_ = boot_id != boot_id_ ? boot_id : boot_id + 1;
}

uint64_t TextRing::GetPosition() {
    taskENTER_CRITICAL(&lock_);
    uint64_t total = total_;
    taskEXIT_CRITICAL(&lock_);
    return total;
}

// "\033[0;32m" style color code at text[i] (ESC): its length; 0 if it is
// not one; -1 if text ends before the code does (the rest may follow)
static int ColorCodeLength(const std::string& text, size_t i) {
    static constexpr size_t kMaxLength = 16;
    size_t j = i + 1;
    if (j == text.size()) {
        return -1;
    }
    if (text[j] != '[') {
        return 0;
    }
    for (j++; j < text.size() && j - i < kMaxLength; j++) {
        if (text[j] == 'm') {
            return j + 1 - i;
        }
        if (!isdigit((unsigned char)text[j]) && text[j] != ';') {
            return 0;
        }
    }
    return j == text.size() && j - i < kMaxLength ? -1 : 0;
}

TextRing::ReadResult TextRing::Read(uint64_t since, bool raw_bytes) {
    ReadResult result = {{}, since, since, false};
    taskENTER_CRITICAL(&lock_);
    bool ready = buffer_ != nullptr;
    uint64_t total = total_;
    uint64_t floor = floor_;
    taskEXIT_CRITICAL(&lock_);
    if (!ready) {
        return result;
    }
    uint64_t oldest = std::max(total > size_ ? total - size_ : 0, floor);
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
        size_t offset = pos % size_;
        size_t first = std::min(n, size_ - offset);
        memcpy(chunk, buffer_ + offset, first);
        memcpy(chunk + first, buffer_, n - first);
        taskEXIT_CRITICAL(&lock_);
        raw.append(chunk, n);
    }
    // Output written meanwhile may have overwritten the start of the copy
    taskENTER_CRITICAL(&lock_);
    uint64_t now_oldest = std::max(total_ > size_ ? total_ - size_ : 0, floor_);
    floor = floor_;
    taskEXIT_CRITICAL(&lock_);
    if (now_oldest > start) {
        raw.erase(0, std::min<uint64_t>(now_oldest - start, raw.size()));
        start = now_oldest;
        result.reset = true;
    }
    if (raw_bytes) {
        result.start = start;
        result.text = std::move(raw);
        return result;
    }
    if (result.reset && start > floor) {
        // The first line was partly overwritten (not cut off by Clear)
        size_t newline = raw.find('\n');
        size_t cut = newline == std::string::npos ? raw.size() : newline + 1;
        raw.erase(0, cut);
        start += cut;
    }
    result.start = start;

    // Strip "\033[0;32m" style color codes. Only whole ones: a stray ESC
    // (noise, binary data) must not take the text after it along.
    result.text.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); i++) {
        if (raw[i] != '\033') {
            result.text += raw[i];
            continue;
        }
        int length = ColorCodeLength(raw, i);
        if (length < 0) {
            // Cut off at the end: the next read returns it whole
            result.next = start + i;
            break;
        }
        if (length > 0) {
            i += length - 1;
        }
        // Else the ESC alone is dropped
    }
    return result;
}
