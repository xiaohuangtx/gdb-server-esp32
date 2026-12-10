#ifndef FLM_H
#define FLM_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

/**
 * CMSIS flash algorithms (.FLM, an Arm ELF file) and the record the debugger
 * stores for one (POST /api/flm). Ported from tools/skill/scripts/flm.py
 * (parse_flm, build_record), which matches the admin page's parseFlm /
 * buildFlmRecord; the format is FlmRecordHeader in main/debug/flm_store.h.
 */
namespace flm {

constexpr uint32_t kNoEntry = 0xFFFFFFFF;

struct Algorithm {
    std::string device;  // FlashDevice's description, e.g. "STM32F10x 512kB Flash"
    uint32_t start = 0;  // Flash start address and size
    uint32_t size = 0;
    uint32_t page = 0;   // Programming page size
    uint32_t empty = 0;  // Value of erased bytes
    uint32_t to_prog = 0;
    uint32_t to_erase = 0;
    std::vector<std::pair<uint32_t, uint32_t>> sectors;  // (size, offset from start)
    std::vector<uint8_t> image;  // Code and data, linked at 0
    uint32_t static_base = 0;
    uint32_t init = kNoEntry;
    uint32_t uninit = kNoEntry;
    uint32_t erase_chip = kNoEntry;
    uint32_t erase_sector = kNoEntry;
    uint32_t program_page = kNoEntry;
    uint32_t required_ram = 0;  // RAM the debugger needs to run it
};

// .FLM -> algorithm. false: *error says why (in the language, see i18n).
bool Parse(const std::vector<uint8_t>& data, size_t language, Algorithm* out, std::string* error);

// The record the debugger stores; name is cut to 63 bytes (whole characters)
std::vector<uint8_t> BuildRecord(const Algorithm& algorithm, const std::string& name, uint32_t ram_start,
                                 uint32_t ram_size);

// RAM to run an algorithm: BKPT area + code + one page of data + the stack
uint32_t RequiredRam(size_t image_size, uint32_t page_size);

// UTF-8 text cut to at most limit bytes, without splitting a character
std::string CutUtf8(const std::string& text, size_t limit);

// e.g. "16 KB x 4, 64 KB, 128 KB x 7" (as the debugger's DescribeSectors)
std::string DescribeSectors(const Algorithm& algorithm);
// "512 KB", "1 MB", "3000 B"
std::string SizeText(uint32_t size);

} // namespace flm

#endif // FLM_H
