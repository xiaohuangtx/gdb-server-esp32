// A stand-in for µVision: loads GdbEsp32.dll and drives it as µVision does
// (debug session, flash download, lost connection), against
// tests/fake_gdb_server.py. Built with MinGW, run under Wine by run_tests.py.
//
//   uv_host.exe <GdbEsp32.dll> <port>

#include <windows.h>
#include <commdlg.h>

#include "AGDI.H"
#include "BOM.H"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr UL32 kFlash = 0x08000000;
constexpr UL32 kRam = 0x20000000;
constexpr UL32 kCounter = kRam + 0x100;
constexpr UL32 kDrop = 0xDEAD0000;
// fake_gdb_server.py's test-only addresses
constexpr UL32 kControl = 0xDEAD2000;  // Write 1: ignore the next Ctrl-C, 2: refuse the next z
constexpr UL32 kSteps = 0xDEAD3000;    // Instructions run
constexpr UL32 kHandler = kFlash + 0xC0;  // Where an UDF (0xDExx) faults to
constexpr unsigned long long kCyclesPerStep = 57266;

int failures = 0;
int checks = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        checks++;                                                                    \
        if (!(cond)) {                                                               \
            failures++;                                                              \
            printf("uv_host.cc:%d: CHECK failed: %s\n", __LINE__, #cond);            \
            fflush(stdout);                                                          \
        }                                                                            \
    } while (0)

#define CHECK_EQ(a, b)                                                                            \
    do {                                                                                          \
        checks++;                                                                                 \
        unsigned long long va = (unsigned long long)(a);                                          \
        unsigned long long vb = (unsigned long long)(b);                                          \
        if (va != vb) {                                                                           \
            failures++;                                                                           \
            printf("uv_host.cc:%d: CHECK_EQ failed: %s == %s (0x%llx vs 0x%llx)\n", __LINE__, #a, #b, va, vb); \
            fflush(stdout);                                                                       \
        }                                                                                         \
    } while (0)

// The driver's exports
using EnumFn = int (*)(void*, DWORD);
using CapFn = int (*)(DWORD, void*);
using InitFn = U32 (*)(U16, void*);
using MemAccFn = U32 (*)(U16, UC8*, GADR*, UL32);
using AllRegFn = U32 (*)(U16, void*);
using RegAccFn = U32 (*)(U16, U32, GVAL*);
using BreakFuncFn = AG_BP* (*)(U16, U16, GADR*, AG_BP*);
using GoStepFn = U32 (*)(U16, U32, GADR*);
using MemAccXFn = U32 (*)(ACCMEMX*);

EnumFn dll_EnumUvARM7;
CapFn dll_DllUv3Cap;
InitFn dll_AG_Init;
MemAccFn dll_AG_MemAcc;
AllRegFn dll_AG_AllReg;
RegAccFn dll_AG_RegAcc;
BreakFuncFn dll_AG_BreakFunc;
GoStepFn dll_AG_GoStep;
MemAccXFn dll_AG_MemAccX;

// µVision's side
struct bom ioc;
struct dbgblk dbg;
struct dbgext dbgx;
AG_BP* bp_head = nullptr;
UL32 cur_pc = 0;
HWND window;
UINT uv_message;
std::string output;       // Command / build window
std::string printf_view;  // Debug (printf) Viewer (serial window #4)
int other_serial = 0;     // Output to the other serial windows
std::string message_box;  // Last message box
bool terminated = false;  // MSG_UV2_TERMINATE received
REGDSC register_copy;  // µVision copies it (the driver's is on its stack)
REGDSC* registers = nullptr;
int progress_calls = 0;
int notify_calls = 0;

// Flash download image
struct Block {
    UL32 start;
    std::vector<UC8> data;
};
std::vector<Block> flash_blocks;
size_t flash_next = 0;
FLASHPARM flash_param;

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == uv_message) {
        if (wparam == MSG_UV2_CMDLINE || wparam == MSG_UV2_TRNLINE) {
            // As µVision: the text as it is, the driver ends each line
            output += reinterpret_cast<const char*>(lparam);
        } else if (wparam == MSG_UV2_TERMINATE) {
            terminated = true;
        } else if (wparam == MSG_UV2_SERBOUT) {
            const auto* out = reinterpret_cast<const SerAS*>(lparam);
            if (out->n1 == 3) {
                printf_view.append(reinterpret_cast<const char*>(out->v.pS), out->n2);
            } else {
                other_serial++;
            }
        }
        return 0;
    }
    return DefWindowProcA(hwnd, message, wparam, lparam);
}

void FillFlashParam() {
    if (flash_next < flash_blocks.size()) {
        Block& b = flash_blocks[flash_next];
        flash_param.start = b.start;
        flash_param.many = static_cast<UL32>(b.data.size());
        flash_param.image = b.data.data();
    } else {
        flash_param.many = 0;
    }
}

// Returns pointers whole (as a 64-bit µVision must)
uintptr_t Callback(U32 code, void* vp) {
    switch (code) {
        case AG_CB_GETBOMPTR:
            return reinterpret_cast<uintptr_t>(&ioc);
        case AG_CB_INITREGV:
            register_copy = *static_cast<REGDSC*>(vp);
            registers = &register_copy;
            return 0;
        case AG_CB_MSGBOX:
            message_box = static_cast<AG_MSGBOX*>(vp)->pMsg;
            printf("  [message box] %s\n", message_box.c_str());
            return IDOK;
        case AG_CB_PROGRESS:
            progress_calls++;
            return 0;
        case AG_CB_GETFLASHPARAM: {
            if (vp == nullptr) {
                flash_next = 0;
                UL32 total = 0;
                for (const auto& b : flash_blocks) {
                    total += static_cast<UL32>(b.data.size());
                }
                memset(&flash_param, 0, sizeof(flash_param));
                flash_param.ActSize = total;
            } else {
                flash_next++;
            }
            FillFlashParam();
            return reinterpret_cast<uintptr_t>(&flash_param);
        }
        default:
            return 0;
    }
}

DWORD Notify(DWORD code, void*) {
    if (code == UV_UPDATE_SELECTIVE) {
        notify_calls++;
    }
    return 0;
}

void Pump() {
    MSG msg;
    while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

void PumpFor(DWORD ms) {
    DWORD end = GetTickCount() + ms;
    while (static_cast<int>(end - GetTickCount()) > 0) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
        Pump();
    }
}

// dll_AG_GoStep on a worker thread, as µVision does; the GUI thread keeps
// pumping messages and may act meanwhile ('during')
struct GoArgs {
    U16 code;
    U32 steps;
    GADR address;
    bool has_address;
};

DWORD WINAPI GoThread(LPVOID p) {
    auto* args = static_cast<GoArgs*>(p);
    dll_AG_GoStep(args->code, args->steps, args->has_address ? &args->address : nullptr);
    return 0;
}

template <typename F>
bool Go(U16 code, U32 steps, UL32 address, F during) {
    static GoArgs args;
    args.code = code;
    args.steps = steps;
    args.address.Adr = address;
    args.has_address = address != 0;
    dll_AG_Init(AG_EXECITEM | AG_RUNSTART, nullptr);  // As µVision: around every Go and Step
    HANDLE thread = CreateThread(nullptr, 0, GoThread, &args, 0, nullptr);
    during();
    DWORD end = GetTickCount() + 10000;
    while (true) {
        DWORD wait = MsgWaitForMultipleObjects(1, &thread, FALSE, 50, QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0) {
            break;
        }
        Pump();
        if (static_cast<int>(end - GetTickCount()) < 0) {
            printf("  Go did not return: stopping\n");
            dll_AG_GoStep(AG_STOPRUN, 0, nullptr);
            WaitForSingleObject(thread, 5000);
            CloseHandle(thread);
            return false;
        }
    }
    CloseHandle(thread);
    dll_AG_Init(AG_EXECITEM | AG_RUNSTOP, nullptr);
    Pump();
    return true;
}

bool Go(U16 code, U32 steps = 0, UL32 address = 0) {
    return Go(code, steps, address, [] {});
}

U32 ReadWord(UL32 address, U32* error = nullptr) {
    U32 value = 0;
    GADR a;
    memset(&a, 0, sizeof(a));
    a.Adr = address;
    U32 e = dll_AG_MemAcc(AG_READ, reinterpret_cast<UC8*>(&value), &a, 4);
    if (error) *error = e;
    return value;
}

// Straight to the target's memory, as AG_MemAccX does
bool RawWrite(UL32 address, UC8* data, DWORD length) {
    ACCMEMX x;
    memset(&x, 0, sizeof(x));
    x.accCmd = ACCMX_WRITE;
    x.accSize = ACCMX_ANYSZ;
    x.accType = ACCMX_TYPE_MEM;
    x.nAddr = address;
    x.nMany = length;
    x.pB8 = data;
    return dll_AG_MemAccX(&x) == ACCMX_DONE;
}

void WriteWord(UL32 address, U32 value) {
    GADR a;
    memset(&a, 0, sizeof(a));
    a.Adr = address;
    CHECK_EQ(dll_AG_MemAcc(AG_WRITE, reinterpret_cast<UC8*>(&value), &a, 4), 0);
}

unsigned long long Cycles() {
    RgARMCM core;
    memset(&core, 0, sizeof(core));
    dll_AG_AllReg(AG_READ, &core);
    return static_cast<unsigned long long>(core.nCycles);
}

U32 Reg(U32 number) {
    GVAL v;
    memset(&v, 0, sizeof(v));
    dll_AG_RegAcc(AG_READ, number, &v);
    return v.u32;
}

void Connect(const char* args, bool flash_load) {
    memset(&ioc, 0, sizeof(ioc));
    memset(&dbg, 0, sizeof(dbg));
    memset(&dbgx, 0, sizeof(dbgx));
    dbg.pDbgX = &dbgx;
    dbgx.pBom = &ioc;
    ioc.Notify = Notify;
    ioc.periodic = 1;
    ioc.FlashLoad = flash_load ? 1 : 0;
    strcpy(dbg.TargArgs, args);
    output.clear();
    printf_view.clear();
    other_serial = 0;
    message_box.clear();
    terminated = false;
    registers = nullptr;

    CHECK_EQ(dll_EnumUvARM7(&dbg, 2), 7);
    dll_AG_Init(AG_INITITEM | AG_INITPHANDLEP, window);
    dll_AG_Init(AG_INITITEM | AG_INITUSRMSG, reinterpret_cast<void*>(static_cast<uintptr_t>(uv_message)));
    dll_AG_Init(AG_INITITEM | AG_INITBPHEAD, &bp_head);
    dll_AG_Init(AG_INITITEM | AG_INITCURPC, &cur_pc);
    dll_AG_Init(AG_INITITEM | AG_INITCALLBACK, reinterpret_cast<void*>(Callback));
}

AG_BP MakeBreakpoint(int type, UL32 address, int number) {
    AG_BP bp;
    memset(&bp, 0, sizeof(bp));
    bp.type = type;
    bp.enabled = 1;
    bp.Adr = address;
    bp.rcount = 1;
    bp.ocount = 1;
    bp.number = number;
    return bp;
}

void Link(AG_BP* bp) {
    GADR a;
    memset(&a, 0, sizeof(a));
    a.Adr = bp->Adr;
    AG_BP* accepted = dll_AG_BreakFunc(AG_BF_ACCEPT, 0, &a, bp);
    CHECK(accepted != reinterpret_cast<AG_BP*>(static_cast<uintptr_t>(0xFFFFFFFF)));
    dll_AG_BreakFunc(AG_BF_LINK, 0, &a, bp);
}

void TestDebugSession(const std::string& target) {
    printf("debug session\n");
    Connect(("-H127.0.0.1 -P" + target + " -R1").c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    printf("  output: %s", output.c_str());
    CHECK(output.find("Cortex-M4 with FPU, 6 breakpoints, 4 watchpoints") != std::string::npos);
    CHECK_EQ(dll_AG_Init(AG_GETFEATURE | AG_F_MEMACCR, nullptr), 1);
    CHECK(registers != nullptr && registers->nRitems > 100);  // With the FPU registers
    CHECK_EQ(cur_pc, kFlash);  // Reset and halted

    // Registers
    CHECK_EQ(Reg(mPC), kFlash);
    CHECK_EQ(Reg(13), kRam + 0x10000);
    GVAL v;
    memset(&v, 0, sizeof(v));
    v.u32 = 0x11223344;
    CHECK_EQ(dll_AG_RegAcc(AG_WRITE, 0, &v), 0);
    CHECK_EQ(Reg(0), 0x11223344u);
    v.u32 = 0x40490FDB;  // 3.14159f in S7
    CHECK_EQ(dll_AG_RegAcc(AG_WRITE, 0x97, &v), 0);
    CHECK_EQ(Reg(0x97), 0x40490FDBu);
    RgARMCM core;
    CHECK_EQ(dll_AG_AllReg(AG_READ, &core), 0);
    CHECK_EQ(core.Rn[15], kFlash);
    CHECK_EQ(core.xPSR, 0x01000000u);
    RgARMFPU fpu;
    CHECK_EQ(dll_AG_AllReg(AG_READFPU, &fpu), 0);
    CHECK_EQ(fpu.Sn[7], 0x40490FDBu);

    // Register window
    if (registers != nullptr) {
        registers->RegGet(nullptr, UPR_NORMAL);
        bool found = false;
        for (int i = 0; i < registers->nRitems; i++) {
            RITEM* item = &registers->RegArr[i];
            if (item->nItem == 15) {
                registers->RegGet(item, 0);
                CHECK(strcmp(item->szVal, "0x08000000") == 0);
                found = true;
            }
            if (item->nItem == 0x77) {  // S7 as float
                registers->RegGet(item, 0);
                CHECK(strncmp(item->szVal, "3.14159", 7) == 0);
            }
        }
        CHECK(found);
    }

    // Memory
    UC8 data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    UC8 back[8] = {};
    GADR a;
    memset(&a, 0, sizeof(a));
    a.Adr = kRam + 0x400;
    CHECK_EQ(dll_AG_MemAcc(AG_WRITE, data, &a, 8), 0);
    CHECK_EQ(dll_AG_MemAcc(AG_READ, back, &a, 8), 0);
    CHECK(memcmp(data, back, 8) == 0);
    a.Adr = 0x30000000;
    CHECK_EQ(dll_AG_MemAcc(AG_READ, back, &a, 8), AG_RDFAILED);
    CHECK_EQ(a.ErrAdr, 0x30000000u);

    // Breakpoint
    AG_BP bp1 = MakeBreakpoint(AG_ABREAK, kFlash + 0x40, 1);
    bp_head = &bp1;
    Link(&bp1);
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(cur_pc, kFlash + 0x40);
    CHECK_EQ(ioc.hitbp.nAcc, HIT_EXEC);
    CHECK_EQ(ioc.hitbp.nBpNum, 1);

    // Step off it
    CHECK(Go(AG_NSTEP, 1));
    CHECK_EQ(cur_pc, kFlash + 0x42);
    // Around the program loop back to it
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(cur_pc, kFlash + 0x40);
    // Starting on the breakpoint: runs off it and around again
    U32 counter = ReadWord(kCounter);
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(cur_pc, kFlash + 0x40);
    CHECK(ReadWord(kCounter) > counter);

    // Count: stops at the third hit
    bp1.rcount = 3;
    counter = ReadWord(kCounter);
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(cur_pc, kFlash + 0x40);
    CHECK_EQ(bp1.rcount, 1);
    CHECK(ReadWord(kCounter) >= counter + 3 * 8);  // 3 loops of 128 instructions, a count every 16

    // Run to an address
    CHECK(Go(AG_GOTILADR, 0, kFlash + 0x60));
    CHECK_EQ(cur_pc, kFlash + 0x60);

    // Write watchpoint on the counter
    bp1.enabled = 0;
    AG_BP bp2 = MakeBreakpoint(AG_WBREAK, kCounter, 2);
    bp2.tsize = 4;
    bp2.many = 1;
    bp2.acc = 2;
    bp1.next = &bp2;
    Link(&bp2);
    counter = ReadWord(kCounter);
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(ioc.hitbp.nAcc, HIT_WRITE);
    CHECK_EQ(ioc.hitbp.nBpNum, 2);
    CHECK_EQ(ioc.hitbp.nAdr, kCounter);  // The data address, not the PC
    CHECK_EQ(ReadWord(kCounter), counter + 1);
    bp_head = nullptr;

    // Running: live memory, no registers, Stop button
    notify_calls = 0;
    U32 first = 0;
    U32 second = 0;
    U32 reg_error = 0;
    CHECK(Go(AG_GOFORBRK, 0, 0, [&] {
        PumpFor(300);
        first = ReadWord(kCounter);
        PumpFor(800);
        second = ReadWord(kCounter);
        GVAL r;
        reg_error = dll_AG_RegAcc(AG_READ, 0, &r);
        dll_AG_GoStep(AG_STOPRUN, 0, nullptr);
    }));
    CHECK(second > first);
    CHECK_EQ(reg_error, AG_NOACCESS);
    CHECK_EQ(ioc.hitbp.nAcc, HIT_ESC);
    CHECK(notify_calls >= 1);  // Periodic window updates

    // A breakpoint set while running
    bp1 = MakeBreakpoint(AG_ABREAK, kFlash + 0x40, 1);
    CHECK(Go(AG_GOFORBRK, 0, 0, [&] {
        PumpFor(300);
        bp_head = &bp1;
        Link(&bp1);
    }));
    CHECK_EQ(cur_pc, kFlash + 0x40);
    CHECK_EQ(ioc.hitbp.nBpNum, 1);

    // More breakpoints than the core has
    AG_BP many[7];
    for (int i = 0; i < 7; i++) {
        many[i] = MakeBreakpoint(AG_ABREAK, kFlash + 0x80 + i * 2, 10 + i);
        many[i].next = i < 6 ? &many[i + 1] : nullptr;
    }
    bp_head = many;
    message_box.clear();
    CHECK(Go(AG_GOFORBRK));
    CHECK(message_box.find("all 6 hardware breakpoints are in use") != std::string::npos);
    bp_head = nullptr;

    // Conditional breakpoints are refused
    AG_BP cond = MakeBreakpoint(AG_CBREAK, 0, 20);
    GADR ca;
    memset(&ca, 0, sizeof(ca));
    CHECK(dll_AG_BreakFunc(AG_BF_ACCEPT, 0, &ca, &cond) == reinterpret_cast<AG_BP*>(static_cast<uintptr_t>(0xFFFFFFFF)));

    // BKPT instruction: stops there, the next Go steps over it
    // planted with a raw write: the fake target's flash takes it, a real one would not
    a.Adr = kFlash + 0x80;
    UC8 bkpt[2] = {0x00, 0xBE};
    CHECK(RawWrite(kFlash + 0x80, bkpt, 2));
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(cur_pc, kFlash + 0x80);
    counter = ReadWord(kCounter);
    CHECK(Go(AG_GOFORBRK));  // Around the loop: hits it again
    CHECK_EQ(cur_pc, kFlash + 0x80);
    CHECK(ReadWord(kCounter) > counter);
    UC8 erased[2] = {0xFF, 0xFF};
    CHECK(RawWrite(kFlash + 0x80, erased, 2));

    // µVision asks this before each "E" command: "not supported" shows there as an error
    ACCMEMX query;
    memset(&query, 0, sizeof(query));
    query.accCmd = ACCMX_QUERY_ACC;
    CHECK(dll_AG_MemAccX(&query) == ACCMX_DONE);

    // Reset
    dll_AG_Init(AG_EXECITEM | AG_RESET, nullptr);
    CHECK_EQ(cur_pc, kFlash);

    // Loading the application for debugging: flash parts are left alone,
    // code (AG_WROPC) and read-only data such as the vector table (AG_WRITE)
    ioc.Loading = 1;
    UC8 code[16];
    memset(code, 0x42, sizeof(code));
    UC8 blank[16];
    memset(blank, 0xFF, sizeof(blank));
    output.clear();
    a.Adr = kFlash + 0x1000;
    CHECK_EQ(dll_AG_MemAcc(AG_WRITE, blank, &a, sizeof(blank)), 0);  // What the flash holds
    CHECK(output.find("does not hold") == std::string::npos);
    CHECK_EQ(dll_AG_MemAcc(AG_WROPC, code, &a, sizeof(code)), 0);
    a.Adr = kFlash + 0x1100;
    CHECK_EQ(dll_AG_MemAcc(AG_WRITE, code, &a, sizeof(code)), 0);
    a.Adr = kRam + 0x800;
    CHECK_EQ(dll_AG_MemAcc(AG_WROPC, code, &a, sizeof(code)), 0);
    ioc.Loading = 0;
    CHECK_EQ(ReadWord(kFlash + 0x1000), 0xFFFFFFFFu);
    CHECK_EQ(ReadWord(kFlash + 0x1100), 0xFFFFFFFFu);
    CHECK_EQ(ReadWord(kRam + 0x800), 0x42424242u);
    // The flash does not hold the program: said once
    size_t warning = output.find("Warning: the flash at 0x08001000 does not hold");
    CHECK(warning != std::string::npos);
    CHECK(output.find("Warning: the flash", warning + 1) == std::string::npos);

    // Writing to flash otherwise: fine when it already holds the data
    a.Adr = kFlash + 0x1000;
    CHECK_EQ(dll_AG_MemAcc(AG_WRITE, blank, &a, sizeof(blank)), 0);
    CHECK_EQ(dll_AG_MemAcc(AG_WRITE, code, &a, sizeof(code)), AG_WRFAILED);
    CHECK_EQ(a.ErrAdr, kFlash + 0x1000);
    CHECK_EQ(ReadWord(kFlash + 0x1000), 0xFFFFFFFFu);

    // End: settings go back to the project
    memset(dbg.TargArgs, 0, sizeof(dbg.TargArgs));
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
    CHECK(strstr(dbg.TargArgs, "-H127.0.0.1") != nullptr);
    CHECK(!terminated);
    CHECK(message_box.empty() || message_box.find("hardware breakpoints") != std::string::npos);
}

void TestFlashLoad(const std::string& target) {
    printf("flash download\n");
    flash_blocks.clear();
    Block b1{kFlash, std::vector<UC8>(5000)};
    for (size_t i = 0; i < b1.data.size(); i++) {
        b1.data[i] = static_cast<UC8>(i * 13);
    }
    Block b2{kFlash + 5000, std::vector<UC8>(100, 0x5A)};  // Continues the first
    Block b3{kFlash + 0x8000, std::vector<UC8>(64, 0x33)};
    flash_blocks = {b1, b2, b3};

    Connect(("-H127.0.0.1 -P" + target + " -FE0 -FP1 -FV1 -FR1").c_str(), true);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    CHECK_EQ(dll_AG_Init(AG_INITITEM | AG_INITFLASHLOAD, nullptr), 0);
    progress_calls = 0;
    CHECK_EQ(dll_AG_Init(AG_INITITEM | AG_STARTFLASHLOAD, nullptr), 0);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
    printf("%s", output.c_str());
    CHECK(output.find("Programming Done.") != std::string::npos);
    CHECK(output.find("Verify OK.\n") != std::string::npos);  // Lines end with their newline
    CHECK(output.find("Application running ...") != std::string::npos);
    CHECK(output.find("Flash Load finished at") == std::string::npos);  // µVision prints it
    CHECK(progress_calls > 4);
    CHECK(!terminated);

    // Flash > Erase, a session of its own: the whole flash; a range is not supported
    Connect(("-H127.0.0.1 -P" + target + " -FE0 -FP1 -FV1 -FR0").c_str(), true);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    CHECK_EQ(dll_AG_MemAcc(AG_F_ERASE, nullptr, nullptr, 0), 0);
    GADR range;
    memset(&range, 0, sizeof(range));
    range.Adr = kFlash;
    range.nLen = 0x400;
    CHECK_EQ(dll_AG_MemAcc(AG_F_ERASE, nullptr, &range, 0), AG_INVALOP);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
    CHECK(output.find("Full Chip Erase Done.\n") != std::string::npos);
    CHECK(output.find("finished") == std::string::npos);  // µVision prints "Flash Erase finished"

    // Part of the image outside the flash: fails, nothing programmed
    Block outside{kFlash + 0xFFF0, std::vector<UC8>(32, 0x44)};
    flash_blocks = {b3, outside};
    Connect(("-H127.0.0.1 -P" + target + " -FE0 -FP1 -FV1 -FR0").c_str(), true);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    CHECK_EQ(dll_AG_Init(AG_INITITEM | AG_INITFLASHLOAD, nullptr), 0);
    CHECK_EQ(dll_AG_Init(AG_INITITEM | AG_STARTFLASHLOAD, nullptr), 1u);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
    CHECK(output.find("No Algorithm found for 0x8010000 - 0x801000f") != std::string::npos);
    CHECK(output.find("Programming Done.") == std::string::npos);

    // Blocks out of order and overlapping: merged, a later one wins
    Block over{kFlash + 4000, std::vector<UC8>(2000, 0x77)};
    flash_blocks = {b3, b1, over};
    Connect(("-H127.0.0.1 -P" + target + " -FE0 -FP1 -FV1 -FR0").c_str(), true);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    CHECK_EQ(dll_AG_Init(AG_INITITEM | AG_INITFLASHLOAD, nullptr), 0);
    CHECK_EQ(dll_AG_Init(AG_INITITEM | AG_STARTFLASHLOAD, nullptr), 0);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
    CHECK(output.find("Verify OK.") != std::string::npos);
    Connect(("-H127.0.0.1 -P" + target + " -R1").c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    U32 word = 0;
    memcpy(&word, &b1.data[3996], 4);
    CHECK_EQ(ReadWord(kFlash + 3996), word);
    CHECK_EQ(ReadWord(kFlash + 4000), 0x77777777u);
    CHECK_EQ(ReadWord(kFlash + 5996), 0x77777777u);
    CHECK_EQ(ReadWord(kFlash + 0x8000), 0x33333333u);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
}

// Settings dialog: opened through DllUv3Cap, filled in and confirmed by a
// helper thread, as a user would
bool language_default = false;
bool language_switched = false;
bool rtt_port_disabled = false;
bool rtt_port_enabled = false;

DWORD WINAPI DialogUser(LPVOID) {
    for (int i = 0; i < 100; i++) {
        HWND dialog = FindWindowA(nullptr, "ESP32 GDB Server (Wi-Fi)");
        char host[64] = {};
        if (dialog != nullptr) {
            GetDlgItemTextA(dialog, 1001, host, sizeof(host));
        }
        if (strcmp(host, "1.2.3.4") == 0) {  // Initialized from the settings
            // Language: English by default; Chinese relabels the dialog at once
            wchar_t label[64] = {};
            GetDlgItemTextW(dialog, 1006, label, 64);  // IDC_SCAN
            language_default = wcscmp(label, L"Scan") == 0;
            SendDlgItemMessageW(dialog, 1020, CB_SETCURSEL, 1, 0);  // IDC_LANGUAGE: 中文
            SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(1020, CBN_SELCHANGE),
                         reinterpret_cast<LPARAM>(GetDlgItem(dialog, 1020)));
            GetDlgItemTextW(dialog, 1006, label, 64);
            language_switched = wcscmp(label, L"\u626b\u63cf") == 0;  // 扫描
            SetDlgItemTextA(dialog, 1001, "gdb-abc123.local");  // IDC_HOST
            SetDlgItemTextA(dialog, 1002, "3344");              // IDC_PORT
            SendDlgItemMessageA(dialog, 1013, BM_SETCHECK, BST_UNCHECKED, 0);  // IDC_RESET_RUN
            // RTT to the printf viewer: its port can be edited once it is ticked
            rtt_port_disabled = !IsWindowEnabled(GetDlgItem(dialog, 1016));       // IDC_RTT_PORT
            SendDlgItemMessageA(dialog, 1015, BM_CLICK, 0, 0);                    // IDC_RTT_PRINTF
            rtt_port_enabled = IsWindowEnabled(GetDlgItem(dialog, 1016)) != FALSE;
            SetDlgItemTextA(dialog, 1016, "19555");
            SendMessageA(dialog, WM_COMMAND, IDOK, 0);
            return 1;
        }
        Sleep(50);
    }
    return 0;
}

void TestSettingsDialog() {
    printf("settings dialog\n");
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\GdbEsp32");  // Default language
    char value[1024] = "-H1.2.3.4 -P3333 -FR1";
    QDLL q;
    memset(&q, 0, sizeof(q));
    q.value = value;
    q.ValSize = sizeof(value);
    HANDLE user = CreateThread(nullptr, 0, DialogUser, nullptr, 0, nullptr);
    CHECK_EQ(dll_DllUv3Cap(1, &q), 1);
    DWORD found = 0;
    WaitForSingleObject(user, 10000);
    GetExitCodeThread(user, &found);
    CloseHandle(user);
    CHECK_EQ(found, 1);
    printf("  %s\n", value);
    CHECK(strstr(value, "-Hgdb-abc123.local") != nullptr);
    CHECK(strstr(value, "-P3344") != nullptr);
    CHECK(strstr(value, "-FR0") != nullptr);
    CHECK(strstr(value, "-T1 -TP19555") != nullptr);
    CHECK(rtt_port_disabled && rtt_port_enabled);
    CHECK(language_default);
    CHECK(language_switched);
    // The language is the user's, not the project's: kept in the registry
    wchar_t language[16] = {};
    DWORD size = sizeof(language);
    CHECK_EQ(RegGetValueW(HKEY_CURRENT_USER, L"Software\\GdbEsp32", L"Language", RRF_RT_REG_SZ, nullptr, language,
                          &size),
             ERROR_SUCCESS);
    CHECK(wcscmp(language, L"zh") == 0);
    CHECK(strstr(value, "-L") == nullptr);
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\GdbEsp32");  // Back to English for the next run
}

// Scan: opens without an address, so it scans by itself (GDBESP32_MDNS points
// it at the fake responder); a debugger is picked from the list
DWORD WINAPI ScanUser(LPVOID) {
    for (int i = 0; i < 200; i++) {
        HWND dialog = FindWindowA(nullptr, "ESP32 GDB Server (Wi-Fi)");
        HWND combo = dialog != nullptr ? GetDlgItem(dialog, 1001) : nullptr;
        if (combo != nullptr && SendMessageA(combo, CB_GETCOUNT, 0, 0) == 3) {
            char item[128] = {};
            SendMessageA(combo, CB_GETLBTEXT, 2, reinterpret_cast<LPARAM>(item));
            printf("  item 2: %s\n", item);
            // As a user: down to the third entry in the open list, close it. The
            // combo box itself notifies and puts the item into the field.
            COMBOBOXINFO info;
            info.cbSize = sizeof(info);
            GetComboBoxInfo(combo, &info);
            for (int key = 0; key < 3; key++) {
                PostMessageA(info.hwndItem, WM_KEYDOWN, VK_DOWN, 0);
                Sleep(50);
            }
            SendMessageA(combo, CB_SHOWDROPDOWN, FALSE, 0);  // (Enter would also press OK)
            Sleep(300);
            char host[128] = {};
            GetDlgItemTextA(dialog, 1001, host, sizeof(host));
            printf("  field: %s\n", host);
            char port[16] = {};
            GetDlgItemTextA(dialog, 1002, port, sizeof(port));
            printf("  port: %s\n", port);
            SendMessageA(dialog, WM_COMMAND, IDOK, 0);
            // The field holds exactly the address (no IP, no spaces), the port follows
            return strcmp(item, "gdb-bbbb02.local") == 0 && strcmp(host, "gdb-bbbb02.local") == 0 &&
                           strcmp(port, "4444") == 0
                       ? 1
                       : 2;
        }
        Sleep(50);
    }
    return 0;
}

void TestScan() {
    if (getenv("GDBESP32_MDNS") == nullptr) {
        printf("scan: skipped (GDBESP32_MDNS not set)\n");
        return;
    }
    printf("scan\n");
    char value[1024] = "-P3333";
    QDLL q;
    memset(&q, 0, sizeof(q));
    q.value = value;
    q.ValSize = sizeof(value);
    HANDLE user = CreateThread(nullptr, 0, ScanUser, nullptr, 0, nullptr);
    CHECK_EQ(dll_DllUv3Cap(1, &q), 1);
    DWORD result = 0;
    WaitForSingleObject(user, 15000);
    GetExitCodeThread(user, &result);
    CloseHandle(user);
    CHECK_EQ(result, 1);
    printf("  %s\n", value);
    CHECK(strstr(value, "-Hgdb-bbbb02.local") != nullptr);
    CHECK(strstr(value, "-P4444") != nullptr);
}

// Upload algorithm: the project's default algorithm is offered; "Other
// file..." opens the file dialog in the device's pack with it chosen, and
// cancelling it comes back; Store stores it. The debugger
// (tests/fake_admin.py) asks for its password, a wrong one is asked again
std::wstring upload_offer;
std::wstring upload_spec;
std::wstring upload_folder;
std::wstring upload_second_prompt;
std::wstring upload_info;

HWND FindPasswordDialog() {
    HWND window = FindWindowA(nullptr, "ESP32 GDB Server");
    return window != nullptr && GetDlgItem(window, 1040) != nullptr ? window : nullptr;  // IDC_PASSWORD
}

HWND FindAlgorithmDialog() {
    HWND window = FindWindowA(nullptr, "ESP32 GDB Server");
    return window != nullptr && GetDlgItem(window, 1045) != nullptr ? window : nullptr;  // IDC_ALGORITHM_TEXT
}

template <typename F>
bool WaitFor(F found, int ms) {
    for (int i = 0; i < ms / 50; i++) {
        if (found()) {
            return true;
        }
        Sleep(50);
    }
    return false;
}

DWORD WINAPI UploadUser(LPVOID) {
    HWND dialog = nullptr;
    if (!WaitFor([&] { return (dialog = FindWindowA(nullptr, "ESP32 GDB Server (Wi-Fi)")) != nullptr; }, 5000)) {
        return 2;
    }
    Sleep(200);
    PostMessageA(dialog, WM_COMMAND, MAKEWPARAM(1014, BN_CLICKED), reinterpret_cast<LPARAM>(GetDlgItem(dialog, 1014)));

    HWND offer = nullptr;
    if (!WaitFor([&] { return (offer = FindAlgorithmDialog()) != nullptr; }, 10000)) {
        return 6;
    }
    Sleep(200);
    wchar_t offered[4096] = {};
    GetDlgItemTextW(offer, 1045, offered, 4096);
    upload_offer = offered;
    PostMessageA(offer, WM_COMMAND, MAKEWPARAM(1046, BN_CLICKED), 0);  // IDC_OTHER_FILE

    HWND files = nullptr;
    if (!WaitFor([&] { return (files = FindWindowW(nullptr, L"Flash algorithm to store in the debugger")) != nullptr; },
                 10000)) {
        return 3;
    }
    Sleep(500);
    wchar_t text[MAX_PATH] = {};
    SendMessageW(files, CDM_GETSPEC, MAX_PATH, reinterpret_cast<LPARAM>(text));
    upload_spec = text;
    SendMessageW(files, CDM_GETFOLDERPATH, MAX_PATH, reinterpret_cast<LPARAM>(text));
    upload_folder = text;
    PostMessageW(files, WM_COMMAND, IDCANCEL, 0);  // Back to the offer

    if (!WaitFor([&] { return (offer = FindAlgorithmDialog()) != nullptr; }, 10000)) {
        return 7;
    }
    Sleep(200);
    PostMessageA(offer, WM_COMMAND, IDOK, 0);  // Store

    for (const char* password : {"guess", "s3cret"}) {
        HWND ask = nullptr;
        if (!WaitFor([&] { return (ask = FindPasswordDialog()) != nullptr; }, 10000)) {
            return 4;
        }
        Sleep(200);
        wchar_t prompt[256] = {};
        GetDlgItemTextW(ask, 1041, prompt, 256);  // IDC_PASSWORD_PROMPT
        if (strcmp(password, "s3cret") == 0) {
            upload_second_prompt = prompt;
        }
        SetDlgItemTextA(ask, 1040, password);
        PostMessageA(ask, WM_COMMAND, IDOK, 0);
        WaitFor([&] { return !IsWindow(ask); }, 5000);
    }

    bool done = WaitFor(
        [&] {
            wchar_t info[4096] = {};
            GetDlgItemTextW(dialog, 1004, info, 4096);  // IDC_INFO
            upload_info = info;
            return upload_info.find(L"Bound to the connected chip") != std::wstring::npos ||
                   upload_info.find(L"Not stored") != std::wstring::npos;
        },
        20000);
    SendMessageA(dialog, WM_COMMAND, IDOK, 0);
    return done ? 1 : 5;
}

void TestUploadAlgorithm(const char* project, const char* http_port) {
    printf("upload algorithm\n");
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\GdbEsp32");  // English
    SetEnvironmentVariableA("GDBESP32_HTTP_PORT", http_port);
    char value[1024] = "-H127.0.0.1 -P3333";
    // Another of the project's files, as µVision may give: the project file is beside it
    char project_name[MAX_PATH] = {};
    strncpy(project_name, project, sizeof(project_name) - 1);
    char* extension = strrchr(project_name, '.');
    if (extension != nullptr) {
        strcpy(extension, ".uvoptx");
    }
    QDLL q;
    memset(&q, 0, sizeof(q));
    q.value = value;
    q.ValSize = sizeof(value);
    q.prjname = project_name;
    HANDLE user = CreateThread(nullptr, 0, UploadUser, nullptr, 0, nullptr);
    CHECK_EQ(dll_DllUv3Cap(1, &q), 1);
    DWORD result = 0;
    WaitForSingleObject(user, 60000);
    GetExitCodeThread(user, &result);
    CloseHandle(user);
    CHECK_EQ(result, 1);
    printf("  offered: %ls\n", upload_offer.c_str());
    printf("  file %ls in %ls\n", upload_spec.c_str(), upload_folder.c_str());
    printf("  second prompt: %ls\n", upload_second_prompt.c_str());
    printf("  %ls\n", upload_info.c_str());
    CHECK(upload_offer.find(L"Store the project's flash algorithm in the debugger at 127.0.0.1?") == 0);
    CHECK(upload_offer.find(L"\\TestChip_DFP\\1.2.0\\Flash\\test.FLM") != std::wstring::npos);
    CHECK(upload_offer.find(L"RAM 0x20000000, 4 KB (RAM for Algorithm of the project)") != std::wstring::npos);
    CHECK(upload_spec == L"test.FLM");
    // The project's pack version, not the newer one beside it
    const std::wstring pack = L"\\TestChip_DFP\\1.2.0\\Flash";
    CHECK(upload_folder.size() > pack.size() &&
          upload_folder.compare(upload_folder.size() - pack.size(), pack.size(), pack) == 0);
    CHECK(upload_second_prompt.find(L"Wrong password") == 0);
    CHECK(upload_info.find(L"Test 128KB Flash: flash 128 KB at 0x08000000, sectors 16 KB x 4, 64 KB") !=
          std::wstring::npos);
    CHECK(upload_info.find(L"RAM 0x20000000, 4 KB (RAM for Algorithm of the project)") != std::wstring::npos);
    CHECK(upload_info.find(L"Stored in the debugger as #0 Test 128KB Flash.") != std::wstring::npos);
    CHECK(upload_info.find(L"Bound to the connected chip") != std::wstring::npos);
    SetEnvironmentVariableA("GDBESP32_HTTP_PORT", nullptr);
}

void TestNoAddress() {
    printf("no address\n");
    Connect("-P3333", false);
    CHECK(dll_AG_Init(AG_INITFEATURES, nullptr) != 0);
    CHECK(message_box.find("address of the ESP32 debugger is not set") != std::string::npos);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
}

// The driver's messages in the language chosen in the settings, when µVision's
// code page (ANSI) can show it; otherwise in English
std::string Ansi(const wchar_t* text) {
    BOOL lost = FALSE;
    char out[512] = {};
    WideCharToMultiByte(CP_ACP, 0, text, -1, out, sizeof(out), nullptr, GetACP() == CP_UTF8 ? nullptr : &lost);
    return lost ? std::string() : std::string(out);
}

void TestLanguage(const std::string& target) {
    std::string chinese = Ansi(L"\u5c1a\u672a\u8bbe\u7f6e ESP32 \u8c03\u8bd5\u5668\u7684\u5730\u5740");  // 尚未设置 ESP32 调试器的地址
    printf("language (code page %u, Chinese %s)\n", GetACP(), chinese.empty() ? "not shown: English" : "shown");
    HKEY key;
    RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\GdbEsp32", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    RegSetValueExW(key, L"Language", 0, REG_SZ, reinterpret_cast<const BYTE*>(L"zh"), 3 * sizeof(wchar_t));
    RegCloseKey(key);

    Connect("-P3333", false);
    CHECK(dll_AG_Init(AG_INITFEATURES, nullptr) != 0);
    if (chinese.empty()) {
        CHECK(message_box.find("address of the ESP32 debugger is not set") != std::string::npos);
    } else {
        CHECK(message_box.find(chinese) != std::string::npos);
    }
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);

    Connect(("-H127.0.0.1 -P" + target + " -R1").c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    printf("%s", output.c_str());
    std::string breakpoints = Ansi(L"6 \u4e2a\u65ad\u70b9");  // 6 个断点
    CHECK(output.find(chinese.empty() ? "6 breakpoints" : breakpoints) != std::string::npos);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);

    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\GdbEsp32");
}

void TestLostConnection(const std::string& target) {
    printf("lost connection\n");
    Connect(("-H127.0.0.1 -P" + target + " -R1").c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    U32 error = 0;
    ReadWord(kDrop, &error);  // The fake server drops the connections
    CHECK(error != 0);
    PumpFor(100);
    CHECK(message_box == "The connection to the debugger was lost.");  // Not followed by the same words
    CHECK(terminated);  // µVision is asked to end the session
    CHECK_EQ(ReadWord(kRam, &error), 0u);
    CHECK_EQ(error, AG_NOACCESS);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
}

template <typename F>
bool PumpUntil(F done, DWORD ms) {
    DWORD end = GetTickCount() + ms;
    while (!done()) {
        if (static_cast<int>(end - GetTickCount()) < 0) {
            return false;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
        Pump();
    }
    return true;
}

// Run control corner cases, each against a fault of the old driver
void TestRunControl(const std::string& target) {
    printf("run control\n");
    Connect(("-H127.0.0.1 -P" + target + " -R1").c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    CHECK_EQ(cur_pc, kFlash);

    // Stop pressed while halted: does not cancel the next Go
    AG_BP bp1 = MakeBreakpoint(AG_ABREAK, kFlash + 0x40, 1);
    bp_head = &bp1;
    Link(&bp1);
    dll_AG_GoStep(AG_STOPRUN, 0, nullptr);
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(cur_pc, kFlash + 0x40);
    CHECK_EQ(ioc.hitbp.nAcc, HIT_EXEC);

    // Stepping off one breakpoint onto another that runs on (count 2): that
    // one is stepped off too, not hit and counted again at once
    AG_BP bp2 = MakeBreakpoint(AG_ABREAK, kFlash + 0x42, 2);
    bp2.rcount = 2;
    bp1.next = &bp2;
    Link(&bp2);
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(cur_pc, kFlash + 0x40);  // Once around the loop
    CHECK_EQ(bp2.rcount, 1);
    bp1.next = nullptr;

    // A fault while stepping off a breakpoint: stops in the handler
    UC8 udf[2] = {0x00, 0xDE};
    UC8 erased[2] = {0xFF, 0xFF};
    CHECK(RawWrite(kFlash + 0x40, udf, 2));
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(cur_pc, kHandler);
    // Also when stepping: the fault ends the steps
    bp_head = nullptr;
    CHECK(Go(AG_GOTILADR, 0, kFlash + 0x40));
    CHECK_EQ(cur_pc, kFlash + 0x40);
    CHECK(Go(AG_NSTEP, 5));
    CHECK_EQ(cur_pc, kHandler);
    CHECK(RawWrite(kFlash + 0x40, erased, 2));

    // Stop while the debugger cannot halt the target: asked again
    WriteWord(kControl, 1);
    output.clear();
    CHECK(Go(AG_GOFORBRK, 0, 0, [] {
        PumpFor(300);
        dll_AG_GoStep(AG_STOPRUN, 0, nullptr);
    }));
    CHECK_EQ(ioc.hitbp.nAcc, HIT_ESC);
    CHECK(output.find("Halting the target failed") != std::string::npos);

    // The cycle counter across its wraps (every 75000 instructions here): read
    // while running too, so none is lost
    unsigned long long cycles = Cycles();
    U32 steps = ReadWord(kSteps);
    CHECK(Go(AG_GOFORBRK, 0, 0, [&] {
        PumpUntil([&] { return ReadWord(kSteps) - steps > 160000; }, 20000);
        dll_AG_GoStep(AG_STOPRUN, 0, nullptr);
    }));
    U32 ran = ReadWord(kSteps) - steps;
    CHECK(ran > 160000);
    CHECK_EQ(Cycles() - cycles, ran * kCyclesPerStep);

    // The debugger refuses to remove a breakpoint: said so, and removed the
    // next time
    bp1 = MakeBreakpoint(AG_ABREAK, kFlash + 0x40, 1);
    bp_head = &bp1;
    Link(&bp1);
    CHECK(Go(AG_GOFORBRK));
    CHECK_EQ(cur_pc, kFlash + 0x40);
    bp_head = nullptr;
    WriteWord(kControl, 2);
    message_box.clear();
    CHECK(Go(AG_GOFORBRK));
    CHECK(message_box.find("Cannot remove the breakpoint or watchpoint at 0x08000040: the debugger refused it (E01)") !=
          std::string::npos);
    CHECK(Go(AG_GOFORBRK, 0, 0, [] {
        PumpFor(300);
        dll_AG_GoStep(AG_STOPRUN, 0, nullptr);
    }));
    CHECK_EQ(ioc.hitbp.nAcc, HIT_ESC);  // Ran until stopped: nothing left at 0x40

    bp_head = nullptr;  // Its breakpoints are gone with it
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
    CHECK(!terminated);
}

// The connection lost during a Go, noticed on the GUI thread too: the driver
// shuts down once the Go is over, not under it
void TestLostWhileRunning(const std::string& target) {
    printf("lost connection while running\n");
    Connect(("-H127.0.0.1 -P" + target + " -R1").c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    U32 error = 0;
    CHECK(Go(AG_GOFORBRK, 0, 0, [&] {
        PumpFor(200);
        ReadWord(kDrop, &error);
        for (int i = 0; i < 20; i++) {
            ReadWord(kRam, &error);
            PumpFor(10);
        }
    }));
    ReadWord(kRam, &error);  // As µVision after a Go
    PumpFor(100);
    CHECK(message_box.find("connection to the debugger was lost") != std::string::npos);
    CHECK(terminated);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
}

// RTT channel 0 in the Debug (printf) Viewer. 'streaming': the fake RTT port
// keeps sending (the session ends while it does); 'closing': it closes the
// connection, as the debugger does when another RTT client connects.
void TestRtt(const std::string& target, const std::string& streaming, const std::string& closing) {
    const std::string expected = "boot OK\r\nterm 1\r\nback\r\n";
    printf("rtt to the printf viewer\n");
    Connect(("-H127.0.0.1 -P" + target + " -R1 -T1 -TP" + streaming).c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    CHECK(output.find("RTT 127.0.0.1:" + streaming) != std::string::npos);
    CHECK(PumpUntil([&] { return printf_view.find("tick\r\ntick\r\n") != std::string::npos; }, 5000));
    CHECK(printf_view.rfind(expected, 0) == 0);
    // Also while the target runs (the reader sends while µVision's GUI thread waits for Go)
    size_t before = printf_view.size();
    CHECK(Go(AG_GOFORBRK, 0, 0, [] {
        PumpFor(300);
        dll_AG_GoStep(AG_STOPRUN, 0, nullptr);
    }));
    CHECK(printf_view.size() > before);
    CHECK_EQ(other_serial, 0);
    DWORD start = GetTickCount();
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);  // Ends the reader while it sends
    CHECK(GetTickCount() - start < 2000);
    size_t after = printf_view.size();
    PumpFor(200);
    CHECK_EQ(printf_view.size(), after);  // Nothing once the session is over

    Connect(("-H127.0.0.1 -P" + target + " -R1 -T1 -TP" + closing).c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    CHECK(PumpUntil([&] { return output.find("closed the connection") != std::string::npos; }, 5000));
    CHECK(printf_view == expected);
    CHECK(message_box.empty());
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);

    // Nothing listening: said in the command window, debugging goes on
    Connect(("-H127.0.0.1 -P" + target + " -R1 -T1 -TP1").c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    printf("%s", output.c_str());
    CHECK(output.find("RTT: cannot connect to 127.0.0.1:1") != std::string::npos);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);

    // Not ticked, or a flash download: no RTT
    Connect(("-H127.0.0.1 -P" + target + " -R1 -T0 -TP" + streaming).c_str(), false);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    PumpFor(200);
    CHECK(printf_view.empty());
    CHECK(output.find("RTT") == std::string::npos);
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
    Connect(("-H127.0.0.1 -P" + target + " -T1 -TP" + streaming).c_str(), true);
    CHECK_EQ(dll_AG_Init(AG_INITFEATURES, nullptr), 0);
    PumpFor(200);
    CHECK(printf_view.empty());
    dll_AG_Init(AG_EXECITEM | AG_UNINIT, nullptr);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        printf("usage: uv_host <GdbEsp32.dll> <port> [<project> <http port> [<RTT port> <closing RTT port>]]\n");
        return 2;
    }
    HMODULE dll = LoadLibraryA(argv[1]);
    if (dll == nullptr) {
        printf("cannot load %s (%lu)\n", argv[1], GetLastError());
        return 2;
    }
#define LOAD(name) dll_##name = reinterpret_cast<decltype(dll_##name)>(reinterpret_cast<void*>(GetProcAddress(dll, #name)))
    LOAD(EnumUvARM7);
    LOAD(DllUv3Cap);
    LOAD(AG_Init);
    LOAD(AG_MemAcc);
    LOAD(AG_AllReg);
    LOAD(AG_RegAcc);
    LOAD(AG_BreakFunc);
    LOAD(AG_GoStep);
    LOAD(AG_MemAccX);
    if (!dll_EnumUvARM7 || !dll_DllUv3Cap || !dll_AG_Init || !dll_AG_MemAcc || !dll_AG_AllReg || !dll_AG_RegAcc || !dll_AG_BreakFunc ||
        !dll_AG_GoStep || !dll_AG_MemAccX) {
        printf("missing exports\n");
        return 2;
    }
    CHECK_EQ(dll_DllUv3Cap(2, nullptr), 7);
    CHECK_EQ(dll_DllUv3Cap(100, nullptr), 1);

    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "UvHost";
    RegisterClassA(&wc);
    window = CreateWindowA("UvHost", "uv_host", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    uv_message = RegisterWindowMessageA("UV2_MESSAGE");

    std::string port = argv[2];
    TestDebugSession(port);
    TestRunControl(port);
    TestFlashLoad(port);
    TestNoAddress();
    TestSettingsDialog();
    TestScan();
    if (argc > 4) {
        TestUploadAlgorithm(argv[3], argv[4]);
    }
    if (argc > 6) {
        TestRtt(port, argv[5], argv[6]);
    }
    TestLanguage(port);
    TestLostConnection(port);
    TestLostWhileRunning(port);

    printf("%d checks, %d failed\n", checks, failures);
    fflush(stdout);
    return failures == 0 ? 0 : 1;
}
