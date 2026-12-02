#ifndef FLASH_PROGRAMMER_H
#define FLASH_PROGRAMMER_H

#include "flash_driver.h"

#include <cstddef>
#include <cstdint>
#include <vector>

struct FlashSpan {
    uint32_t addr;
    uint32_t length;
};

/**
 * Programs data into the flash through a FlashDriver as it comes in: buffers
 * it into whole write units, and fills up a gap inside a unit (e.g. between
 * two segments on the same page) with the erased value, so that each unit
 * is programmed once. The core must be halted.
 *
 * Erase first, then Write in ascending address order, then Finish (or
 * Abort after a failure).
 */
class FlashProgrammer {
public:
    explicit FlashProgrammer(FlashDriver& flash) : flash_(flash) {}

    // Whether the span is inside the flash
    bool Contains(uint32_t addr, uint32_t length) const;
    // Erases every sector the spans touch, each one once
    bool Erase(const std::vector<FlashSpan>& spans);
    bool EraseAll();
    bool Write(uint32_t addr, const uint8_t* data, size_t length);
    // Programs what is still buffered and ends the programming
    // (FlashDriver::Finish)
    bool Finish();
    // Ends the programming without programming what is buffered
    void Abort();

private:
    // all: also a partial unit at the end, filled up
    bool Flush(bool all);

    FlashDriver& flash_;
    std::vector<uint8_t> buffer_;
    uint32_t buffer_addr_ = 0;  // Start of a write unit
};

#endif // FLASH_PROGRAMMER_H
