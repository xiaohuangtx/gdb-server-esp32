#include "cortex_m.h"

#include <esp_log.h>
#include <esp_timer.h>

#define TAG "CortexM"

// System control and debug registers
static constexpr uint32_t kCpuid = 0xE000ED00;
static constexpr uint32_t kAircr = 0xE000ED0C;
static constexpr uint32_t kDfsr = 0xE000ED30;
static constexpr uint32_t kDhcsr = 0xE000EDF0;
static constexpr uint32_t kDcrsr = 0xE000EDF4;
static constexpr uint32_t kDcrdr = 0xE000EDF8;
static constexpr uint32_t kDemcr = 0xE000EDFC;
static constexpr uint32_t kMvfr0 = 0xE000EF40;
static constexpr uint32_t kFpCtrl = 0xE0002000;
static constexpr uint32_t kFpComp0 = 0xE0002008;
static constexpr uint32_t kDwtCtrl = 0xE0001000;
static constexpr uint32_t kDwtComp0 = 0xE0001020;  // + 16 * n: COMP, MASK, FUNCTION

// DHCSR
static constexpr uint32_t kDbgKey = 0xA05F0000;
static constexpr uint32_t kCDebugEn = 1 << 0;
static constexpr uint32_t kCHalt = 1 << 1;
static constexpr uint32_t kCStep = 1 << 2;
static constexpr uint32_t kCMaskInts = 1 << 3;
static constexpr uint32_t kSRegRdy = 1 << 16;
static constexpr uint32_t kSHalt = 1 << 17;
// DCRSR
static constexpr uint32_t kRegWrite = 1 << 16;
// DEMCR
static constexpr uint32_t kVcCoreReset = 1 << 0;
static constexpr uint32_t kVcMmErr = 1 << 4;
static constexpr uint32_t kVcNoCpErr = 1 << 5;
static constexpr uint32_t kVcChkErr = 1 << 6;
static constexpr uint32_t kVcStatErr = 1 << 7;
static constexpr uint32_t kVcBusErr = 1 << 8;
static constexpr uint32_t kVcIntErr = 1 << 9;
static constexpr uint32_t kVcHardErr = 1 << 10;
static constexpr uint32_t kVcFaults =
    kVcMmErr | kVcNoCpErr | kVcChkErr | kVcStatErr | kVcBusErr | kVcIntErr | kVcHardErr;
static constexpr uint32_t kTrcEna = 1 << 24;
// AIRCR
static constexpr uint32_t kVectKey = 0x05FA0000;
static constexpr uint32_t kSysResetReq = 1 << 2;
// DFSR
static constexpr uint32_t kDfsrHalted = 1 << 0;
static constexpr uint32_t kDfsrBkpt = 1 << 1;
static constexpr uint32_t kDfsrDwtTrap = 1 << 2;
static constexpr uint32_t kDfsrVcatch = 1 << 3;
static constexpr uint32_t kDfsrExternal = 1 << 4;
static constexpr uint32_t kDfsrAll = 0x1F;
// DWT_FUNCTION
static constexpr uint32_t kDwtMatched = 1 << 24;

static constexpr int64_t kHaltTimeoutUs = 100 * 1000;
static constexpr int kRegisterReadyRetries = 100;

static const char* PartName(uint32_t partno) {
    switch (partno) {
        case 0xC20: return "Cortex-M0";
        case 0xC60: return "Cortex-M0+";
        case 0xC21: return "Cortex-M1";
        case 0xC23: return "Cortex-M3";
        case 0xC24: return "Cortex-M4";
        case 0xC27: return "Cortex-M7";
        case 0xD20: return "Cortex-M23";
        case 0xD21: return "Cortex-M33";
        case 0xD22: return "Cortex-M55";
        case 0xD23: return "Cortex-M85";
        case 0xD24: return "Cortex-M52";
        default: return nullptr;
    }
}

std::string CortexM::GetName() const {
    uint32_t partno = (cpuid_ >> 4) & 0xFFF;
    const char* name = PartName(partno);
    char text[48];
    if (name != nullptr) {
        snprintf(text, sizeof(text), "%s r%lup%lu", name, (unsigned long)((cpuid_ >> 20) & 0xF),
                 (unsigned long)(cpuid_ & 0xF));
    } else {
        snprintf(text, sizeof(text), "Unknown core (CPUID 0x%08lx)", (unsigned long)cpuid_);
    }
    return text;
}

bool CortexM::Attach() {
    if (!dap_.Read32(kCpuid, &cpuid_)) {
        return false;
    }
    uint32_t partno = (cpuid_ >> 4) & 0xFFF;
    uint32_t architecture = (cpuid_ >> 16) & 0xF;
    v8m_ = (partno & 0xFF0) == 0xD20;
    v6m_ = architecture == 0xC && !v8m_;  // M23 (v8-M baseline) reports 0xC too
    mainline_ = !v6m_ && partno != 0xD20;

    // Keep the core as it is: writing C_DEBUGEN alone would release a halt
    if (!dap_.Read32(kDhcsr, &dhcsr_)) {
        return false;
    }
    if (!(dhcsr_ & kCDebugEn) && !WriteDhcsr(0)) {
        return false;
    }
    // TRCENA powers the DWT. Fault catch as asked for: a target power cycle
    // cleared it, and one left over from before (this device rebooted during
    // a session) is cleared.
    uint32_t demcr = 0;
    if (!dap_.Read32(kDemcr, &demcr)) {
        return false;
    }
    demcr = (demcr & ~kVcFaults) | kTrcEna | (fault_catch_ ? FaultCatchMask() : 0);
    if (!dap_.Write32(kDemcr, demcr)) {
        return false;
    }

    has_fpu_ = false;
    if (!v6m_ && partno != 0xC23 && partno != 0xD20) {
        uint32_t mvfr0 = 0;
        if (!dap_.Read32(kMvfr0, &mvfr0)) {
            return false;
        }
        has_fpu_ = (mvfr0 & 0xF0) != 0;  // Single precision supported
    }

    uint32_t fp_ctrl = 0;
    if (!dap_.Read32(kFpCtrl, &fp_ctrl)) {
        return false;
    }
    num_breakpoints_ = ((fp_ctrl >> 8) & 0x70) | ((fp_ctrl >> 4) & 0xF);
    if (num_breakpoints_ > kMaxBreakpoints) {
        num_breakpoints_ = kMaxBreakpoints;
    }
    fpb_revision_ = (fp_ctrl >> 28) & 0xF;
    // KEY | ENABLE
    if (num_breakpoints_ > 0 && !dap_.Write32(kFpCtrl, 3)) {
        return false;
    }

    uint32_t dwt_ctrl = 0;
    if (!dap_.Read32(kDwtCtrl, &dwt_ctrl)) {
        return false;
    }
    num_watchpoints_ = dwt_ctrl >> 28;
    if (num_watchpoints_ > kMaxWatchpoints) {
        num_watchpoints_ = kMaxWatchpoints;
    }

    // Comparators left over from before (e.g. this device rebooted during a
    // session) are cleared; ours are set again after a reconnection
    for (int i = 0; i < num_breakpoints_; i++) {
        if (!WriteBreakpoint(i)) {
            return false;
        }
    }
    for (int i = 0; i < num_watchpoints_; i++) {
        if (!WriteWatchpoint(i)) {
            return false;
        }
    }
    ESP_LOGI(TAG, "%s%s, %d breakpoints, %d watchpoints", GetName().c_str(), has_fpu_ ? " with FPU" : "",
             num_breakpoints_, num_watchpoints_);
    return true;
}

bool CortexM::Detach() {
    // Off even if the target is gone: not set up again on reconnecting
    fault_catch_ = false;
    if (!ClearAll()) {
        return false;
    }
    uint32_t demcr = 0;
    if (dap_.Read32(kDemcr, &demcr)) {
        dap_.Write32(kDemcr, demcr & ~(kVcCoreReset | kVcFaults));
    }
    // Resume, then turn debug off: a BKPT left in the code would otherwise
    // halt the core with nobody attached
    return dap_.Write32(kDfsr, kDfsrAll) && WriteDhcsr(0) && dap_.Write32(kDhcsr, kDbgKey);
}

bool CortexM::WriteDhcsr(uint32_t control) {
    return dap_.Write32(kDhcsr, kDbgKey | kCDebugEn | control);
}

bool CortexM::IsHalted(bool* halted) {
    if (!dap_.Read32(kDhcsr, &dhcsr_)) {
        return false;
    }
    *halted = dhcsr_ & kSHalt;
    return true;
}

bool CortexM::WaitForHalt() {
    int64_t start = esp_timer_get_time();
    bool halted = false;
    while (true) {
        if (!IsHalted(&halted)) {
            return false;
        }
        if (halted) {
            return true;
        }
        if (esp_timer_get_time() - start > kHaltTimeoutUs) {
            return false;
        }
    }
}

bool CortexM::Halt() {
    if (!WriteDhcsr(kCHalt)) {
        return false;
    }
    if (!WaitForHalt()) {
        ESP_LOGW(TAG, "Core did not halt, DHCSR 0x%08lx", (unsigned long)dhcsr_);
        return false;
    }
    return true;
}

bool CortexM::Resume() {
    return dap_.Write32(kDfsr, kDfsrAll) && WriteDhcsr(0);
}

bool CortexM::Step() {
    // C_MASKINTS may only change while halted, so set it first; without it the
    // step would usually end up in a pending interrupt handler
    if (!dap_.Write32(kDfsr, kDfsrAll) || !WriteDhcsr(kCHalt | kCMaskInts) || !WriteDhcsr(kCStep | kCMaskInts)) {
        return false;
    }
    bool ok = WaitForHalt();
    if (!ok) {
        // e.g. stepping WFI with interrupts masked
        WriteDhcsr(kCHalt | kCMaskInts);
        ok = WaitForHalt();
    }
    return WriteDhcsr(kCHalt) && ok;
}

bool CortexM::SetResetVectorCatch(bool enabled) {
    uint32_t demcr = 0;
    if (!dap_.Read32(kDemcr, &demcr)) {
        return false;
    }
    demcr = enabled ? (demcr | kVcCoreReset) : (demcr & ~kVcCoreReset);
    return dap_.Write32(kDemcr, demcr | kTrcEna);
}

uint32_t CortexM::FaultCatchMask() const {
    // ARMv6-M and ARMv8-M baseline have HardFault only
    return mainline_ ? kVcFaults : kVcHardErr;
}

bool CortexM::SetFaultCatch(bool enabled, bool write) {
    fault_catch_ = enabled;
    if (!write) {
        return true;
    }
    uint32_t demcr = 0;
    if (!dap_.Read32(kDemcr, &demcr)) {
        return false;
    }
    demcr = (demcr & ~kVcFaults) | (fault_catch_ ? FaultCatchMask() : 0);
    if (!dap_.Write32(kDemcr, demcr | kTrcEna)) {
        return false;
    }
    if (!fault_catch_) {
        return true;
    }
    // Vector catch needs C_DEBUGEN, which Detach() turns off while the probe
    // stays attached. Only when it is off: writing it alone would release a halt.
    return dap_.Read32(kDhcsr, &dhcsr_) && ((dhcsr_ & kCDebugEn) || WriteDhcsr(0));
}

void CortexM::RequestReset() {
    // Not acknowledged on some chips: the reset may cut the transfer short
    dap_.Write32(kAircr, kVectKey | kSysResetReq);
}

bool CortexM::GetHaltReason(HaltReason* reason) {
    *reason = HaltReason();
    uint32_t dfsr = 0;
    if (!dap_.Read32(kDfsr, &dfsr)) {
        return false;
    }
    reason->breakpoint = dfsr & kDfsrBkpt;
    reason->step = dfsr & kDfsrHalted;
    reason->vector_catch = dfsr & kDfsrVcatch;
    reason->external = dfsr & kDfsrExternal;
    if (dfsr & kDfsrDwtTrap) {
        // Reading FUNCTION clears MATCHED: every one is read, or one that hit
        // together with the reported one would be reported at the next trap
        for (int i = 0; i < num_watchpoints_; i++) {
            if (!watchpoints_[i].used) {
                continue;
            }
            uint32_t function = 0;
            if (!dap_.Read32(kDwtComp0 + i * 16 + 8, &function)) {
                return false;
            }
            if ((function & kDwtMatched) && !reason->watchpoint) {
                reason->watchpoint = true;
                reason->watch_type = watchpoints_[i].type;
                reason->watch_address = watchpoints_[i].addr;
            }
        }
    }
    return dap_.Write32(kDfsr, dfsr);
}

bool CortexM::WaitForRegisterReady() {
    for (int i = 0; i < kRegisterReadyRetries; i++) {
        uint32_t dhcsr = 0;
        if (!dap_.Read32(kDhcsr, &dhcsr)) {
            return false;
        }
        if (dhcsr & kSRegRdy) {
            return true;
        }
    }
    ESP_LOGW(TAG, "Core register transfer timed out");
    return false;
}

bool CortexM::ReadRegister(uint8_t regsel, uint32_t* value) {
    return dap_.Write32(kDcrsr, regsel) && WaitForRegisterReady() && dap_.Read32(kDcrdr, value);
}

bool CortexM::WriteRegister(uint8_t regsel, uint32_t value) {
    return dap_.Write32(kDcrdr, value) && dap_.Write32(kDcrsr, regsel | kRegWrite) && WaitForRegisterReady();
}

bool CortexM::WriteBreakpoint(int index) {
    const Breakpoint& bp = breakpoints_[index];
    uint32_t value = 0;
    if (bp.used) {
        if (fpb_revision_ == 0) {
            // COMP[28:2], REPLACE: 01 lower halfword, 10 upper, 11 both
            value = (bp.addr & 0x1FFFFFFC) | ((uint32_t)bp.halves << 30) | 1;
        } else {
            value = bp.addr | 1;
        }
    }
    return dap_.Write32(kFpComp0 + index * 4, value);
}

bool CortexM::SetBreakpoint(uint32_t addr) {
    addr &= ~1u;
    if (fpb_revision_ == 0) {
        // Rev 1 only covers the code region
        if (addr >= 0x20000000) {
            return false;
        }
        uint32_t word = addr & ~3u;
        uint8_t half = (addr & 2) ? 2 : 1;
        for (int i = 0; i < num_breakpoints_; i++) {
            if (breakpoints_[i].used && breakpoints_[i].addr == word) {
                breakpoints_[i].halves |= half;
                return WriteBreakpoint(i);
            }
        }
        for (int i = 0; i < num_breakpoints_; i++) {
            if (!breakpoints_[i].used) {
                breakpoints_[i] = {true, word, half};
                return WriteBreakpoint(i);
            }
        }
        return false;
    }
    for (int i = 0; i < num_breakpoints_; i++) {
        if (breakpoints_[i].used && breakpoints_[i].addr == addr) {
            return true;
        }
    }
    for (int i = 0; i < num_breakpoints_; i++) {
        if (!breakpoints_[i].used) {
            breakpoints_[i] = {true, addr, 0};
            return WriteBreakpoint(i);
        }
    }
    return false;
}

bool CortexM::ClearBreakpoint(uint32_t addr) {
    addr &= ~1u;
    for (int i = 0; i < num_breakpoints_; i++) {
        Breakpoint& bp = breakpoints_[i];
        if (!bp.used) {
            continue;
        }
        if (fpb_revision_ == 0 && bp.addr == (addr & ~3u)) {
            bp.halves &= ~((addr & 2) ? 2 : 1);
            if (bp.halves == 0) {
                bp = Breakpoint();
            }
            return WriteBreakpoint(i);
        }
        if (fpb_revision_ != 0 && bp.addr == addr) {
            bp = Breakpoint();
            return WriteBreakpoint(i);
        }
    }
    return true;  // Not set: nothing to do
}

bool CortexM::WriteWatchpoint(int index) {
    const Watchpoint& wp = watchpoints_[index];
    uint32_t base = kDwtComp0 + index * 16;
    if (!wp.used) {
        return dap_.Write32(base + 8, 0);
    }
    uint32_t function;
    if (v8m_) {
        // MATCH: 0100 read/write, 0101 write, 0110 read. ACTION 01: debug
        // event. DATAVSIZE: log2(len).
        uint32_t match = wp.type == WatchType::kAccess ? 4 : wp.type == WatchType::kWrite ? 5 : 6;
        uint32_t size = wp.len == 4 ? 2 : wp.len == 2 ? 1 : 0;
        function = match | (1 << 4) | (size << 10);
        return dap_.Write32(base, wp.addr) && dap_.Write32(base + 8, function);
    }
    // 0101 read, 0110 write, 0111 read/write. MASK: log2(len) address bits ignored.
    function = wp.type == WatchType::kRead ? 5 : wp.type == WatchType::kWrite ? 6 : 7;
    uint32_t mask = __builtin_ctz(wp.len);
    return dap_.Write32(base, wp.addr) && dap_.Write32(base + 4, mask) && dap_.Write32(base + 8, function);
}

bool CortexM::SetWatchpoint(uint32_t addr, uint32_t len, WatchType type) {
    if (len == 0 || (len & (len - 1)) != 0 || (addr & (len - 1)) != 0 || (v8m_ && len > 4)) {
        return false;
    }
    for (int i = 0; i < num_watchpoints_; i++) {
        Watchpoint& wp = watchpoints_[i];
        if (wp.used && wp.addr == addr && wp.len == len && wp.type == type) {
            return true;
        }
    }
    for (int i = 0; i < num_watchpoints_; i++) {
        if (!watchpoints_[i].used) {
            watchpoints_[i] = {true, addr, len, type};
            return WriteWatchpoint(i);
        }
    }
    return false;
}

bool CortexM::ClearWatchpoint(uint32_t addr, uint32_t len, WatchType type) {
    for (int i = 0; i < num_watchpoints_; i++) {
        Watchpoint& wp = watchpoints_[i];
        if (wp.used && wp.addr == addr && wp.len == len && wp.type == type) {
            wp = Watchpoint();
            return WriteWatchpoint(i);
        }
    }
    return true;
}

bool CortexM::ClearAll() {
    bool ok = true;
    for (int i = 0; i < num_breakpoints_; i++) {
        breakpoints_[i] = Breakpoint();
        ok = WriteBreakpoint(i) && ok;
    }
    for (int i = 0; i < num_watchpoints_; i++) {
        watchpoints_[i] = Watchpoint();
        ok = WriteWatchpoint(i) && ok;
    }
    return ok;
}

void CortexM::ForgetAll() {
    for (auto& bp : breakpoints_) {
        bp = Breakpoint();
    }
    for (auto& wp : watchpoints_) {
        wp = Watchpoint();
    }
}
