#include "ram_stub.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <vector>

#define TAG "RamStub"

#include "stubs/stm32_stub.inc"

// Layout from ram_start: the loop, room for an exception frame (the loop
// itself uses no stack), the ring header, the ring
static constexpr uint32_t kStackTop = 0x200;
static constexpr uint32_t kHeaderOffset = 0x200;
static constexpr uint32_t kRingOffset = 0x220;
static constexpr uint32_t kRingSize = RamStub::kRamSize - kRingOffset;
static_assert(sizeof(kStubCode) <= kStackTop - 0x40, "stub code overlaps its stack");
static_assert(kRingSize % 8 == 0, "the ring must hold whole units");

static constexpr uint32_t kDfsr = 0xE000ED30;
static constexpr uint32_t kDfsrAll = 0x1F;
static constexpr uint32_t kDemcr = 0xE000EDFC;
static constexpr uint32_t kDemcrVcHardErr = 1 << 10;
static constexpr uint32_t kDemcrTrcEna = 1 << 24;
// PRIMASK set (no interrupts of the application), CONTROL 0 (MSP, privileged)
static constexpr uint32_t kSpecialForStub = 1;
static constexpr uint32_t kXpsrThumb = 1 << 24;

// The ring is topped up in pieces of at least this much (or what is left)
static constexpr size_t kMinWrite = 256;
// No unit programmed for this long: the loop is stuck. A unit takes well
// under a millisecond.
static constexpr int64_t kStallTimeoutUs = 1000 * 1000;
// Busy polling, but let the idle task (watchdog) run now and then
static constexpr int64_t kYieldIntervalUs = 100 * 1000;

bool RamStub::Load() {
    bool halted = false;
    if (!core_.IsHalted(&halted) || (!halted && !core_.Halt())) {
        return false;
    }
    for (size_t i = 0; i < sizeof(kSavedRegisters); i++) {
        if (!core_.ReadRegister(kSavedRegisters[i], &saved_[i])) {
            return false;
        }
    }
    // A fault in the loop halts right away instead of running the
    // application's HardFault handler until the timeout
    if (!dap_.Read32(kDemcr, &saved_demcr_) || !dap_.Write32(kDemcr, saved_demcr_ | kDemcrVcHardErr | kDemcrTrcEna)) {
        return false;
    }
    uint8_t check[sizeof(kStubCode)];
    if (!dap_.WriteMemory(ram_start_, kStubCode, sizeof(kStubCode)) ||
        !dap_.ReadMemory(ram_start_, check, sizeof(check)) || memcmp(check, kStubCode, sizeof(check)) != 0) {
        ESP_LOGE(TAG, "Loading the programming loop to RAM at 0x%08lx failed", (unsigned long)ram_start_);
        dap_.Write32(kDemcr, saved_demcr_);
        return false;
    }
    loaded_ = true;
    return true;
}

void RamStub::Abort() {
    dap_.Write32(ram_start_ + kHeaderOffset, 0);  // Cancels the loop
    core_.Halt();
}

RamStub::Result RamStub::Program(const Controller& controller, uint32_t addr, const uint8_t* data, size_t length,
                                 uint32_t* status) {
    *status = 0;
    if (length == 0) {
        return Result::kOk;
    }
    uint32_t unit = controller.unit;
    uint32_t entry = unit == 2 ? kStubProgram16 : unit == 4 ? kStubProgram32 : kStubProgram64;
    if ((unit != 2 && unit != 4 && unit != 8) || addr % unit != 0 || length % unit != 0) {
        return Result::kFailed;
    }
    if (!loaded_ && !Load()) {
        return Result::kFailed;
    }

    const uint32_t header = ram_start_ + kHeaderOffset;
    const uint32_t ring = ram_start_ + kRingOffset;
    const uint32_t ring_end = ring + kRingSize;
    // The ring filled before starting: one unit stays free, wp == rp is empty
    size_t sent = std::min<size_t>(length, kRingSize - unit);
    uint32_t wp = ring + sent;
    const uint32_t header_words[5] = {wp, ring, controller.busy_mask, controller.error_mask, ring};
    if (!dap_.WriteMemory(ring, data, sent) ||
        !dap_.WriteMemory(header, reinterpret_cast<const uint8_t*>(header_words), sizeof(header_words))) {
        return Result::kFailed;
    }
    // CONTROL first: it selects which stack pointer SP is
    bool ok = core_.WriteRegister(kRegSpecial, kSpecialForStub) && core_.WriteRegister(kRegMsp, ram_start_ + kStackTop) &&
              core_.WriteRegister(kRegR0, controller.sr) && core_.WriteRegister(kRegR0 + 1, length / unit) &&
              core_.WriteRegister(kRegR0 + 2, header) && core_.WriteRegister(kRegR0 + 3, ring_end) &&
              core_.WriteRegister(kRegR0 + 4, addr) && core_.WriteRegister(kRegPc, ram_start_ + entry) &&
              core_.WriteRegister(kRegXpsr, kXpsrThumb) && core_.Resume();
    if (!ok) {
        Abort();
        return Result::kFailed;
    }

    int64_t last_progress = esp_timer_get_time();
    int64_t last_yield = last_progress;
    uint32_t last_rp = ring;
    bool halted = false;
    while (!halted) {
        int64_t now = esp_timer_get_time();
        if (sent < length) {
            uint32_t rp = 0;
            if (!dap_.Read32(header + 4, &rp)) {
                Abort();
                return Result::kFailed;
            }
            if (rp == 0) {
                break;  // An error: the loop stops at its BKPT
            }
            if (rp != last_rp) {
                last_rp = rp;
                last_progress = now;
            }
            uint32_t used = (wp + kRingSize - rp) % kRingSize;
            size_t n = std::min<size_t>({kRingSize - unit - used, length - sent, ring_end - wp});
            if (n > 0 && n >= std::min<size_t>({kMinWrite, length - sent, ring_end - wp})) {
                if (!dap_.WriteMemory(wp, data + sent, n)) {
                    Abort();
                    return Result::kFailed;
                }
                sent += n;
                wp += n;
                if (wp == ring_end) {
                    wp = ring;
                }
                // After the data: the loop may use it right away
                if (!dap_.Write32(header, wp)) {
                    Abort();
                    return Result::kFailed;
                }
                continue;
            }
        } else if (!core_.IsHalted(&halted)) {
            Abort();
            return Result::kFailed;
        }
        if (now - last_progress > kStallTimeoutUs) {
            uint32_t pc = 0;
            Abort();
            core_.ReadRegister(kRegPc, &pc);
            ESP_LOGE(TAG, "Programming 0x%08lx: no progress for %lld ms (PC 0x%08lx)", (unsigned long)addr,
                     (long long)(kStallTimeoutUs / 1000), (unsigned long)pc);
            return Result::kFailed;
        }
        if (now - last_yield > kYieldIntervalUs) {
            vTaskDelay(1);
            last_yield = esp_timer_get_time();
        }
    }

    // Stopped at an error: wait for the BKPT
    int64_t wait_start = esp_timer_get_time();
    while (!halted) {
        if (!core_.IsHalted(&halted)) {
            Abort();
            return Result::kFailed;
        }
        if (!halted && esp_timer_get_time() - wait_start > kStallTimeoutUs) {
            Abort();
            ESP_LOGE(TAG, "The programming loop did not stop after an error");
            return Result::kFailed;
        }
    }
    uint32_t pc = 0;
    uint32_t r0 = 0;
    if (!core_.ReadRegister(kRegPc, &pc) || !core_.ReadRegister(kRegR0, &r0)) {
        return Result::kFailed;
    }
    if (pc < ram_start_ || pc >= ram_start_ + sizeof(kStubCode)) {
        ESP_LOGE(TAG, "The programming loop stopped at 0x%08lx (a fault?)", (unsigned long)pc);
        return Result::kFailed;
    }
    if (r0 != 0) {
        *status = r0;
        return Result::kFlashError;
    }
    uint32_t rp = 0;
    if (!dap_.Read32(header + 4, &rp) || rp != wp || sent != length) {
        ESP_LOGE(TAG, "The programming loop stopped early");
        return Result::kFailed;
    }
    return Result::kOk;
}

bool RamStub::Restore() {
    if (!loaded_) {
        return true;
    }
    loaded_ = false;
    bool ok = true;
    // CONTROL first, as in Program
    for (size_t i = 0; i < sizeof(kSavedRegisters) && ok; i++) {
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
