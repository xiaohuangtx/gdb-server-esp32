#ifndef FLASH_LOADER_H
#define FLASH_LOADER_H

#include "flash_driver.h"
#include "flash_programmer.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <utility>
#include <vector>

class Dap;

/**
 * Programs what GDB "load" sends (vFlashErase, vFlashWrite, vFlashDone), or
 * the admin page with incremental programming on, through a FlashDriver.
 * The core must be halted.
 *
 * Incremental (the default): sectors GDB asks to erase are not erased right
 * away. The data written to each of them is collected, then compared with
 * what the flash already holds (the data, the erased value elsewhere in the
 * sector). A sector that already holds it is left alone; only the others are
 * erased and programmed. Loading the same or a slightly changed image again
 * then mostly reads instead of erasing and programming.
 *
 * Data is expected in ascending address order, as GDB sends it. A sector is
 * compared once data for another one arrives, and at Finish. Sectors too
 * large to collect in memory are erased and programmed as they come.
 *
 * Not incremental: Erase erases right away, as GDB asks.
 */
class FlashLoader {
public:
    FlashLoader(FlashDriver& flash, Dap& dap, bool incremental);
    ~FlashLoader();
    FlashLoader(const FlashLoader&) = delete;
    FlashLoader& operator=(const FlashLoader&) = delete;

    bool Erase(uint32_t addr, uint32_t length);
    bool Write(uint32_t addr, const uint8_t* data, size_t length);
    // Handles what is left and ends the programming (FlashDriver::Finish)
    bool Finish();
    // Ends the programming, leaving what is left undone
    void Abort();

    struct Stats {
        size_t received = 0;    // Bytes from GDB
        size_t programmed = 0;  // Bytes programmed
        size_t skipped = 0;     // Bytes in sectors left alone (incremental only)
        // Incremental only
        int sectors = 0;    // Sectors GDB asked to erase
        int unchanged = 0;  // Of those, left alone: they already held the data
    };
    const Stats& GetStats() const { return stats_; }

    // Called whenever GetHandled grew, for showing progress. Large sectors
    // are then programmed in pieces.
    void SetProgressCallback(std::function<void()> callback) { progress_callback_ = std::move(callback); }
    // Bytes received that are in the flash: programmed, or there already
    size_t GetHandled() const;

private:
    struct Sector {
        uint32_t start;
        uint32_t size;
    };

    bool LocateSector(uint32_t addr, Sector* sector) const;
    // Starts collecting the data of the sector; false if there is no memory for it
    bool OpenSector(const Sector& sector);
    // Compares the collected data with the flash, erases and programs the sector if it differs
    bool CloseSector();
    bool EraseSector(const Sector& sector);
    // Whether the flash holds data (nullptr: only the erased value) at addr.
    // 1 same, 0 different (or not readable), -1 link error.
    int Compare(uint32_t addr, const uint8_t* data, uint32_t length);
    void ReportProgress() const {
        if (progress_callback_) {
            progress_callback_();
        }
    }

    FlashDriver& flash_;
    Dap& dap_;
    bool incremental_;
    std::vector<FlashRegion> regions_;
    FlashProgrammer programmer_;
    // Sectors GDB asked to erase that are not erased (nor compared) yet: start -> size
    std::map<uint32_t, uint32_t> pending_;

    // Sector whose data is being collected
    bool open_ = false;
    Sector sector_ = {0, 0};
    uint8_t* sector_data_ = nullptr;  // sector_capacity_ bytes, reused for every sector
    size_t sector_capacity_ = 0;
    std::vector<FlashSpan> sector_spans_;  // What was written to it, ascending

    Stats stats_;
    std::function<void()> progress_callback_;
    // Flash read per piece when comparing
    static constexpr uint32_t kCompareChunk = 1024;
    uint8_t compare_chunk_[kCompareChunk];
};

#endif // FLASH_LOADER_H
