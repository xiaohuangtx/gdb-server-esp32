#include "i18n.h"

#include <atomic>

namespace i18n {
namespace {

struct Entry {
    Text id;
    const char* text;  // UTF-8
};

/*
 * Adding a language:
 *   1. copy kEnglish below, rename it (e.g. kJapanese) and translate the texts
 *      (keep {0}, {1} where they are; the order of the entries does not matter);
 *   2. add it to kLanguages with its code and its name in the language itself.
 * A text left out shows in English. New texts: add an id to the Text enum in
 * i18n.h and the text to every table (the tests check that none is missing).
 */

const Entry kEnglish[] = {
    {kDebuggerGroup, "Debugger"},
    {kAddressLabel, "Address:"},
    {kScan, "Scan"},
    {kTest, "Test"},
    {kPortLabel, "Port:"},
    {kScanHint, "Scan lists the debuggers on this network"},
    {kResetOnStart, "Reset and halt the target when the debug session starts"},
    {kFlashGroup, "Flash download (Load)"},
    {kEraseAll, "Erase the whole flash (otherwise only the sectors the image uses)"},
    {kProgram, "Program"},
    {kVerify, "Verify"},
    {kResetRun, "Reset and run"},
    {kFlashNote,
     "The debugger programs the flash with the flash algorithm (FLM) uploaded on its admin page. "
     "Sectors that already hold the data are skipped. "
     "The Programming Algorithm list of the Flash Download page is not used."},
    {kLanguageLabel, "Language:"},
    {kOk, "OK"},
    {kCancel, "Cancel"},

    {kTestHint, "Test: shows the debugger's state and the target it is connected to, without halting the target."},
    {kEnterAddress, "Enter the address of the debugger."},
    {kCannotConnect, "Cannot connect to {0}: {1}"},
    {kNotGdbServer, "Connected, but {0} does not answer as a GDB server."},
    {kNoExtensions,
     "Connected to a GDB server without the ESP32 debugger's extensions "
     "(older firmware?): memory cannot be read while the target runs."},
    {kMonitorInfoFailed, "Connected, but \"monitor info\" failed{0}."},
    {kConnected, "Connected to {0}"},
    {kConnecting, "Connecting ..."},
    {kScanning, "Scanning the network for debuggers ..."},
    {kNoDebugger,
     "No debugger answered.\n"
     "The PC and the debugger must be in the same network (multicast is not routed). "
     "Otherwise enter the debugger's IP address."},
    {kFoundOne, "Found 1 debugger (choose it in the Address list):"},
    {kFoundMany, "Found {0} debuggers (choose one in the Address list):"},
    {kBadAddress, "The address must not contain spaces or quotes."},
    {kBadPort, "The port must be between 1 and 65535."},

    {kConnectionLost, "The connection to the debugger was lost:\n{0}"},
    {kConditionalBreakpoints,
     "Conditional breakpoints (checked after every instruction) are not supported.\n"
     "Please remove them and start again."},
    {kConditionalBreakpointsLine, "Conditional breakpoints (checked after every instruction) are not supported"},
    {kNoFreeBreakpoint,
     "Cannot set the breakpoint at {0}: all {1} hardware breakpoints are in use.\n"
     "Please reduce the number of breakpoints and start again."},
    {kBadWatchpoint,
     "Cannot set the watchpoint at {0}, {1} bytes.\n"
     "Watchpoints need a size of 2^n bytes at an address aligned to it, and there are {2}."},
    {kNoFlashOperation, "No flash operation selected (Options for Target > Utilities > Settings)."},
    {kProgressProgramming, "Programming"},
    {kProgressVerify, "Verify"},
    {kFlashDownloadFailed, "Error: Flash Download failed - {0}"},
    {kProgrammingDone, "Erase Done.\nProgramming Done. ({0} bytes, {1} s; sectors already holding the data are skipped)"},
    {kFlashEraseFailed, "Error: Flash Erase failed - {0}"},
    {kFullEraseDone, "Full Chip Erase Done."},
    {kVerifyFailed, "Error: Verify failed - {0}"},
    {kVerifyMismatch, "Contents mismatch in the block at {0}\nError: Flash Download failed - Verify"},
    {kVerifyOk, "Verify OK."},
    {kApplicationRunning, "Application running ..."},
    {kResetFailedWarning, "Warning: reset failed - {0}"},
    {kResetFailed, "Reset failed: {0}"},
    {kFlashLoadFinished, "Flash Load finished at {0}"},
    {kAddressNotSet,
     "The address of the ESP32 debugger is not set.\n"
     "Options for Target > Debug > Settings: enter gdb-xxxxxx.local or its IP address."},
    {kCannotConnectDebugger, "Cannot connect to the ESP32 debugger {0}\n{1}"},
    {kConnectedTo, "ESP32 GDB Server {0}: {1}, {2} breakpoints, {3} watchpoints"},
    {kUnknownCore, "unknown core"},
    {kCoreWithFpu, "{0} with FPU"},
    {kMemoryNotReadable, " (memory not readable while running)"},
    {kNoFlashDriverWarning, "Warning: the debugger has no flash driver for this chip; upload its FLM on the admin page"},

    {kErrNoAnswer, "no answer from the GDB server at {0}"},
    {kErrNoTarget, "the debugger cannot reach the target (check the wiring and the target's power)"},
    {kErrNoReply, "no reply to {0}"},
    {kErrConnectionLost, "connection to the debugger lost"},
    {kErrBadRegisterReply, "bad register reply"},
    {kErrStepFailed, "step failed"},
    {kErrResetFailed, "reset failed"},
    {kErrNoFreeBreakpoint, "no free breakpoint unit"},
    {kErrTargetRunning, "the target is running"},
    {kErrNoFlashDriver, "the debugger has no flash driver for this chip: upload its FLM on the debugger's admin page"},
    {kErrNothingInFlash, "nothing in the image lies in the flash"},
    {kErrEraseFailed, "erasing {0} failed"},
    {kErrProgramFailed, "programming {0} failed"},
    {kErrFinishFailed, "finishing the programming failed"},
    {kErrReadBackFailed, "reading {0} back failed"},
    {kErrCannotResolve, "cannot resolve {0}"},
    {kErrCannotConnect, "cannot connect to {0}"},
};

const Entry kChinese[] = {
    {kDebuggerGroup, "调试器"},
    {kAddressLabel, "地址:"},
    {kScan, "扫描"},
    {kTest, "测试"},
    {kPortLabel, "端口:"},
    {kScanHint, "扫描可列出本网络中的调试器"},
    {kResetOnStart, "调试会话开始时复位并停住目标"},
    {kFlashGroup, "Flash 下载 (Load)"},
    {kEraseAll, "擦除整片 Flash（否则只擦除镜像用到的扇区）"},
    {kProgram, "编程"},
    {kVerify, "校验"},
    {kResetRun, "复位并运行"},
    {kFlashNote,
     "调试器用其管理页面上传的 Flash 算法（FLM）烧写 Flash，内容已相同的扇区会跳过。"
     "Flash Download 页面的 Programming Algorithm 列表不会被使用。"},
    {kLanguageLabel, "语言:"},
    {kOk, "确定"},
    {kCancel, "取消"},

    {kTestHint, "测试：显示调试器的状态和它所连接的目标，不会停住目标。"},
    {kEnterAddress, "请输入调试器的地址。"},
    {kCannotConnect, "无法连接到 {0}: {1}"},
    {kNotGdbServer, "已连接，但 {0} 没有按 GDB server 应答。"},
    {kNoExtensions, "已连接到 GDB server，但它没有 ESP32 调试器的扩展（固件较旧？）：目标运行时无法读取内存。"},
    {kMonitorInfoFailed, "已连接，但 \"monitor info\" 失败{0}。"},
    {kConnected, "已连接到 {0}"},
    {kConnecting, "正在连接 ..."},
    {kScanning, "正在扫描网络中的调试器 ..."},
    {kNoDebugger,
     "没有调试器应答。\n"
     "电脑和调试器必须在同一网络中（组播不经过路由器），否则请直接输入调试器的 IP 地址。"},
    {kFoundOne, "找到 1 个调试器（在地址列表中选择）："},
    {kFoundMany, "找到 {0} 个调试器（在地址列表中选择）："},
    {kBadAddress, "地址中不能有空格或引号。"},
    {kBadPort, "端口必须在 1 到 65535 之间。"},

    {kConnectionLost, "与调试器的连接已断开：\n{0}"},
    {kConditionalBreakpoints, "不支持条件断点（每条指令执行后检查）。\n请删除这些断点后重新开始。"},
    {kConditionalBreakpointsLine, "不支持条件断点（每条指令执行后检查）"},
    {kNoFreeBreakpoint, "无法在 {0} 设置断点：{1} 个硬件断点已全部占用。\n请减少断点数量后重新开始。"},
    {kBadWatchpoint, "无法在 {0} 设置 {1} 字节的观察点。\n观察点的大小必须是 2^n 字节、地址按大小对齐，最多 {2} 个。"},
    {kNoFlashOperation, "没有选择任何 Flash 操作（Options for Target > Utilities > Settings）。"},
    {kProgressProgramming, "编程"},
    {kProgressVerify, "校验"},
    {kFlashDownloadFailed, "错误：Flash 下载失败 - {0}"},
    {kProgrammingDone, "擦除完成。\n编程完成。（{0} 字节，{1} 秒；内容已相同的扇区已跳过）"},
    {kFlashEraseFailed, "错误：Flash 擦除失败 - {0}"},
    {kFullEraseDone, "整片擦除完成。"},
    {kVerifyFailed, "错误：校验失败 - {0}"},
    {kVerifyMismatch, "{0} 处的数据块内容不一致\n错误：Flash 下载失败 - 校验"},
    {kVerifyOk, "校验通过。"},
    {kApplicationRunning, "应用程序已运行 ..."},
    {kResetFailedWarning, "警告：复位失败 - {0}"},
    {kResetFailed, "复位失败：{0}"},
    {kFlashLoadFinished, "Flash 下载完成于 {0}"},
    {kAddressNotSet,
     "尚未设置 ESP32 调试器的地址。\n"
     "请在 Options for Target > Debug > Settings 中填写 gdb-xxxxxx.local 或它的 IP 地址。"},
    {kCannotConnectDebugger, "无法连接到 ESP32 调试器 {0}\n{1}"},
    {kConnectedTo, "ESP32 GDB Server {0}：{1}，{2} 个断点，{3} 个观察点"},
    {kUnknownCore, "未知内核"},
    {kCoreWithFpu, "{0}（带 FPU）"},
    {kMemoryNotReadable, "（运行时无法读取内存）"},
    {kNoFlashDriverWarning, "警告：调试器没有此芯片的 Flash 驱动，请在管理页面上传它的 FLM"},

    {kErrNoAnswer, "{0} 上的 GDB server 没有应答"},
    {kErrNoTarget, "调试器连接不到目标（请检查接线和目标供电）"},
    {kErrNoReply, "{0} 没有应答"},
    {kErrConnectionLost, "与调试器的连接已断开"},
    {kErrBadRegisterReply, "寄存器应答有误"},
    {kErrStepFailed, "单步执行失败"},
    {kErrResetFailed, "复位失败"},
    {kErrNoFreeBreakpoint, "没有空闲的断点单元"},
    {kErrTargetRunning, "目标正在运行"},
    {kErrNoFlashDriver, "调试器没有此芯片的 Flash 驱动：请在调试器的管理页面上传它的 FLM"},
    {kErrNothingInFlash, "镜像中没有位于 Flash 中的内容"},
    {kErrEraseFailed, "擦除 {0} 失败"},
    {kErrProgramFailed, "编程 {0} 失败"},
    {kErrFinishFailed, "结束编程失败"},
    {kErrReadBackFailed, "回读 {0} 失败"},
    {kErrCannotResolve, "无法解析 {0}"},
    {kErrCannotConnect, "无法连接到 {0}"},
};

struct Language {
    const char* code;
    const wchar_t* name;
    const Entry* entries;
    size_t count;
};

template <size_t N>
constexpr Language Make(const char* code, const wchar_t* name, const Entry (&entries)[N]) {
    return {code, name, entries, N};
}

// English first: the default and the fallback
const Language kLanguages[] = {
    Make("en", L"English", kEnglish),
    Make("zh", L"中文", kChinese),
};
constexpr size_t kCount = sizeof(kLanguages) / sizeof(kLanguages[0]);

const char* Find(size_t language, Text text) {
    if (language >= kCount) {
        return nullptr;
    }
    const Language& l = kLanguages[language];
    for (size_t i = 0; i < l.count; i++) {
        if (l.entries[i].id == text) {
            return l.entries[i].text;
        }
    }
    return nullptr;
}

} // namespace

size_t LanguageCount() {
    return kCount;
}

const char* LanguageCode(size_t language) {
    return kLanguages[language < kCount ? language : 0].code;
}

const wchar_t* LanguageName(size_t language) {
    return kLanguages[language < kCount ? language : 0].name;
}

size_t FindLanguage(const std::string& code) {
    for (size_t i = 0; i < kCount; i++) {
        if (code == kLanguages[i].code) {
            return i;
        }
    }
    return 0;
}

const char* Get(size_t language, Text text) {
    const char* found = Find(language, text);
    if (found == nullptr) {
        found = Find(0, text);
    }
    return found != nullptr ? found : "";
}

std::string Format(size_t language, Text text, std::initializer_list<std::string> args) {
    // One pass: what the arguments contain is not replaced again
    const char* p = Get(language, text);
    std::string out;
    while (*p != '\0') {
        if (p[0] == '{' && p[1] >= '0' && p[1] <= '9' && p[2] == '}' && static_cast<size_t>(p[1] - '0') < args.size()) {
            out += args.begin()[p[1] - '0'];
            p += 3;
        } else {
            out += *p++;
        }
    }
    return out;
}

bool Translated(size_t language, Text text) {
    return Find(language, text) != nullptr;
}

namespace {
std::atomic<size_t> current{0};
}

size_t Current() {
    return current;
}

void SetCurrent(size_t language) {
    current = language < kCount ? language : 0;
}

const char* Get(Text text) {
    return Get(current, text);
}

std::string Format(Text text, std::initializer_list<std::string> args) {
    return Format(current, text, args);
}

} // namespace i18n
