#ifndef STM32_PROTECT_H
#define STM32_PROTECT_H

#include "dap.h"
#include "cortex_m.h"

#include <cstdint>
#include <string>

/**
 * Read protection (RDP) of the chips Stm32Flash knows: STM32F0 / F1 / F3 and
 * the compatibles that report the same DEV_ID (APM32, GD32, ...). They share
 * the flash controller at 0x40022000 and the option bytes at 0x1FFFF800
 * (RDP, USER, DATA0, DATA1, WRP0..3, each a byte and its complement).
 * Nothing is written to any other chip.
 *
 * Removing the protection erases the whole flash: the chip does it itself.
 * RDP is only ever written as 0xAA / 0xA5 (no protection) or kProtectValue
 * (Level 1), never 0xCC (Level 2, permanent). An interrupted write cannot
 * end up as 0xCC either: programming only clears bits, and all three values
 * keep bit 5, which 0xCC has cleared.
 */
class Stm32Protection {
public:
    struct Info {
        bool supported = false;
        std::string family;      // e.g. "STM32F07x"
        bool genuine_st = false; // ROM table made by ST, not a compatible
        bool f1 = false;         // STM32F1 layout of FLASH_OBR, no OBL_LAUNCH
        int level = -1;          // 0, 1, 2; -1 if not known
        // "No protection" value most likely right for this chip: 0xAA for
        // STM32 and STM32F0 compatibles (APM32F0), 0xA5 for STM32F1
        // compatibles (GD32F10x, APM32F1)
        uint8_t unlock_value = 0xAA;
        // 96-bit unique ID in hex, "" if not readable
        std::string uid;
    };

    // Level 1 for the STM32 (anything but 0xAA / 0xCC) and for the
    // compatibles that use 0xA5
    static constexpr uint8_t kProtectValue = 0xBB;

    // chip: FlmStore::ReadSignature (CPUID, ROM table)
    static Info Read(Dap& dap, uint32_t cpuid, uint32_t rom_id);

    // Writes value (0xAA or 0xA5) as RDP after erasing the option bytes,
    // and the previous USER and DATA0 / DATA1 back. Write protection (WRP)
    // ends up off. On F0 / F3 the option bytes are then reloaded, which
    // resets the target and drops the debug connection (*reloaded = true);
    // on F1 that takes a power cycle. "" on success.
    static std::string Unlock(Dap& dap, CortexM& core, const Info& info, uint8_t value, bool* reloaded);
    // Sets Level 1 (kProtectValue), keeping USER, DATA and WRP. Reloads as
    // Unlock does. With a debugger connected the protected chip cannot run
    // from its flash: it does after a power cycle.
    static std::string Protect(Dap& dap, CortexM& core, const Info& info, bool* reloaded);

private:
    // Erases the option bytes and writes rdp and those of the others that
    // are kept, then reloads them (F0 / F3)
    static std::string Rewrite(Dap& dap, CortexM& core, const Info& info, uint8_t rdp, bool keep_wrp, bool* reloaded);
};

#endif // STM32_PROTECT_H
