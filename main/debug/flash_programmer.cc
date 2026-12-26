#include "flash_programmer.h"

#include <esp_log.h>

#include <algorithm>
#include <utility>

#define TAG "FlashProgrammer"

// Programmed in pieces of about this size (whole write units)
static constexpr size_t kBufferSize = 4096;

bool FlashProgrammer::Contains(uint32_t addr, uint32_t length) const {
    uint64_t start = flash_.GetStart();
    return addr >= start && (uint64_t)addr + length <= start + flash_.GetSize();
}

size_t FlashProgrammer::CountSectors(uint64_t start, uint64_t end) const {
    auto regions = flash_.GetRegions();
    size_t count = 0;
    uint64_t sector_start = 0, sector_end = 0;
    for (uint64_t a = start; a < end && FindSector(regions, a, &sector_start, &sector_end); a = sector_end) {
        count++;
    }
    return count;
}

void FlashProgrammer::ReportErase(size_t total, const EraseProgress& progress) {
    if (!progress) {
        flash_.SetEraseCallback(nullptr);
        return;
    }
    progress(0, total);
    flash_.SetEraseCallback([progress, total, done = (size_t)0]() mutable { progress(++done, total); });
}

bool FlashProgrammer::Erase(const std::vector<FlashSpan>& spans, const EraseProgress& progress) {
    auto regions = flash_.GetRegions();
    std::vector<std::pair<uint64_t, uint64_t>> sectors;
    for (const auto& span : spans) {
        if (span.length == 0) {
            continue;
        }
        uint64_t first_start = 0, first_end = 0, last_start = 0, last_end = 0;
        if (!FindSector(regions, span.addr, &first_start, &first_end) ||
            !FindSector(regions, span.addr + span.length - 1, &last_start, &last_end)) {
            ESP_LOGE(TAG, "0x%08lx, %lu bytes: not in the flash", (unsigned long)span.addr, (unsigned long)span.length);
            return false;
        }
        sectors.emplace_back(first_start, last_end);
    }
    std::sort(sectors.begin(), sectors.end());
    // Spans sharing a sector: erase it once
    std::vector<std::pair<uint64_t, uint64_t>> merged;
    for (const auto& sector : sectors) {
        if (!merged.empty() && sector.first <= merged.back().second) {
            merged.back().second = std::max(merged.back().second, sector.second);
        } else {
            merged.push_back(sector);
        }
    }
    if (progress) {
        size_t total = 0;
        for (const auto& [start, end] : merged) {
            total += CountSectors(start, end);
        }
        ReportErase(total, progress);
    }
    bool ok = true;
    for (const auto& [start, end] : merged) {
        ESP_LOGI(TAG, "Erasing 0x%08lx, %lu bytes", (unsigned long)start, (unsigned long)(end - start));
        if (!flash_.Erase(start, end - start)) {
            ESP_LOGE(TAG, "Erasing 0x%08lx failed", (unsigned long)start);
            ok = false;
            break;
        }
    }
    ReportErase(0, nullptr);
    return ok;
}

bool FlashProgrammer::EraseAll(const EraseProgress& progress) {
    ESP_LOGI(TAG, "Erasing the whole flash, 0x%08lx, %lu bytes", (unsigned long)flash_.GetStart(),
             (unsigned long)flash_.GetSize());
    if (progress) {
        ReportErase(CountSectors(flash_.GetStart(), (uint64_t)flash_.GetStart() + flash_.GetReadableSize()), progress);
    }
    bool ok = flash_.Erase(flash_.GetStart(), flash_.GetSize());
    ReportErase(0, nullptr);
    if (!ok) {
        ESP_LOGE(TAG, "Erasing the flash failed");
    }
    return ok;
}

bool FlashProgrammer::Flush(bool all) {
    uint32_t unit = flash_.GetWriteSize();
    if (all) {
        buffer_.resize((buffer_.size() + unit - 1) / unit * unit, flash_.GetErasedValue());
    }
    size_t length = buffer_.size() / unit * unit;
    if (length == 0) {
        return true;
    }
    if (!flash_.Program(buffer_addr_, buffer_.data(), length)) {
        ESP_LOGE(TAG, "Programming 0x%08lx failed", (unsigned long)buffer_addr_);
        return false;
    }
    buffer_.erase(buffer_.begin(), buffer_.begin() + length);
    buffered_data_ = all ? 0 : std::min(buffered_data_, buffer_.size());
    buffer_addr_ += length;
    return true;
}

bool FlashProgrammer::Write(uint32_t addr, const uint8_t* data, size_t length) {
    uint32_t unit = flash_.GetWriteSize();
    if (!buffer_.empty()) {
        uint64_t end = (uint64_t)buffer_addr_ + buffer_.size();
        uint64_t unit_end = (uint64_t)buffer_addr_ + (buffer_.size() + unit - 1) / unit * unit;
        if (addr > end && addr < unit_end) {
            buffer_.resize(addr - buffer_addr_, flash_.GetErasedValue());
        } else if (addr != end && !Flush(true)) {
            return false;
        }
    }
    if (buffer_.empty()) {
        // Write units count from the start of the flash
        uint32_t offset = (addr - flash_.GetStart()) % unit;
        buffer_addr_ = addr - offset;
        buffer_.assign(offset, flash_.GetErasedValue());
    }
    buffer_.insert(buffer_.end(), data, data + length);
    buffered_data_ += length;
    return buffer_.size() < kBufferSize || Flush(false);
}

bool FlashProgrammer::Finish() {
    bool ok = Flush(true);
    buffer_.clear();
    buffered_data_ = 0;
    return flash_.Finish() && ok;
}

void FlashProgrammer::Abort() {
    buffer_.clear();
    buffered_data_ = 0;
    flash_.Finish();
}
