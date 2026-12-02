#ifndef STM32_FLASH_H
#define STM32_FLASH_H

#include "flash_driver.h"
#include "dap.h"

#include <memory>

/**
 * STM32F0 / F1 / F3 flash (and the GD32 chips compatible with them): the
 * flash controller at 0x40022000, halfword programming, 1 or 2 KB pages.
 * Only the first bank of the 768 KB / 1 MB STM32F1 (XL density) chips.
 */
class Stm32Flash : public FlashDriver {
public:
    // nullptr if the chip is not one of these. cpuid: CortexM::GetCpuid()
    static std::unique_ptr<FlashDriver> Detect(Dap& dap, uint32_t cpuid);
    // Family name (e.g. "STM32F07x") of a chip Detect knows, "" otherwise
    static std::string Identify(Dap& dap, uint32_t cpuid);

    std::string GetName() const override { return name_; }
    uint32_t GetStart() const override { return 0x08000000; }
    uint32_t GetSize() const override { return size_; }
    std::vector<FlashRegion> GetRegions() const override { return {{GetStart(), size_, page_size_}}; }
    uint32_t GetWriteSize() const override { return 2; }

    bool Erase(uint32_t addr, uint32_t length) override;
    bool Program(uint32_t addr, const uint8_t* data, size_t length) override;
    bool Finish() override;

private:
    Stm32Flash(Dap& dap, const std::string& name, uint32_t size, uint32_t page_size)
        : dap_(dap), name_(name), size_(size), page_size_(page_size) {}

    bool Unlock();
    // Waits for BSY to clear, then checks and clears the error flags
    bool WaitReady(int timeout_ms);
    bool ProgramChunk(uint32_t addr, const uint16_t* data, size_t count);

    Dap& dap_;
    std::string name_;
    uint32_t size_;
    uint32_t page_size_;
};

#endif // STM32_FLASH_H
