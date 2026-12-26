#include "stm32_flash.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <vector>

#define TAG "Stm32Flash"

enum class Kind : uint8_t { kF1, kF4, kL4 };

// How the banks of the chip are set up (the option register tells)
enum Banks : uint8_t {
    kSingle,
    kF4Db1m,   // F42x/43x/469/479: two above 1 MB, or with OPTCR.DB1M
    kF7Dual,   // F76x/77x: two unless OPTCR.nDBANK (not supported)
    kL4Dual,   // L47x/48x/49x/4Ax: two at full size, or with OPTR.DUAL_BANK
    kL4rDual,  // L4R/S/P/Q: two with OPTR.DBANK (full size) / DB1M, 4 KB pages then
    kG0Dual,   // G0B/G0C: two with OPTR.DUAL_BANK, BKER is bit 13
    kG4Dual,   // G47x/48x: two with OPTR.DBANK, 2 KB pages then
};

struct Stm32Flash::Family {
    uint32_t dbgmcu_idcode;   // DBGMCU_IDCODE address
    uint32_t flash_size_reg;  // Flash size in KB (16 bits)
    uint16_t dev_id;
    const char* name;
    Kind kind;
    uint32_t sector_kb;  // F1, L4: page (L4: in single bank mode); F4: the largest sector
    uint32_t max_kb;     // F1: bank 1 only above it (0: no limit); F4, L4: the largest of the family
    Banks banks;
};

static constexpr uint32_t kM0Idcode = 0x40015800;
static constexpr uint32_t kM3Idcode = 0xE0042000;

static const Stm32Flash::Family kFamilies[] = {
    // F1 kind, Cortex-M0
    {kM0Idcode, 0x1FFFF7CC, 0x444, "STM32F03x", Kind::kF1, 1, 0, kSingle},
    {kM0Idcode, 0x1FFFF7CC, 0x440, "STM32F05x/F030x8", Kind::kF1, 1, 0, kSingle},
    {kM0Idcode, 0x1FFFF7CC, 0x445, "STM32F04x/F070x6", Kind::kF1, 1, 0, kSingle},
    {kM0Idcode, 0x1FFFF7CC, 0x448, "STM32F07x", Kind::kF1, 2, 0, kSingle},
    {kM0Idcode, 0x1FFFF7CC, 0x442, "STM32F09x/F030xC", Kind::kF1, 2, 0, kSingle},
    // F1 kind, Cortex-M3
    {kM3Idcode, 0x1FFFF7E0, 0x412, "STM32F1 low density", Kind::kF1, 1, 0, kSingle},
    {kM3Idcode, 0x1FFFF7E0, 0x410, "STM32F1 medium density", Kind::kF1, 1, 0, kSingle},
    {kM3Idcode, 0x1FFFF7E0, 0x414, "STM32F1 high density", Kind::kF1, 2, 0, kSingle},
    {kM3Idcode, 0x1FFFF7E0, 0x418, "STM32F105/F107", Kind::kF1, 2, 0, kSingle},
    {kM3Idcode, 0x1FFFF7E0, 0x420, "STM32F100 low/medium density", Kind::kF1, 1, 0, kSingle},
    {kM3Idcode, 0x1FFFF7E0, 0x428, "STM32F100 high density", Kind::kF1, 2, 0, kSingle},
    {kM3Idcode, 0x1FFFF7E0, 0x430, "STM32F1 XL density", Kind::kF1, 2, 512, kSingle},
    // F1 kind, Cortex-M4
    {kM3Idcode, 0x1FFFF7CC, 0x422, "STM32F30x/F31x", Kind::kF1, 2, 0, kSingle},
    {kM3Idcode, 0x1FFFF7CC, 0x432, "STM32F37x", Kind::kF1, 2, 0, kSingle},
    {kM3Idcode, 0x1FFFF7CC, 0x438, "STM32F303x6/8/F334", Kind::kF1, 2, 0, kSingle},
    {kM3Idcode, 0x1FFFF7CC, 0x439, "STM32F301/F302x6/8", Kind::kF1, 2, 0, kSingle},
    {kM3Idcode, 0x1FFFF7CC, 0x446, "STM32F303xD/E", Kind::kF1, 2, 0, kSingle},
    // F4 kind
    {kM3Idcode, 0x1FFF7A22, 0x411, "STM32F2", Kind::kF4, 128, 1024, kSingle},
    {kM3Idcode, 0x1FFF7A22, 0x413, "STM32F40x/F41x", Kind::kF4, 128, 1024, kSingle},
    {kM3Idcode, 0x1FFF7A22, 0x419, "STM32F42x/F43x", Kind::kF4, 128, 2048, kF4Db1m},
    {kM3Idcode, 0x1FFF7A22, 0x434, "STM32F469/F479", Kind::kF4, 128, 2048, kF4Db1m},
    {kM3Idcode, 0x1FFF7A22, 0x423, "STM32F401xB/C", Kind::kF4, 128, 256, kSingle},
    {kM3Idcode, 0x1FFF7A22, 0x433, "STM32F401xD/E", Kind::kF4, 128, 512, kSingle},
    {kM3Idcode, 0x1FFF7A22, 0x431, "STM32F411", Kind::kF4, 128, 512, kSingle},
    {kM3Idcode, 0x1FFF7A22, 0x421, "STM32F446", Kind::kF4, 128, 512, kSingle},
    {kM3Idcode, 0x1FFF7A22, 0x441, "STM32F412", Kind::kF4, 128, 1024, kSingle},
    {kM3Idcode, 0x1FFF7A22, 0x458, "STM32F410", Kind::kF4, 128, 128, kSingle},
    {kM3Idcode, 0x1FFF7A22, 0x463, "STM32F413/F423", Kind::kF4, 128, 1536, kSingle},
    {kM3Idcode, 0x1FF0F442, 0x449, "STM32F74x/F75x", Kind::kF4, 256, 1024, kSingle},
    {kM3Idcode, 0x1FF0F442, 0x451, "STM32F76x/F77x", Kind::kF4, 256, 2048, kF7Dual},
    {kM3Idcode, 0x1FF07A22, 0x452, "STM32F72x/F73x", Kind::kF4, 128, 512, kSingle},
    // L4 kind, Cortex-M4
    {kM3Idcode, 0x1FFF75E0, 0x415, "STM32L47x/L48x", Kind::kL4, 2, 1024, kL4Dual},
    {kM3Idcode, 0x1FFF75E0, 0x461, "STM32L49x/L4Ax", Kind::kL4, 2, 1024, kL4Dual},
    {kM3Idcode, 0x1FFF75E0, 0x435, "STM32L43x/L44x", Kind::kL4, 2, 256, kSingle},
    {kM3Idcode, 0x1FFF75E0, 0x462, "STM32L45x/L46x", Kind::kL4, 2, 512, kSingle},
    {kM3Idcode, 0x1FFF75E0, 0x464, "STM32L41x/L42x", Kind::kL4, 2, 128, kSingle},
    {kM3Idcode, 0x1FFF75E0, 0x470, "STM32L4R/L4S", Kind::kL4, 8, 2048, kL4rDual},
    {kM3Idcode, 0x1FFF75E0, 0x471, "STM32L4P/L4Q", Kind::kL4, 8, 1024, kL4rDual},
    {kM3Idcode, 0x1FFF75E0, 0x468, "STM32G43x/G44x", Kind::kL4, 2, 128, kSingle},
    {kM3Idcode, 0x1FFF75E0, 0x479, "STM32G49x/G4Ax", Kind::kL4, 2, 512, kSingle},
    {kM3Idcode, 0x1FFF75E0, 0x469, "STM32G47x/G48x", Kind::kL4, 4, 512, kG4Dual},
    // L4 kind, Cortex-M0+
    {kM0Idcode, 0x1FFF75E0, 0x466, "STM32G03x/G04x", Kind::kL4, 2, 64, kSingle},
    {kM0Idcode, 0x1FFF75E0, 0x456, "STM32G05x/G06x", Kind::kL4, 2, 64, kSingle},
    {kM0Idcode, 0x1FFF75E0, 0x460, "STM32G07x/G08x", Kind::kL4, 2, 128, kSingle},
    {kM0Idcode, 0x1FFF75E0, 0x467, "STM32G0Bx/G0Cx", Kind::kL4, 2, 512, kG0Dual},
    {kM0Idcode, 0x1FFF75A0, 0x443, "STM32C01x", Kind::kL4, 2, 32, kSingle},
    {kM0Idcode, 0x1FFF75A0, 0x453, "STM32C03x", Kind::kL4, 2, 32, kSingle},
    {kM0Idcode, 0x1FFF75A0, 0x44C, "STM32C05x", Kind::kL4, 2, 64, kSingle},
    {kM0Idcode, 0x1FFF75A0, 0x493, "STM32C071", Kind::kL4, 2, 128, kSingle},
    {kM0Idcode, 0x1FFF75A0, 0x44D, "STM32C09x", Kind::kL4, 2, 256, kSingle},
};

// Every supported chip has at least this much RAM there (4 KB)
static constexpr uint32_t kRamStart = 0x20000000;

static constexpr uint32_t kKey1 = 0x45670123;
static constexpr uint32_t kKey2 = 0xCDEF89AB;
static constexpr uint32_t kSrWrpErr = 1 << 4;  // Write protection error, on every kind

// Registers and bits of each kind
struct Controller {
    uint32_t base;
    uint32_t keyr;
    uint32_t sr;
    uint32_t cr;
    uint32_t options;     // FLASH_OPTCR (F4) / FLASH_OPTR (L4)
    uint32_t lock;
    uint32_t busy;
    uint32_t errors;
    uint32_t clear;       // SR flags cleared by writing 1
    uint32_t program;     // CR for programming
    uint32_t erase;       // CR for erasing (with the unit selected)
    uint32_t start;       // CR: starts the erase
    uint32_t unit;        // Bytes programmed at once
    int erase_timeout_ms;
};

static constexpr Controller kF1Controller = {
    0x40022000, 0x04, 0x0C, 0x10, 0,
    1 << 7,                       // LOCK
    1 << 0,                       // BSY
    (1 << 2) | kSrWrpErr,         // PGERR, WRPRTERR
    (1 << 5) | (1 << 4) | (1 << 2),  // EOP, WRPRTERR, PGERR
    1 << 0,                       // PG
    1 << 1,                       // PER (the page goes to FLASH_AR)
    1 << 6,                       // STRT
    2, 200,
};
static constexpr Controller kF4Controller = {
    0x40023C00, 0x04, 0x0C, 0x10, 0x14,
    1u << 31,                     // LOCK
    1 << 16,                      // BSY
    0xF2,                         // PGSERR, PGPERR, PGAERR, WRPERR, OPERR
    0x1F3,                        // and EOP, RDERR
    (1 << 0) | (2 << 8),          // PG, PSIZE x32
    (1 << 1) | (2 << 8),          // SER, PSIZE x32 (SNB added)
    1 << 16,                      // STRT
    4, 8000,                      // A 256 KB sector takes seconds
};
static constexpr Controller kL4Controller = {
    0x40022000, 0x08, 0x10, 0x14, 0x20,
    1u << 31,                     // LOCK
    1 << 16,                      // BSY (G0 / C0: also BSY2, CFGBSY, see BusyMask)
    0x3FA,                        // FASTERR, MISERR, PGSERR, SIZERR, PGAERR, WRPERR, PROGERR, OPERR
    0xC3FB,                       // and EOP, RDERR, OPTVERR
    1 << 0,                       // PG
    1 << 1,                       // PER (PNB and BKER added)
    1 << 16,                      // STRT
    8, 200,
};

static const Controller& ControllerOf(Kind kind) {
    switch (kind) {
    case Kind::kF4:
        return kF4Controller;
    case Kind::kL4:
        return kL4Controller;
    default:
        return kF1Controller;
    }
}

// G0 / C0 (Cortex-M0+): BSY2 (second bank) and CFGBSY besides BSY1. Bit 17
// is PEMPTY on the L4, not a busy bit.
static uint32_t BusyMask(const Stm32Flash::Family& family) {
    uint32_t busy = ControllerOf(family.kind).busy;
    if (family.kind == Kind::kL4 && family.dbgmcu_idcode == kM0Idcode) {
        busy |= (1 << 17) | (1 << 18);
    }
    return busy;
}

// nullptr if the chip is not one of kFamilies. idcode: DBGMCU_IDCODE, 0 if
// not read.
static const Stm32Flash::Family* FindFamily(Dap& dap, uint32_t cpuid, uint32_t* idcode) {
    *idcode = 0;
    uint32_t partno = (cpuid >> 4) & 0xFFF;
    uint32_t idcode_addr;
    // Cortex-M0, M0+ (also compatibles of the STM32F0 that have one)
    if (partno == 0xC20 || partno == 0xC60) {
        idcode_addr = kM0Idcode;
    } else if (partno == 0xC23 || partno == 0xC24 || partno == 0xC27) {
        idcode_addr = kM3Idcode;
    } else {
        return nullptr;
    }
    if (!dap.Read32(idcode_addr, idcode)) {
        *idcode = 0;
        return nullptr;
    }
    uint32_t dev_id = *idcode & 0xFFF;
    // STM32F4 rev A erratum: reports the DEV_ID of the F2
    if (dev_id == 0x411 && partno == 0xC24) {
        dev_id = 0x413;
    }
    for (const auto& family : kFamilies) {
        if (family.dbgmcu_idcode == idcode_addr && family.dev_id == dev_id) {
            return &family;
        }
    }
    return nullptr;
}

std::string Stm32Flash::Identify(Dap& dap, uint32_t cpuid) {
    uint32_t idcode = 0;
    const Family* family = FindFamily(dap, cpuid, &idcode);
    return family && family->kind == Kind::kF1 ? family->name : "";
}

std::unique_ptr<FlashDriver> Stm32Flash::Detect(Dap& dap, CortexM& core) {
    uint32_t cpuid = core.GetCpuid();
    uint32_t partno = (cpuid >> 4) & 0xFFF;
    uint32_t idcode = 0;
    const Family* found = FindFamily(dap, cpuid, &idcode);
    if (found == nullptr) {
        if (idcode != 0) {
            ESP_LOGI(TAG, "Unknown DBGMCU_IDCODE 0x%08lx: no flash driver", (unsigned long)idcode);
        }
        return nullptr;
    }
    const Family& family = *found;
    uint32_t size_word = 0;
    uint32_t size_kb = 0;
    // 16-bit register, read through the word that holds it
    if (dap.Read32(family.flash_size_reg & ~3u, &size_word)) {
        size_kb = (family.flash_size_reg & 2) ? size_word >> 16 : size_word & 0xFFFF;
    }
    if (size_kb == 0 || size_kb == 0xFFFF) {
        size_kb = family.kind == Kind::kF1 ? 64 : family.max_kb;
        ESP_LOGW(TAG, "%s: flash size not readable, assuming %lu KB", family.name, (unsigned long)size_kb);
    }
    if (family.max_kb != 0 && size_kb > family.max_kb) {
        if (family.kind == Kind::kF1) {
            ESP_LOGW(TAG, "%s: only the first %lu KB (bank 1) are supported", family.name,
                     (unsigned long)family.max_kb);
        } else {
            ESP_LOGW(TAG, "%s: %lu KB flash is more than the family has, using %lu KB", family.name,
                     (unsigned long)size_kb, (unsigned long)family.max_kb);
        }
        size_kb = family.max_kb;
    }
    // The genuine STM32F0 is a Cortex-M0
    std::string name = family.name;
    if (family.kind == Kind::kF1 && partno == 0xC60) {
        name += " compatible (Cortex-M0+)";
    }
    std::unique_ptr<Stm32Flash> flash(new Stm32Flash(dap, core, family, name, size_kb * 1024));
    if (!flash->Setup()) {
        return nullptr;
    }
    ESP_LOGI(TAG, "%s (DEV_ID 0x%03x, rev 0x%04lx), %lu KB flash%s, sectors %s", name.c_str(), family.dev_id,
             (unsigned long)(idcode >> 16), (unsigned long)size_kb,
             flash->dual_bank_ ? " in two banks" : "",
             DescribeSectors(flash->regions_).c_str());
    return flash;
}

Stm32Flash::Stm32Flash(Dap& dap, CortexM& core, const Family& family, const std::string& name, uint32_t size)
    : dap_(dap), core_(core), family_(family), name_(name), size_(size), stub_(dap, core, kRamStart) {}

uint32_t Stm32Flash::GetWriteSize() const {
    return ControllerOf(family_.kind).unit;
}

uint32_t Stm32Flash::Reg(uint32_t offset) const {
    return ControllerOf(family_.kind).base + offset;
}

// Sector sizes of an F4 bank: 4 x 1/8, 1 x 1/2, then the largest
static void AddF4Bank(std::vector<Stm32Flash::EraseUnit>* sectors, uint32_t start, uint32_t size, uint32_t largest,
                      uint32_t first_snb) {
    uint32_t offset = 0;
    for (uint32_t i = 0; offset < size; i++) {
        uint32_t sector = i < 4 ? largest / 8 : i == 4 ? largest / 2 : largest;
        sector = std::min(sector, size - offset);
        sectors->push_back({start + offset, sector, (first_snb + i) << 3});  // SNB
        offset += sector;
    }
}

bool Stm32Flash::Setup() {
    const Controller& controller = ControllerOf(family_.kind);
    uint32_t options = 0;
    if (family_.banks != kSingle && !dap_.Read32(Reg(controller.options), &options)) {
        ESP_LOGE(TAG, "%s: option register not readable", name_.c_str());
        return false;
    }
    bool full_size = size_ == family_.max_kb * 1024;

    if (family_.kind == Kind::kF4) {
        uint32_t largest = family_.sector_kb * 1024;
        bool dual = false;
        if (family_.banks == kF4Db1m) {
            dual = size_ > 1024 * 1024 || (options & (1 << 30));
        } else if (family_.banks == kF7Dual && !(options & (1 << 29))) {
            // Dual bank mode (nDBANK clear; single bank is the default):
            // how SNB numbers the second bank is not certain
            ESP_LOGW(TAG, "%s in dual bank mode: not supported", name_.c_str());
            return false;
        }
        dual_bank_ = dual;
        if (dual) {
            // Bank 2: SNB with bit 4 set
            AddF4Bank(&sectors_, kFlashStart, size_ / 2, largest, 0);
            AddF4Bank(&sectors_, kFlashStart + size_ / 2, size_ / 2, largest, 0x10);
        } else {
            AddF4Bank(&sectors_, kFlashStart, size_, largest, 0);
        }
        // Regions of equal sectors, in address order
        for (const auto& sector : sectors_) {
            if (!regions_.empty() && regions_.back().sector_size == sector.size) {
                regions_.back().size += sector.size;
            } else {
                regions_.push_back({sector.start, sector.size, sector.size});
            }
        }
        return true;
    }

    page_size_ = family_.sector_kb * 1024;
    bool dual = false;
    switch (family_.banks) {
    case kL4Dual:
        dual = full_size || (options & (1 << 21));
        break;
    case kL4rDual:
        dual = full_size ? (options & (1 << 22)) : (options & (1 << 21));
        if (dual) {
            page_size_ = 4 * 1024;
        }
        break;
    case kG0Dual:
        dual = options & (1 << 21);
        break;
    case kG4Dual:
        dual = options & (1 << 22);
        if (dual) {
            page_size_ = 2 * 1024;
            if (!full_size) {
                ESP_LOGW(TAG, "%s with %lu KB in dual bank mode: the banks are apart, not supported", name_.c_str(),
                         (unsigned long)(size_ / 1024));
                return false;
            }
        }
        break;
    default:
        break;
    }
    if (size_ % page_size_ != 0) {
        ESP_LOGE(TAG, "%s: %lu bytes is not whole pages", name_.c_str(), (unsigned long)size_);
        return false;
    }
    dual_bank_ = dual;
    if (dual) {
        bank_pages_ = size_ / page_size_ / 2;
    }
    regions_.push_back({kFlashStart, size_, page_size_});
    return true;
}

bool Stm32Flash::LocateEraseUnit(uint32_t addr, EraseUnit* unit) const {
    if (addr < kFlashStart || addr - kFlashStart >= size_) {
        return false;
    }
    if (family_.kind == Kind::kF4) {
        for (const auto& sector : sectors_) {
            if (addr - sector.start < sector.size) {
                *unit = sector;
                return true;
            }
        }
        return false;
    }
    uint32_t page = (addr - kFlashStart) / page_size_;
    unit->start = kFlashStart + page * page_size_;
    unit->size = page_size_;
    if (family_.kind == Kind::kF1) {
        unit->select = unit->start;
        return true;
    }
    uint32_t select = 0;
    if (bank_pages_ != 0 && page >= bank_pages_) {
        page -= bank_pages_;
        select = family_.banks == kG0Dual ? 1 << 13 : 1 << 11;  // BKER
    }
    unit->select = select | page << 3;  // PNB
    return true;
}

bool Stm32Flash::Unlock() {
    const Controller& controller = ControllerOf(family_.kind);
    uint32_t cr = 0;
    if (!dap_.Read32(Reg(controller.cr), &cr)) {
        return false;
    }
    if (!(cr & controller.lock)) {
        return true;
    }
    if (!dap_.Write32(Reg(controller.keyr), kKey1) || !dap_.Write32(Reg(controller.keyr), kKey2) ||
        !dap_.Read32(Reg(controller.cr), &cr)) {
        return false;
    }
    if (cr & controller.lock) {
        ESP_LOGE(TAG, "Flash stays locked (wrong key sequence earlier? reset the target)");
        return false;
    }
    return true;
}

bool Stm32Flash::ClearFlags() {
    const Controller& controller = ControllerOf(family_.kind);
    return dap_.Write32(Reg(controller.sr), controller.clear);
}

void Stm32Flash::LogError(uint32_t sr, uint32_t addr) const {
    const Controller& controller = ControllerOf(family_.kind);
    if (sr & kSrWrpErr) {
        ESP_LOGE(TAG, "0x%08lx: write protected (option bytes)", (unsigned long)addr);
    } else if (family_.kind == Kind::kF1) {
        ESP_LOGE(TAG, "0x%08lx: programming error, location not erased", (unsigned long)addr);
    } else {
        ESP_LOGE(TAG, "0x%08lx: flash error, SR 0x%08lx", (unsigned long)addr, (unsigned long)(sr & controller.clear));
    }
}

bool Stm32Flash::WaitReady(int timeout_ms, uint32_t addr, bool check_errors) {
    const Controller& controller = ControllerOf(family_.kind);
    uint32_t busy = BusyMask(family_);
    int64_t start = esp_timer_get_time();
    int64_t last_yield = start;
    uint32_t sr = 0;
    while (true) {
        if (!dap_.Read32(Reg(controller.sr), &sr)) {
            return false;
        }
        if (!(sr & busy)) {
            break;
        }
        int64_t now = esp_timer_get_time();
        if (now - start > timeout_ms * 1000LL) {
            ESP_LOGE(TAG, "Flash busy for more than %d ms", timeout_ms);
            return false;
        }
        // Busy polling (a page is erased in some 20 ms), but let the idle
        // task (watchdog) run during long sector erases
        if (now - last_yield > 100 * 1000) {
            vTaskDelay(1);
            last_yield = esp_timer_get_time();
        }
    }
    if (sr & controller.clear) {
        dap_.Write32(Reg(controller.sr), sr & controller.clear);
    }
    if (check_errors && (sr & controller.errors)) {
        LogError(sr, addr);
        return false;
    }
    return true;
}

bool Stm32Flash::FlushCaches() {
    if (family_.kind == Kind::kF1) {
        return true;
    }
    // FLASH_ACR: ICEN 9 / DCEN 10 (F7: ARTEN 9), reset by ICRST 11 / DCRST 12
    // (ARTRST 11) while disabled
    uint32_t acr = 0;
    if (!dap_.Read32(Reg(0), &acr)) {
        return false;
    }
    uint32_t enabled = acr & (3 << 9);
    if (enabled == 0) {
        return true;
    }
    uint32_t disabled = acr & ~enabled;
    return dap_.Write32(Reg(0), disabled) && dap_.Write32(Reg(0), disabled | enabled << 2) &&
           dap_.Write32(Reg(0), disabled) && dap_.Write32(Reg(0), acr);
}

bool Stm32Flash::Erase(uint32_t addr, uint32_t length) {
    const Controller& controller = ControllerOf(family_.kind);
    // Flags left from before (the application, an earlier failure) are not
    // errors of this operation: only wait, they are cleared
    if (!Unlock() || !WaitReady(controller.erase_timeout_ms, kFlashStart, false)) {
        return false;
    }
    uint64_t end = (uint64_t)addr + length;
    bool ok = true;
    EraseUnit unit;
    for (uint64_t a = addr; ok && a < end; a = (uint64_t)unit.start + unit.size) {
        if (!LocateEraseUnit(a, &unit)) {
            ESP_LOGE(TAG, "Erase 0x%08lx: not in the flash", (unsigned long)a);
            ok = false;
            break;
        }
        if (family_.kind == Kind::kF1) {
            ok = dap_.Write32(Reg(controller.cr), controller.erase) && dap_.Write32(Reg(0x14), unit.select) &&
                 dap_.Write32(Reg(controller.cr), controller.erase | controller.start);
        } else {
            uint32_t cr = controller.erase | unit.select;
            ok = dap_.Write32(Reg(controller.cr), cr) && dap_.Write32(Reg(controller.cr), cr | controller.start);
        }
        ok = ok && WaitReady(controller.erase_timeout_ms, unit.start);
        if (ok) {
            OnSectorErased();
        } else {
            ESP_LOGE(TAG, "Erasing 0x%08lx failed", (unsigned long)unit.start);
        }
    }
    ok = dap_.Write32(Reg(controller.cr), 0) && ok;
    return FlushCaches() && ok;
}

bool Stm32Flash::Verify(uint32_t addr, const uint8_t* data, size_t length) {
    // Small pieces: no large buffer on the stack or heap
    uint8_t actual[256];
    for (size_t done = 0; done < length;) {
        size_t n = std::min(length - done, sizeof(actual));
        if (!dap_.ReadMemory(addr + done, actual, n)) {
            ESP_LOGE(TAG, "Reading back 0x%08lx failed", (unsigned long)(addr + done));
            return false;
        }
        if (memcmp(actual, data + done, n) != 0) {
            for (size_t i = 0; i < n; i++) {
                if (actual[i] != data[done + i]) {
                    ESP_LOGE(TAG, "0x%08lx: reads 0x%02x after programming 0x%02x",
                             (unsigned long)(addr + done + i), actual[i], data[done + i]);
                    break;
                }
            }
            return false;
        }
        done += n;
    }
    return true;
}

bool Stm32Flash::ProgramWithStub(uint32_t addr, const uint8_t* data, size_t length, bool* fall_back) {
    const Controller& controller = ControllerOf(family_.kind);
    *fall_back = false;
    RamStub::Controller target = {Reg(controller.sr), BusyMask(family_), controller.errors, controller.unit};
    if (!dap_.Write32(Reg(controller.cr), controller.program)) {
        return false;
    }
    uint32_t status = 0;
    RamStub::Result result = stub_.Program(target, addr, data, length, &status);
    bool ok = dap_.Write32(Reg(controller.cr), 0);
    if (result == RamStub::Result::kFlashError) {
        dap_.Write32(Reg(controller.sr), status & controller.clear);
        LogError(status, addr);
        return false;
    }
    if (result == RamStub::Result::kFailed) {
        *fall_back = true;
        return false;
    }
    return ok && FlushCaches() && Verify(addr, data, length);
}

bool Stm32Flash::Program(uint32_t addr, const uint8_t* data, size_t length) {
    const Controller& controller = ControllerOf(family_.kind);
    if (addr % controller.unit != 0 || length % controller.unit != 0) {
        return false;
    }
    // Flags left from before (the application, an earlier failure) are not
    // errors of this operation: only wait, they are cleared
    if (!Unlock() || !WaitReady(controller.erase_timeout_ms, kFlashStart, false)) {
        return false;
    }
    if (stub_usable_) {
        bool fall_back = false;
        if (ProgramWithStub(addr, data, length, &fall_back)) {
            return true;
        }
        if (!fall_back) {
            return false;
        }
        // The loop could not run: the flash may be fine, the RAM not. Only the
        // F1 kind can do without it (ProgramDirect knows only its registers).
        if (family_.kind != Kind::kF1) {
            ESP_LOGE(TAG, "Programming from RAM at 0x%08lx failed", (unsigned long)kRamStart);
            return false;
        }
        stub_usable_ = false;
        ESP_LOGW(TAG, "Programming from RAM failed, programming through the debug port (slower)");
        if (!ClearFlags()) {
            return false;
        }
    }
    return ProgramDirect(addr, data, length);
}

// F1 kind, through the debug port: programmed in pieces, each read back
static constexpr size_t kChunkHalfwords = 512;
static constexpr int kProgramTimeoutMs = 50;
// Halfword programming takes up to 60 us. The STM32 stalls the bus meanwhile;
// some compatibles do not and drop the next write, so leave time for it.
static constexpr uint32_t kProgramPaceUs = 50;

bool Stm32Flash::ProgramDirect(uint32_t addr, const uint8_t* data, size_t length) {
    uint16_t halfwords[kChunkHalfwords];
    int64_t last_yield = esp_timer_get_time();
    while (length > 0) {
        size_t count = std::min(length / 2, kChunkHalfwords);
        memcpy(halfwords, data, count * 2);
        if (!ProgramChunk(addr, halfwords, count)) {
            return false;
        }
        // Let the idle task (watchdog) run during long downloads
        if (esp_timer_get_time() - last_yield > 100 * 1000) {
            vTaskDelay(1);
            last_yield = esp_timer_get_time();
        }
        addr += count * 2;
        data += count * 2;
        length -= count * 2;
    }
    return true;
}

// Programs the whole chunk with auto-incrementing writes, paced so that each
// halfword is done before the next one arrives (the STM32 would also stall
// the bus), without polling BSY in between. Halfwords that did not make it
// anyway are found by reading back and programmed one at a time.
bool Stm32Flash::ProgramChunk(uint32_t addr, const uint16_t* data, size_t count) {
    const Controller& controller = kF1Controller;
    uint32_t sr_reg = Reg(controller.sr);
    uint32_t cr_reg = Reg(controller.cr);
    if (!dap_.Write32(cr_reg, controller.program) || !dap_.WriteBlock16(addr, data, count, kProgramPaceUs)) {
        dap_.Write32(cr_reg, 0);
        return false;
    }
    // Errors here are expected if some writes were dropped; the read back tells
    uint32_t sr = 0;
    int64_t start = esp_timer_get_time();
    do {
        if (!dap_.Read32(sr_reg, &sr)) {
            return false;
        }
    } while ((sr & controller.busy) && esp_timer_get_time() - start < kProgramTimeoutMs * 1000LL);
    dap_.Write32(sr_reg, sr & controller.clear);
    if (sr & kSrWrpErr) {
        dap_.Write32(cr_reg, 0);
        LogError(sr, addr);
        return false;
    }

    std::vector<uint16_t> actual(count);
    if (!dap_.ReadMemory(addr, reinterpret_cast<uint8_t*>(actual.data()), count * 2)) {
        dap_.Write32(cr_reg, 0);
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
            dap_.Write32(cr_reg, 0);
            return false;
        }
        uint32_t verify = 0;
        if (!dap_.Write16(halfword_addr, data[i]) || !WaitReady(kProgramTimeoutMs, halfword_addr) ||
            !dap_.Read32(halfword_addr & ~3u, &verify) ||
            (uint16_t)(verify >> ((halfword_addr & 2) * 8)) != data[i]) {
            ESP_LOGE(TAG, "Programming 0x%08lx failed", (unsigned long)halfword_addr);
            dap_.Write32(cr_reg, 0);
            return false;
        }
        retried++;
    }
    if (retried > 0) {
        ESP_LOGW(TAG, "0x%08lx: %d of %d halfwords programmed again", (unsigned long)addr, retried, (int)count);
    }
    return dap_.Write32(cr_reg, 0);
}

// Chips that boot the system memory when the flash was empty at power on:
// they latch that in a flag, which a reset does not update
enum class EmptyFlag : uint8_t { kNone, kAcrEmpty, kSrPempty };

static EmptyFlag EmptyFlagOf(const Stm32Flash::Family& family) {
    if (family.kind != Kind::kL4) {
        return EmptyFlag::kNone;
    }
    if (family.dbgmcu_idcode == kM0Idcode) {
        return EmptyFlag::kAcrEmpty;  // G0, C0: FLASH_ACR.EMPTY
    }
    switch (family.dev_id) {
    case 0x464:  // L41x/L42x
    case 0x435:  // L43x/L44x
    case 0x462:  // L45x/L46x
        return EmptyFlag::kSrPempty;  // FLASH_SR.PEMPTY
    default:
        return EmptyFlag::kNone;
    }
}

// After programming a blank chip: without this, "reset and run" would start
// the bootloader until the next power on
void Stm32Flash::UpdateEmptyFlag() {
    EmptyFlag flag = EmptyFlagOf(family_);
    uint32_t first = 0;
    if (flag == EmptyFlag::kNone || !dap_.Read32(kFlashStart, &first) || first == 0xFFFFFFFF) {
        return;
    }
    if (flag == EmptyFlag::kAcrEmpty) {
        constexpr uint32_t kEmpty = 1 << 16;
        uint32_t acr = 0;
        if (dap_.Read32(Reg(0), &acr) && (acr & kEmpty)) {
            dap_.Write32(Reg(0), acr & ~kEmpty);
            ESP_LOGI(TAG, "Flash no longer marked empty");
        }
    } else {
        // Writing 1 while it is set clears it (no other flag written)
        constexpr uint32_t kPempty = 1 << 17;
        const Controller& controller = ControllerOf(family_.kind);
        uint32_t sr = 0;
        if (dap_.Read32(Reg(controller.sr), &sr) && (sr & kPempty)) {
            dap_.Write32(Reg(controller.sr), kPempty);
            ESP_LOGI(TAG, "Flash no longer marked empty");
        }
    }
}

bool Stm32Flash::Finish() {
    const Controller& controller = ControllerOf(family_.kind);
    UpdateEmptyFlag();
    bool ok = dap_.Write32(Reg(controller.cr), controller.lock);
    stub_usable_ = true;
    return stub_.Restore() && ok;
}
