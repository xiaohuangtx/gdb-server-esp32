#include "stm32_protect.h"
#include "stm32_flash.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>

#define TAG "Stm32Protect"

static constexpr uint32_t kFlashKeyr = 0x40022004;
static constexpr uint32_t kFlashOptkeyr = 0x40022008;
static constexpr uint32_t kFlashSr = 0x4002200C;
static constexpr uint32_t kFlashCr = 0x40022010;
static constexpr uint32_t kFlashObr = 0x4002201C;
static constexpr uint32_t kKey1 = 0x45670123;
static constexpr uint32_t kKey2 = 0xCDEF89AB;
// RDP, USER, DATA0, DATA1, WRP0..3: a byte and its complement each
static constexpr uint32_t kOptionBytes = 0x1FFFF800;
static constexpr int kOptionCount = 8;
static constexpr uint32_t kUidF0F3 = 0x1FFFF7AC;
static constexpr uint32_t kUidF1 = 0x1FFFF7E8;

// SR
static constexpr uint32_t kSrBsy = 1 << 0;
static constexpr uint32_t kSrPgErr = 1 << 2;
static constexpr uint32_t kSrWrPrtErr = 1 << 4;
static constexpr uint32_t kSrEop = 1 << 5;
static constexpr uint32_t kSrClear = kSrEop | kSrWrPrtErr | kSrPgErr;
// CR
static constexpr uint32_t kCrOptPg = 1 << 4;
static constexpr uint32_t kCrOptEr = 1 << 5;
static constexpr uint32_t kCrStrt = 1 << 6;
static constexpr uint32_t kCrLock = 1 << 7;
static constexpr uint32_t kCrOptWre = 1 << 9;  // Cleared by writing 0: keep it in every write
static constexpr uint32_t kCrOblLaunch = 1 << 13;  // F0 / F3

// With Level 1 active, erasing the option bytes also erases the whole flash
static constexpr int kOptionEraseTimeoutMs = 10000;
static constexpr int kOptionProgramTimeoutMs = 100;
static constexpr int kReloadDelayMs = 50;

static constexpr uint32_t kJep106St = 0x20;

Stm32Protection::Info Stm32Protection::Read(Dap& dap, uint32_t cpuid, uint32_t rom_id) {
    Info info;
    info.family = Stm32Flash::Identify(dap, cpuid);
    if (info.family.empty()) {
        return info;
    }
    info.supported = true;
    info.genuine_st = (rom_id >> 24) == 0 && ((rom_id >> 16) & 0x7F) == kJep106St;
    // Stm32Flash knows the F1 only as Cortex-M3
    info.f1 = ((cpuid >> 4) & 0xFFF) == 0xC23;
    // "No protection": 0xA5 on every F1 (ST's own as well as GD32F10x,
    // APM32F1 ...), 0xAA on the F0 / F3. An F1 cannot reload its option
    // bytes, so there is no trying the other value there: it must be right.
    info.unlock_value = info.f1 ? 0xA5 : 0xAA;
    uint8_t uid[12];
    if (dap.ReadMemory(info.f1 ? kUidF1 : kUidF0F3, uid, sizeof(uid))) {
        bool blank = true;
        char hex[sizeof(uid) * 2 + 1];
        for (size_t i = 0; i < sizeof(uid); i++) {
            blank = blank && (uid[i] == 0xFF || uid[i] == 0);
            snprintf(hex + i * 2, 3, "%02x", uid[i]);
        }
        if (!blank) {
            info.uid = hex;
        }
    }
    uint32_t obr = 0;
    if (dap.Read32(kFlashObr, &obr)) {
        if (info.f1) {
            info.level = (obr >> 1) & 1;
        } else {
            // RDPRT: 00 Level 0, 01 Level 1, 1x Level 2
            uint32_t rdprt = (obr >> 1) & 3;
            info.level = rdprt == 0 ? 0 : rdprt == 1 ? 1 : 2;
        }
    }
    return info;
}

static bool WaitReady(Dap& dap, int timeout_ms, uint32_t* sr) {
    int64_t start = esp_timer_get_time();
    while (true) {
        if (!dap.Read32(kFlashSr, sr)) {
            return false;
        }
        if (!(*sr & kSrBsy)) {
            return true;
        }
        if (esp_timer_get_time() - start > timeout_ms * 1000LL) {
            ESP_LOGE(TAG, "Flash busy for more than %d ms", timeout_ms);
            return false;
        }
        vTaskDelay(1);
    }
}

// Programs one option byte (and its complement) at addr; OPTPG is set
static std::string ProgramOptionByte(Dap& dap, uint32_t addr, uint8_t value) {
    uint32_t sr = 0;
    uint16_t halfword = (uint16_t)((uint8_t)~value << 8 | value);
    if (!dap.Write16(addr, halfword) || !WaitReady(dap, kOptionProgramTimeoutMs, &sr)) {
        return "写选项字节失败";
    }
    dap.Write32(kFlashSr, sr & kSrClear);
    if (sr & (kSrPgErr | kSrWrPrtErr)) {
        char text[64];
        snprintf(text, sizeof(text), "写选项字节 0x%08lx 出错（SR 0x%02lx）", (unsigned long)addr, (unsigned long)sr);
        return text;
    }
    return "";
}

std::string Stm32Protection::Unlock(Dap& dap, CortexM& core, const Info& info, uint8_t value, bool* reloaded) {
    *reloaded = false;
    if (value != 0xAA && value != 0xA5) {
        return "解除值只能是 0xAA 或 0xA5";
    }
    // WRP goes: it would keep the erased flash from being programmed
    return Rewrite(dap, core, info, value, false, reloaded);
}

std::string Stm32Protection::Protect(Dap& dap, CortexM& core, const Info& info, bool* reloaded) {
    return Rewrite(dap, core, info, kProtectValue, true, reloaded);
}

std::string Stm32Protection::Rewrite(Dap& dap, CortexM& core, const Info& info, uint8_t rdp, bool keep_wrp,
                                     bool* reloaded) {
    *reloaded = false;
    if (!info.supported) {
        return "不支持这个芯片的读保护（只支持 STM32F0 / F1 / F3 及兼容芯片）";
    }
    bool halted = false;
    if (!core.IsHalted(&halted) || (!halted && !core.Halt())) {
        return "暂停内核失败";
    }

    // The others to write back: only if they read back with a matching
    // complement, else they stay erased (0xFF, the defaults)
    uint8_t values[kOptionCount];
    std::fill(values, values + kOptionCount, 0xFF);
    uint8_t options[kOptionCount * 2] = {};
    if (dap.ReadMemory(kOptionBytes, options, sizeof(options))) {
        for (int i = 1; i < (keep_wrp ? kOptionCount : 4); i++) {
            if ((uint8_t)(options[i * 2] ^ options[i * 2 + 1]) == 0xFF) {
                values[i] = options[i * 2];
            }
        }
        ESP_LOGI(TAG, "Option bytes: RDP 0x%02x, USER 0x%02x, DATA 0x%02x 0x%02x, WRP 0x%02x 0x%02x 0x%02x 0x%02x",
                 options[0], values[1], values[2], values[3], values[4], values[5], values[6], values[7]);
    } else {
        ESP_LOGW(TAG, "Option bytes not readable: the others go back to 0xFF");
    }
    values[0] = rdp;

    uint32_t cr = 0;
    if (!dap.Read32(kFlashCr, &cr)) {
        return "读 FLASH_CR 失败";
    }
    if (cr & kCrLock) {
        if (!dap.Write32(kFlashKeyr, kKey1) || !dap.Write32(kFlashKeyr, kKey2) || !dap.Read32(kFlashCr, &cr) ||
            (cr & kCrLock)) {
            return "Flash 控制器解锁失败，请给目标重新上电后再试";
        }
    }
    if (!(cr & kCrOptWre)) {
        if (!dap.Write32(kFlashOptkeyr, kKey1) || !dap.Write32(kFlashOptkeyr, kKey2) || !dap.Read32(kFlashCr, &cr) ||
            !(cr & kCrOptWre)) {
            return "选项字节解锁失败，请给目标重新上电后再试";
        }
    }
    uint32_t sr = 0;
    if (!WaitReady(dap, kOptionProgramTimeoutMs, &sr)) {
        return "Flash 控制器忙";
    }
    dap.Write32(kFlashSr, sr & kSrClear);

    // With Level 1 active, the chip erases the whole flash too
    ESP_LOGW(TAG, "Erasing the option bytes");
    if (!dap.Write32(kFlashCr, kCrOptEr | kCrOptWre) || !dap.Write32(kFlashCr, kCrOptEr | kCrStrt | kCrOptWre) ||
        !WaitReady(dap, kOptionEraseTimeoutMs, &sr)) {
        dap.Write32(kFlashCr, kCrLock);
        return "擦除选项字节失败";
    }
    dap.Write32(kFlashSr, sr & kSrClear);
    if (sr & kSrWrPrtErr) {
        dap.Write32(kFlashCr, kCrLock);
        return "擦除选项字节被拒绝（写保护错误）";
    }

    std::string error;
    if (!dap.Write32(kFlashCr, kCrOptPg | kCrOptWre)) {
        error = "写 FLASH_CR 失败";
    }
    // RDP first. Erased (0xFF) is Level 1 already: an interrupted unlock
    // leaves the chip at Level 1, an interrupted protect too.
    for (int i = 0; i < kOptionCount && error.empty(); i++) {
        if (i == 0 || values[i] != 0xFF) {
            error = ProgramOptionByte(dap, kOptionBytes + i * 2, values[i]);
        }
    }
    dap.Write32(kFlashCr, kCrOptWre);
    uint8_t check[2] = {};
    if (error.empty() && (!dap.ReadMemory(kOptionBytes, check, sizeof(check)) || check[0] != rdp)) {
        error = "选项字节读回不一致";
    }
    if (!error.empty()) {
        dap.Write32(kFlashCr, kCrLock);
        return error;
    }
    ESP_LOGI(TAG, "RDP set to 0x%02x", rdp);

    if (info.f1) {
        dap.Write32(kFlashCr, kCrLock);
        return "";
    }
    // Loads the option bytes: a system reset, the debug connection drops
    ESP_LOGI(TAG, "Reloading the option bytes (target resets)");
    dap.Write32(kFlashCr, kCrOblLaunch | kCrOptWre);
    vTaskDelay(pdMS_TO_TICKS(kReloadDelayMs));
    *reloaded = true;
    return "";
}
