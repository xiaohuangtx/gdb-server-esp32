#include "flm_flash.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>

#define TAG "FlmFlash"

static constexpr uint32_t kDfsr = 0xE000ED30;
static constexpr uint32_t kDfsrAll = 0x1F;
static constexpr uint32_t kDemcr = 0xE000EDFC;
static constexpr uint32_t kDemcrVcHardErr = 1 << 10;
static constexpr uint32_t kDemcrTrcEna = 1 << 24;

// Two BKPT #0: the return address of every call
static constexpr uint8_t kBkpt[8] = {0x00, 0xBE, 0x00, 0xBE, 0x00, 0xBE, 0x00, 0xBE};
// PRIMASK set (no interrupts of the application), CONTROL 0 (MSP, privileged)
static constexpr uint32_t kSpecialForAlgorithm = 1;
static constexpr uint32_t kXpsrThumb = 1 << 24;

static constexpr int kInitTimeoutMs = 3000;
static constexpr int kMinEraseTimeoutMs = 2000;
static constexpr int kMinProgramTimeoutMs = 500;
static constexpr int kMaxTimeoutMs = 120000;
static constexpr int kEraseChipTimeoutMs = 120000;
// Waiting for a call: busy polling (a page is programmed in a few ms; a
// tick is 10 ms), giving the idle task (watchdog) a tick this often
static constexpr int64_t kYieldIntervalUs = 100 * 1000;
// Sectors checked on each side of the end found by ProbeReadableSize
static constexpr uint32_t kProbeSamples = 4;

static int Timeout(uint32_t from_device, int minimum) {
    uint64_t ms = (uint64_t)from_device * 2;
    return (int)std::clamp<uint64_t>(ms, minimum, kMaxTimeoutMs);
}

FlmFlash::FlmFlash(Dap& dap, CortexM& core, std::vector<uint8_t> record)
    : dap_(dap), core_(core), record_(std::move(record)) {
    FlmRecordView view = FlmStore::View(record_.data());
    header_ = view.header;
    image_ = view.image;
    regions_ = FlmStore::GetRegions(header_, view.sectors);
    FlmStore::GetLayout(header_, &layout_);
    readable_size_ = header_.flash_size;
}

uint32_t FlmFlash::GetSectorCount() const {
    uint32_t count = 0;
    for (const auto& region : regions_) {
        count += region.size / region.sector_size;
    }
    return count;
}

uint32_t FlmFlash::GetSectorAddress(uint32_t index) const {
    for (const auto& region : regions_) {
        uint32_t count = region.size / region.sector_size;
        if (index < count) {
            return region.start + index * region.sector_size;
        }
        index -= count;
    }
    return header_.flash_start + header_.flash_size;
}

int FlmFlash::ProbeSector(uint32_t index) {
    uint32_t value = 0;
    if (dap_.Read32(GetSectorAddress(index), &value)) {
        return 1;
    }
    return dap_.LastFailedWithFault() ? 0 : -1;
}

void FlmFlash::ProbeReadableSize() {
    readable_size_ = header_.flash_size;
    uint32_t count = GetSectorCount();
    int64_t start_us = esp_timer_get_time();
    // The usual case: the chip has all of it (or the end cannot be found)
    if (count < 2 || ProbeSector(count - 1) != 0) {
        return;
    }
    int first = ProbeSector(0);
    if (first != 1) {
        if (first == 0) {
            ESP_LOGI(TAG, "The flash cannot be read at 0x%08lx (read protection?)",
                     (unsigned long)header_.flash_start);
        }
        return;
    }
    // Sector lo reads, hi does not
    uint32_t lo = 0;
    uint32_t hi = count - 1;
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        int state = ProbeSector(mid);
        if (state < 0) {
            return;
        }
        (state ? lo : hi) = mid;
    }
    for (uint32_t i = 1; i <= kProbeSamples; i++) {
        uint32_t below = (uint32_t)((uint64_t)lo * i / (kProbeSamples + 1));
        uint32_t above = hi + (uint32_t)((uint64_t)(count - 1 - hi) * i / (kProbeSamples + 1));
        if (ProbeSector(below) != 1 || ProbeSector(above) != 0) {
            ESP_LOGI(TAG, "Flash readable in parts only (protected or erased ECC pages?), taking all %lu KB",
                     (unsigned long)(header_.flash_size / 1024));
            return;
        }
    }
    readable_size_ = GetSectorAddress(hi) - header_.flash_start;
    ESP_LOGI(TAG, "Flash readable up to 0x%08lx: %lu of %lu KB of the algorithm (probed in %lld us)",
             (unsigned long)(header_.flash_start + readable_size_), (unsigned long)(readable_size_ / 1024),
             (unsigned long)(header_.flash_size / 1024), (long long)(esp_timer_get_time() - start_us));
}

std::string FlmFlash::GetName() const {
    return std::string(header_.name) + " (FLM)";
}

bool FlmFlash::Load() {
    bool halted = false;
    if (!core_.IsHalted(&halted) || (!halted && !core_.Halt())) {
        return false;
    }
    for (size_t i = 0; i < sizeof(kSavedRegisters); i++) {
        if (!core_.ReadRegister(kSavedRegisters[i], &saved_[i])) {
            return false;
        }
    }
    // A fault in the algorithm halts right away instead of running the
    // application's HardFault handler until the timeout
    if (!dap_.Read32(kDemcr, &saved_demcr_) || !dap_.Write32(kDemcr, saved_demcr_ | kDemcrVcHardErr | kDemcrTrcEna)) {
        return false;
    }

    std::vector<uint8_t> check(header_.image_size);
    bool ok = dap_.WriteMemory(layout_.bkpt, kBkpt, sizeof(kBkpt)) &&
              dap_.WriteMemory(layout_.code, image_, header_.image_size) &&
              dap_.ReadMemory(layout_.code, check.data(), check.size());
    if (!ok || memcmp(check.data(), image_, check.size()) != 0) {
        ESP_LOGE(TAG, "Loading the algorithm to RAM at 0x%08lx failed: check its RAM start and size",
                 (unsigned long)header_.ram_start);
        dap_.Write32(kDemcr, saved_demcr_);
        return false;
    }
    ESP_LOGI(TAG, "Algorithm \"%s\" loaded at 0x%08lx (%lu bytes), page buffer 0x%08lx, stack 0x%08lx", header_.name,
             (unsigned long)layout_.code, (unsigned long)header_.image_size, (unsigned long)layout_.buffer,
             (unsigned long)layout_.stack_top);
    loaded_ = true;
    function_ = kNone;
    return true;
}

bool FlmFlash::Call(const char* name, uint32_t entry, uint32_t r0, uint32_t r1, uint32_t r2, int timeout_ms,
                    uint32_t* result) {
    // CONTROL first: it selects which stack pointer SP is
    bool ok = core_.WriteRegister(kRegSpecial, kSpecialForAlgorithm) &&
              core_.WriteRegister(kRegMsp, layout_.stack_top) && core_.WriteRegister(kRegR0, r0) &&
              core_.WriteRegister(kRegR0 + 1, r1) && core_.WriteRegister(kRegR0 + 2, r2) &&
              core_.WriteRegister(kRegR0 + 9, layout_.code + header_.static_base) &&
              core_.WriteRegister(kRegLr, layout_.bkpt | 1) && core_.WriteRegister(kRegPc, layout_.code + entry) &&
              core_.WriteRegister(kRegXpsr, kXpsrThumb) && core_.Resume();
    if (!ok) {
        return false;
    }

    int64_t start = esp_timer_get_time();
    bool halted = false;
    while (true) {
        if (!core_.IsHalted(&halted)) {
            return false;
        }
        if (halted) {
            break;
        }
        int64_t elapsed = esp_timer_get_time() - start;
        if (elapsed > timeout_ms * 1000LL) {
            uint32_t pc = 0;
            core_.Halt();
            core_.ReadRegister(kRegPc, &pc);
            ESP_LOGE(TAG, "%s did not return within %d ms (PC 0x%08lx)", name, timeout_ms, (unsigned long)pc);
            return false;
        }
        YieldNow();
    }
    uint32_t pc = 0;
    if (!core_.ReadRegister(kRegPc, &pc) || !core_.ReadRegister(kRegR0, result)) {
        return false;
    }
    if (pc != layout_.bkpt) {
        ESP_LOGE(TAG, "%s stopped at 0x%08lx instead of returning (fault in the algorithm? RAM too small?)", name,
                 (unsigned long)pc);
        return false;
    }
    return true;
}

bool FlmFlash::UnInit() {
    Function function = function_;
    function_ = kNone;
    if (function == kNone || header_.entry_uninit == kFlmNoEntry) {
        return true;
    }
    uint32_t result = 0;
    if (!Call("UnInit", header_.entry_uninit, function, 0, 0, kInitTimeoutMs, &result)) {
        return false;
    }
    if (result != 0) {
        ESP_LOGW(TAG, "UnInit(%lu) returned %lu", (unsigned long)function, (unsigned long)result);
    }
    return true;
}

bool FlmFlash::Begin(Function function) {
    if (!loaded_ && !Load()) {
        return false;
    }
    if (function_ == function) {
        return true;
    }
    if (!UnInit()) {
        return false;
    }
    uint32_t result = 0;
    if (!Call("Init", header_.entry_init, header_.flash_start, 0, function, kInitTimeoutMs, &result)) {
        return false;
    }
    if (result != 0) {
        ESP_LOGE(TAG, "Init(0x%08lx, 0, %lu) returned %lu", (unsigned long)header_.flash_start,
                 (unsigned long)function, (unsigned long)result);
        return false;
    }
    function_ = function;
    return true;
}

bool FlmFlash::Erase(uint32_t addr, uint32_t length) {
    if (!Begin(kErase)) {
        return false;
    }
    uint64_t end = (uint64_t)addr + length;
    uint32_t result = 0;
    bool whole = addr <= header_.flash_start && end >= (uint64_t)header_.flash_start + header_.flash_size;
    if (header_.entry_erase_chip != kFlmNoEntry && whole) {
        ESP_LOGI(TAG, "Erasing the whole chip");
        if (!Call("EraseChip", header_.entry_erase_chip, 0, 0, 0, kEraseChipTimeoutMs, &result)) {
            return false;
        }
        if (result != 0) {
            ESP_LOGE(TAG, "EraseChip returned %lu", (unsigned long)result);
            return false;
        }
        return true;
    }
    int timeout = Timeout(header_.erase_timeout_ms, kMinEraseTimeoutMs);
    // Everything, sector by sector: not past what this chip has (see
    // ProbeReadableSize), the algorithm would fail or time out there
    uint64_t limit = whole ? (uint64_t)header_.flash_start + readable_size_ : end;
    if (limit < end) {
        ESP_LOGI(TAG, "Erasing up to 0x%08lx: the debug port cannot read the flash after it",
                 (unsigned long)limit);
    }
    for (const auto& region : regions_) {
        uint64_t region_end = (uint64_t)region.start + region.size;
        for (uint64_t sector = region.start; sector < region_end; sector += region.sector_size) {
            if (sector + region.sector_size <= addr || sector >= end || sector >= limit) {
                continue;
            }
            if (!Call("EraseSector", header_.entry_erase_sector, sector, 0, 0, timeout, &result)) {
                return false;
            }
            if (result != 0) {
                ESP_LOGE(TAG, "Erasing sector 0x%08lx failed (%lu): write protected?", (unsigned long)sector,
                         (unsigned long)result);
                return false;
            }
            OnSectorErased();
        }
    }
    return true;
}

bool FlmFlash::Program(uint32_t addr, const uint8_t* data, size_t length) {
    if (!Begin(kProgram)) {
        return false;
    }
    int timeout = Timeout(header_.program_timeout_ms, kMinProgramTimeoutMs);
    std::vector<uint8_t> actual(header_.page_size);
    size_t done = 0;
    while (done < length) {
        uint32_t page_addr = addr + done;
        size_t count = std::min<size_t>(length - done,
                                        header_.page_size - (page_addr - header_.flash_start) % header_.page_size);
        uint32_t result = 0;
        if (!dap_.WriteMemory(layout_.buffer, data + done, count) ||
            !Call("ProgramPage", header_.entry_program_page, page_addr, count, layout_.buffer, timeout, &result)) {
            return false;
        }
        if (result != 0) {
            ESP_LOGE(TAG, "Programming 0x%08lx failed (%lu)", (unsigned long)page_addr, (unsigned long)result);
            return false;
        }
        if (!dap_.ReadMemory(page_addr, actual.data(), count)) {
            ESP_LOGE(TAG, "Reading back 0x%08lx failed", (unsigned long)page_addr);
            return false;
        }
        for (size_t i = 0; i < count; i++) {
            if (actual[i] != data[done + i]) {
                ESP_LOGE(TAG, "0x%08lx: reads 0x%02x after programming 0x%02x", (unsigned long)(page_addr + i),
                         actual[i], data[done + i]);
                return false;
            }
        }
        done += count;
    }
    YieldNow();  // Long downloads: let the idle task (watchdog) run
    return true;
}

void FlmFlash::YieldNow() {
    if (esp_timer_get_time() - last_yield_us_ >= kYieldIntervalUs) {
        vTaskDelay(1);
        last_yield_us_ = esp_timer_get_time();
    }
}

bool FlmFlash::Restore() {
    // CONTROL first, as in Call
    bool ok = true;
    for (size_t i = 0; i < sizeof(kSavedRegisters); i++) {
        if (kSavedRegisters[i] == kRegSpecial) {
            ok = core_.WriteRegister(kRegSpecial, saved_[i]);
        }
    }
    for (size_t i = 0; i < sizeof(kSavedRegisters) && ok; i++) {
        if (kSavedRegisters[i] != kRegSpecial) {
            ok = core_.WriteRegister(kSavedRegisters[i], saved_[i]);
        }
    }
    return ok && dap_.Write32(kDemcr, saved_demcr_) && dap_.Write32(kDfsr, kDfsrAll);
}

bool FlmFlash::Finish() {
    if (!loaded_) {
        return true;
    }
    bool ok = UnInit();
    ok = Restore() && ok;
    loaded_ = false;
    return ok;
}
