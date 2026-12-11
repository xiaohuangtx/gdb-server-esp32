#ifndef FLM_STORE_H
#define FLM_STORE_H

#include "dap.h"
#include "flash_driver.h"

#include <esp_partition.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

/*
 * A flash algorithm from a CMSIS-Pack (.FLM), as the admin page extracts it
 * from the ELF file: this header, the rules, the sector table, then the
 * algorithm image (code and data, linked at 0). All little endian.
 *
 * Version 1 had a single rule in the header (legacy_match_*) and no rule
 * table; it is converted when read.
 */
static constexpr uint32_t kFlmRecordMagic = 0x414D4C46;  // "FLMA"
static constexpr uint32_t kFlmRecordVersion = 2;
static constexpr uint32_t kFlmNoEntry = 0xFFFFFFFF;
static constexpr uint32_t kFlmMaxRules = 16;

struct FlmRecordHeader {
    uint32_t magic;
    uint32_t version;
    char name[64];                // Shown on the admin page, UTF-8, NUL terminated
    char device[64];              // FlashDevice.DevName
    uint32_t ram_start;           // Target RAM the algorithm runs in
    uint32_t ram_size;
    uint32_t legacy_match_addr;   // Version 1 only, 0 in version 2
    uint32_t legacy_match_mask;
    uint32_t legacy_match_value;
    uint32_t flash_start;         // FlashDevice.DevAdr
    uint32_t flash_size;          // szDev
    uint32_t page_size;           // szPage, the ProgramPage unit
    uint32_t erased_value;        // valEmpty
    uint32_t program_timeout_ms;  // toProg
    uint32_t erase_timeout_ms;    // toErase
    uint32_t image_size;
    uint32_t static_base;         // Offset in the image (R9)
    uint32_t entry_init;          // Offsets in the image, kFlmNoEntry if missing
    uint32_t entry_uninit;
    uint32_t entry_erase_chip;
    uint32_t entry_erase_sector;
    uint32_t entry_program_page;
    uint32_t sector_count;
    uint32_t rule_count;          // Version 2
    uint32_t reserved[10];
};
static_assert(sizeof(FlmRecordHeader) == 256, "FlmRecordHeader must match the admin page");

/*
 * Which chips an algorithm is for. A chip matches a rule when every part
 * of it that is set matches (0 = any); an algorithm is for every chip that
 * matches one of its rules.
 *
 * The signature of a chip (FlmStore::ReadSignature) has the same form, so it
 * can be stored as a rule as it is.
 */
struct FlmRule {
    uint32_t cpuid;   // CPUID & kFlmCpuidMask
    uint32_t rom_id;  // ROM table: JEP106 continuation << 24 | JEP106 ID << 16 | part number
    uint32_t addr;    // (*addr & mask) == value, e.g. DBGMCU_IDCODE
    uint32_t mask;
    uint32_t value;

    bool operator==(const FlmRule& other) const {
        return cpuid == other.cpuid && rom_id == other.rom_id && addr == other.addr && mask == other.mask &&
               value == other.value;
    }
};
static_assert(sizeof(FlmRule) == 20, "FlmRule must match the admin page");
// Implementer, architecture, part number: not variant and revision, which
// change between steppings of the same chip
static constexpr uint32_t kFlmCpuidMask = 0xFF0FFFF0;

// FlashDevice.sectors: sectors of `size` from `offset` (relative to flash_start)
// up to the next entry
struct FlmSector {
    uint32_t size;
    uint32_t offset;
};

/*
 * Where the algorithm goes in the target RAM:
 *   ram_start    BKPT, the return address of every call
 *   code         image, kFlmCodeOffset from ram_start
 *   buffer       one page of data for ProgramPage, 8-aligned
 *   ...          stack (at least kFlmMinStack), down from the end of the RAM
 */
static constexpr uint32_t kFlmCodeOffset = 32;
static constexpr uint32_t kFlmMinStack = 256;

struct FlmLayout {
    uint32_t bkpt;
    uint32_t code;
    uint32_t buffer;
    uint32_t stack_top;
};

// A record split up. Points into the record it was made from.
struct FlmRecordView {
    FlmRecordHeader header;
    const FlmRule* rules;
    const FlmSector* sectors;
    const uint8_t* image;
};

// The values the admin page can change after uploading
struct FlmSettings {
    std::string name;
    uint32_t ram_start = 0;
    uint32_t ram_size = 0;
    std::vector<FlmRule> rules;
};

struct FlmInfo {
    int id = -1;
    std::string device;
    FlmSettings settings;
    uint32_t flash_start = 0;
    uint32_t flash_size = 0;
    uint32_t page_size = 0;
    uint32_t image_size = 0;
    uint32_t image_crc = 0;     // CRC-32 of the image (as zlib), to tell builds apart
    // CRC-32 of everything that makes the algorithm what it is: the header
    // from flash_start to sector_count, then the sectors and the image as in
    // the record. Not the name, device name, RAM or rules (compared apart or
    // changeable). The tools compute it from the record they would upload.
    uint32_t algo_crc = 0;
    uint32_t required_ram = 0;  // For ram_start as it is
    std::vector<FlashRegion> regions;
};

/**
 * Uploaded flash algorithms, kept in the "flm" data partition: one slot of
 * kSlotSize each (a small slot header with a CRC, then the record), so
 * that adding or removing one never touches the others.
 *
 * Which one a target uses (see Probe::DetectFlash):
 *   1. the forced one, if set
 *   2. the one the chip is bound to (a rule with its whole signature), else
 *      the first with a rule that matches the chip
 *   3. the default one, if the user set one (SetDefault)
 *   4. the built-in driver
 *   5. the first without rules
 * Steps 3 and 5 only take one whose flash and RAM can be read on the chip.
 *
 * Thread-safe.
 */
class FlmStore {
public:
    static FlmStore& GetInstance() {
        static FlmStore instance;
        return instance;
    }
    FlmStore(const FlmStore&) = delete;
    FlmStore& operator=(const FlmStore&) = delete;

    static constexpr size_t kSlotSize = 64 * 1024;
    static constexpr size_t kSlotHeaderSize = 16;
    static constexpr size_t kMaxRecordSize = kSlotSize - kSlotHeaderSize;

    // Whether the partition table has the "flm" partition
    bool IsAvailable();
    int GetCapacity();

    std::vector<FlmInfo> List();
    // record: as built by the admin page. "" on success, else the error.
    std::string Add(const uint8_t* record, size_t length, int* id);
    std::string Update(int id, const FlmSettings& settings);
    // Adds the chip (a signature) to the rules of id and removes the same
    // rule from every other algorithm, so that the chip uses id from now on.
    // moved_from: names of those algorithms.
    std::string Bind(int id, const FlmRule& chip, std::vector<std::string>* moved_from);
    std::string Remove(int id);
    // -1: none
    int GetForced();
    std::string SetForced(int id);
    int GetDefault();
    std::string SetDefault(int id);

    // For the connected chip, steps 1 and 2 above, or with fallback steps 3
    // and 5. -1 if none.
    int Select(Dap& dap, const FlmRule& chip, bool fallback);
    // Step 3 above: the default the user set, if it suits the chip; -1 if not
    int SelectDefault(Dap& dap);
    // The whole record, checked and in the current version
    bool Read(int id, std::vector<uint8_t>* record);

    // What identifies the connected chip. cpuid: CortexM::GetCpuid().
    static FlmRule ReadSignature(Dap& dap, uint32_t cpuid);
    // "" if the record is usable
    static std::string Validate(const uint8_t* record, size_t length);
    // record: validated
    static FlmRecordView View(const uint8_t* record);
    static bool GetLayout(const FlmRecordHeader& header, FlmLayout* layout);
    // RAM the algorithm needs at least, for an 8-aligned ram_start
    static uint32_t GetRequiredRam(const FlmRecordHeader& header);
    static std::vector<FlashRegion> GetRegions(const FlmRecordHeader& header, const FlmSector* sectors);

private:
    FlmStore() = default;

    struct SlotHeader {
        uint32_t magic;
        uint32_t length;  // Of the record
        uint32_t crc;     // Of the record
        uint32_t reserved;
    };
    static_assert(sizeof(SlotHeader) == kSlotHeaderSize, "slot header size");

    // Caller holds mutex_
    const esp_partition_t* GetPartition();
    void LoadCache();
    bool ReadSlot(int id, std::vector<uint8_t>* record);
    std::string WriteSlot(int id, const uint8_t* record, size_t length);
    std::string UpdateLocked(int id, const FlmSettings& settings);
    int FindCached(int id);
    // Whether the chip has memory where the algorithm expects its flash and RAM
    bool IsPlausible(Dap& dap, const FlmInfo& info);

    std::mutex mutex_;
    const esp_partition_t* partition_ = nullptr;
    bool searched_ = false;
    bool cache_valid_ = false;
    std::vector<FlmInfo> cache_;  // In slot order
};

#endif // FLM_STORE_H
