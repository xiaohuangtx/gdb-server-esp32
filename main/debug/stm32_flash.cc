#include "stm32_flash.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <vector>

#define TAG "Stm32Flash"

static constexpr uint32_t kFlashKeyr = 0x40022004;
static constexpr uint32_t kFlashSr = 0x4002200C;
static constexpr uint32_t kFlashCr = 0x40022010;
static constexpr uint32_t kFlashAr = 0x40022014;
static constexpr uint32_t kKey1 = 0x45670123;
static constexpr uint32_t kKey2 = 0xCDEF89AB;

// SR
static constexpr uint32_t kSrBsy = 1 << 0;
static constexpr uint32_t kSrPgErr = 1 << 2;
static constexpr uint32_t kSrWrPrtErr = 1 << 4;
static constexpr uint32_t kSrEop = 1 << 5;
static constexpr uint32_t kSrClear = kSrEop | kSrWrPrtErr | kSrPgErr;
// CR
static constexpr uint32_t kCrPg = 1 << 0;
static constexpr uint32_t kCrPer = 1 << 1;
static constexpr uint32_t kCrStrt = 1 << 6;
static constexpr uint32_t kCrLock = 1 << 7;

// Programmed in one go, then read back
static constexpr size_t kChunkHalfwords = 512;
static constexpr int kPageEraseTimeoutMs = 200;
static constexpr int kProgramTimeoutMs = 50;
// Halfword programming takes up to 60 us. The STM32 stalls the bus meanwhile;
// some compatibles do not and drop the next write, so leave time for it.
static constexpr uint32_t kProgramPaceUs = 50;

struct Family {
    uint32_t dbgmcu_idcode;   // DBGMCU_IDCODE address
    uint32_t flash_size_reg;  // Flash size in KB (16 bits)
    uint16_t dev_id;
    const char* name;
    uint32_t page_size;
    uint32_t max_size;        // Bank 1 only on XL density
};

static const Family kFamilies[] = {
    // Cortex-M0
    {0x40015800, 0x1FFFF7CC, 0x444, "STM32F03x", 1024, 0},
    {0x40015800, 0x1FFFF7CC, 0x440, "STM32F05x/F030x8", 1024, 0},
    {0x40015800, 0x1FFFF7CC, 0x445, "STM32F04x/F070x6", 1024, 0},
    {0x40015800, 0x1FFFF7CC, 0x448, "STM32F07x", 2048, 0},
    {0x40015800, 0x1FFFF7CC, 0x442, "STM32F09x/F030xC", 2048, 0},
    // Cortex-M3
    {0xE0042000, 0x1FFFF7E0, 0x412, "STM32F1 low density", 1024, 0},
    {0xE0042000, 0x1FFFF7E0, 0x410, "STM32F1 medium density", 1024, 0},
    {0xE0042000, 0x1FFFF7E0, 0x414, "STM32F1 high density", 2048, 0},
    {0xE0042000, 0x1FFFF7E0, 0x418, "STM32F105/F107", 2048, 0},
    {0xE0042000, 0x1FFFF7E0, 0x420, "STM32F100 low/medium density", 1024, 0},
    {0xE0042000, 0x1FFFF7E0, 0x428, "STM32F100 high density", 2048, 0},
    {0xE0042000, 0x1FFFF7E0, 0x430, "STM32F1 XL density", 2048, 512 * 1024},
    // Cortex-M4
    {0xE0042000, 0x1FFFF7CC, 0x422, "STM32F30x/F31x", 2048, 0},
    {0xE0042000, 0x1FFFF7CC, 0x432, "STM32F37x", 2048, 0},
    {0xE0042000, 0x1FFFF7CC, 0x438, "STM32F303x6/8/F334", 2048, 0},
    {0xE0042000, 0x1FFFF7CC, 0x439, "STM32F301/F302x6/8", 2048, 0},
    {0xE0042000, 0x1FFFF7CC, 0x446, "STM32F303xD/E", 2048, 0},
};

// nullptr if the chip is not one of kFamilies. idcode: DBGMCU_IDCODE, 0 if
// not read.
static const Family* FindFamily(Dap& dap, uint32_t cpuid, uint32_t* idcode) {
    *idcode = 0;
    uint32_t partno = (cpuid >> 4) & 0xFFF;
    uint32_t idcode_addr;
    // Cortex-M0, or M0+ on some compatibles that report an STM32F0 DEV_ID
    if (partno == 0xC20 || partno == 0xC60) {
        idcode_addr = 0x40015800;
    } else if (partno == 0xC23 || partno == 0xC24) {
        idcode_addr = 0xE0042000;
    } else {
        return nullptr;
    }
    if (!dap.Read32(idcode_addr, idcode)) {
        *idcode = 0;
        return nullptr;
    }
    for (const auto& family : kFamilies) {
        if (family.dbgmcu_idcode == idcode_addr && family.dev_id == (*idcode & 0xFFF)) {
            return &family;
        }
    }
    return nullptr;
}

std::string Stm32Flash::Identify(Dap& dap, uint32_t cpuid) {
    uint32_t idcode = 0;
    const Family* family = FindFamily(dap, cpuid, &idcode);
    return family ? family->name : "";
}

std::unique_ptr<FlashDriver> Stm32Flash::Detect(Dap& dap, uint32_t cpuid) {
    uint32_t partno = (cpuid >> 4) & 0xFFF;
    uint32_t idcode = 0;
    const Family* found = FindFamily(dap, cpuid, &idcode);
    uint16_t dev_id = idcode & 0xFFF;
    if (found != nullptr) {
        const Family& family = *found;
        uint32_t size_word = 0;
        uint32_t size_kb = 0;
        // 16-bit register, read through the word that holds it
        if (dap.Read32(family.flash_size_reg & ~3u, &size_word)) {
            size_kb = (family.flash_size_reg & 2) ? size_word >> 16 : size_word & 0xFFFF;
        }
        if (size_kb == 0 || size_kb == 0xFFFF) {
            ESP_LOGW(TAG, "%s: flash size not readable, assuming 64 KB", family.name);
            size_kb = 64;
        }
        uint32_t size = size_kb * 1024;
        if (family.max_size != 0 && size > family.max_size) {
            ESP_LOGW(TAG, "%s: only the first %lu KB (bank 1) are supported", family.name,
                     (unsigned long)(family.max_size / 1024));
            size = family.max_size;
        }
        // The genuine STM32F0 is a Cortex-M0
        std::string name = family.name;
        if (partno == 0xC60) {
            name += " compatible (Cortex-M0+)";
        }
        ESP_LOGI(TAG, "%s (DEV_ID 0x%03x, rev 0x%04lx), %lu KB flash, %lu byte pages", name.c_str(), dev_id,
                 (unsigned long)(idcode >> 16), (unsigned long)(size / 1024), (unsigned long)family.page_size);
        return std::unique_ptr<FlashDriver>(new Stm32Flash(dap, name, size, family.page_size));
    }
    if (idcode != 0) {
        ESP_LOGI(TAG, "Unknown DBGMCU_IDCODE 0x%08lx: no flash driver", (unsigned long)idcode);
    }
    return nullptr;
}

bool Stm32Flash::Unlock() {
    uint32_t cr = 0;
    if (!dap_.Read32(kFlashCr, &cr)) {
        return false;
    }
    if (!(cr & kCrLock)) {
        return true;
    }
    if (!dap_.Write32(kFlashKeyr, kKey1) || !dap_.Write32(kFlashKeyr, kKey2) || !dap_.Read32(kFlashCr, &cr)) {
        return false;
    }
    if (cr & kCrLock) {
        ESP_LOGE(TAG, "Flash stays locked (wrong key sequence earlier? reset the target)");
        return false;
    }
    return true;
}

bool Stm32Flash::WaitReady(int timeout_ms) {
    int64_t start = esp_timer_get_time();
    uint32_t sr = 0;
    while (true) {
        if (!dap_.Read32(kFlashSr, &sr)) {
            return false;
        }
        if (!(sr & kSrBsy)) {
            break;
        }
        if (esp_timer_get_time() - start > timeout_ms * 1000LL) {
            ESP_LOGE(TAG, "Flash busy for more than %d ms", timeout_ms);
            return false;
        }
        // A page erase takes tens of ms: let the idle task (watchdog) run
        vTaskDelay(1);
    }
    if (sr & kSrClear) {
        dap_.Write32(kFlashSr, sr & kSrClear);
    }
    if (sr & kSrWrPrtErr) {
        ESP_LOGE(TAG, "Write protected (option bytes)");
        return false;
    }
    if (sr & kSrPgErr) {
        ESP_LOGE(TAG, "Programming error: location not erased");
        return false;
    }
    return true;
}

bool Stm32Flash::Erase(uint32_t addr, uint32_t length) {
    if (!Unlock() || !WaitReady(kPageEraseTimeoutMs)) {
        return false;
    }
    uint32_t end = addr + length;
    for (uint32_t page = addr & ~(page_size_ - 1); page < end; page += page_size_) {
        if (!dap_.Write32(kFlashCr, kCrPer) || !dap_.Write32(kFlashAr, page) ||
            !dap_.Write32(kFlashCr, kCrPer | kCrStrt) || !WaitReady(kPageEraseTimeoutMs)) {
            ESP_LOGE(TAG, "Erasing page 0x%08lx failed", (unsigned long)page);
            dap_.Write32(kFlashCr, 0);
            return false;
        }
    }
    return dap_.Write32(kFlashCr, 0);
}

// Programs the whole chunk with auto-incrementing writes, paced so that each
// halfword is done before the next one arrives (the STM32 would also stall
// the bus), without polling BSY in between. Halfwords that did not make it
// anyway are found by reading back and programmed one at a time.
bool Stm32Flash::ProgramChunk(uint32_t addr, const uint16_t* data, size_t count) {
    if (!dap_.Write32(kFlashCr, kCrPg) || !dap_.WriteBlock16(addr, data, count, kProgramPaceUs)) {
        dap_.Write32(kFlashCr, 0);
        return false;
    }
    // Errors here are expected if some writes were dropped; the read back tells
    uint32_t sr = 0;
    int64_t start = esp_timer_get_time();
    do {
        if (!dap_.Read32(kFlashSr, &sr)) {
            return false;
        }
    } while ((sr & kSrBsy) && esp_timer_get_time() - start < kProgramTimeoutMs * 1000LL);
    dap_.Write32(kFlashSr, sr & kSrClear);
    if (sr & kSrWrPrtErr) {
        dap_.Write32(kFlashCr, 0);
        ESP_LOGE(TAG, "Write protected (option bytes)");
        return false;
    }

    std::vector<uint16_t> actual(count);
    if (!dap_.ReadMemory(addr, reinterpret_cast<uint8_t*>(actual.data()), count * 2)) {
        dap_.Write32(kFlashCr, 0);
        return false;
    }
    int retried = 0;
    for (size_t i = 0; i < count; i++) {
        if (actual[i] == data[i]) {
            continue;
        }
        uint32_t halfword_addr = addr + i * 2;
        if (actual[i] != 0xFFFF) {
            ESP_LOGE(TAG, "0x%08lx: reads 0x%04x, not erased", (unsigned long)halfword_addr, actual[i]);
            dap_.Write32(kFlashCr, 0);
            return false;
        }
        uint32_t verify = 0;
        if (!dap_.Write16(halfword_addr, data[i]) || !WaitReady(kProgramTimeoutMs) ||
            !dap_.Read32(halfword_addr & ~3u, &verify) ||
            (uint16_t)(verify >> ((halfword_addr & 2) * 8)) != data[i]) {
            ESP_LOGE(TAG, "Programming 0x%08lx failed", (unsigned long)halfword_addr);
            dap_.Write32(kFlashCr, 0);
            return false;
        }
        retried++;
    }
    if (retried > 0) {
        ESP_LOGW(TAG, "0x%08lx: %d of %d halfwords programmed again", (unsigned long)addr, retried, (int)count);
    }
    return dap_.Write32(kFlashCr, 0);
}

bool Stm32Flash::Program(uint32_t addr, const uint8_t* data, size_t length) {
    if ((addr & 1) || (length & 1)) {
        return false;
    }
    if (!Unlock() || !WaitReady(kProgramTimeoutMs)) {
        return false;
    }
    uint16_t halfwords[kChunkHalfwords];
    while (length > 0) {
        size_t count = std::min(length / 2, kChunkHalfwords);
        memcpy(halfwords, data, count * 2);
        if (!ProgramChunk(addr, halfwords, count)) {
            return false;
        }
        vTaskDelay(1);  // Let the idle task (watchdog) run during long downloads
        addr += count * 2;
        data += count * 2;
        length -= count * 2;
    }
    return true;
}

bool Stm32Flash::Finish() {
    return dap_.Write32(kFlashCr, kCrLock);
}
