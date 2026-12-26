#ifndef FLASH_DRIVER_H
#define FLASH_DRIVER_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// Part of the flash made of equal sectors (erase units)
struct FlashRegion {
    uint32_t start;
    uint32_t size;
    uint32_t sector_size;
};

/**
 * Programs the internal flash of one chip family through the debug port.
 * The core must be halted. Erase and Program take ranges inside the flash;
 * Erase ranges are aligned to the sectors. Finish ends the programming
 * (locks the flash again, restores the core).
 */
class FlashDriver {
public:
    virtual ~FlashDriver() = default;

    // e.g. "STM32F07x"
    virtual std::string GetName() const = 0;
    virtual uint32_t GetStart() const = 0;
    virtual uint32_t GetSize() const = 0;
    // Sectors from GetStart() up to the end, in address order
    virtual std::vector<FlashRegion> GetRegions() const = 0;
    // Programming unit: Program lengths and addresses are multiples of it
    virtual uint32_t GetWriteSize() const = 0;
    // Value of erased bytes, also used to fill up partial write units
    virtual uint8_t GetErasedValue() const { return 0xFF; }
    // How much of it, from GetStart(), the debug port can read: less when one
    // algorithm covers several sizes and this chip is a smaller one. Only for
    // showing and for erasing everything; GDB and programming use GetSize().
    virtual uint32_t GetReadableSize() const { return GetSize(); }

    virtual bool Erase(uint32_t addr, uint32_t length) = 0;
    virtual bool Program(uint32_t addr, const uint8_t* data, size_t length) = 0;
    virtual bool Finish() = 0;

    // Called by Erase after each sector, for showing progress; not when the
    // whole chip is erased in one go. nullptr: nobody.
    void SetEraseCallback(std::function<void()> callback) { erase_callback_ = std::move(callback); }

protected:
    void OnSectorErased() const {
        if (erase_callback_) {
            erase_callback_();
        }
    }

private:
    std::function<void()> erase_callback_;
};

// e.g. "1 KB" or "16 KB x 4, 64 KB, 128 KB x 7"
std::string DescribeSectors(const std::vector<FlashRegion>& regions);

// The sector addr is in: [*start, *end). False if addr is not in the flash.
bool FindSector(const std::vector<FlashRegion>& regions, uint32_t addr, uint64_t* start, uint64_t* end);

#endif // FLASH_DRIVER_H
