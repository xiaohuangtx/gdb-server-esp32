#ifndef RAM_STUB_H
#define RAM_STUB_H

#include "dap.h"
#include "cortex_m.h"

#include <cstddef>
#include <cstdint>

/**
 * Programs flash through the loop of stubs/stm32_stub.S, run from the
 * target RAM: the data is streamed into a ring buffer there while the loop
 * writes it to the flash, so the SWD transfers overlap the programming.
 *
 * The first Program halts the core (if needed), saves its registers and
 * copies the loop to the RAM; Restore puts the registers back. The RAM it
 * uses (kRamSize bytes from ram_start) is overwritten, as with any flash
 * algorithm.
 */
class RamStub {
public:
    // RAM used from ram_start
    static constexpr uint32_t kRamSize = 0xA20;

    enum class Result {
        kOk,
        kFlashError,  // The controller reported an error: *status is SR
        kFailed,      // The loop could not run or did not finish
    };

    // How the flash controller is driven
    struct Controller {
        uint32_t sr;          // Address of FLASH_SR, FLASH_CR follows it
        uint32_t busy_mask;   // SR bits set while programming
        uint32_t error_mask;  // SR bits that mean the write failed
        uint32_t unit;        // Bytes programmed at once: 2, 4 or 8
    };

    RamStub(Dap& dap, CortexM& core, uint32_t ram_start) : dap_(dap), core_(core), ram_start_(ram_start) {}

    // The flash must be unlocked, the SR flags cleared and CR set for
    // programming. addr and length aligned to controller.unit.
    Result Program(const Controller& controller, uint32_t addr, const uint8_t* data, size_t length,
                   uint32_t* status);
    // Puts the core registers back; nothing to do if Program never ran
    bool Restore();

private:
    bool Load();
    // Stops the loop and the core after a failure
    void Abort();

    Dap& dap_;
    CortexM& core_;
    uint32_t ram_start_;
    bool loaded_ = false;

    // R0-R12, LR, PC, xPSR, MSP, PSP, CONTROL / PRIMASK etc.
    static constexpr uint8_t kSavedRegisters[] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10,
                                                  11, 12, 14, 15, 16, 17, 18, 20};
    uint32_t saved_[sizeof(kSavedRegisters)] = {};
    uint32_t saved_demcr_ = 0;
};

#endif // RAM_STUB_H
