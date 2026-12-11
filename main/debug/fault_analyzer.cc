#include "fault_analyzer.h"
#include "probe.h"

#include <esp_timer.h>

#include <cstdio>

// System control block
static constexpr uint32_t kIcsr = 0xE000ED04;
static constexpr uint32_t kVtor = 0xE000ED08;
static constexpr uint32_t kCfsr = 0xE000ED28;  // Then HFSR, DFSR, MMFAR, BFAR

// ICSR
static constexpr uint32_t kVectActive = 0x1FF;
// DHCSR
static constexpr uint32_t kSLockup = 1 << 19;
// xPSR
static constexpr uint32_t kIpsrMask = 0x1FF;
static constexpr uint32_t kXpsrPadded = 1 << 9;  // 4 bytes of padding above the frame
static constexpr uint32_t kXpsrThumb = 1 << 24;
// CFSR
static constexpr uint32_t kMStkErr = 1 << 4;
static constexpr uint32_t kMmarValid = 1 << 7;
static constexpr uint32_t kStkErr = 1 << 12;
static constexpr uint32_t kBfarValid = 1 << 15;
static constexpr uint32_t kUnalignedBit = 1 << 24;
// EXC_RETURN
static constexpr uint32_t kExcReturnPsp = 1 << 2;
static constexpr uint32_t kExcReturnBasicFrame = 1 << 4;  // FType: no FPU registers

static constexpr uint32_t kBasicFrameSize = 0x20;
static constexpr uint32_t kFpuFrameSize = 0x68;
// How far up the main stack to look for the EXC_RETURN a handler pushed
static constexpr int kExcReturnSearchWords = 16;

// Start of the SRAM region; below it is the code region (flash, ROM)
static constexpr uint32_t kSramStart = 0x20000000;

// Where code cannot run (peripherals, devices, system), and where reading
// memory may have side effects (peripheral registers): not read to probe it
static bool IsDeviceRegion(uint32_t addr) {
    return (addr >= 0x40000000 && addr < 0x60000000) || addr >= 0xA0000000;
}

// Bit 1 is reserved, 0 on v6-M, v7-M and v8-M: rules out 0xFFFFFFFF (stack
// fill, erased flash) when the stack is searched for one
static bool IsExcReturn(uint32_t value) {
    return (value & 0xFFFFFF82) == 0xFFFFFF80;
}

static bool IsThumb32(uint16_t first) {
    return (first & 0xF800) >= 0xE800;
}

// The 32-bit instructions of ARMv6-M: BL, MSR, MRS, DMB / DSB / ISB, UDF.W
static bool IsV6mThumb32(uint16_t hw1, uint16_t hw2) {
    return ((hw1 & 0xF800) == 0xF000 && (hw2 & 0xD000) == 0xD000) ||
           ((hw1 & 0xFFE0) == 0xF380 && (hw2 & 0xD000) == 0x8000) ||
           (hw1 == 0xF3EF && (hw2 & 0xD000) == 0x8000) ||
           (hw1 == 0xF3BF && (hw2 & 0xFF00) == 0x8F00) ||
           ((hw1 & 0xFFF0) == 0xF7F0 && (hw2 & 0xF000) == 0xA000);
}

static bool IsUdf(uint16_t hw1, uint16_t hw2, bool thumb32) {
    return thumb32 ? (hw1 & 0xFFF0) == 0xF7F0 && (hw2 & 0xF000) == 0xA000 : (hw1 & 0xFF00) == 0xDE00;
}

struct FindingText {
    const char* key;
    const char* text;
    // With the address, if known: a format with one %08lx
    const char* with_address;
};

// In the order of FaultFinding
static const FindingText kFindingTexts[] = {
    {"lockup", "Core locked up: a fault in the HardFault handler or NMI, or a bad vector table at reset", nullptr},
    {"iaccviol", "MPU: instruction fetch from a no-execute or protected region", nullptr},
    {"daccviol", "MPU: data access not allowed", "MPU: data access to 0x%08lx not allowed"},
    {"munstkerr", "MPU fault while unstacking on exception return", nullptr},
    {"mstkerr", "MPU fault while stacking on exception entry (stack overflow?)", nullptr},
    {"mlsperr", "MPU fault while saving the FPU state lazily", nullptr},
    {"ibuserr", "Bus error on instruction fetch", nullptr},
    {"preciserr", "Precise data bus error", "Precise data bus error at 0x%08lx"},
    {"impreciserr", "Imprecise data bus error: the stacked PC is past the store that failed", nullptr},
    {"unstkerr", "Bus error while unstacking on exception return", nullptr},
    {"stkerr", "Bus error while stacking on exception entry (stack overflow?), the stacked frame is unreliable", nullptr},
    {"lsperr", "Bus error while saving the FPU state lazily", nullptr},
    {"undefinstr", "Undefined instruction", nullptr},
    {"invstate", "Invalid state: executed with the Thumb bit clear", nullptr},
    {"invpc", "Invalid EXC_RETURN or PC on exception return (corrupted stack?)", nullptr},
    {"nocp", "Coprocessor instruction with the coprocessor off (FPU not enabled in CPACR?)", nullptr},
    {"stkof", "Stack limit overflow (MSPLIM / PSPLIM)", nullptr},
    {"unaligned", "Unaligned access trapped", nullptr},
    {"divbyzero", "Division by zero", nullptr},
    {"vecttbl", "Bus error reading the vector table", nullptr},
    {"forced", "Escalated to HardFault: the handler of the original fault is disabled or could not run", nullptr},
    {"debugevt", "Debug event while not halting (BKPT with no debugger?)", nullptr},
    {"null_call", "Call through a NULL function pointer", nullptr},
    {"thumb_clear", "Branch to an even address (Thumb bit clear): bad function pointer, or a vector without bit 0 set",
     "Branch to the even address 0x%08lx (Thumb bit clear): bad function pointer, or a vector without bit 0 set"},
    {"pc_xn", "PC is in a region that cannot execute code: jump to a wrong address",
     "PC 0x%08lx is in a region that cannot execute code: jump to a wrong address"},
    {"pc_no_memory", "PC points to no memory: jump to a wrong address (corrupted function pointer or stack?)",
     "PC 0x%08lx points to no memory: jump to a wrong address (corrupted function pointer or stack?)"},
    {"wrong_arch", "Instruction does not exist on this core: code built for another Cortex-M?",
     "Instruction 0x%08lx does not exist on this core: code built for another Cortex-M?"},
    {"udf", "UDF instruction (e.g. __builtin_trap())", nullptr},
    {"unaligned_access", "Unaligned access", nullptr},  // Formatted in Format()
    {"no_memory_access", "Access to an address with no memory (NULL or wild pointer?)",
     "Access to 0x%08lx: no memory there (NULL or wild pointer?)"},
    {"peripheral_access", "Access in the peripheral region: a reserved address, or a peripheral whose clock is off",
     "Access to 0x%08lx in the peripheral region: a reserved address, or a peripheral whose clock is off"},
    {"read_only_write", "Write to read-only memory?",
     "Write to 0x%08lx, which can be read: read-only memory (flash written directly?)"},
    {"frame_unreadable", "Stack frame cannot be read (stack overflow?)",
     "Stack frame at 0x%08lx cannot be read (stack overflow?)"},
    {"frame_not_found", "Stack frame not found: the handler already changed LR and the stack", nullptr},
    {"not_at_entry",
     "Halted after the handler started: registers may have changed since the fault "
     "(with GDB connected, \"monitor faultcatch on\" halts at the fault itself)", nullptr},
    {"bad_initial_sp", "Initial SP in the vector table is invalid", "Initial SP in the vector table is invalid: 0x%08lx"},
    {"bad_vector", "Invalid vector", nullptr},  // Formatted in Format()
    {"bad_vector_table", "Vector table cannot be read", "Vector table at 0x%08lx cannot be read"},
    {"no_fault", "The core is not in a fault handler", nullptr},
    {"stale_flags", "Fault status flags left from an earlier fault", nullptr},
};
static_assert(sizeof(kFindingTexts) / sizeof(kFindingTexts[0]) == (size_t)FaultFinding::kStaleFlags + 1,
              "kFindingTexts must match FaultFinding");

struct StatusBit {
    bool hfsr;  // Else CFSR
    uint32_t mask;
    FaultFinding finding;
};

static const StatusBit kStatusBits[] = {
    {false, 1 << 0, FaultFinding::kIaccViol},
    {false, 1 << 1, FaultFinding::kDaccViol},
    {false, 1 << 3, FaultFinding::kMUnstkErr},
    {false, 1 << 4, FaultFinding::kMStkErr},
    {false, 1 << 5, FaultFinding::kMLspErr},
    {false, 1 << 8, FaultFinding::kIBusErr},
    {false, 1 << 9, FaultFinding::kPreciseErr},
    {false, 1 << 10, FaultFinding::kImpreciseErr},
    {false, 1 << 11, FaultFinding::kUnstkErr},
    {false, 1 << 12, FaultFinding::kStkErr},
    {false, 1 << 13, FaultFinding::kLspErr},
    {false, 1 << 16, FaultFinding::kUndefInstr},
    {false, 1 << 17, FaultFinding::kInvState},
    {false, 1 << 18, FaultFinding::kInvPc},
    {false, 1 << 19, FaultFinding::kNoCp},
    {false, 1 << 20, FaultFinding::kStkOf},
    {false, 1 << 24, FaultFinding::kUnaligned},
    {false, 1 << 25, FaultFinding::kDivByZero},
    {true, 1 << 1, FaultFinding::kVectTbl},
    {true, 1 << 30, FaultFinding::kForced},
    {true, 1u << 31, FaultFinding::kDebugEvt},
};
static constexpr uint32_t kCfsrBits = 0x031F3F3B;
static constexpr uint32_t kHfsrBits = 0xC0000002;

namespace {

// Registers of the faulting code known for decoding its instruction
struct Registers {
    uint32_t value[16] = {};
    uint16_t known = 0;  // Bit n: value[n] is known

    void Set(int n, uint32_t v) {
        value[n] = v;
        known |= 1 << n;
    }
    bool Has(int n) const { return known & (1 << n); }
};

// Memory accessed by a load / store instruction
struct Access {
    bool valid = false;
    uint32_t address = 0;
    uint32_t size = 0;    // Of each element, the alignment it needs
    uint32_t length = 0;  // In total
    bool write = false;
};

// One analysis
struct Context {
    Dap& dap;
    CortexM& core;
    FaultReport& report;
    bool lost = false;  // The target could not be reached

    // Memory that may not exist. False if not read; on a lost connection
    // (not a FAULT) lost is set too.
    bool TryRead(uint32_t addr, void* data, size_t length) {
        if (lost) {
            return false;
        }
        if (dap.ReadMemory(addr, static_cast<uint8_t*>(data), length)) {
            return true;
        }
        if (!dap.LastFailedWithFault()) {
            lost = true;
        }
        return false;
    }
    void Add(FaultFinding code) { report.findings.push_back({code}); }
    void Add(FaultFinding code, uint32_t address, uint32_t extra = 0) {
        report.findings.push_back({code, true, address, extra});
    }
};

}  // namespace

static const char* const kRegNames[16] = {"r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
                                          "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc"};

// e.g. "{r4, r5, lr}"
static std::string RegisterList(uint32_t list) {
    std::string text = "{";
    for (int i = 0; i < 16; i++) {
        if (list & (1 << i)) {
            if (text.size() > 1) {
                text += ", ";
            }
            text += kRegNames[i];
        }
    }
    return text + "}";
}

// Text of a 16-bit Thumb instruction, and for a load / store the memory it
// accesses if its registers are known. Only the loads, stores and a few others
// are disassembled.
static std::string DecodeThumb16(uint16_t op, const Registers& regs, Access* access) {
    char text[64];
    auto set_access = [&](int base, uint32_t offset, uint32_t size, uint32_t length, bool write) {
        if (regs.Has(base)) {
            *access = {true, regs.value[base] + offset, size, length, write};
        }
    };

    if ((op & 0xE000) == 0x6000 || (op & 0xF000) == 0x8000) {
        // LDR / STR / LDRB / STRB / LDRH / STRH (immediate)
        bool load = op & 0x0800;
        uint32_t size = (op & 0xF000) == 0x8000 ? 2 : (op & 0x1000) ? 1 : 4;
        int rn = (op >> 3) & 7, rt = op & 7;
        uint32_t offset = ((op >> 6) & 0x1F) * size;
        const char* name = size == 4 ? (load ? "ldr" : "str") : size == 1 ? (load ? "ldrb" : "strb")
                                                                          : (load ? "ldrh" : "strh");
        snprintf(text, sizeof(text), "%s %s, [%s, #%lu]", name, kRegNames[rt], kRegNames[rn], (unsigned long)offset);
        set_access(rn, offset, size, size, !load);
        return text;
    }
    if ((op & 0xF000) == 0x5000) {
        // Register offset
        static const char* const kNames[] = {"str", "strh", "strb", "ldrsb", "ldr", "ldrh", "ldrb", "ldrsh"};
        static const uint8_t kSizes[] = {4, 2, 1, 1, 4, 2, 1, 2};
        int opc = (op >> 9) & 7, rm = (op >> 6) & 7, rn = (op >> 3) & 7, rt = op & 7;
        snprintf(text, sizeof(text), "%s %s, [%s, %s]", kNames[opc], kRegNames[rt], kRegNames[rn], kRegNames[rm]);
        if (regs.Has(rm)) {
            set_access(rn, regs.value[rm], kSizes[opc], kSizes[opc], opc < 3);
        }
        return text;
    }
    if ((op & 0xF800) == 0x4800) {
        // LDR (literal)
        uint32_t offset = (op & 0xFF) * 4;
        snprintf(text, sizeof(text), "ldr %s, [pc, #%lu]", kRegNames[(op >> 8) & 7], (unsigned long)offset);
        if (regs.Has(15)) {
            *access = {true, ((regs.value[15] + 4) & ~3u) + offset, 4, 4, false};
        }
        return text;
    }
    if ((op & 0xF000) == 0x9000) {
        // LDR / STR (SP relative)
        bool load = op & 0x0800;
        uint32_t offset = (op & 0xFF) * 4;
        snprintf(text, sizeof(text), "%s %s, [sp, #%lu]", load ? "ldr" : "str", kRegNames[(op >> 8) & 7],
                 (unsigned long)offset);
        set_access(13, offset, 4, 4, !load);
        return text;
    }
    if ((op & 0xF000) == 0xC000) {
        // LDM / STM
        bool load = op & 0x0800;
        int rn = (op >> 8) & 7;
        uint32_t list = op & 0xFF;
        bool writeback = !load || !(list & (1 << rn));
        snprintf(text, sizeof(text), "%s %s%s, %s", load ? "ldm" : "stm", kRegNames[rn], writeback ? "!" : "",
                 RegisterList(list).c_str());
        set_access(rn, 0, 4, 4 * __builtin_popcount(list), !load);
        return text;
    }
    if ((op & 0xFE00) == 0xB400 || (op & 0xFE00) == 0xBC00) {
        // PUSH / POP
        bool pop = op & 0x0800;
        uint32_t list = (op & 0xFF) | ((op & 0x100) ? (pop ? 1 << 15 : 1 << 14) : 0);
        uint32_t length = 4 * __builtin_popcount(list);
        snprintf(text, sizeof(text), "%s %s", pop ? "pop" : "push", RegisterList(list).c_str());
        set_access(13, pop ? 0 : -length, 4, length, !pop);
        return text;
    }
    if ((op & 0xFF00) == 0xDE00 || (op & 0xFF00) == 0xDF00 || (op & 0xFF00) == 0xBE00) {
        const char* name = (op & 0xFF00) == 0xDE00 ? "udf" : (op & 0xFF00) == 0xDF00 ? "svc" : "bkpt";
        snprintf(text, sizeof(text), "%s #%u", name, op & 0xFF);
        return text;
    }
    if ((op & 0xFF07) == 0x4700) {
        snprintf(text, sizeof(text), "%s %s", (op & 0x80) ? "blx" : "bx", kRegNames[(op >> 3) & 0xF]);
        return text;
    }
    snprintf(text, sizeof(text), ".short 0x%04x", op);
    return text;
}

// Text of a 32-bit Thumb-2 load / store, and the memory it accesses if its
// registers are known; "" for other instructions. Compiled code for a
// mainline core uses these for most of its memory accesses, and an unaligned
// trap has no address register: decoding is the only way to tell where.
static std::string DecodeThumb32(uint16_t hw1, uint16_t hw2, const Registers& regs, Access* access) {
    char text[64];
    int rn = hw1 & 0xF;
    // The base of PC-relative addressing: the instruction + 4, word aligned
    auto base = [&](uint32_t* value) {
        if (!regs.Has(rn)) {
            return false;
        }
        *value = rn == 15 ? (regs.value[15] + 4) & ~3u : regs.value[rn];
        return true;
    };
    auto set_access = [&](uint32_t address, uint32_t size, uint32_t length, bool write) {
        *access = {true, address, size, length, write};
    };
    uint32_t value = 0;

    if ((hw1 & 0xFE50) == 0xE810 || (hw1 & 0xFE50) == 0xE800) {
        // LDM / STM (increment after: E88x / E89x, decrement before: E90x / E91x)
        bool db = (hw1 & 0x0180) == 0x0100;
        if ((hw1 & 0x0180) != 0x0080 && !db) {
            return "";
        }
        bool load = hw1 & 0x0010, writeback = hw1 & 0x0020;
        uint32_t list = hw2 & (load ? 0xDFFF : 0x5FFF);
        uint32_t length = 4 * __builtin_popcount(list);
        if (rn == 13 && writeback && (load ? !db : db)) {
            snprintf(text, sizeof(text), "%s.w %s", load ? "pop" : "push", RegisterList(list).c_str());
        } else {
            snprintf(text, sizeof(text), "%s%s.w %s%s, %s", load ? "ldm" : "stm", db ? "db" : "", kRegNames[rn],
                     writeback ? "!" : "", RegisterList(list).c_str());
        }
        if (rn != 15 && base(&value)) {
            set_access(db ? value - length : value, 4, length, !load);
        }
        return text;
    }
    if ((hw1 & 0xFFE0) == 0xE840) {
        // LDREX / STREX
        bool load = hw1 & 0x0010;
        uint32_t offset = (hw2 & 0xFF) * 4;
        if (load) {
            snprintf(text, sizeof(text), "ldrex %s, [%s, #%lu]", kRegNames[hw2 >> 12], kRegNames[rn],
                     (unsigned long)offset);
        } else {
            snprintf(text, sizeof(text), "strex %s, %s, [%s, #%lu]", kRegNames[(hw2 >> 8) & 0xF], kRegNames[hw2 >> 12],
                     kRegNames[rn], (unsigned long)offset);
        }
        if (rn != 15 && base(&value)) {
            set_access(value + offset, 4, 4, !load);
        }
        return text;
    }
    if ((hw1 & 0xFE40) == 0xE840 && (hw1 & 0x0120)) {
        // LDRD / STRD (immediate; PC-relative LDRD)
        bool index = hw1 & 0x0100, add = hw1 & 0x0080, writeback = hw1 & 0x0020, load = hw1 & 0x0010;
        uint32_t offset = (hw2 & 0xFF) * 4;
        const char* sign = add ? "" : "-";
        if (index) {
            snprintf(text, sizeof(text), "%s %s, %s, [%s, #%s%lu]%s", load ? "ldrd" : "strd", kRegNames[hw2 >> 12],
                     kRegNames[(hw2 >> 8) & 0xF], kRegNames[rn], sign, (unsigned long)offset, writeback ? "!" : "");
        } else {
            snprintf(text, sizeof(text), "%s %s, %s, [%s], #%s%lu", load ? "ldrd" : "strd", kRegNames[hw2 >> 12],
                     kRegNames[(hw2 >> 8) & 0xF], kRegNames[rn], sign, (unsigned long)offset);
        }
        if (base(&value)) {
            set_access(index ? (add ? value + offset : value - offset) : value, 4, 8, !load);
        }
        return text;
    }
    if ((hw1 & 0xFE00) == 0xF800) {
        // LDR / STR / LDRB / STRB / LDRH / STRH / LDRSB / LDRSH (.w)
        bool sign_extend = hw1 & 0x0100, load = hw1 & 0x0010;
        int size_bits = (hw1 >> 5) & 3, rt = hw2 >> 12;
        if (size_bits == 3 || (sign_extend && (!load || size_bits == 2)) || (load && rt == 15 && size_bits != 2)) {
            return "";  // Not a load / store, or a preload hint (PLD / PLI), which does not fault
        }
        uint32_t size = 1u << size_bits;
        static const char* const kSuffixes[] = {"b", "h", ""};
        char name[8];
        snprintf(name, sizeof(name), "%s%s%s", load ? "ldr" : "str", sign_extend ? "s" : "", kSuffixes[size_bits]);
        bool has_base = base(&value);
        if (rn == 15 || (hw1 & 0x0080)) {
            // 12-bit immediate; PC-relative (literal) with U in hw1
            uint32_t offset = hw2 & 0xFFF;
            bool add = rn != 15 || (hw1 & 0x0080);
            if (rn == 15 && !load) {
                return "";
            }
            snprintf(text, sizeof(text), "%s.w %s, [%s, #%s%lu]", name, kRegNames[rt], kRegNames[rn], add ? "" : "-",
                     (unsigned long)offset);
            if (has_base) {
                set_access(add ? value + offset : value - offset, size, size, !load);
            }
            return text;
        }
        if (hw2 & 0x0800) {
            // 8-bit immediate, with pre / post index and writeback
            bool index = hw2 & 0x0400, add = hw2 & 0x0200, writeback = hw2 & 0x0100;
            uint32_t offset = hw2 & 0xFF;
            const char* sign = add ? "" : "-";
            if (index) {
                snprintf(text, sizeof(text), "%s %s, [%s, #%s%lu]%s", name, kRegNames[rt], kRegNames[rn], sign,
                         (unsigned long)offset, writeback ? "!" : "");
            } else {
                snprintf(text, sizeof(text), "%s %s, [%s], #%s%lu", name, kRegNames[rt], kRegNames[rn], sign,
                         (unsigned long)offset);
            }
            if (has_base) {
                set_access(index ? (add ? value + offset : value - offset) : value, size, size, !load);
            }
            return text;
        }
        if ((hw2 & 0x0FC0) == 0) {
            // Register offset, optionally shifted left
            int rm = hw2 & 0xF, shift = (hw2 >> 4) & 3;
            if (shift) {
                snprintf(text, sizeof(text), "%s.w %s, [%s, %s, lsl #%d]", name, kRegNames[rt], kRegNames[rn],
                         kRegNames[rm], shift);
            } else {
                snprintf(text, sizeof(text), "%s.w %s, [%s, %s]", name, kRegNames[rt], kRegNames[rn], kRegNames[rm]);
            }
            if (has_base && regs.Has(rm)) {
                set_access(value + (regs.value[rm] << shift), size, size, !load);
            }
            return text;
        }
    }
    return "";
}

// CFSR, HFSR, MMFAR and BFAR of a mainline core, and what they tell
static void ReadStatus(Context& c) {
    if (!c.core.IsMainline()) {
        return;
    }
    uint32_t regs[5];  // CFSR, HFSR, DFSR, MMFAR, BFAR
    if (!c.TryRead(kCfsr, regs, sizeof(regs))) {
        return;
    }
    FaultReport& report = c.report;
    report.has_status = true;
    report.cfsr = regs[0];
    report.hfsr = regs[1];
    report.mmfar = regs[3];
    report.bfar = regs[4];
}

static void AddStatusFindings(Context& c) {
    FaultReport& report = c.report;
    if (!report.has_status) {
        return;
    }
    for (const auto& bit : kStatusBits) {
        if (!((bit.hfsr ? report.hfsr : report.cfsr) & bit.mask)) {
            continue;
        }
        if (bit.finding == FaultFinding::kDaccViol && (report.cfsr & kMmarValid)) {
            c.Add(bit.finding, report.mmfar);
        } else if (bit.finding == FaultFinding::kPreciseErr && (report.cfsr & kBfarValid)) {
            c.Add(bit.finding, report.bfar);
        } else {
            c.Add(bit.finding);
        }
    }
}

// Whether a vector points to code: odd (Thumb), executable and readable
static bool IsValidHandler(Context& c, uint32_t vector) {
    uint16_t instruction;
    return (vector & 1) && !IsDeviceRegion(vector) && c.TryRead(vector & ~1u, &instruction, 2);
}

// The initial SP and the vectors of the exceptions involved
static void CheckVectors(Context& c, int stacked_exception) {
    FaultReport& report = c.report;
    uint32_t sp = 0;
    if (!c.TryRead(report.vtor, &sp, 4)) {
        if (!c.lost) {
            c.Add(FaultFinding::kBadVectorTable, report.vtor);
        }
        return;
    }
    uint32_t below_top;
    if (sp == 0 || (sp & 3) || IsDeviceRegion(sp - 4) || !c.TryRead(sp - 4, &below_top, 4)) {
        c.Add(FaultFinding::kBadInitialSp, sp);
    }
    int numbers[] = {1, 2, 3, report.exception, stacked_exception};
    for (size_t i = 0; i < sizeof(numbers) / sizeof(numbers[0]) && !c.lost; i++) {
        int number = numbers[i];
        bool checked = number < 1;
        for (size_t j = 0; j < i; j++) {
            checked = checked || numbers[j] == number;
        }
        uint32_t vector = 0;
        if (checked || !c.TryRead(report.vtor + number * 4, &vector, 4)) {
            continue;
        }
        if (!IsValidHandler(c, vector)) {
            c.Add(FaultFinding::kBadVector, vector, number);
        }
    }
}

// The stacked PC and the instruction there
static void InspectFrame(Context& c, const Registers& regs) {
    FaultReport& report = c.report;
    uint32_t pc = report.stacked[6];
    if (!(report.stacked[7] & kXpsrThumb)) {
        if (pc == 0) {
            c.Add(FaultFinding::kNullCall);
        } else {
            c.Add(FaultFinding::kThumbClear, pc);
        }
        return;
    }
    if (IsDeviceRegion(pc)) {
        c.Add(FaultFinding::kPcNotExecutable, pc);
        return;
    }
    uint16_t hw[2] = {};
    if (!c.TryRead(pc & ~1u, &hw[0], 2)) {
        if (!c.lost) {
            c.Add(FaultFinding::kPcNoMemory, pc);
        }
        return;
    }
    bool thumb32 = IsThumb32(hw[0]);
    if (thumb32 && !c.TryRead((pc & ~1u) + 2, &hw[1], 2)) {
        return;
    }

    Access access;
    char text[32];
    if (thumb32) {
        // Loads and stores are disassembled, the rest only shown. ARMv6-M has
        // none of them: there the instruction itself is the problem.
        if (!c.core.IsV6m()) {
            report.instruction = DecodeThumb32(hw[0], hw[1], regs, &access);
        }
        if (report.instruction.empty()) {
            snprintf(text, sizeof(text), "%04x %04x (32-bit)", hw[0], hw[1]);
            report.instruction = text;
        }
    } else {
        report.instruction = DecodeThumb16(hw[0], regs, &access);
    }
    if (IsUdf(hw[0], hw[1], thumb32)) {
        c.Add(FaultFinding::kUdf);
    } else if (thumb32 && c.core.IsV6m() && !IsV6mThumb32(hw[0], hw[1])) {
        c.Add(FaultFinding::kWrongArch, ((uint32_t)hw[0] << 16) | hw[1]);
    }

    // A mainline core tells the address itself (MMFAR / BFAR), but not for
    // an unaligned access
    bool mainline = c.core.IsMainline();
    if (!access.valid || (mainline && !(report.cfsr & kUnalignedBit))) {
        return;
    }
    if (access.address % access.size != 0) {
        c.Add(FaultFinding::kUnalignedAccess, access.address, access.size);
        return;
    }
    if (mainline) {
        return;
    }
    // ARMv6-M: an aligned access faults on a bad address
    uint32_t last = access.address + access.length - access.size;
    if (IsDeviceRegion(access.address) || IsDeviceRegion(last)) {
        c.Add(FaultFinding::kPeripheralAccess, access.address);
        return;
    }
    uint32_t value;
    for (uint32_t addr : {access.address, last}) {
        if (!c.TryRead(addr, &value, access.size)) {
            if (!c.lost) {
                c.Add(FaultFinding::kNoMemoryAccess, addr);
            }
            return;
        }
    }
    // Writable or not, RAM does not fault: in the code region it is flash
    if (access.write && access.address < kSramStart) {
        c.Add(FaultFinding::kReadOnlyWrite, access.address);
    }
}

// How far a handler moved SP from its first instruction up to pc, if all it
// ran was a prologue: push, sub sp, setting up r7 as frame pointer, and
// instructions that do not touch the stack (e.g. "cpsid i"). -1 otherwise.
static int PrologueSize(Context& c, uint32_t handler, uint32_t pc) {
    static constexpr int kMaxInstructions = 8;
    uint32_t addr = handler & ~1u;
    int size = 0;
    for (int i = 0; i < kMaxInstructions && addr < pc; i++) {
        uint16_t hw[2];
        if (!c.TryRead(addr, hw, 4)) {
            return -1;
        }
        if ((hw[0] & 0xFE00) == 0xB400) {
            size += 4 * __builtin_popcount(hw[0] & 0x1FF);  // push {..., lr}
        } else if ((hw[0] & 0xFF80) == 0xB080) {
            size += (hw[0] & 0x7F) * 4;  // sub sp, #imm
        } else if ((hw[0] & 0xFF00) == 0xAF00 || hw[0] == 0x466F || hw[0] == 0xB672 || hw[0] == 0xBF00) {
            // add r7, sp, #imm; mov r7, sp; cpsid i; nop
        } else if (hw[0] == 0xE92D) {
            size += 4 * __builtin_popcount(hw[1]);  // push.w
            addr += 2;
        } else if (hw[0] == 0xF84D && hw[1] == 0xED04) {
            size += 4;  // str lr, [sp, #-4]!
            addr += 2;
        } else {
            return -1;
        }
        addr += 2;
    }
    return addr == pc ? size : -1;
}

// Where the core stacked the faulting code's registers, read them
static void FindFrame(Context& c, uint32_t handler, uint32_t msp, uint32_t psp) {
    FaultReport& report = c.report;
    uint32_t exc_return = IsExcReturn(report.lr) ? report.lr : 0;
    uint32_t frame = msp;
    int prologue = -1;
    if (report.at_entry || (exc_return & kExcReturnPsp)) {
        // As stacked; a handler does not move the process stack
    } else if (exc_return != 0 && (prologue = PrologueSize(c, handler, report.pc)) >= 0) {
        frame = msp + prologue;
    } else {
        // The handler ran further: "push {..., lr}" usually left EXC_RETURN
        // right below the frame
        for (int i = 0; i < kExcReturnSearchWords; i++) {
            uint32_t word;
            if (!c.TryRead(msp + i * 4, &word, 4)) {
                break;
            }
            if (IsExcReturn(word) && (exc_return == 0 || word == exc_return)) {
                exc_return = word;
                frame = msp + (i + 1) * 4;
                break;
            }
        }
    }
    if (c.lost) {
        return;
    }
    if (exc_return == 0) {
        c.Add(FaultFinding::kFrameNotFound);
        return;
    }
    report.psp = exc_return & kExcReturnPsp;
    if (report.psp) {
        frame = psp;
    }
    report.frame_address = frame;
    if ((frame & 3) || !c.TryRead(frame, report.stacked, sizeof(report.stacked))) {
        if (!c.lost) {
            c.Add(FaultFinding::kFrameUnreadable, frame);
        }
        return;
    }
    report.frame = true;
    uint32_t size = exc_return & kExcReturnBasicFrame ? kBasicFrameSize : kFpuFrameSize;
    report.sp = frame + size + (report.stacked[7] & kXpsrPadded ? 4 : 0);
}

std::string FaultAnalyzer::GetExceptionName(int exception) {
    static const char* const kNames[] = {"Thread", "Reset", "NMI", "HardFault", "MemManage", "BusFault",
                                         "UsageFault", "SecureFault", nullptr, nullptr, nullptr, "SVCall",
                                         "DebugMonitor", nullptr, "PendSV", "SysTick"};
    if (exception >= 16) {
        return "IRQ " + std::to_string(exception - 16);
    }
    if (exception >= 0 && kNames[exception] != nullptr) {
        return kNames[exception];
    }
    return "Exception " + std::to_string(exception);
}

const char* FaultAnalyzer::GetFindingKey(FaultFinding finding) {
    return kFindingTexts[(size_t)finding].key;
}

bool FaultAnalyzer::Analyze(const char* source, FaultReport* out) {
    auto& probe = Probe::GetInstance();
    auto& core = probe.GetCore();
    FaultReport report;
    report.source = source;
    report.time_us = esp_timer_get_time();
    Context c{probe.GetDap(), core, report};

    bool halted = false;
    uint32_t xpsr = 0, msp = 0, psp = 0;
    if (!core.IsHalted(&halted) || !halted) {
        return false;
    }
    // Lockup ends with the halt on some cores: a caller that halted the core
    // passes the lockup it saw before
    report.lockup = out->lockup || (core.GetLastDhcsr() & kSLockup);
    if (!core.ReadRegister(kRegXpsr, &xpsr) || !core.ReadRegister(kRegPc, &report.pc) ||
        !core.ReadRegister(kRegLr, &report.lr) || !core.ReadRegister(kRegMsp, &msp) ||
        !core.ReadRegister(kRegPsp, &psp)) {
        return false;
    }
    report.exception = xpsr & kIpsrMask;
    report.fault = report.lockup || IsFault(report.exception);
    ReadStatus(c);
    if (!report.fault) {
        c.Add(FaultFinding::kNoFault);
        if ((report.cfsr & kCfsrBits) || (report.hfsr & kHfsrBits)) {
            c.Add(FaultFinding::kStaleFlags);
            AddStatusFindings(c);
        }
        *out = report;
        return !c.lost;
    }

    if (report.lockup) {
        c.Add(FaultFinding::kLockup);
    }
    AddStatusFindings(c);

    // Cortex-M0 and M1 have no VTOR: the vector table is at 0
    uint32_t partno = (core.GetCpuid() >> 4) & 0xFFF;
    if (partno != 0xC20 && partno != 0xC21 && !c.TryRead(kVtor, &report.vtor, 4)) {
        report.vtor = 0;
    }
    uint32_t handler = 0;
    report.at_entry = !report.lockup && c.TryRead(report.vtor + report.exception * 4, &handler, 4) &&
                      report.pc == (handler & ~1u);

    FindFrame(c, handler, msp, psp);
    if (!report.at_entry && !report.lockup) {
        c.Add(FaultFinding::kNotAtEntry);
    }
    // After a stacking error the frame holds whatever was there
    if (report.frame && !(report.cfsr & (kStkErr | kMStkErr))) {
        Registers regs;
        static const int kStackedRegs[] = {0, 1, 2, 3, 12, 14, 15};
        for (int i = 0; i < 7; i++) {
            regs.Set(kStackedRegs[i], report.stacked[i]);
        }
        regs.Set(13, report.sp);
        // The handler has not run yet: r4-r7 are still the faulting code's
        for (int r = 4; r <= 7 && report.at_entry; r++) {
            uint32_t value;
            if (!core.ReadRegister(kRegR0 + r, &value)) {
                return false;
            }
            regs.Set(r, value);
        }
        InspectFrame(c, regs);
    }
    CheckVectors(c, report.frame ? report.stacked[7] & kIpsrMask : 0);
    if (c.lost) {
        return false;
    }
    *out = report;
    Keep(report);
    return true;
}

bool FaultAnalyzer::AnalyzeNow(const char* source, FaultReport* report) {
    auto& probe = Probe::GetInstance();
    auto& core = probe.GetCore();
    bool halted = false;
    if (!core.IsHalted(&halted)) {
        return false;
    }
    *report = FaultReport();
    report->lockup = core.GetLastDhcsr() & kSLockup;
    if (halted) {
        return Analyze(source, report);
    }
    uint32_t icsr = 0;
    if (!probe.GetDap().Read32(kIcsr, &icsr)) {
        return false;
    }
    if (report->lockup || IsFault(icsr & kVectActive)) {
        // Stuck in the handler (or locked up): halting changes nothing
        bool ok = core.Halt() && Analyze(source, report);
        return core.Resume() && ok;
    }
    // Running normally: no need to halt for the fault status registers
    report->source = source;
    report->time_us = esp_timer_get_time();
    report->exception = icsr & kVectActive;
    Context c{probe.GetDap(), core, *report};
    ReadStatus(c);
    c.Add(FaultFinding::kNoFault);
    if ((report->cfsr & kCfsrBits) || (report->hfsr & kHfsrBits)) {
        c.Add(FaultFinding::kStaleFlags);
        AddStatusFindings(c);
    }
    return !c.lost;
}

std::string FaultAnalyzer::Format(const FaultReport& report) {
    char line[160];
    std::string text;
    if (!report.fault) {
        text = "No fault: the core is not in a fault handler\n";
    } else {
        snprintf(line, sizeof(line), "*** %s%s ***\n", GetExceptionName(report.exception).c_str(),
                 report.lockup ? ", core locked up" : "");
        text = line;
    }
    if (report.frame) {
        const uint32_t* s = report.stacked;
        snprintf(line, sizeof(line), "Faulting code (%s, %s stack):\n", GetExceptionName(s[7] & kIpsrMask).c_str(),
                 report.psp ? "process" : "main");
        text += line;
        snprintf(line, sizeof(line), "  pc 0x%08lx  lr 0x%08lx  sp 0x%08lx  xpsr 0x%08lx\n", (unsigned long)s[6],
                 (unsigned long)s[5], (unsigned long)report.sp, (unsigned long)s[7]);
        text += line;
        snprintf(line, sizeof(line), "  r0 0x%08lx  r1 0x%08lx  r2 0x%08lx  r3 0x%08lx  r12 0x%08lx\n",
                 (unsigned long)s[0], (unsigned long)s[1], (unsigned long)s[2], (unsigned long)s[3],
                 (unsigned long)s[4]);
        text += line;
        if (!report.instruction.empty()) {
            text += "  instruction at pc: " + report.instruction + "\n";
        }
    }
    if (report.has_status) {
        snprintf(line, sizeof(line), "  CFSR 0x%08lx  HFSR 0x%08lx  MMFAR 0x%08lx  BFAR 0x%08lx\n",
                 (unsigned long)report.cfsr, (unsigned long)report.hfsr, (unsigned long)report.mmfar,
                 (unsigned long)report.bfar);
        text += line;
    }
    bool causes = false;
    for (const auto& finding : report.findings) {
        if (finding.code == FaultFinding::kNoFault) {
            continue;
        }
        if (!causes) {
            text += report.fault ? "Causes:\n" : "";
            causes = true;
        }
        const FindingText& entry = kFindingTexts[(size_t)finding.code];
        if (finding.code == FaultFinding::kUnalignedAccess) {
            snprintf(line, sizeof(line), "Unaligned %lu-byte access to 0x%08lx", (unsigned long)finding.extra,
                     (unsigned long)finding.address);
        } else if (finding.code == FaultFinding::kBadVector) {
            snprintf(line, sizeof(line), "Vector %lu (%s) is invalid: 0x%08lx, must be odd and point to code",
                     (unsigned long)finding.extra, GetExceptionName(finding.extra).c_str(),
                     (unsigned long)finding.address);
        } else if (finding.has_address && entry.with_address != nullptr) {
            snprintf(line, sizeof(line), entry.with_address, (unsigned long)finding.address);
        } else {
            snprintf(line, sizeof(line), "%s", entry.text);
        }
        text += "  - ";
        text += line;
        text += "\n";
    }
    if (report.frame) {
        text += "\"bt\" shows the call stack of the faulting code\n";
    }
    return text;
}

void FaultAnalyzer::Keep(const FaultReport& report) {
    std::lock_guard<std::mutex> lock(mutex_);
    last_ = report;
    has_last_ = true;
    sequence_++;
}

bool FaultAnalyzer::GetLast(FaultReport* report) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (has_last_) {
        *report = last_;
    }
    return has_last_;
}

uint32_t FaultAnalyzer::GetSequence() {
    std::lock_guard<std::mutex> lock(mutex_);
    return sequence_;
}
