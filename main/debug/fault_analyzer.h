#ifndef FAULT_ANALYZER_H
#define FAULT_ANALYZER_H

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// What an analysis found. GetFindingKey() names them for the admin page,
// which has its own texts.
enum class FaultFinding : uint8_t {
    kLockup,
    // CFSR (mainline cores)
    kIaccViol,
    kDaccViol,      // address: MMFAR if valid
    kMUnstkErr,
    kMStkErr,
    kMLspErr,
    kIBusErr,
    kPreciseErr,    // address: BFAR if valid
    kImpreciseErr,
    kUnstkErr,
    kStkErr,
    kLspErr,
    kUndefInstr,
    kInvState,
    kInvPc,
    kNoCp,
    kStkOf,
    kUnaligned,
    kDivByZero,
    // HFSR
    kVectTbl,
    kForced,
    kDebugEvt,
    // Inferred from the stacked frame and the instruction at its PC
    kNullCall,
    kThumbClear,        // address: PC
    kPcNotExecutable,   // address: PC
    kPcNoMemory,        // address: PC
    kWrongArch,         // address: opcode
    kUdf,
    kUnalignedAccess,   // address, extra: access size
    kNoMemoryAccess,    // address
    kPeripheralAccess,  // address
    kReadOnlyWrite,     // address
    kFrameUnreadable,   // address: frame
    kFrameNotFound,
    kNotAtEntry,
    // Vector table
    kBadInitialSp,      // address: the initial SP
    kBadVector,         // address: the vector, extra: its number
    kBadVectorTable,    // address: VTOR
    // No fault
    kNoFault,
    kStaleFlags,
};

struct FaultReport {
    struct Finding {
        FaultFinding code;
        bool has_address = false;
        uint32_t address = 0;
        uint32_t extra = 0;
    };

    bool fault = false;   // In a fault handler or locked up
    int exception = 0;    // Active exception (IPSR)
    bool lockup = false;
    // Halted on the first instruction of the handler (fault catch): all
    // registers are as they were when the fault happened
    bool at_entry = false;
    uint32_t pc = 0;      // Current, in the handler
    uint32_t lr = 0;
    uint32_t vtor = 0;

    // The frame the core stacked on exception entry: the faulting code
    bool frame = false;
    bool psp = false;     // On the process stack
    uint32_t frame_address = 0;
    uint32_t stacked[8] = {};  // r0 r1 r2 r3 r12 lr pc xpsr
    uint32_t sp = 0;      // Of the faulting code, before the frame was stacked

    // Mainline cores only
    bool has_status = false;
    uint32_t cfsr = 0;
    uint32_t hfsr = 0;
    uint32_t mmfar = 0;
    uint32_t bfar = 0;

    // At the stacked PC; empty if not read
    std::string instruction;

    std::vector<Finding> findings;

    std::string source;    // "gdb", "web" or "monitor" (FaultMonitor)
    int64_t time_us = 0;   // esp_timer_get_time() of the analysis
};

/**
 * Why the target is in a fault handler: the fault status registers of
 * ARMv7-M / ARMv8-M mainline cores (CFSR, HFSR, MMFAR, BFAR), and for every
 * core the frame stacked on exception entry, the instruction at its PC (the
 * load / store address it used, on ARMv6-M where nothing else tells it) and
 * the vector table.
 *
 * Exact when the core halted on the handler's first instruction (fault
 * catch, CortexM::SetFaultCatch): every register still holds the faulting
 * value. Later, the handler may have changed them: the report says so.
 *
 * The last report with a fault is kept for the admin page.
 */
class FaultAnalyzer {
public:
    static FaultAnalyzer& GetInstance() {
        static FaultAnalyzer instance;
        return instance;
    }
    FaultAnalyzer(const FaultAnalyzer&) = delete;
    FaultAnalyzer& operator=(const FaultAnalyzer&) = delete;

    // HardFault, MemManage, BusFault, UsageFault, SecureFault
    static bool IsFault(int exception) { return exception >= 3 && exception <= 7; }
    // e.g. "HardFault", "IRQ 5"; "Thread" for 0
    static std::string GetExceptionName(int exception);
    static const char* GetFindingKey(FaultFinding finding);
    // For GDB's console, in English
    static std::string Format(const FaultReport& report);

    // The core must be halted, Probe's mutex held. report must be new, with
    // lockup set if the core was locked up before it was halted (the halt
    // ends lockup on some cores). False if the target could not be reached.
    bool Analyze(const char* source, FaultReport* report);
    // For the admin page, the core running or halted, Probe's mutex held: a
    // core running in a fault handler (or locked up) is halted for the
    // analysis and resumed after it
    bool AnalyzeNow(const char* source, FaultReport* report);

    // False if there was none
    bool GetLast(FaultReport* report);
    // Changes with every new report kept
    uint32_t GetSequence();

private:
    FaultAnalyzer() = default;

    void Keep(const FaultReport& report);

    std::mutex mutex_;
    bool has_last_ = false;
    FaultReport last_;
    uint32_t sequence_ = 0;
};

#endif // FAULT_ANALYZER_H
