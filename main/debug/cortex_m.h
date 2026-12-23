#ifndef CORTEX_M_H
#define CORTEX_M_H

#include "dap.h"

#include <cstdint>
#include <string>

// Core register selectors (DCRSR.REGSEL)
static constexpr uint8_t kRegR0 = 0;
static constexpr uint8_t kRegSp = 13;
static constexpr uint8_t kRegLr = 14;
static constexpr uint8_t kRegPc = 15;  // DebugReturnAddress
static constexpr uint8_t kRegXpsr = 16;
static constexpr uint8_t kRegMsp = 17;
static constexpr uint8_t kRegPsp = 18;
// CONTROL [31:24], FAULTMASK [23:16], BASEPRI [15:8], PRIMASK [7:0]
static constexpr uint8_t kRegSpecial = 20;
static constexpr uint8_t kRegFpscr = 0x21;
static constexpr uint8_t kRegS0 = 0x40;

enum class WatchType { kWrite, kRead, kAccess };

// Why the core is halted
struct HaltReason {
    bool breakpoint = false;  // BKPT instruction or FPB match
    bool step = false;
    bool watchpoint = false;
    WatchType watch_type = WatchType::kAccess;
    uint32_t watch_address = 0;
    bool vector_catch = false;  // e.g. halted on reset
    bool external = false;      // Halt request from the debugger
};

/**
 * Debug of an ARMv6-M / ARMv7-M / ARMv8-M core through the MEM-AP: run
 * control, core registers, hardware breakpoints (FPB) and watchpoints (DWT).
 * All of it is architectural, so it works the same on every vendor's chip.
 *
 * Not thread-safe: Probe serializes all access.
 */
class CortexM {
public:
    explicit CortexM(Dap& dap) : dap_(dap) {}

    // Enables debug (keeps the core running or halted as it is) and reads
    // what the core has: CPUID, FPU, breakpoint and watchpoint units
    bool Attach();
    // Clears breakpoints and watchpoints, resumes and disables debug
    bool Detach();

    uint32_t GetCpuid() const { return cpuid_; }
    // e.g. "Cortex-M0 r0p0"
    std::string GetName() const;
    bool IsV6m() const { return v6m_; }
    bool IsV8m() const { return v8m_; }
    // ARMv7-M or ARMv8-M mainline: configurable faults (MemManage, BusFault,
    // UsageFault) and their status registers (CFSR, MMFAR, BFAR)
    bool IsMainline() const { return mainline_; }
    bool HasFpu() const { return has_fpu_; }
    int GetBreakpointCount() const { return num_breakpoints_; }
    int GetWatchpointCount() const { return num_watchpoints_; }

    bool IsHalted(bool* halted);
    // S_LOCKUP / S_SLEEP / S_RESET_ST of the last IsHalted
    uint32_t GetLastDhcsr() const { return dhcsr_; }
    bool Halt();
    bool Resume();
    // One instruction with interrupts masked; returns once halted again
    bool Step();
    // Halt at the reset vector on the next reset
    bool SetResetVectorCatch(bool enabled);
    // Halt on entry to the fault handlers (vector catch: HardFault, and on
    // mainline cores MemManage, BusFault, UsageFault and the faults on
    // exception entry / return). Kept after a reconnection, Attach() sets it
    // up again; Detach() turns it off. write: set it up now (enabling debug
    // again if Detach() turned it off), else on the next Attach().
    bool SetFaultCatch(bool enabled, bool write = true);
    bool GetFaultCatch() const { return fault_catch_; }
    // Through AIRCR.SYSRESETREQ. Returns right away: the debug port may not
    // answer until the reset is over (Probe waits for it).
    void RequestReset();
    bool GetHaltReason(HaltReason* reason);

    // Halted core only
    bool ReadRegister(uint8_t regsel, uint32_t* value);
    bool WriteRegister(uint8_t regsel, uint32_t value);

    // Returns false if no comparator is free or the address is out of range
    bool SetBreakpoint(uint32_t addr);
    bool ClearBreakpoint(uint32_t addr);
    // len: 1, 2 or 4 (any power of two on v6-M / v7-M), addr aligned to it
    bool SetWatchpoint(uint32_t addr, uint32_t len, WatchType type);
    bool ClearWatchpoint(uint32_t addr, uint32_t len, WatchType type);
    bool ClearAll();
    // Only forgets them, for a target that cannot be reached: Attach() clears
    // the comparators then, instead of setting them up again
    void ForgetAll();

private:
    static constexpr int kMaxBreakpoints = 8;
    static constexpr int kMaxWatchpoints = 4;

    // FPB rev 1 matches a word and can replace either halfword of it, so two
    // breakpoints in the same word share a comparator
    struct Breakpoint {
        bool used = false;
        uint32_t addr = 0;   // Word address on rev 1
        uint8_t halves = 0;  // Rev 1: bit 0 lower, bit 1 upper halfword
    };
    struct Watchpoint {
        bool used = false;
        uint32_t addr = 0;
        uint32_t len = 0;
        WatchType type = WatchType::kAccess;
    };

    bool WaitForRegisterReady();
    bool WriteDhcsr(uint32_t control);
    bool WaitForHalt();
    bool WriteBreakpoint(int index);
    bool WriteWatchpoint(int index);
    // DEMCR vector catch bits of SetFaultCatch() for this core
    uint32_t FaultCatchMask() const;

    Dap& dap_;
    uint32_t cpuid_ = 0;
    uint32_t dhcsr_ = 0;
    bool v6m_ = false;
    bool v8m_ = false;
    bool mainline_ = false;
    bool fault_catch_ = false;
    bool has_fpu_ = false;
    int fpb_revision_ = 0;
    int num_breakpoints_ = 0;
    int num_watchpoints_ = 0;
    Breakpoint breakpoints_[kMaxBreakpoints];
    Watchpoint watchpoints_[kMaxWatchpoints];
};

#endif // CORTEX_M_H
