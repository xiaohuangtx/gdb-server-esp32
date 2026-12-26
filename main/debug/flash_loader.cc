#include "flash_loader.h"
#include "dap.h"

#include <esp_heap_caps.h>
#include <esp_log.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#define TAG "FlashLoader"

// Larger sectors are not collected but erased and programmed as they come
// (in PSRAM when present: 128 KB sectors of STM32F4 / F7 fit)
static constexpr uint32_t kMaxCollectedSector = 256 * 1024;
// A sector is programmed in pieces of this size when somebody watches the
// progress (some 100 ms each)
static constexpr uint32_t kProgressPiece = 16 * 1024;

FlashLoader::FlashLoader(FlashDriver& flash, Dap& dap, bool incremental)
    : flash_(flash), dap_(dap), incremental_(incremental), regions_(flash.GetRegions()), programmer_(flash) {
}

FlashLoader::~FlashLoader() {
    free(sector_data_);
}

bool FlashLoader::LocateSector(uint32_t addr, Sector* sector) const {
    uint64_t start = 0, end = 0;
    if (!FindSector(regions_, addr, &start, &end)) {
        return false;
    }
    sector->start = start;
    sector->size = end - start;
    return true;
}

bool FlashLoader::Erase(uint32_t addr, uint32_t length) {
    if (!incremental_) {
        ESP_LOGI(TAG, "Erasing 0x%08lx, %lu bytes", (unsigned long)addr, (unsigned long)length);
        if (!flash_.Erase(addr, length)) {
            ESP_LOGE(TAG, "Erase failed");
            return false;
        }
        return true;
    }
    uint64_t end = (uint64_t)addr + length;
    // Everything: not past what this chip has, as FlmFlash::Erase does. An
    // algorithm may cover bigger chips; their sectors here would only fault.
    uint64_t flash_end = (uint64_t)flash_.GetStart() + flash_.GetSize();
    if (addr <= flash_.GetStart() && end >= flash_end) {
        uint64_t readable_end = (uint64_t)flash_.GetStart() + flash_.GetReadableSize();
        if (readable_end < end) {
            ESP_LOGI(TAG, "Erasing up to 0x%08lx: the debug port cannot read the flash after it",
                     (unsigned long)readable_end);
            end = readable_end;
        }
    }
    for (uint64_t a = addr; a < end;) {
        Sector sector;
        if (!LocateSector(a, &sector)) {
            ESP_LOGE(TAG, "Erase 0x%08lx: not in the flash", (unsigned long)a);
            return false;
        }
        if (open_ && sector.start == sector_.start) {
            // Erased again after data was written to it: that data is gone
            memset(sector_data_, flash_.GetErasedValue(), sector_.size);
            sector_spans_.clear();
        } else if (pending_.emplace(sector.start, sector.size).second) {
            stats_.sectors++;
        }
        a = (uint64_t)sector.start + sector.size;
    }
    return true;
}

bool FlashLoader::Write(uint32_t addr, const uint8_t* data, size_t length) {
    stats_.received += length;
    while (length > 0) {
        if (open_ && addr >= sector_.start && addr - sector_.start < sector_.size) {
            size_t n = std::min<size_t>(length, sector_.start + sector_.size - addr);
            memcpy(sector_data_ + (addr - sector_.start), data, n);
            if (!sector_spans_.empty() && sector_spans_.back().addr + sector_spans_.back().length == addr) {
                sector_spans_.back().length += n;
            } else {
                sector_spans_.push_back({addr, (uint32_t)n});
            }
            addr += n;
            data += n;
            length -= n;
            continue;
        }
        if (open_ && !CloseSector()) {
            return false;
        }
        Sector sector;
        if (!LocateSector(addr, &sector)) {
            ESP_LOGE(TAG, "Write 0x%08lx: not in the flash", (unsigned long)addr);
            return false;
        }
        auto pending = pending_.find(sector.start);
        if (pending != pending_.end()) {
            pending_.erase(pending);
            if (OpenSector(sector)) {
                continue;
            }
            // No memory to collect it: as without incremental programming
            if (!EraseSector(sector)) {
                return false;
            }
        }
        // Erased already, or not to be erased: program as it comes
        size_t n = std::min<size_t>(length, sector.start + sector.size - addr);
        if (!programmer_.Write(addr, data, n)) {
            return false;
        }
        stats_.programmed += n;
        ReportProgress();
        addr += n;
        data += n;
        length -= n;
    }
    return true;
}

bool FlashLoader::OpenSector(const Sector& sector) {
    if (sector.size > kMaxCollectedSector) {
        return false;
    }
    if (sector.size > sector_capacity_) {
        free(sector_data_);
        sector_capacity_ = 0;
        // Large ones preferably in PSRAM, which has room to spare
        sector_data_ = static_cast<uint8_t*>(
            heap_caps_malloc_prefer(sector.size, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT));
        if (sector_data_ == nullptr) {
            ESP_LOGW(TAG, "No memory to compare %lu-byte sectors: erasing and programming them",
                     (unsigned long)sector.size);
            return false;
        }
        sector_capacity_ = sector.size;
    }
    open_ = true;
    sector_ = sector;
    memset(sector_data_, flash_.GetErasedValue(), sector.size);
    sector_spans_.clear();
    return true;
}

bool FlashLoader::CloseSector() {
    open_ = false;
    int same = Compare(sector_.start, sector_data_, sector_.size);
    if (same < 0) {
        return false;
    }
    if (same > 0) {
        stats_.unchanged++;
        for (const auto& span : sector_spans_) {
            stats_.skipped += span.length;
        }
        ReportProgress();
        return true;
    }
    if (!EraseSector(sector_)) {
        return false;
    }
    for (const auto& span : sector_spans_) {
        uint32_t piece = progress_callback_ ? kProgressPiece : span.length;
        for (uint32_t done = 0; done < span.length;) {
            uint32_t n = std::min(piece, span.length - done);
            if (!programmer_.Write(span.addr + done, sector_data_ + (span.addr + done - sector_.start), n)) {
                return false;
            }
            stats_.programmed += n;
            done += n;
            ReportProgress();
        }
    }
    return true;
}

size_t FlashLoader::GetHandled() const {
    size_t programmed = stats_.programmed - std::min(stats_.programmed, programmer_.GetBuffered());
    return stats_.skipped + programmed;
}

bool FlashLoader::EraseSector(const Sector& sector) {
    ESP_LOGI(TAG, "Erasing 0x%08lx, %lu bytes", (unsigned long)sector.start, (unsigned long)sector.size);
    if (!flash_.Erase(sector.start, sector.size)) {
        ESP_LOGE(TAG, "Erasing 0x%08lx failed", (unsigned long)sector.start);
        return false;
    }
    return true;
}

int FlashLoader::Compare(uint32_t addr, const uint8_t* data, uint32_t length) {
    uint8_t* chunk = compare_chunk_;
    uint8_t erased = flash_.GetErasedValue();
    for (uint32_t done = 0; done < length;) {
        uint32_t n = std::min(length - done, kCompareChunk);
        if (!dap_.ReadMemory(addr + done, chunk, n)) {
            // A fault: not readable (read protection, ECC error in erased
            // flash...), programming will tell. Else the link is gone.
            if (dap_.LastFailedWithFault()) {
                return 0;
            }
            ESP_LOGE(TAG, "Reading 0x%08lx failed", (unsigned long)(addr + done));
            return -1;
        }
        if (data != nullptr) {
            if (memcmp(chunk, data + done, n) != 0) {
                return 0;
            }
        } else if (std::any_of(chunk, chunk + n, [erased](uint8_t b) { return b != erased; })) {
            return 0;
        }
        done += n;
    }
    return 1;
}

bool FlashLoader::Finish() {
    bool ok = !open_ || CloseSector();
    // Erased by GDB but nothing written to them: they must end up erased
    for (auto it = pending_.begin(); ok && it != pending_.end(); ++it) {
        Sector sector = {it->first, it->second};
        int blank = Compare(sector.start, nullptr, sector.size);
        if (blank > 0) {
            stats_.unchanged++;
        } else {
            ok = blank == 0 && EraseSector(sector);
        }
    }
    pending_.clear();
    // Also after a failure: locks the flash again, restores the core
    return programmer_.Finish() && ok;
}

void FlashLoader::Abort() {
    open_ = false;
    pending_.clear();
    programmer_.Abort();
}
