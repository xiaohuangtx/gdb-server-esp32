#ifndef STM32_FLASH_H
#define STM32_FLASH_H

#include "flash_driver.h"
#include "dap.h"
#include "cortex_m.h"
#include "ram_stub.h"

#include <memory>
#include <vector>

/**
 * Internal flash of the STM32 (and the compatibles that report the same
 * DEV_ID), three kinds of flash controller:
 *
 *   F1: STM32F0 / F1 / F3, 0x40022000, halfwords, 1 or 2 KB pages. Only the
 *       first bank of the 768 KB / 1 MB STM32F1 (XL density).
 *   F4: STM32F2 / F4 / F7, 0x40023C00, words (PSIZE x32, 2.7 V and up),
 *       16 to 256 KB sectors, one or two banks (not the STM32F76x/77x in
 *       dual bank mode).
 *   L4: STM32L4 / L4+ / G0 / G4 / C0, 0x40022000, double words, 2 to 8 KB
 *       pages, one or two banks (not the STM32G47x/48x with less than 512 KB
 *       in dual bank mode: its banks are apart).
 *
 * Erasing is done through the debug port. Programming runs a small loop in
 * the target RAM (RamStub) and streams the data to it; on the F1 kind the
 * old way (halfwords written through the debug port) is kept as a fallback
 * for when the loop cannot run.
 */
class Stm32Flash : public FlashDriver {
public:
    // nullptr if the chip is not one of these
    static std::unique_ptr<FlashDriver> Detect(Dap& dap, CortexM& core);
    // Family name (e.g. "STM32F07x") of an STM32F0 / F1 / F3 (the F1 kind),
    // "" for any other chip. cpuid: CortexM::GetCpuid()
    static std::string Identify(Dap& dap, uint32_t cpuid);

    std::string GetName() const override { return name_; }
    uint32_t GetStart() const override { return kFlashStart; }
    uint32_t GetSize() const override { return size_; }
    std::vector<FlashRegion> GetRegions() const override { return regions_; }
    uint32_t GetWriteSize() const override;

    bool Erase(uint32_t addr, uint32_t length) override;
    bool Program(uint32_t addr, const uint8_t* data, size_t length) override;
    bool Finish() override;

    struct Family;
    // An erase unit: where it is and what selects it (FLASH_AR on the F1
    // kind, the CR bits else)
    struct EraseUnit {
        uint32_t start;
        uint32_t size;
        uint32_t select;
    };

private:
    static constexpr uint32_t kFlashStart = 0x08000000;

    Stm32Flash(Dap& dap, CortexM& core, const Family& family, const std::string& name, uint32_t size);

    // Works out the sectors (and banks, from the option bytes). False if
    // this chip cannot be supported.
    bool Setup();
    bool LocateEraseUnit(uint32_t addr, EraseUnit* unit) const;
    uint32_t Reg(uint32_t offset) const;
    bool Unlock();
    bool ClearFlags();
    // Waits for the busy bits to clear, then checks and clears the error
    // flags. addr: for the message.
    // Waits while busy and clears the flags; check_errors: fails on error flags
    bool WaitReady(int timeout_ms, uint32_t addr = kFlashStart, bool check_errors = true);
    void LogError(uint32_t sr, uint32_t addr) const;
    // Instruction / data caches (ART) of the F4 and L4 kinds: they may hold
    // what the flash read before it was erased or programmed
    bool FlushCaches();
    void UpdateEmptyFlag();
    bool Verify(uint32_t addr, const uint8_t* data, size_t length);
    bool ProgramWithStub(uint32_t addr, const uint8_t* data, size_t length, bool* fall_back);
    // F1 kind, without the RAM loop
    bool ProgramDirect(uint32_t addr, const uint8_t* data, size_t length);
    bool ProgramChunk(uint32_t addr, const uint16_t* data, size_t count);

    Dap& dap_;
    CortexM& core_;
    const Family& family_;
    std::string name_;
    uint32_t size_;
    uint32_t page_size_ = 0;       // F1 and L4 kinds
    bool dual_bank_ = false;
    uint32_t bank_pages_ = 0;      // L4 kind in dual bank mode: pages of a bank
    std::vector<EraseUnit> sectors_;  // F4 kind
    std::vector<FlashRegion> regions_;
    RamStub stub_;
    bool stub_usable_ = true;
};

#endif // STM32_FLASH_H
