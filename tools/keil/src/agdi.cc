// µVision debug driver (AGDI) on top of the GDB server of the ESP32 debugger.
//
// µVision loads the DLL, calls the AG_xxx functions below and expects the
// driver to run, stop and inspect the target. Arm's Cortex-M driver template
// (DbgCM) shows what µVision expects of each call; this driver follows it,
// but leaves the debug logic to the GDB server: memory, registers,
// breakpoints and flash programming become GDB packets.

#include "driver.h"
#include "i18n.h"
#include "register_view.h"
#include "rtt_printf.h"
#include "setup_dialog.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <set>
#include <string>

struct bom* pio = nullptr;  // Declared by BOM.H

namespace driver {

HMODULE module = nullptr;
pCBF callback = nullptr;
HWND main_window = nullptr;
DriverConfig config;
DebugSession* session = nullptr;
volatile bool running = false;

} // namespace driver

using namespace driver;

namespace {

constexpr char kTitle[] = "ESP32 GDB Server";
// Interrupt sent but the target not halted yet: sent again after this long
constexpr int kInterruptRetryMs = 1000;
// While running: how often the target is checked and µVision's windows updated
constexpr int kPollMs = 50;
constexpr int kPeriodicMs = 500;

// Memory attributes (Arm template's Collect.h)
constexpr DWORD ATRX_EXEC = 0x00000001;
constexpr DWORD ATRX_READ = 0x00000002;
constexpr DWORD ATRX_WRITE = 0x00000004;
constexpr DWORD ATRX_EXECD = 0x00000100;
constexpr DWORD ATRX_ITAKEN = 0x00000200;
constexpr DWORD ATRX_BREAK = 0x00000400;
constexpr DWORD ATRX_BPDIS = 0x00000800;
constexpr DWORD ATRX_BPQ = ATRX_BREAK | ATRX_BPDIS | ATRX_EXECD | ATRX_ITAKEN;

// Cortex-M debug registers
constexpr uint32_t kDemcr = 0xE000EDFC;
constexpr uint32_t kDemcrTrcena = 1u << 24;
constexpr uint32_t kDwtCtrl = 0xE0001000;
constexpr uint32_t kDwtCyccnt = 0xE0001004;

struct dbgblk* pdbg = nullptr;
DWORD uv_message = 0;          // Registered message for SendMessage
AG_BP** bp_head = nullptr;     // µVision's breakpoint list
UL32* current_pc = nullptr;    // µVision's PC
HWND* modeless_dialog = nullptr;
SUPP supp;

volatile bool stop_run = false;     // Stop button
volatile bool bp_changed = false;   // Breakpoints changed while running
bool skip_bkpt = false;             // Step over a BKPT instruction at the PC
bool multiple_step = false;         // HLL step in progress (µVision steps repeatedly)
uint32_t go_until = 0xFFFFFFFF;     // Temporary breakpoint of the current Go
bool flash_differs_warned = false;  // Loaded program not in the flash: said once per session

// AG_GoStep in progress (on µVision's execution thread): the session must not
// be closed under it
volatile bool in_go = false;

// The connection is gone: the driver stops. Set from the execution thread
// (Go) and the GUI thread alike.
std::atomic<bool> play_dead{false};
bool play_dead_done = false;  // GUI thread only
std::mutex play_dead_mutex;   // Guards play_dead_message
std::string play_dead_message;

std::mutex output_mutex;
std::string pending_output;

RttPrintf rtt;  // RTT to the Debug (printf) Viewer

bool cycles_available = false;
uint32_t cycles_last = 0;
uint64_t cycles_total = 0;

//--- Messages ---------------------------------------------------------------

// Texts come from i18n (UTF-8); Flush and MessageBoxText hand them to µVision
// in its code page

// One line for the command / build window
void PrintText(const std::string& line) {
    std::lock_guard<std::mutex> lock(output_mutex);
    pending_output += line + "\n";
}

std::string Hex(uint32_t value) {
    char text[16];
    snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(value));
    return text;
}

// Callbacks that return a pointer. AGDI.H declares the callback with a 32-bit
// result; called with a pointer-sized one, a 64-bit µVision's pointer stays whole.
void* CallbackPointer(U32 code, void* vp) {
    using PointerCallback = uintptr_t (*)(U32, void*);
    return reinterpret_cast<void*>(reinterpret_cast<PointerCallback>(reinterpret_cast<void*>(callback))(code, vp));
}

// µVision's state, as the Arm template gets it: from the debug block
void TakeBom(struct dbgblk* block) {
    if (block != nullptr && block->pDbgX != nullptr && block->pDbgX->pBom != nullptr) {
        pio = static_cast<struct bom*>(block->pDbgX->pBom);
    }
}

bool OnGuiThread() {
    return main_window != nullptr && GetWindowThreadProcessId(main_window, nullptr) == GetCurrentThreadId();
}

void SetPlayDead(const std::string& message) {
    std::lock_guard<std::mutex> lock(play_dead_mutex);
    if (!play_dead) {
        play_dead_message = message;
        play_dead = true;
    }
}

void CheckConnection() {
    if (session != nullptr && session->IsBroken()) {
        // The plain "connection lost" said once, not as its own detail
        const std::string error = session->LastError();
        SetPlayDead(error == i18n::Get(i18n::kErrConnectionLost) ? std::string(i18n::Get(i18n::kConnectionLostNoDetail))
                                                                 : i18n::Format(i18n::kConnectionLost, {error}));
    }
}

// Serial window #4 of µVision (n1 = 3) is the Debug (printf) Viewer
void PrintfViewerOut(const std::string& text) {
    if (main_window == nullptr) {
        return;
    }
    struct SerAS out;
    memset(&out, 0, sizeof(out));
    out.n1 = 3;
    out.n2 = static_cast<DWORD>(text.size());
    out.v.pS = const_cast<SC8*>(reinterpret_cast<const SC8*>(text.data()));
    SendMessage(main_window, uv_message, MSG_UV2_SERBOUT, reinterpret_cast<LPARAM>(&out));
}

// RTT channel 0 to the Debug (printf) Viewer, if chosen in the settings
void StartRtt() {
    if (!config.rtt_printf) {
        return;
    }
    std::string address = config.host + ":" + std::to_string(config.rtt_port);
    std::string error;
    bool ok = rtt.Start(
        config.host, config.rtt_port, PrintfViewerOut,
        []() {
            if (!play_dead) {  // Lost with the GDB connection: that message says it
                PrintText(i18n::Get(i18n::kRttClosed));
                Flush();
            }
        },
        &error);
    PrintText(ok ? i18n::Format(i18n::kRttStarted, {address}) : i18n::Format(i18n::kRttCannotConnect, {error}));
}

// The reader may be sending to µVision's window: on its thread, take those
// messages while waiting, or both would wait for each other
void StopRtt() {
    rtt.Stop([]() {
        if (OnGuiThread()) {
            MSG msg;
            PeekMessage(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
    });
}

void CloseSession() {
    StopRtt();
    if (session != nullptr) {
        session->Close();
        delete session;
        session = nullptr;
    }
}

// Shuts the driver down once the connection is gone; only on µVision's GUI
// thread, as the Arm template does
void ExecPlayDead() {
    // During a Go: the next call on the GUI thread after it does it
    if (!play_dead || play_dead_done || !OnGuiThread() || in_go) {
        return;
    }
    play_dead_done = true;
    Flush();
    std::string message;
    {
        std::lock_guard<std::mutex> lock(play_dead_mutex);
        message = play_dead_message;
    }
    if (!message.empty()) {
        MessageBoxText(message.c_str(), MB_OK | MB_ICONHAND);
    }
    CloseSession();
    if (pio != nullptr && !pio->FlashLoad) {
        PostMessage(main_window, uv_message, MSG_UV2_TERMINATE, 0);
    }
}

//--- Memory attribute map (as in the Arm template) ------------------------

struct Emm {
    DWORD* mem;
    DWORD* atr;
};
constexpr size_t kSegmentBytes = 65536 + 4;
Emm (*slots[256])[256];

DWORD* GetAttr(DWORD address) {
    Emm (*s)[256] = slots[address >> 24];
    if (s == nullptr) {
        return nullptr;
    }
    Emm& acc = (*s)[(address >> 16) & 0xFF];
    return acc.atr != nullptr ? &acc.atr[(address & 0xFFFF) >> 2] : nullptr;
}

WORD* GetAttr16(DWORD address) {
    Emm (*s)[256] = slots[address >> 24];
    if (s == nullptr) {
        return nullptr;
    }
    Emm& acc = (*s)[(address >> 16) & 0xFF];
    return acc.atr != nullptr ? reinterpret_cast<WORD*>(acc.atr) + ((address & 0xFFFF) >> 1) : nullptr;
}

void MapSegment(DWORD segment, DWORD offset, DWORD length, DWORD attributes) {
    if (length == 0) {
        return;
    }
    DWORD address = (segment << 16) + offset;
    Emm (*&s)[256] = slots[address >> 24];
    if (s == nullptr) {
        s = static_cast<Emm (*)[256]>(calloc(sizeof(Emm) * 256, 1));
        if (s == nullptr) {
            return;
        }
    }
    Emm& acc = (*s)[(address >> 16) & 0xFF];
    if (acc.mem == nullptr) {
        acc.mem = static_cast<DWORD*>(calloc(kSegmentBytes, 1));
        acc.atr = static_cast<DWORD*>(calloc(kSegmentBytes, 1));
        if (acc.mem == nullptr || acc.atr == nullptr) {
            return;
        }
    }
    DWORD words = (length + 3) >> 2;
    DWORD* p = &acc.atr[(address & 0xFFFF) >> 2];
    for (DWORD n = 0; n < words; n++, p++) {
        *p = attributes == 0 ? 0 : (*p | attributes);  // Merge: keeps breakpoints
    }
}

void MapMemory(DWORD attributes, DWORD address, DWORD length) {
    DWORD segment = address >> 16;
    DWORD offset = address & 0xFFFF;
    while (offset + length > 0x10000) {
        MapSegment(segment, offset, 0x10000 - offset, attributes);
        segment++;
        length -= 0x10000 - offset;
        offset = 0;
    }
    MapSegment(segment, offset, length, attributes);
}

WORD* GetOrMapAttr16(DWORD address) {
    WORD* p = GetAttr16(address);
    if (p == nullptr) {
        MapMemory(ATRX_EXEC | ATRX_READ | ATRX_WRITE, address, (address & 2) ? 2 : 4);
        p = GetAttr16(address);
    }
    return p;
}

//--- Registers --------------------------------------------------------------

void ResetCycles() {
    cycles_total = 0;
    uint32_t value = 0;
    if (cycles_available && session != nullptr &&
        session->ReadMemory(kDwtCyccnt, reinterpret_cast<uint8_t*>(&value), 4)) {
        cycles_last = value;
    }
}

// Adds what CYCCNT counted since it was last read. Also while running
// (PeriodicUpdate), or a run longer than its wrap (2^32 cycles: under 30 s
// at 150 MHz) would lose cycles.
void UpdateCycles() {
    uint32_t value = 0;
    if (cycles_available && session != nullptr &&
        session->ReadMemory(kDwtCyccnt, reinterpret_cast<uint8_t*>(&value), 4)) {
        cycles_total += static_cast<uint32_t>(value - cycles_last);
        cycles_last = value;
    }
}

// The cycle counter of mainline cores (DWT CYCCNT), turned on
void EnableCycles() {
    cycles_available = false;
    if (session == nullptr || !session->GetCoreInfo().mainline) {
        return;
    }
    uint32_t demcr = 0;
    uint32_t ctrl = 0;
    if (!session->ReadMemory(kDemcr, reinterpret_cast<uint8_t*>(&demcr), 4)) {
        return;
    }
    demcr |= kDemcrTrcena;
    if (!session->WriteMemory(kDemcr, reinterpret_cast<uint8_t*>(&demcr), 4) ||
        !session->ReadMemory(kDwtCtrl, reinterpret_cast<uint8_t*>(&ctrl), 4)) {
        return;
    }
    if ((ctrl & 0x02000000) != 0) {  // NOCYCCNT
        return;
    }
    ctrl |= 1;
    cycles_available = session->WriteMemory(kDwtCtrl, reinterpret_cast<uint8_t*>(&ctrl), 4);
    ResetCycles();
}

//--- Breakpoints ------------------------------------------------------------

uint32_t WatchLength(const AG_BP* bp) {
    uint32_t size = bp->tsize != 0 ? bp->tsize : 1;
    if (bp->many > 1) {
        size *= bp->many;
    }
    return size;
}

int WatchType(const AG_BP* bp) {
    switch (bp->acc) {
        case 1: return 3;  // Read
        case 2: return 2;  // Write
        default: return 4; // Read/write
    }
}

uint32_t CurrentPc() {
    DebugSession::Registers regs;
    return GetRegisters(&regs) ? regs.r[DebugSession::kPc] : 0;
}

bool IsBreakAt(uint32_t pc) {
    if (go_until != 0xFFFFFFFF && (go_until & ~1u) == pc) {
        return true;
    }
    for (AG_BP* bp = *bp_head; bp != nullptr; bp = bp->next) {
        if (bp->enabled && bp->type == AG_ABREAK && (bp->Adr & ~1u) == pc) {
            return true;
        }
    }
    return false;
}

// Breakpoints to install: the enabled ones, the temporary one, none at 'skip'
// (stepping off it). false: one µVision may define is not supported.
bool CollectBreakpoints(std::set<DebugSession::Breakpoint>* wanted, uint32_t skip, std::string* error) {
    wanted->clear();
    for (AG_BP* bp = *bp_head; bp != nullptr; bp = bp->next) {
        if (!bp->enabled) {
            continue;
        }
        switch (bp->type) {
            case AG_ABREAK:
                if ((bp->Adr & ~1u) != skip) {
                    wanted->insert({0, bp->Adr & ~1u, 2});
                }
                break;
            case AG_WBREAK:
                wanted->insert({WatchType(bp), bp->Adr, WatchLength(bp)});
                break;
            case AG_CBREAK:
                *error = i18n::Get(i18n::kConditionalBreakpoints);
                return false;
            default:  // Tracepoints and others: not supported, ignored
                break;
        }
    }
    if (go_until != 0xFFFFFFFF && (go_until & ~1u) != skip) {
        wanted->insert({0, go_until & ~1u, 2});
    }
    return true;
}

bool InstallBreakpoints(uint32_t skip) {
    std::set<DebugSession::Breakpoint> wanted;
    std::string error;
    if (!CollectBreakpoints(&wanted, skip, &error)) {
        Flush();
        MessageBoxText(error.c_str(), MB_OK | MB_ICONHAND);
        return false;
    }
    DebugSession::Breakpoint failed{};
    bool removing = false;
    if (!session->SetBreakpoints(wanted, &failed, &removing)) {
        if (session->IsBroken()) {
            return false;
        }
        const auto& core = session->GetCoreInfo();
        std::string text =
            removing ? i18n::Format(i18n::kRemoveBreakpointFailed, {Hex(failed.address), session->LastError()})
            : failed.type == 0
                ? i18n::Format(i18n::kNoFreeBreakpoint, {Hex(failed.address), std::to_string(core.breakpoints)})
                : i18n::Format(i18n::kBadWatchpoint, {Hex(failed.address), std::to_string(failed.length),
                                                      std::to_string(core.watchpoints)});
        Flush();
        MessageBoxText(text.c_str(), MB_OK | MB_ICONHAND);
        return false;
    }
    return true;
}

void SetHit(AG_BP* bp, DWORD address, DWORD access, DWORD pc) {
    pio->hitbp.nAdr = address;
    pio->hitbp.nAcc = static_cast<WORD16>(access);
    pio->hitbp.nPC = pc;
    pio->hitbp.nBpNum = bp != nullptr ? static_cast<WORD16>(bp->number) : 0xFFFF;
    pio->hitbp.nTickMark = bp != nullptr ? bp->nTickMark : 0;
}

void ExecuteCommand(char* command) {
    // µVision may read memory for it: the target is halted now
    running = false;
    callback(AG_CB_EXECCMD, command);
    running = true;
}

// Which breakpoint stopped the target, as BrkWalk in the template.
// 1: stop; 0: run on (count not reached, command executed, condition false);
// 2: stopped for another reason.
int CheckBreak(const DebugSession::StopInfo& stop, bool step) {
    uint32_t pc = CurrentPc();
    // A fault stops also a step (off a breakpoint, or of a Go)
    if (stop.kind == DebugSession::StopKind::kFault || (!step && stop.kind == DebugSession::StopKind::kInterrupted)) {
        SetHit(nullptr, pc, stop_run ? HIT_ESC : HIT_EXEC, pc);
        return 1;
    }
    int reason = 2;
    for (AG_BP* bp = *bp_head; bp != nullptr; bp = bp->next) {
        if (!bp->enabled) {
            continue;
        }
        if (bp->type == AG_ABREAK && (step || stop.kind == DebugSession::StopKind::kBreak) &&
            (bp->Adr & ~1u) == pc) {
            SetHit(bp, pc, HIT_EXEC, pc);
            if (bp->rcount == 1) {
                if (bp->cmd != nullptr) {
                    ExecuteCommand(bp->cmd);
                    // Run-to destination: stop anyway
                    return go_until != 0xFFFFFFFF && (go_until & ~1u) == pc ? 1 : 0;
                }
                return 1;
            }
            bp->rcount--;
            return 0;
        }
        if (bp->type == AG_WBREAK && stop.kind == DebugSession::StopKind::kWatch &&
            stop.watch_address - bp->Adr < WatchLength(bp)) {
            if (bp->ReCalc && bp->ep != nullptr) {
                running = false;
                U32 result = callback(AG_CB_TRUEXPR, bp->ep);
                running = true;
                if (result == 0) {
                    reason = 0;  // Condition false: run on
                    continue;
                }
            }
            DWORD access = bp->acc == 1 ? HIT_READ : bp->acc == 3 ? (HIT_READ | HIT_WRITE) : HIT_WRITE;
            SetHit(bp, stop.watch_address, access, pc);
            if (bp->rcount == 1) {
                if (bp->cmd != nullptr) {
                    ExecuteCommand(bp->cmd);
                    return 0;
                }
                return 1;
            }
            bp->rcount--;
            return 0;
        }
    }
    SetHit(nullptr, pc, stop_run ? HIT_ESC : HIT_EXEC, pc);
    return reason;
}

// A BKPT instruction (__breakpoint()) at the PC is stepped over by moving the PC
void SkipBkptInstruction() {
    if (!skip_bkpt) {
        return;
    }
    if (multiple_step) {
        skip_bkpt = false;
    }
    uint32_t pc = CurrentPc();
    uint16_t opcode = 0;
    if (session->ReadMemory(pc, reinterpret_cast<uint8_t*>(&opcode), 2) && (opcode >> 8) == 0xBE) {
        // Not SetRegister: that refuses while a Go is in progress (this one)
        if (session->WriteRegister(DebugSession::kPc, pc + 2)) {
            CurrentPc();
        }
    }
}

// One instruction, without a breakpoint at the PC (it would hit again)
bool StepOnce(DebugSession::StopInfo* stop) {
    uint32_t pc = CurrentPc();
    if (!InstallBreakpoints(pc)) {
        return false;
    }
    if (!session->Step(stop)) {
        return false;
    }
    CurrentPc();  // Tells µVision
    return true;
}

void PeriodicUpdate() {
    UpdateCycles();
    Flush();
    if (pio->periodic) {
        DWORD updates = VW_MEMORY | VW_WATCHWINDOW | VW_LOGIC_ANALYZER | VW_RTXVIEW | VW_PERIDIALOGS |
                        VW_AGDIDIALOGS | VW_COMPONENTS;
        pio->Notify(UV_UPDATE_SELECTIVE, reinterpret_cast<void*>(static_cast<uintptr_t>(updates)));
    }
}

// Runs until the target stops; false when the connection failed
bool RunUntilStop(DebugSession::StopInfo* stop, bool* breakpoints_changed) {
    *breakpoints_changed = false;
    if (!session->Resume()) {
        return false;
    }
    bool interrupted = false;
    auto last_update = std::chrono::steady_clock::now();
    auto last_interrupt = last_update;
    while (true) {
        switch (session->WaitForStop(kPollMs, stop)) {
            case DebugSession::Wait::kStopped:
                CurrentPc();
                return true;
            case DebugSession::Wait::kError:
                if (!session->IsBroken()) {
                    PrintText(session->LastError());  // The target did not start
                }
                return false;
            case DebugSession::Wait::kTimeout:
                break;
        }
        auto now = std::chrono::steady_clock::now();
        if (!interrupted && (stop_run || bp_changed)) {
            // A breakpoint change needs the target halted for a moment
            *breakpoints_changed = !stop_run;
            bp_changed = false;
            interrupted = true;
            last_interrupt = now;
            session->Interrupt();
        } else if (interrupted && now - last_interrupt >= std::chrono::milliseconds(kInterruptRetryMs)) {
            // Not halted yet: the server could not halt it (it says why on
            // the console), try again
            *breakpoints_changed = *breakpoints_changed && !stop_run;
            last_interrupt = now;
            session->Interrupt();
        }
        if (now - last_update >= std::chrono::milliseconds(kPeriodicMs)) {
            last_update = now;
            PeriodicUpdate();
        }
    }
}

// Go until 'address' (0xFFFFFFFF: no such address) or a breakpoint stops it
void GoUntil(uint32_t address) {
    if (stop_run) {
        stop_run = false;
        return;
    }
    go_until = address;
    SkipBkptInstruction();
    bool stepped_off = false;
    while (!stop_run && !play_dead) {
        DebugSession::StopInfo stop;
        uint32_t pc = CurrentPc();
        if (!stepped_off && IsBreakAt(pc)) {
            // Breakpoint at the PC: step off it first
            stepped_off = true;
            if (!StepOnce(&stop)) {
                break;
            }
            int result = CheckBreak(stop, true);
            if (result == 1) {
                break;
            }
            // On another breakpoint that runs on (count, command): step off
            // that one too, or running would hit and count it again
            stepped_off = result != 0;
            continue;
        }
        stepped_off = false;
        if (!InstallBreakpoints(0xFFFFFFFF)) {
            break;
        }
        bool breakpoints_changed = false;
        if (!RunUntilStop(&stop, &breakpoints_changed)) {
            break;
        }
        if (breakpoints_changed && stop.kind == DebugSession::StopKind::kInterrupted) {
            stepped_off = true;  // Halted by us between two instructions: no breakpoint hit here
            continue;
        }
        pc = CurrentPc();
        int result = CheckBreak(stop, false);
        if (result != 0 || (address != 0xFFFFFFFF && pc == (address & ~1u))) {
            break;
        }
    }
    go_until = 0xFFFFFFFF;
    CheckConnection();
}

//--- Flash download ---------------------------------------------------------

OIL progress_bar;

void ProgressStart(const char* label) {
    static char text[64];
    strncpy(text, i18n::ToAnsi(label).c_str(), sizeof(text) - 1);
    progress_bar.Job = PROGRESS_INITTXT;
    progress_bar.pos = 0;
    progress_bar.low = 0;
    progress_bar.hig = 100;
    progress_bar.label = reinterpret_cast<SC8*>(text);
    progress_bar.ctext = nullptr;
    callback(AG_CB_PROGRESS, &progress_bar);
}

void ProgressSet(uint64_t done, uint64_t total) {
    int percent = total > 0 ? static_cast<int>(done * 100 / total) : 0;
    if (percent != progress_bar.pos) {
        progress_bar.Job = PROGRESS_SETPOS;
        progress_bar.pos = percent;
        callback(AG_CB_PROGRESS, &progress_bar);
    }
}

void ProgressStop() {
    progress_bar.Job = PROGRESS_SETPOS;
    progress_bar.pos = 100;
    callback(AG_CB_PROGRESS, &progress_bar);
    progress_bar.Job = PROGRESS_KILL;
    callback(AG_CB_PROGRESS, &progress_bar);
}

// Blocks come in any order and may overlap (a later one wins): each block
// of the image is contiguous and apart from the others
void AddToImage(DebugSession::Image* image, uint32_t start, const uint8_t* data, uint32_t length) {
    uint64_t from = start;
    uint64_t to = from + length;
    std::vector<uint8_t> merged(data, data + length);
    // Blocks that overlap or touch it are merged into it
    auto it = image->upper_bound(start);
    if (it != image->begin() && std::prev(it)->first + std::prev(it)->second.size() >= from) {
        --it;
    }
    while (it != image->end() && it->first <= to) {
        uint64_t at = it->first;
        uint64_t end = at + it->second.size();
        uint64_t new_from = std::min(from, at);
        uint64_t new_to = std::max(to, end);
        std::vector<uint8_t> bytes(new_to - new_from);
        std::copy(it->second.begin(), it->second.end(), bytes.begin() + (at - new_from));
        std::copy(merged.begin(), merged.end(), bytes.begin() + (from - new_from));  // Newer wins
        merged.swap(bytes);
        from = new_from;
        to = new_to;
        it = image->erase(it);
    }
    (*image)[static_cast<uint32_t>(from)] = std::move(merged);
}

DWORD FlashLoad() {
    if (!config.erase_all && !config.program && !config.verify && !config.reset_run) {
        MessageBoxText(i18n::Get(i18n::kNoFlashOperation), MB_OK);
        return 0;
    }
    // The image, merged into contiguous blocks
    DebugSession::Image image;
    FLASHPARM* block = static_cast<FLASHPARM*>(CallbackPointer(AG_CB_GETFLASHPARAM, nullptr));
    if (block != nullptr && block->ActSize == 0) {
        block->many = 0;
    }
    while (block != nullptr && block->many != 0) {
        AddToImage(&image, block->start, block->image, block->many);
        block = static_cast<FLASHPARM*>(CallbackPointer(AG_CB_GETFLASHPARAM, block));
    }

    std::string error;
    uint64_t bytes = 0;
    for (const auto& [address, data] : image) {
        bytes += data.size();
    }
    auto started = std::chrono::steady_clock::now();
    if (config.program) {
        ProgressStart(i18n::Get(i18n::kProgressProgramming));
        bool ok = session->ProgramFlash(image, config.erase_all, ProgressSet, &error);
        ProgressStop();
        if (!ok) {
            PrintText(i18n::Format(i18n::kFlashDownloadFailed, {error}));
            return 1;
        }
        double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        char duration[32];
        snprintf(duration, sizeof(duration), "%.1f", seconds);
        PrintText(i18n::Format(i18n::kProgrammingDone, {std::to_string(bytes), duration}));
    } else if (config.erase_all) {
        if (!session->EraseAllFlash(&error)) {
            PrintText(i18n::Format(i18n::kFlashEraseFailed, {error}));
            return 1;
        }
        PrintText(i18n::Get(i18n::kFullEraseDone));
    }
    if (config.verify) {
        ProgressStart(i18n::Get(i18n::kProgressVerify));
        bool match = false;
        uint32_t mismatch = 0;
        bool ok = session->VerifyImage(image, ProgressSet, &match, &mismatch, &error);
        ProgressStop();
        if (!ok) {
            PrintText(i18n::Format(i18n::kVerifyFailed, {error}));
            return 1;
        }
        if (!match) {
            PrintText(i18n::Format(i18n::kVerifyMismatch, {Hex(mismatch)}));
            return 1;
        }
        PrintText(i18n::Get(i18n::kVerifyOk));
    }
    if (config.reset_run) {
        if (session->Reset(false)) {
            PrintText(i18n::Get(i18n::kApplicationRunning));
        } else {
            PrintText(i18n::Format(i18n::kResetFailedWarning, {session->LastError()}));
        }
    }
    // µVision prints "Flash Load finished at ..." itself
    return 0;
}

//--- Connection -------------------------------------------------------------

U32 InitTarget() {
    if (config.host.empty()) {
        MessageBoxText(i18n::Get(i18n::kAddressNotSet), MB_OK | MB_ICONHAND);
        return 1;
    }
    session = new DebugSession();
    session->SetOutputHandler([](const std::string& text) { Print("%s", text.c_str()); });
    DebugSession::Options options;
    options.host = config.host;
    options.port = config.port;
    std::string error;
    if (!session->Open(options, &error)) {
        std::string text = i18n::Format(i18n::kCannotConnectDebugger,
                                        {config.host + ":" + std::to_string(config.port), error});
        delete session;
        session = nullptr;
        MessageBoxText(text.c_str(), MB_OK | MB_ICONHAND);
        return 1;
    }
    const auto& core = session->GetCoreInfo();
    std::string name = core.name.empty() ? i18n::Get(i18n::kUnknownCore) : core.name;
    if (core.fpu) {
        name = i18n::Format(i18n::kCoreWithFpu, {name});
    }
    PrintText(i18n::Format(i18n::kConnectedTo, {config.host + ":" + std::to_string(config.port), name,
                                                std::to_string(core.breakpoints), std::to_string(core.watchpoints)}) +
              (session->HasWatch() ? "" : i18n::Get(i18n::kMemoryNotReadable)));
    if (session->GetFlashRegions().empty()) {
        PrintText(i18n::Get(i18n::kNoFlashDriverWarning));
    }
    return 0;
}

} // namespace

//--- Shared helpers ------------------------------------------------------------

namespace driver {

bool GetRegisters(DebugSession::Registers* registers) {
    if (session == nullptr || !session->ReadRegisters(registers)) {
        return false;
    }
    if (current_pc != nullptr) {
        *current_pc = registers->r[DebugSession::kPc];
    }
    pio->Thumb = (registers->r[DebugSession::kXpsr] >> 24) & 1;
    return true;
}

bool SetRegister(int number, uint64_t value) {
    if (session == nullptr || running) {
        return false;
    }
    bool ok = session->WriteRegister(number, value);
    if (ok && number == DebugSession::kPc && current_pc != nullptr) {
        *current_pc = static_cast<UL32>(value);
    }
    return ok;
}

uint64_t GetCycles() {
    if (!running) {
        UpdateCycles();
    }
    return cycles_total;
}

void Print(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    std::lock_guard<std::mutex> lock(output_mutex);
    pending_output += text;
}

void Flush() {
    std::string text;
    {
        std::lock_guard<std::mutex> lock(output_mutex);
        text.swap(pending_output);
    }
    if (text.empty() || main_window == nullptr || pio == nullptr) {
        return;
    }
    // One line per message, each with its newline. The build window shows each
    // message as a line anyway, but the log of "UV4 -f/-b -o" runs them together without it
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        std::string line = i18n::ToAnsi(text.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
        pos = end == std::string::npos ? text.size() : end + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        line += "\n";
        if (pio->FlashLoad) {
            SendMessage(main_window, uv_message, MSG_UV2_TRNLINE, reinterpret_cast<LPARAM>(line.c_str()));
        } else {
            SendMessage(main_window, uv_message, MSG_UV2_CMDLINE, reinterpret_cast<LPARAM>(line.c_str()));
        }
    }
}

UINT MessageBoxText(const char* text, UINT type) {
    std::string ansi = i18n::ToAnsi(text);
    if (callback == nullptr) {
        return static_cast<UINT>(MessageBoxA(main_window, ansi.c_str(), kTitle, type));
    }
    AG_MSGBOX box;
    box.hWnd = main_window;
    box.pMsg = ansi.c_str();
    box.pCaption = kTitle;
    box.uiType = type;
    box.uiDefAnswer = IDOK;
    return static_cast<UINT>(callback(AG_CB_MSGBOX, &box));
}

} // namespace driver

//--- Exports ---------------------------------------------------------------------

extern "C" {

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        module = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}

// µVision checks the driver with it first (ARM family) and hands over the debug block
int _EXPO_ EnumUvARM7(void* p, DWORD nCode) {
    if (nCode == 2) {
        pdbg = static_cast<struct dbgblk*>(p);
        TakeBom(pdbg);
        config = DriverConfig::Parse(pdbg != nullptr ? pdbg->TargArgs : nullptr);
        return 7;
    }
    return 0;
}

// The project, for the settings dialog's "Upload algorithm"
static ProjectContext GetProjectContext(const QDLL* q) {
    ProjectContext project;
    const struct dbgext* extended = pdbg != nullptr ? pdbg->pDbgX : nullptr;
    if (q->prjname != nullptr) {
        project.project = q->prjname;
    }
    if (extended != nullptr) {
        project.project_path.assign(extended->szPrjPath, strnlen(extended->szPrjPath, sizeof(extended->szPrjPath)));
        if (extended->pTargName != nullptr) {
            project.target = extended->pTargName;
        }
        project.tool_root.assign(extended->szTRoot, strnlen(extended->szTRoot, sizeof(extended->szTRoot)));
    }
    return project;
}

// Settings dialogs of Options for Target > Debug and Utilities
int _EXPO_ DllUv3Cap(DWORD nCode, void* p) {
    switch (nCode) {
        case 2:  // Family: ARM
            return 7;
        case 100:  // Can download to flash
            return 1;
        case 109:  // Debug block
            pdbg = static_cast<struct dbgblk*>(p);
            TakeBom(pdbg);
            return 0;
        case 1:     // Debug settings
        case 110: { // Utilities (flash) settings
            QDLL* q = static_cast<QDLL*>(p);
            DriverConfig settings = DriverConfig::Parse(q->value);
            if (!ShowSetupDialog(module, q->parent, &settings, GetProjectContext(q))) {
                return 0;
            }
            std::string text = settings.Format();
            if (q->value != nullptr && q->ValSize > 0) {
                strncpy(q->value, text.c_str(), static_cast<size_t>(q->ValSize) - 1);
                q->value[q->ValSize - 1] = '\0';
            }
            config = settings;
            return 1;
        }
    }
    return 0;
}

U32 _EXPO_ AG_Init(U16 nCode, void* vp) {
    U32 result = 0;
    switch (nCode & 0xFF00) {
        case AG_INITFEATURES:
            i18n::UseSaved();  // The language chosen in the settings, if µVision can show it
            {
                std::lock_guard<std::mutex> lock(play_dead_mutex);
                play_dead = false;
                play_dead_message.clear();
            }
            play_dead_done = false;
            stop_run = false;
            bp_changed = false;
            go_until = 0xFFFFFFFF;
            flash_differs_warned = false;
            memset(&supp, 0, sizeof(supp));
            supp.MemAccR = 1;     // Memory while running: through the watch connection
            supp.RegAccR = 0;     // Registers only while halted
            supp.ResetR = 0;      // Reset only while halted
            supp.ExtBrkSupp = 1;  // Breakpoints change while running (briefly halted)
            if (pdbg != nullptr) {
                config = DriverConfig::Parse(pdbg->TargArgs);
            }
            result = InitTarget();
            if (result == 0) {
                if (config.reset_after_connect || pio->FlashLoad) {
                    if (!session->Reset(true)) {
                        PrintText(i18n::Format(i18n::kResetFailedWarning, {session->LastError()}));
                    }
                }
                supp.MemAccR = session->HasWatch() ? 1 : 0;
                if (!pio->FlashLoad) {
                    register_view::Install(session->GetCoreInfo());
                    EnableCycles();
                    CurrentPc();
                    StartRtt();
                }
            }
            Flush();
            break;

        case AG_INITITEM:
            switch (nCode & 0x00FF) {
                case AG_INITMENU:  // No extension menu
                    *static_cast<DYMENU**>(vp) = nullptr;
                    break;
                case AG_INITEXTDLGUPD:
                    *static_cast<UC8**>(vp) = nullptr;
                    break;
                case AG_INITMHANDLEP:
                    modeless_dialog = static_cast<HWND*>(vp);
                    break;
                case AG_INITPHANDLEP:
                    main_window = static_cast<HWND>(vp);
                    break;
                case AG_INITINSTHANDLE:
                    break;
                case AG_INITBPHEAD:
                    bp_head = static_cast<AG_BP**>(vp);
                    break;
                case AG_INITCURPC:
                    current_pc = static_cast<UL32*>(vp);
                    break;
                case AG_INITUSRMSG:
                    uv_message = static_cast<DWORD>(reinterpret_cast<uintptr_t>(vp));
                    break;
                case AG_INITCALLBACK:
                    callback = reinterpret_cast<pCBF>(vp);
                    if (pio == nullptr) {
                        pio = static_cast<struct bom*>(CallbackPointer(AG_CB_GETBOMPTR, nullptr));
                    }
                    break;
                case AG_INITFLASHLOAD:
                    break;
                case AG_STARTFLASHLOAD:
                    result = session != nullptr ? FlashLoad() : 1;
                    Flush();
                    break;
            }
            break;

        case AG_GETFEATURE:
            switch (nCode & 0x00FF) {
                case AG_F_MEMACCR: result = supp.MemAccR; break;
                case AG_F_REGACCR: result = supp.RegAccR; break;
                case AG_F_RESETR: result = supp.ResetR; break;
                case AG_F_EXTBRKSUPP: result = supp.ExtBrkSupp; break;
                default: result = 0; break;
            }
            break;

        case AG_EXECITEM:
            switch (nCode & 0x00FF) {
                case AG_UNINIT:
                    if (pdbg != nullptr) {
                        std::string text = config.Format();
                        strncpy(pdbg->TargArgs, text.c_str(), sizeof(pdbg->TargArgs) - 1);
                    }
                    Flush();
                    CloseSession();
                    play_dead = true;  // Regular shutdown: no message
                    play_dead_done = true;
                    break;
                case AG_RESET:
                    if (session == nullptr || running) {
                        break;
                    }
                    if (!session->Reset(true)) {
                        PrintText(i18n::Format(i18n::kResetFailed, {session->LastError()}));
                    }
                    ResetCycles();
                    CurrentPc();
                    Flush();
                    break;
                case AG_RUNSTART:
                    multiple_step = false;
                    skip_bkpt = true;
                    break;
                case AG_RUNSTOP:
                    if (session != nullptr) {
                        session->InvalidateCaches();
                    }
                    break;
                case AG_STEPINTO_START:
                case AG_STEPLINE_START:
                case AG_OVERSTEP_START:
                    multiple_step = true;
                    skip_bkpt = true;
                    break;
            }
            break;
    }
    CheckConnection();
    ExecPlayDead();
    return result;
}

U32 _EXPO_ AG_MemAcc(U16 nCode, UC8* pB, GADR* pA, UL32 nMany) {
    if ((running && !supp.MemAccR) || play_dead || session == nullptr || main_window == nullptr) {
        ExecPlayDead();
        return AG_NOACCESS;
    }
    U32 error = 0;
    uint32_t failed = 0;
    switch (nCode) {
        case AG_READ:
        case AG_RDOPC:
            if (!session->ReadMemory(pA->Adr, pB, nMany, &failed)) {
                pA->ErrAdr = failed;
                error = AG_RDFAILED;
            } else {
                pA->ErrAdr = 0;
            }
            break;
        case AG_WRITE:
        case AG_WROPC: {
            // Memory writes cannot program flash (the flash download does):
            // writing to it succeeds when it already holds the data. Loading
            // the application for debugging writes code (AG_WROPC) and
            // read-only data such as the vector table (AG_WRITE).
            uint32_t address = pA->Adr;
            UL32 done = 0;
            pA->ErrAdr = 0;
            while (done < nMany) {
                UL32 n = 0;
                bool flash = session->InFlash(address + done);
                while (done + n < nMany && session->InFlash(address + done + n) == flash) {
                    n++;
                }
                if (flash) {
                    bool match = false;
                    bool checked = session->Holds(address + done, pB + done, n, &match);
                    if (pio->Loading) {
                        // Only a warning: debugging goes on with what the flash holds
                        if (checked && !match && !flash_differs_warned) {
                            flash_differs_warned = true;
                            PrintText(i18n::Format(i18n::kFlashDiffersWarning, {Hex(address + done)}));
                        }
                    } else if (!checked || !match) {
                        pA->ErrAdr = address + done;
                        error = AG_WRFAILED;
                        break;
                    }
                } else if (!session->WriteMemory(address + done, pB + done, n, &failed)) {
                    pA->ErrAdr = failed;
                    error = AG_WRFAILED;
                    break;
                }
                done += n;
            }
            break;
        }
        case AG_F_ERASE:
            if (pA != nullptr) {
                error = AG_INVALOP;  // Erasing a range: not supported
                break;
            }
            {
                std::string text;
                if (session->EraseAllFlash(&text)) {
                    PrintText(i18n::Get(i18n::kFullEraseDone));
                } else {
                    PrintText(i18n::Format(i18n::kFlashEraseFailed, {text}));
                    error = AG_WRFAILED;
                }
                // µVision prints "Flash Erase finished ..." itself
            }
            break;
        default:
            error = AG_INVALOP;
            break;
    }
    if (OnGuiThread()) {
        Flush();
    }
    CheckConnection();
    ExecPlayDead();
    return error;
}

U32 _EXPO_ AG_AllReg(U16 nCode, void* vp) {
    if (running || play_dead || session == nullptr) {
        ExecPlayDead();
        return AG_NOACCESS;
    }
    DebugSession::Registers regs;
    if (!GetRegisters(&regs)) {
        CheckConnection();
        ExecPlayDead();
        return AG_NOACCESS;
    }
    U32 error = 0;
    switch (nCode) {
        case AG_READ: {
            RgARMCM* out = static_cast<RgARMCM*>(vp);
            for (int i = 0; i < 16; i++) {
                out->Rn[i] = regs.r[i];
            }
            out->xPSR = regs.r[DebugSession::kXpsr];
            out->MSP = regs.r[DebugSession::kMsp];
            out->PSP = regs.r[DebugSession::kPsp];
            out->DSP = 0;
            out->SYS.R.PRIMASK = static_cast<BYTE>(regs.r[DebugSession::kPrimask]);
            out->SYS.R.BASEPRI = static_cast<BYTE>(regs.r[DebugSession::kBasepri]);
            out->SYS.R.FAULTMASK = static_cast<BYTE>(regs.r[DebugSession::kFaultmask]);
            out->SYS.R.CONTROL = static_cast<BYTE>(regs.r[DebugSession::kControl]);
            out->nCycles = static_cast<INT64>(GetCycles());
            break;
        }
        case AG_WRITE: {
            const RgARMCM* in = static_cast<const RgARMCM*>(vp);
            const uint32_t values[] = {in->xPSR, in->MSP, in->PSP, in->SYS.R.PRIMASK, in->SYS.R.BASEPRI,
                                       in->SYS.R.FAULTMASK, in->SYS.R.CONTROL};
            for (int i = 0; i < 16; i++) {
                if (in->Rn[i] != regs.r[i] && !SetRegister(i, in->Rn[i])) {
                    error = AG_WRFAILED;
                }
            }
            for (int i = 0; i < 7; i++) {
                if (values[i] != regs.r[DebugSession::kXpsr + i] && !SetRegister(DebugSession::kXpsr + i, values[i])) {
                    error = AG_WRFAILED;
                }
            }
            break;
        }
        case AG_READFPU: {
            RgARMFPU* out = static_cast<RgARMFPU*>(vp);
            for (int i = 0; i < 32; i++) {
                out->Sn[i] = static_cast<DWORD>(regs.d[i / 2] >> ((i % 2) * 32));
            }
            out->FPSCR = regs.fpscr;
            break;
        }
        case AG_WRITEFPU: {
            const RgARMFPU* in = static_cast<const RgARMFPU*>(vp);
            for (int i = 0; i < 16; i++) {
                uint64_t d = static_cast<uint64_t>(in->Sn[i * 2]) | (static_cast<uint64_t>(in->Sn[i * 2 + 1]) << 32);
                if (d != regs.d[i] && !SetRegister(DebugSession::kD0 + i, d)) {
                    error = AG_WRFAILED;
                }
            }
            if (in->FPSCR != regs.fpscr && !SetRegister(DebugSession::kFpscr, in->FPSCR)) {
                error = AG_WRFAILED;
            }
            break;
        }
        default:
            error = AG_INVALOP;
            break;
    }
    CheckConnection();
    ExecPlayDead();
    return error;
}

U32 _EXPO_ AG_RegAcc(U16 nCode, U32 nReg, GVAL* pV) {
    if (running || play_dead || session == nullptr) {
        ExecPlayDead();
        return AG_NOACCESS;
    }
    // µVision's register numbers (Arm template's Collect.h)
    constexpr U32 kSys = 0x14;
    constexpr U32 kDsp = 0x13;
    constexpr U32 kFpscr = 0x1F;
    constexpr U32 kS0 = 0x90;
    constexpr U32 kS31 = 0xAF;

    DebugSession::Registers regs;
    if (!GetRegisters(&regs)) {
        CheckConnection();
        ExecPlayDead();
        return AG_NOACCESS;
    }
    U32 error = 0;
    if (nReg == mPC) {
        nReg = DebugSession::kPc;
    }
    if (nCode == AG_READ) {
        if (nReg <= 0x12) {
            pV->u32 = regs.r[nReg];
        } else if (nReg == kDsp) {
            pV->u32 = 0;
        } else if (nReg == kSys) {
            pV->u32 = (regs.r[DebugSession::kPrimask] & 0xFF) | ((regs.r[DebugSession::kBasepri] & 0xFF) << 8) |
                      ((regs.r[DebugSession::kFaultmask] & 0xFF) << 16) | ((regs.r[DebugSession::kControl] & 0xFF) << 24);
        } else if (nReg >= kS0 && nReg <= kS31) {
            U32 s = nReg - kS0;
            pV->u32 = static_cast<U32>(regs.d[s / 2] >> ((s % 2) * 32));
        } else if (nReg == kFpscr) {
            pV->u32 = regs.fpscr;
        }
    } else if (nCode == AG_WRITE) {
        bool ok = true;
        if (nReg <= 0x12) {
            ok = SetRegister(static_cast<int>(nReg), pV->u32);
        } else if (nReg == kSys) {
            for (int i = 0; i < 4 && ok; i++) {
                static const int kOrder[] = {DebugSession::kPrimask, DebugSession::kBasepri, DebugSession::kFaultmask,
                                             DebugSession::kControl};
                uint32_t value = (pV->u32 >> (8 * i)) & 0xFF;
                if (value != (regs.r[kOrder[i]] & 0xFF)) {
                    ok = SetRegister(kOrder[i], value);
                }
            }
        } else if (nReg >= kS0 && nReg <= kS31) {
            U32 s = nReg - kS0;
            int shift = (s % 2) * 32;
            uint64_t d = (regs.d[s / 2] & ~(0xFFFFFFFFull << shift)) | (static_cast<uint64_t>(pV->u32) << shift);
            ok = SetRegister(DebugSession::kD0 + static_cast<int>(s / 2), d);
        } else if (nReg == kFpscr) {
            ok = SetRegister(DebugSession::kFpscr, pV->u32);
        }
        if (!ok) {
            error = AG_WRFAILED;
        }
    } else {
        error = AG_INVALOP;
    }
    CheckConnection();
    ExecPlayDead();
    return error;
}

U32 _EXPO_ AG_MemAtt(U16 nCode, UL32 nAttr, GADR* pA) {
    switch (nCode) {
        case AG_MEMMAP:
            MapMemory(nAttr, pA->Adr, pA->nLen);
            pA->ErrAdr = 0;
            break;
        case AG_GETMEMATT:
        {
            // A 32-bit field: a pointer that does not fit reads as "no attributes"
            uintptr_t attr = reinterpret_cast<uintptr_t>(GetAttr(pA->Adr));
            pA->Adr = attr <= 0xFFFFFFFFu ? static_cast<UL32>(attr) : 0;
        }
            break;
    }
    return 0;
}

U32 _EXPO_ AG_BpInfo(U16 nCode, void* vp) {
    if (play_dead) {
        ExecPlayDead();
        return 0;
    }
    if (nCode == AG_BPDISALL || nCode == AG_BPKILLALL) {
        U32 count = 0;
        for (AG_BP* bp = *bp_head; bp != nullptr; bp = bp->next) {
            if (bp->type == AG_TBREAK) {
                continue;
            }
            if (bp->type == AG_ABREAK) {
                WORD* attr = GetAttr16(bp->Adr);
                if (attr != nullptr) {
                    *attr = nCode == AG_BPKILLALL ? (*attr & ~(ATRX_BREAK | ATRX_BPDIS))
                                                  : ((*attr & ~ATRX_BREAK) | ATRX_BPDIS);
                }
            }
            bp->enabled = 0;
            count++;
        }
        if (running) {
            bp_changed = true;
        }
        return count;
    }

    DWORD address = static_cast<GADR*>(vp)->Adr;
    WORD* attr = nCode == AG_BPSET ? GetOrMapAttr16(address) : GetAttr16(address);
    if (attr == nullptr) {
        return 0x80000000;  // Unmapped address
    }
    U32 result = 0;
    switch (nCode) {
        case AG_BPQUERY:
        case AG_BPEXQUERY:
            result = *attr & ATRX_BPQ;
            break;
        case AG_CANHANDLEBP:
            result = 1;  // Also while running: the target halts for a moment
            break;
        case AG_BPENABLE:
            if (*attr & ATRX_BPDIS) {
                *attr = (*attr & ~ATRX_BPDIS) | ATRX_BREAK;
            }
            result = *attr;
            break;
        case AG_BPDISABLE:
            if (*attr & ATRX_BREAK) {
                *attr = (*attr & ~ATRX_BREAK) | ATRX_BPDIS;
            }
            result = *attr;
            break;
        case AG_BPKILL:
            *attr = *attr & ~(ATRX_BREAK | ATRX_BPDIS);
            result = *attr;
            break;
        case AG_BPSET:
            *attr = (*attr & ~ATRX_BPDIS) | ATRX_BREAK;
            result = *attr;
            break;
    }
    if (running && (nCode == AG_BPENABLE || nCode == AG_BPDISABLE || nCode == AG_BPKILL || nCode == AG_BPSET)) {
        bp_changed = true;
    }
    return result;
}

_EXPO_ AG_BP* AG_BreakFunc(U16 nCode, U16 n1, GADR* pA, AG_BP* pBp) {
    (void)n1;
    if (play_dead) {
        ExecPlayDead();
        return nullptr;
    }
    if (pA == nullptr || pBp == nullptr) {
        if (nCode == AG_BF_CLEARATTR || nCode == AG_BF_SETATTR) {
            return pBp;
        }
        if (nCode != AG_BF_ACCEPT) {
            return nullptr;
        }
    }
    WORD* attr = nullptr;
    if (nCode != AG_BF_ACCEPT) {
        attr = GetOrMapAttr16(pA->Adr);
        if (attr == nullptr) {
            return nullptr;
        }
    }
    switch (nCode) {
        case AG_BF_UNLINK:
            if (pBp->type != AG_TBREAK) {
                *attr &= ~(ATRX_BREAK | ATRX_BPDIS);
            }
            break;
        case AG_BF_LINK:
        case AG_BF_CHANGE:
        case AG_BF_TARGET:
            if (pBp->type == AG_ABREAK) {
                *attr = pBp->enabled ? ((*attr & ~ATRX_BPDIS) | ATRX_BREAK) : ((*attr & ~ATRX_BREAK) | ATRX_BPDIS);
            }
            break;
        case AG_BF_ACCEPT:
            if (pBp != nullptr && pBp->type == AG_CBREAK) {
                PrintText(i18n::Get(i18n::kConditionalBreakpointsLine));
                if (OnGuiThread()) {
                    Flush();
                }
                return reinterpret_cast<AG_BP*>(static_cast<uintptr_t>(0xFFFFFFFF));
            }
            break;
        default:
            break;
    }
    if (running && (nCode == AG_BF_UNLINK || nCode == AG_BF_LINK || nCode == AG_BF_CHANGE || nCode == AG_BF_TARGET)) {
        bp_changed = true;
    }
    return pBp;
}

_EXPO_ U32 AG_GoStep(U16 nCode, U32 nSteps, GADR* pA) {
    if (play_dead || session == nullptr) {
        if (nCode == AG_STOPRUN) {
            stop_run = true;
        }
        ExecPlayDead();
        return 0;
    }
    if (nCode == AG_STOPRUN) {
        // Only for a Go in progress: left set, it would cancel the next one
        if (running) {
            stop_run = true;
        }
        return 0;
    }
    in_go = true;
    pio->hitbp.nAcc = HIT_NOREASON;
    switch (nCode) {
        case AG_NSTEP: {
            running = true;
            SkipBkptInstruction();
            for (; nSteps != 0; nSteps--) {
                if (stop_run) {
                    break;
                }
                DebugSession::StopInfo stop;
                if (!StepOnce(&stop)) {
                    break;
                }
                if (pio->hitbp.nAcc != HIT_NOREASON) {
                    break;
                }
                if (CheckBreak(stop, true) == 1) {
                    break;
                }
                pio->hitbp.nAcc = HIT_NOREASON;
            }
            if (pio->hitbp.nAcc == HIT_NOREASON || stop_run) {
                uint32_t pc = CurrentPc();
                SetHit(nullptr, pc, stop_run ? HIT_ESC : HIT_EXEC, pc);
            }
            stop_run = false;
            running = false;
            break;
        }
        case AG_GOTILADR:
            running = true;
            GoUntil(pA != nullptr ? pA->Adr : 0xFFFFFFFF);
            stop_run = false;
            running = false;
            break;
        case AG_GOFORBRK:
            running = true;
            GoUntil(0xFFFFFFFF);
            stop_run = false;
            running = false;
            break;
        default:  // AG_WAITFORBRK: connecting without stopping is not supported
            break;
    }
    CheckConnection();
    Flush();
    in_go = false;
    ExecPlayDead();
    return 0;
}

_EXPO_ U32 AG_Serial(U16 nCode, U32 nSerNo, U32 nMany, void* vp) {
    (void)nCode;
    (void)nSerNo;
    (void)nMany;
    (void)vp;
    return 0;
}

_EXPO_ U32 AG_HistFunc(U32 nCode, I32 indx, I32 dir, void* vp) {
    (void)nCode;
    (void)indx;
    (void)dir;
    (void)vp;
    return 0;
}

U32 _EXPO_ AG_MemAccX(ACCMEMX* pIn) {
    if (pIn == nullptr) {
        return ACCMX_BADPARM;
    }
    if (play_dead || session == nullptr) {
        return ACCMX_CONNECTION;
    }
    if (pIn->accType != ACCMX_TYPE_MEM || pIn->bNoAddrIncr) {
        return ACCMX_NOTSUPP;
    }
    uint32_t bytes = pIn->accSize == ACCMX_ANYSZ ? pIn->nMany : pIn->nMany * pIn->accSize;
    uint32_t address = static_cast<uint32_t>(pIn->nAddr);
    uint32_t failed = 0;
    bool ok;
    switch (pIn->accCmd) {
        case ACCMX_READ:
            ok = session->ReadMemory(address, pIn->pB8, bytes, &failed);
            break;
        case ACCMX_WRITE:
            ok = session->WriteMemory(address, pIn->pB8, bytes, &failed);
            break;
        case ACCMX_QUERY_ACC:
            // Asked before each "E" command (nothing in it): any size goes. Not
            // answering makes µVision print "unsupported interface function"
            if (pIn->pB8 != nullptr && pIn->nMany > 0) {
                memset(pIn->pB8, ACCMX_U8 | ACCMX_U16 | ACCMX_U32, pIn->nMany);
            }
            return ACCMX_DONE;
        default:
            return ACCMX_NOTSUPP;
    }
    if (!ok) {
        pIn->bErr = 1;
        pIn->nErr = ACCMX_ERR_GENERAL;
        pIn->nErrAddr = failed;
        CheckConnection();
        return ACCMX_FAILED;
    }
    return ACCMX_DONE;
}

U32 _EXPO_ AG_DapAcc(ACCDAP* pIn) {
    (void)pIn;
    return ACCDAP_NOTSUPP;  // No DAP level access through GDB
}

} // extern "C"
