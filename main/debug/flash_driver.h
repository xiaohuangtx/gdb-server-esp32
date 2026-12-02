#ifndef FLASH_DRIVER_H
#define FLASH_DRIVER_H

#include <cstddef>
#include <cstdint>
#include <string>

/**
 * Programs the internal flash of one chip family through the debug port.
 * The core must be halted. Erase and Program take ranges inside the flash;
 * Erase ranges are aligned to the page size. Finish locks the flash again.
 */
class FlashDriver {
public:
    virtual ~FlashDriver() = default;

    // e.g. "STM32F07x"
    virtual std::string GetName() const = 0;
    virtual uint32_t GetStart() const = 0;
    virtual uint32_t GetSize() const = 0;
    virtual uint32_t GetPageSize() const = 0;
    // Programming unit: Program lengths and addresses are multiples of it
    virtual uint32_t GetWriteSize() const = 0;

    virtual bool Erase(uint32_t addr, uint32_t length) = 0;
    virtual bool Program(uint32_t addr, const uint8_t* data, size_t length) = 0;
    virtual bool Finish() = 0;
};

#endif // FLASH_DRIVER_H
