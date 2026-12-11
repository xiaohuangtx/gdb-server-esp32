#ifndef FLM_FLASH_H
#define FLM_FLASH_H

#include "flash_driver.h"
#include "flm_store.h"
#include "dap.h"
#include "cortex_m.h"

#include <vector>

/**
 * Programs the flash with an uploaded CMSIS-Pack flash algorithm (see
 * FlmStore): the algorithm is copied to the target RAM on the first Erase /
 * Program and its functions are called on the halted core, each returning
 * to a BKPT. The core registers are saved before and restored by Finish, so
 * GDB finds the core as it left it.
 *
 * Call sequence, as the CMSIS spec wants it: Init(1), EraseSector...,
 * UnInit(1), Init(2), ProgramPage..., UnInit(2).
 */
class FlmFlash : public FlashDriver {
public:
    // record: checked by FlmStore (Read or Validate)
    FlmFlash(Dap& dap, CortexM& core, std::vector<uint8_t> record);

    std::string GetName() const override;
    uint32_t GetStart() const override { return header_.flash_start; }
    uint32_t GetSize() const override { return header_.flash_size; }
    std::vector<FlashRegion> GetRegions() const override { return regions_; }
    // Whole pages, as Keil does: some algorithms only program whole pages
    uint32_t GetWriteSize() const override { return header_.page_size; }
    uint8_t GetErasedValue() const override { return header_.erased_value; }
    uint32_t GetReadableSize() const override { return readable_size_; }

    /**
     * Finds where the debug port stops reading the flash, by sector (a binary
     * search, reads only: the core keeps running). The record keeps the whole
     * range of the algorithm, which may be for a bigger chip of the same kind.
     *
     * Not every unreadable sector is past the end: some chips fault on erased
     * pages (ECC) or protected areas. So the result is only used where a
     * smaller value does no harm, and is kept only if a few sectors below the
     * end read and a few above do not.
     */
    void ProbeReadableSize();

    bool Erase(uint32_t addr, uint32_t length) override;
    bool Program(uint32_t addr, const uint8_t* data, size_t length) override;
    bool Finish() override;

private:
    enum Function : uint32_t { kNone = 0, kErase = 1, kProgram = 2 };

    // Saves the core state and copies the algorithm to the RAM
    bool Load();
    // Init for function, after UnInit of the current one
    bool Begin(Function function);
    bool UnInit();
    // Runs the function at entry (offset in the image) until it returns.
    // result: R0.
    // A tick for the idle task (watchdog) if it has not had one for a while
    void YieldNow();
    bool Call(const char* name, uint32_t entry, uint32_t r0, uint32_t r1, uint32_t r2, int timeout_ms,
              uint32_t* result);
    bool Restore();
    uint32_t GetSectorCount() const;
    // Start of sector index, counting through all regions
    uint32_t GetSectorAddress(uint32_t index) const;
    // 1 readable, 0 not (FAULT), -1 the target did not answer
    int ProbeSector(uint32_t index);

    Dap& dap_;
    CortexM& core_;
    std::vector<uint8_t> record_;
    FlmRecordHeader header_;
    const uint8_t* image_ = nullptr;  // In record_
    FlmLayout layout_;
    std::vector<FlashRegion> regions_;
    uint32_t readable_size_;
    int64_t last_yield_us_ = 0;
    bool loaded_ = false;
    Function function_ = kNone;

    // Core registers saved by Load: R0-R12, LR, PC, xPSR, MSP, PSP, CONTROL etc.
    static constexpr uint8_t kSavedRegisters[] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10,
                                                  11, 12, 14, 15, 16, 17, 18, 20};
    uint32_t saved_[sizeof(kSavedRegisters)] = {};
    uint32_t saved_demcr_ = 0;
};

#endif // FLM_FLASH_H
