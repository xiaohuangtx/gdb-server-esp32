#include "sent_log.h"

#include <esp_heap_caps.h>
#include <esp_timer.h>

#include <algorithm>

void SentLog::Init(size_t psram_bytes, size_t internal_bytes, size_t psram_count, size_t internal_count) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pieces_ != nullptr) {
        return;
    }
    if (!bytes_.Init(psram_bytes, internal_bytes)) {
        return;
    }
    pieces_ = static_cast<Piece*>(heap_caps_malloc(psram_count * sizeof(Piece), MALLOC_CAP_SPIRAM));
    size_ = psram_count;
    if (pieces_ == nullptr) {
        pieces_ = static_cast<Piece*>(heap_caps_malloc(internal_count * sizeof(Piece), MALLOC_CAP_INTERNAL));
        size_ = pieces_ != nullptr ? internal_count : 0;
    }
}

void SentLog::Add(uint64_t position, Source source, bool hex, const uint8_t* data, size_t length, uint32_t join_ms) {
    if (length == 0) {
        return;
    }
    int64_t now = esp_timer_get_time();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (size_ == 0) {
            return;
        }
        uint64_t end = bytes_.GetPosition();
        bytes_.Append(reinterpret_cast<const char*>(data), length);
        Piece* last = count_ > 0 ? &pieces_[(head_ + count_ - 1) % size_] : nullptr;
        if (last != nullptr && source != kPage && last->source == source && last->position == position &&
            last->data_start + last->length == end && (join_ms == 0 || now - last->last_us <= join_ms * 1000LL)) {
            last->length += length;
            last->last_us = now;
        } else {
            if (count_ == size_) {
                head_ = (head_ + 1) % size_;
                count_--;
            }
            pieces_[(head_ + count_) % size_] = {next_id_++, position, now, now, end, length, source, hex};
            count_++;
        }
    }
    generation_++;
}

void SentLog::Clear() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        head_ = 0;
        count_ = 0;
    }
    generation_++;
}

std::vector<SentLog::Entry> SentLog::Get(uint64_t since, uint64_t until) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Entry> result;
    size_t first = 0;
    while (first < count_ && pieces_[(head_ + first) % size_].position < since) {
        first++;
    }
    if (first == count_ || pieces_[(head_ + first) % size_].position > until) {
        return result;
    }
    // The bytes of all of them in one go: they follow each other
    auto read = bytes_.Read(pieces_[(head_ + first) % size_].data_start, true);
    for (size_t i = first; i < count_; i++) {
        const Piece& piece = pieces_[(head_ + i) % size_];
        if (piece.position > until) {
            break;
        }
        uint64_t end = piece.data_start + piece.length;
        if (end <= read.start) {
            continue;  // Overwritten by what was sent after it
        }
        uint64_t from = std::max(piece.data_start, read.start);
        size_t offset = from - read.start;
        result.push_back({piece.id, piece.position, piece.time_us, piece.source, piece.hex, from > piece.data_start,
                          read.text.substr(offset, std::min<size_t>(end - from, read.text.size() - offset))});
    }
    return result;
}
