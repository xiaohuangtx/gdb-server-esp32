#include "register_view.h"
#include "driver.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace register_view {
namespace {

// Item numbers (as in Arm's template)
constexpr U16 kXpsr = 0x100;
constexpr U16 kMsp = 0x11;
constexpr U16 kPsp = 0x12;
constexpr U16 kBasepri = 0x20;
constexpr U16 kPrimask = 0x21;
constexpr U16 kFaultmask = 0x22;
constexpr U16 kControl = 0x23;
constexpr U16 kMode = 0x30;
constexpr U16 kPrivilege = 0x31;
constexpr U16 kStack = 0x32;
constexpr U16 kStates = 0x33;
constexpr U16 kSec = 0x34;
constexpr U16 kFpscr = 0xA00;

struct BitField {
    uint32_t mask;
    int shift;
};

// xPSR fields, items 0x101..0x109
const BitField kPsrBits[] = {
    {0x80000000, 31},  // N
    {0x40000000, 30},  // Z
    {0x20000000, 29},  // C
    {0x10000000, 28},  // V
    {0x08000000, 27},  // Q
    {0x000F0000, 16},  // GE
    {0x01000000, 24},  // T
    {0x0600FC00, 10},  // IT
    {0x000001FF, 0},   // ISR
};

// FPSCR fields, items 0xA01..0xA0E
const BitField kFpscrBits[] = {
    {0x80000000, 31},  // N
    {0x40000000, 30},  // Z
    {0x20000000, 29},  // C
    {0x10000000, 28},  // V
    {0x04000000, 26},  // AHP
    {0x02000000, 25},  // DN
    {0x01000000, 24},  // FZ
    {0x00C00000, 22},  // RMode
    {0x00000080, 7},   // IDC
    {0x00000010, 4},   // IXC
    {0x00000008, 3},   // UFC
    {0x00000004, 2},   // OFC
    {0x00000002, 1},   // DZC
    {0x00000001, 0},   // IOC
};
const char* const kFpscrNames[] = {"N", "Z", "C", "V", "AHP", "DN", "FZ", "RMode",
                                   "IDC", "IXC", "UFC", "OFC", "DZC", "IOC"};

char kCore[] = "Core";
char kBanked[] = "Banked";
char kSystem[] = "System";
char kInternal[] = "Internal";
char kFpu[] = "FPU";

RGROUP groups[] = {
    {0x00, 0x03, kCore},      // Expanded, bold
    {0x00, 0x00, kBanked},
    {0x00, 0x00, kSystem},
    {0x00, 0x01, kInternal},  // Expanded
    {0x00, 0x00, kFpu},
};

std::vector<RITEM> items;
DebugSession::Registers shadow;  // Values the window shows
uint64_t shadow_cycles = 0;
bool shadow_valid = false;

void Add(U16 group, U16 number, const char* name, bool can_change, bool is_pc = false) {
    RITEM item;
    memset(&item, 0, sizeof(item));
    item.desc = 0x01;
    item.nGi = group;
    item.nItem = number;
    strncpy(item.szReg, name, sizeof(item.szReg) - 1);
    item.isPC = is_pc ? 1 : 0;
    item.canChg = can_change ? 1 : 0;
    items.push_back(item);
}

float AsFloat(uint32_t bits) {
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

double AsDouble(uint64_t bits) {
    double d;
    memcpy(&d, &bits, sizeof(d));
    return d;
}

uint32_t SingleOf(const DebugSession::Registers& regs, int n) {
    return static_cast<uint32_t>(regs.d[n / 2] >> ((n % 2) * 32));
}

// IT state as text: "ITTE EQ"
void FormatIt(uint32_t it, char* out) {
    if (it == 0) {
        strcpy(out, "Disabled");
        return;
    }
    if ((it & 0x0F) == 0) {
        strcpy(out, "???");
        return;
    }
    static const char* const kConditions[] = {"EQ", "NE", "CS", "CC", "MI", "PL", "VS", "VC",
                                              "HI", "LS", "GE", "LT", "GT", "LE", "AL", "NV"};
    int z = 0;
    while (z < 4 && !(it & (1u << z))) {
        z++;
    }
    z = 3 - z;
    int n = 0;
    out[0] = 'I';
    out[1] = 'T';
    for (; n < z; n++) {
        out[2 + n] = (((it << (n + 1)) ^ it) & 0x10) ? 'E' : 'T';
    }
    out[2 + n] = ' ';
    strcpy(&out[3 + n], kConditions[(it >> 4) & 0x0F]);
}

void RegGet(RITEM* vp, int nR) {
    switch (nR & 0xF0000000) {
        case UPR_NORMAL:
            shadow_valid = driver::GetRegisters(&shadow);
            shadow_cycles = driver::GetCycles();
            return;
        case UPR_HIST:  // No trace history
            return;
    }
    if (!shadow_valid) {
        return;
    }

    GVAL v;
    v.u64 = 0;
    vp->iDraw = 0;
    const uint32_t xpsr = shadow.r[DebugSession::kXpsr];
    const uint8_t control = static_cast<uint8_t>(shadow.r[DebugSession::kControl]);
    bool changed;
    U16 n = vp->nItem;
    // µVision starts each item at 0 with no text: a register that is 0 at once
    // is no change, but its text still has to be drawn
    char shown[sizeof(vp->szVal)];
    memcpy(shown, vp->szVal, sizeof(shown));

    if (n <= 0x0F || n == kMsp || n == kPsp) {
        v.u32 = shadow.r[n <= 0x0F ? static_cast<int>(n) : (n == kMsp ? DebugSession::kMsp : DebugSession::kPsp)];
        sprintf(vp->szVal, "0x%08X", v.u32);
    } else if (n == kXpsr) {
        v.u32 = xpsr;
        sprintf(vp->szVal, "0x%08X", v.u32);
    } else if (n >= 0x101 && n <= 0x109) {
        const BitField& field = kPsrBits[n - 0x101];
        v.u32 = (xpsr & field.mask) >> field.shift;
        if (n == 0x106) {
            sprintf(vp->szVal, "0x%X", v.u32);
        } else if (n == 0x108) {
            v.u32 = ((xpsr >> 8) & 0xFC) | ((xpsr >> 25) & 0x03);
            FormatIt(v.u32, vp->szVal);
        } else {
            sprintf(vp->szVal, "%u       ", v.u32);  // Spaces: easier to hit with the mouse
        }
    } else if (n == kBasepri || n == kControl) {
        v.u32 = n == kBasepri ? shadow.r[DebugSession::kBasepri] & 0xFF : control;
        sprintf(vp->szVal, "0x%02X", v.u32);
    } else if (n == kPrimask || n == kFaultmask) {
        v.u32 = shadow.r[n == kPrimask ? DebugSession::kPrimask : DebugSession::kFaultmask] & 0xFF;
        sprintf(vp->szVal, "%u       ", v.u32);
    } else if (n == kMode) {
        v.u32 = (xpsr & 0x1FF) ? 1 : 0;
        strcpy(vp->szVal, v.u32 ? "Handler" : "Thread");
    } else if (n == kPrivilege) {
        v.u32 = ((xpsr & 0x1FF) == 0 && (control & 0x01)) ? 1 : 0;
        strcpy(vp->szVal, v.u32 ? "Unprivileged" : "Privileged");
    } else if (n == kStack) {
        v.u32 = ((xpsr & 0x1FF) == 0 && (control & 0x02)) ? 1 : 0;
        strcpy(vp->szVal, v.u32 ? "PSP" : "MSP");
    } else if (n == kStates || n == kSec) {
        if (shadow_cycles != vp->v.u64 || vp->szVal[0] == 0) {
            vp->iDraw = 1;
            if (n == kStates) {
                sprintf(vp->szVal, "%llu", static_cast<unsigned long long>(shadow_cycles));
            } else if (pio->OscFrq != 0 && pio->pCalcTime != nullptr) {
                char text[64];
                double seconds = pio->pCalcTime(static_cast<INT64>(shadow_cycles));
                sprintf(text, shadow_cycles < 10000 ? "%10.8f" : "%10.8g", seconds);
                const char* p = text;
                while (*p == ' ') {
                    p++;
                }
                snprintf(vp->szVal, sizeof(vp->szVal), "%s", p);
            } else {
                vp->szVal[0] = 0;  // Clock unknown: no time
            }
        }
        vp->v.u64 = shadow_cycles;
        vp->iHigh = 0;  // Never highlighted
        return;
    } else if (n >= 0x40 && n <= 0x5F) {  // S0..S31 hex
        v.u32 = SingleOf(shadow, n - 0x40);
        sprintf(vp->szVal, "0x%08X", v.u32);
    } else if (n >= 0x60 && n <= 0x6F) {  // D0..D15 hex
        v.u64 = shadow.d[n - 0x60];
        sprintf(vp->szVal, "0x%016llX", static_cast<unsigned long long>(v.u64));
    } else if (n >= 0x70 && n <= 0x8F) {  // S0..S31 float
        v.u32 = SingleOf(shadow, n - 0x70);
        sprintf(vp->szVal, "%g", AsFloat(v.u32));
    } else if (n >= 0x90 && n <= 0x9F) {  // D0..D15 double
        v.u64 = shadow.d[n - 0x90];
        sprintf(vp->szVal, "%g", AsDouble(v.u64));
    } else if (n == kFpscr) {
        v.u32 = shadow.fpscr;
        sprintf(vp->szVal, "0x%08X", v.u32);
    } else if (n >= 0xA01 && n <= 0xA0E) {
        const BitField& field = kFpscrBits[n - 0xA01];
        v.u32 = (shadow.fpscr & field.mask) >> field.shift;
        sprintf(vp->szVal, "%u       ", v.u32);
    } else {
        return;  // Group headers
    }

    changed = v.u64 != vp->v.u64;
    if (!changed) {
        if (vp->iHigh) {
            vp->iHigh = 0;
            vp->iDraw = 1;
        }
        if (memcmp(shown, vp->szVal, sizeof(shown)) != 0) {
            vp->iDraw = 1;
        }
    } else {
        vp->iHigh = 1;
        vp->iDraw = 1;
    }
    vp->v.u64 = v.u64;
}

I32 RegSet(RITEM* vp, GVAL* pV) {
    if (driver::running || !shadow_valid) {
        return 0;
    }
    U16 n = vp->nItem;
    const uint32_t xpsr = shadow.r[DebugSession::kXpsr];
    bool ok;
    if (n <= 0x0F) {
        ok = driver::SetRegister(n, pV->u32);
    } else if (n == kMsp || n == kPsp) {
        ok = driver::SetRegister(n == kMsp ? DebugSession::kMsp : DebugSession::kPsp, pV->u32);
    } else if (n == kXpsr) {
        ok = driver::SetRegister(DebugSession::kXpsr, pV->u32);
    } else if (n >= 0x101 && n <= 0x109 && n != 0x108) {
        const BitField& field = kPsrBits[n - 0x101];
        uint32_t value = (xpsr & ~field.mask) | ((pV->u32 << field.shift) & field.mask);
        ok = driver::SetRegister(DebugSession::kXpsr, value);
    } else if (n == kBasepri) {
        ok = driver::SetRegister(DebugSession::kBasepri, pV->uc);
    } else if (n == kPrimask) {
        ok = driver::SetRegister(DebugSession::kPrimask, pV->uc);
    } else if (n == kFaultmask) {
        ok = driver::SetRegister(DebugSession::kFaultmask, pV->uc);
    } else if (n == kControl) {
        ok = driver::SetRegister(DebugSession::kControl, pV->uc);
    } else if ((n >= 0x40 && n <= 0x5F) || (n >= 0x70 && n <= 0x8F)) {
        int s = n >= 0x70 ? n - 0x70 : n - 0x40;
        uint32_t bits = pV->u32;
        if (n >= 0x70) {
            // Entered as a number: uVision passes a double (or an integer)
            float f = std::fabs(pV->f64) < 1e-50 ? static_cast<float>(pV->i32) : static_cast<float>(pV->f64);
            memcpy(&bits, &f, sizeof(bits));
        }
        uint64_t d = shadow.d[s / 2];
        int shift = (s % 2) * 32;
        d = (d & ~(0xFFFFFFFFull << shift)) | (static_cast<uint64_t>(bits) << shift);
        ok = driver::SetRegister(DebugSession::kD0 + s / 2, d);
    } else if (n >= 0x60 && n <= 0x6F) {
        ok = driver::SetRegister(DebugSession::kD0 + (n - 0x60), pV->u64);
    } else if (n >= 0x90 && n <= 0x9F) {
        double value = pV->f64;
        uint64_t bits;
        memcpy(&bits, &value, sizeof(bits));
        ok = driver::SetRegister(DebugSession::kD0 + (n - 0x90), bits);
    } else if (n == kFpscr) {
        ok = driver::SetRegister(DebugSession::kFpscr, pV->u32);
    } else if (n >= 0xA01 && n <= 0xA0E) {
        const BitField& field = kFpscrBits[n - 0xA01];
        uint32_t value = (shadow.fpscr & ~field.mask) | ((pV->u32 << field.shift) & field.mask);
        ok = driver::SetRegister(DebugSession::kFpscr, value);
    } else {
        return 0;  // Read only
    }
    if (ok) {
        shadow_valid = driver::GetRegisters(&shadow);
    }
    return ok ? 1 : 0;
}

} // namespace

void Install(const DebugSession::CoreInfo& core) {
    static const char* const kCoreNames[] = {"R0", "R1", "R2",  "R3",  "R4",       "R5",       "R6",      "R7",
                                             "R8", "R9", "R10", "R11", "R12", "R13 (SP)", "R14 (LR)", "R15 (PC)"};
    items.clear();
    for (U16 i = 0; i < 16; i++) {
        Add(0, i, kCoreNames[i], true, i == 15);
    }
    Add(0, kXpsr, "xPSR", true);
    Add(0, 0x101, "N", true);
    Add(0, 0x102, "Z", true);
    Add(0, 0x103, "C", true);
    Add(0, 0x104, "V", true);
    if (core.mainline) {
        Add(0, 0x105, "Q", true);
    }
    if (core.dsp) {
        Add(0, 0x106, "GE", true);
    }
    Add(0, 0x107, "T", true);
    if (core.mainline) {
        Add(0, 0x108, "IT", false);
    }
    Add(0, 0x109, "ISR", true);
    Add(0, 0x10F, "", false);

    Add(1, kMsp, "MSP", true);
    Add(1, kPsp, "PSP", true);

    if (core.mainline) {
        Add(2, kBasepri, "BASEPRI", true);
    }
    Add(2, kPrimask, "PRIMASK", true);
    if (core.mainline) {
        Add(2, kFaultmask, "FAULTMASK", true);
    }
    Add(2, kControl, "CONTROL", true);

    Add(3, kMode, "Mode", false);
    Add(3, kPrivilege, "Privilege", false);
    Add(3, kStack, "Stack", false);
    if (core.mainline) {
        Add(3, kStates, "States", false);
        Add(3, kSec, "Sec", false);
    }

    if (core.fpu) {
        char name[16];
        Add(4, 0x400, "S<n>", false);
        for (U16 i = 0; i < 32; i++) {
            sprintf(name, "S%u", i);
            Add(4, 0x40 + i, name, true);
        }
        Add(4, 0x600, "D<n>", false);
        for (U16 i = 0; i < 16; i++) {
            sprintf(name, "D%u", i);
            Add(4, 0x60 + i, name, true);
        }
        Add(4, 0x700, "Float", false);
        for (U16 i = 0; i < 32; i++) {
            sprintf(name, "S%u", i);
            Add(4, 0x70 + i, name, true);
        }
        Add(4, 0x900, "Double", false);
        for (U16 i = 0; i < 16; i++) {
            sprintf(name, "D%u", i);
            Add(4, 0x90 + i, name, true);
        }
        Add(4, kFpscr, "FPSCR", true);
        for (U16 i = 0; i < 14; i++) {
            Add(4, 0xA01 + i, kFpscrNames[i], true);
        }
        Add(4, 0xA0F, "", false);
    }

    shadow_valid = false;
    REGDSC dsc;
    memset(&dsc, 0, sizeof(dsc));
    dsc.nGitems = core.fpu ? 5 : 4;
    dsc.GrpArr = groups;
    dsc.nRitems = static_cast<I32>(items.size());
    dsc.RegArr = items.data();
    dsc.RegGet = RegGet;
    dsc.RegSet = RegSet;
    driver::callback(AG_CB_INITREGV, &dsc);
}

} // namespace register_view
