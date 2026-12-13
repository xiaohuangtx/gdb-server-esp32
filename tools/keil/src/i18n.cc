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
 * Every text must fit the language's ANSI code page (Chinese: 936/GBK, so no
 * "µ", "…", "✓"): µVision shows messages in it, and one text that does not
 * fit makes the driver show all of them in English (tests/run_tests.py
 * checks the code pages it knows).
 */

const Entry kEnglish[] = {
    {kDebuggerGroup, "Debugger"},
    {kAddressLabel, "Address:"},
    {kScan, "Scan"},
    {kTest, "Test"},
    {kPortLabel, "Port:"},
    {kScanHint, "Scan lists the debuggers on this network"},
    {kResetOnStart, "Reset and halt the target when the debug session starts"},
    {kRttPrintf, "Show RTT output in the Debug (printf) Viewer"},
    {kFlashGroup, "Flash download (Load)"},
    {kEraseAll, "Erase the whole flash (otherwise only the sectors the image uses)"},
    {kProgram, "Program"},
    {kVerify, "Verify"},
    {kResetRun, "Reset and run"},
    {kFlashNote,
     "The debugger programs the flash with a flash algorithm (FLM) stored in it: store the device's "
     "once with Upload algorithm (or on the debugger's admin page). Sectors that already hold the data "
     "are skipped. The Programming Algorithm list of the Flash Download page is not used."},
    {kLanguageLabel, "Language:"},
    {kOk, "OK"},
    {kCancel, "Cancel"},
    {kUploadAlgorithm, "Upload algorithm..."},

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

    {kChooseAlgorithm, "Flash algorithm to store in the debugger"},
    {kStoreProjectAlgorithm, "Store the project's flash algorithm in the debugger at {0}?"},
    {kProjectAlgorithmUnusable, "The project's flash algorithm cannot be used. Choose another file:"},
    {kStore, "Store"},
    {kOtherFile, "Other file..."},
    {kNoProjectFile, "The project file is not found (µVision gives: {0}), choose the algorithm's file."},
    {kNoProjectDevice, "The project file {0} names no device, choose the algorithm's file."},
    {kNoProjectAlgorithm, "The project names no flash algorithm, choose the algorithm's file."},
    {kProjectAlgorithmMissing, "The project's flash algorithm {0} is not found, choose the algorithm's file."},
    {kAlgorithmFiles, "Flash algorithms (*.FLM)"},
    {kAllFiles, "All files"},
    {kCannotReadFile, "Cannot read {0}."},
    {kNotAnAlgorithm, "{0} is not a usable flash algorithm: {1}."},
    {kAlgorithmSummary, "{0}\n{1}: flash {3} at {2}, sectors {4}, page {5} B"},
    {kAlgorithmRam, "RAM {0}, {1} ({2})"},
    {kRamFromProject, "RAM for Algorithm of the project"},
    {kRamFromDevice, "the device's IRAM"},
    {kRamDefault, "a guess, the project gives no RAM: check it on the admin page"},
    {kRamTooSmall, "The RAM for the algorithm is too small: it needs {0} bytes. Set it on the admin page."},
    {kStoringAlgorithm, "Storing the algorithm in the debugger at {0} ..."},
    {kPasswordPrompt, "The debugger has an admin password. Enter it to store the algorithm:"},
    {kPasswordWrong, "Wrong password. Enter the debugger's admin password:"},
    {kUploadCancelled, "Cancelled, nothing was stored."},
    {kUploadFailed, "Not stored: {0}"},
    {kNoFlmPartition,
     "the debugger has no flm partition: flash its complete firmware (with the new partition table) over the "
     "serial port once"},
    {kFlmRecordTooLarge, "the algorithm is too large ({0} bytes, the debugger takes up to {1})"},
    {kUploadNoChip,
     "the debugger is not connected to a chip, which the algorithm is bound to: connect the target and try "
     "again"},
    {kReplaceBuiltinDriver,
     "The debugger programs this chip with its built-in driver {0}. Bound to the chip, the algorithm replaces "
     "it.\n\nStore and bind it anyway?"},
    {kFlmSlotsFull, "all {0} places for algorithms are taken: remove one on the admin page"},
    {kAlgorithmUploaded, "Stored in the debugger as #{0} {1}."},
    {kAlgorithmAlreadyStored, "The debugger already holds this algorithm as #{0} {1}; it was not stored again."},
    {kAlgorithmBound, "Bound to the connected chip: Load programs it with this algorithm from now on."},
    {kChipMovedFrom, "The chip was bound to {0} before."},
    {kUploadedNotBound, "Stored as #{0} {1}, but not bound to the chip: {2}"},
    {kOtherAlgorithmActive,
     "Note: the chip uses #{0} now (an algorithm forced for every chip on the admin page?)."},
    {kReconnectForLayout, "A debug session that is running gets the new flash layout when it starts again."},

    {kFlmNotElf, "not an ELF file"},
    {kFlmNotArm, "not a 32-bit Arm ELF file"},
    {kFlmDamaged, "the file is incomplete or damaged"},
    {kFlmNotAlgorithm, "not a CMSIS flash algorithm (no {0})"},
    {kFlmMissingFunction, "the function {0} is missing"},
    {kFlmTooLarge, "the algorithm's code is too large"},
    {kFlmBadFlashDevice, "its FlashDevice gives no size or no sectors"},

    {kConnectionLost, "The connection to the debugger was lost:\n{0}"},
    {kConnectionLostNoDetail, "The connection to the debugger was lost."},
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
    {kRemoveBreakpointFailed, "Cannot remove the breakpoint or watchpoint at {0}: {1}."},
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
    {kAddressNotSet,
     "The address of the ESP32 debugger is not set.\n"
     "Options for Target > Debug > Settings: enter gdb-xxxxxx.local or its IP address."},
    {kCannotConnectDebugger, "Cannot connect to the ESP32 debugger {0}\n{1}"},
    {kConnectedTo, "ESP32 GDB Server {0}: {1}, {2} breakpoints, {3} watchpoints"},
    {kUnknownCore, "unknown core"},
    {kCoreWithFpu, "{0} with FPU"},
    {kMemoryNotReadable, " (memory not readable while running)"},
    {kNoFlashDriverWarning,
     "Warning: the debugger has no flash driver for this chip; upload its FLM with Settings > Upload algorithm"},
    {kFlashDiffersWarning,
     "Warning: the flash at {0} does not hold the program being debugged; download it first "
     "(Load / F8, or tick Update Target before Debugging under Options for Target > Utilities)"},
    {kRttStarted, "RTT {0}: channel 0 goes to the Debug (printf) Viewer (View > Serial Windows)"},
    {kRttCannotConnect, "RTT: {0}; the Debug (printf) Viewer gets no RTT output"},
    {kRttClosed,
     "RTT: the debugger closed the connection (another RTT client connected?); "
     "the Debug (printf) Viewer gets no more RTT output"},

    {kErrNoAnswer, "no answer from the GDB server at {0}"},
    {kErrNoTarget, "the debugger cannot reach the target (check the wiring and the target's power)"},
    {kErrNoReply, "no reply to {0}"},
    {kErrConnectionLost, "connection to the debugger lost"},
    {kErrBadRegisterReply, "bad register reply"},
    {kErrStepFailed, "step failed"},
    {kErrCannotRun, "the debugger could not start the target ({0}); it stays halted"},
    {kErrResetFailed, "reset failed"},
    {kErrNoFreeBreakpoint, "no free breakpoint unit"},
    {kErrServerRefused, "the debugger refused it ({0})"},
    {kErrTargetRunning, "the target is running"},
    {kErrNoFlashDriver,
     "the debugger has no flash driver for this chip: upload its FLM with Settings > Upload algorithm (Utilities "
     "or Debug page)"},
    {kErrNothingInFlash, "nothing in the image lies in the flash"},
    {kErrOutsideFlash,
     "No Algorithm found for {0} - {1}: the flash algorithm in the debugger does not cover it "
     "(Settings > Upload algorithm)"},
    {kErrEraseFailed, "erasing {0} failed"},
    {kErrProgramFailed, "programming {0} failed"},
    {kErrFinishFailed, "finishing the programming failed"},
    {kErrReadBackFailed, "reading {0} back failed"},
    {kErrCannotResolve, "cannot resolve {0}"},
    {kErrCannotConnect, "cannot connect to {0}"},
    {kErrNoHttpAnswer, "no answer from the web server at {0}"},
    {kErrHttpStatus, "the debugger answered HTTP {0}"},
    {kErrBadHttpAnswer, "the debugger's answer cannot be read"},
};

const Entry kChinese[] = {
    {kDebuggerGroup, "调试器"},
    {kAddressLabel, "地址:"},
    {kScan, "扫描"},
    {kTest, "测试"},
    {kPortLabel, "端口:"},
    {kScanHint, "扫描可列出本网络中的调试器"},
    {kResetOnStart, "调试会话开始时复位并停住目标"},
    {kRttPrintf, "RTT 输出到 Debug (printf) Viewer 窗口"},
    {kFlashGroup, "Flash 下载 (Load)"},
    {kEraseAll, "擦除整片 Flash（否则只擦除镜像用到的扇区）"},
    {kProgram, "编程"},
    {kVerify, "校验"},
    {kResetRun, "复位并运行"},
    {kFlashNote,
     "调试器用存在它里面的 Flash 算法（FLM）烧写 Flash：用“上传算法”把器件的算法存进去一次即可"
     "（也可以在调试器的管理页面上传）。内容已相同的扇区会跳过。"
     "Flash Download 页面的 Programming Algorithm 列表不会被使用。"},
    {kLanguageLabel, "语言:"},
    {kOk, "确定"},
    {kCancel, "取消"},
    {kUploadAlgorithm, "上传算法..."},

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

    {kChooseAlgorithm, "选择要存进调试器的 Flash 算法"},
    {kStoreProjectAlgorithm, "把工程的 Flash 算法存进调试器 {0}？"},
    {kProjectAlgorithmUnusable, "工程的 Flash 算法不能用，请选择其他文件："},
    {kStore, "存入"},
    {kOtherFile, "其他文件..."},
    {kNoProjectFile, "找不到工程文件（Keil 给的是：{0}），请选择算法文件。"},
    {kNoProjectDevice, "工程文件 {0} 里没有器件信息，请选择算法文件。"},
    {kNoProjectAlgorithm, "工程里没有指定 Flash 算法，请选择算法文件。"},
    {kProjectAlgorithmMissing, "找不到工程的 Flash 算法 {0}，请选择算法文件。"},
    {kAlgorithmFiles, "Flash 算法 (*.FLM)"},
    {kAllFiles, "所有文件"},
    {kCannotReadFile, "无法读取 {0}。"},
    {kNotAnAlgorithm, "{0} 不是可用的 Flash 算法：{1}。"},
    {kAlgorithmSummary, "{0}\n{1}：Flash {2} 起 {3}，扇区 {4}，页 {5} B"},
    {kAlgorithmRam, "RAM {0} 起 {1}（{2}）"},
    {kRamFromProject, "工程的 RAM for Algorithm"},
    {kRamFromDevice, "器件的 IRAM"},
    {kRamDefault, "猜的，工程里没有 RAM 信息：请在管理页面核对"},
    {kRamTooSmall, "给算法的 RAM 不够：至少需要 {0} 字节。请在管理页面上传并设置 RAM。"},
    {kStoringAlgorithm, "正在把算法存进调试器 {0} ..."},
    {kPasswordPrompt, "调试器设置了管理密码，请输入密码以存入算法："},
    {kPasswordWrong, "密码不对，请重新输入调试器的管理密码："},
    {kUploadCancelled, "已取消，没有存入任何算法。"},
    {kUploadFailed, "没有存入：{0}"},
    {kNoFlmPartition, "调试器没有 flm 分区：需要用串口烧录一次完整固件（含新的分区表）"},
    {kFlmRecordTooLarge, "算法太大（{0} 字节，调试器最多 {1} 字节）"},
    {kUploadNoChip, "调试器没有连接到芯片，算法要绑定到芯片上：请接好目标后再试"},
    {kReplaceBuiltinDriver,
     "调试器正在用内置驱动 {0} 烧写这颗芯片。算法绑定到芯片后会代替它。\n\n仍然存入并绑定吗？"},
    {kFlmSlotsFull, "调试器的 {0} 个算法位置都已占用：请先在管理页面删掉不用的"},
    {kAlgorithmUploaded, "已存进调试器：#{0} {1}。"},
    {kAlgorithmAlreadyStored, "调试器里已有这个算法：#{0} {1}，没有重复存入。"},
    {kAlgorithmBound, "已绑定当前连接的芯片：以后 Load 都用这个算法烧写。"},
    {kChipMovedFrom, "这颗芯片原来绑定在 {0}。"},
    {kUploadedNotBound, "已存为 #{0} {1}，但没有绑定到芯片：{2}"},
    {kOtherAlgorithmActive, "注意：芯片现在用的是 #{0}（可能在管理页面强制所有芯片使用某个算法）。"},
    {kReconnectForLayout, "正在运行的调试会话要重新开始后才会用新的 Flash 布局。"},

    {kFlmNotElf, "不是 ELF 文件"},
    {kFlmNotArm, "不是 32 位 Arm 的 ELF 文件"},
    {kFlmDamaged, "文件不完整或已损坏"},
    {kFlmNotAlgorithm, "不是 CMSIS Flash 算法（没有 {0}）"},
    {kFlmMissingFunction, "缺少函数 {0}"},
    {kFlmTooLarge, "算法代码过大"},
    {kFlmBadFlashDevice, "FlashDevice 中没有大小或扇区表"},

    {kConnectionLost, "与调试器的连接已断开：\n{0}"},
    {kConnectionLostNoDetail, "与调试器的连接已断开。"},
    {kConditionalBreakpoints, "不支持条件断点（每条指令执行后检查）。\n请删除这些断点后重新开始。"},
    {kConditionalBreakpointsLine, "不支持条件断点（每条指令执行后检查）"},
    {kNoFreeBreakpoint, "无法在 {0} 设置断点：{1} 个硬件断点已全部占用。\n请减少断点数量后重新开始。"},
    {kRemoveBreakpointFailed, "无法删除 {0} 处的断点或观察点：{1}。"},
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
    {kAddressNotSet,
     "尚未设置 ESP32 调试器的地址。\n"
     "请在 Options for Target > Debug > Settings 中填写 gdb-xxxxxx.local 或它的 IP 地址。"},
    {kCannotConnectDebugger, "无法连接到 ESP32 调试器 {0}\n{1}"},
    {kConnectedTo, "ESP32 GDB Server {0}：{1}，{2} 个断点，{3} 个观察点"},
    {kUnknownCore, "未知内核"},
    {kCoreWithFpu, "{0}（带 FPU）"},
    {kMemoryNotReadable, "（运行时无法读取内存）"},
    {kNoFlashDriverWarning, "警告：调试器没有此芯片的 Flash 驱动，请用 Settings 里的“上传算法”上传它的 FLM"},
    {kFlashDiffersWarning,
     "警告：{0} 处的 Flash 与正在调试的程序不一致，请先下载程序（Load / F8，或在 Options for Target > Utilities "
     "勾选 Update Target before Debugging）"},
    {kRttStarted, "RTT {0}：通道 0 输出到 Debug (printf) Viewer 窗口（View > Serial Windows）"},
    {kRttCannotConnect, "RTT：{0}，Debug (printf) Viewer 不会有 RTT 输出"},
    {kRttClosed, "RTT：调试器关闭了连接（有别的 RTT 客户端连上了？），Debug (printf) Viewer 不再有 RTT 输出"},

    {kErrNoAnswer, "{0} 上的 GDB server 没有应答"},
    {kErrNoTarget, "调试器连接不到目标（请检查接线和目标供电）"},
    {kErrNoReply, "{0} 没有应答"},
    {kErrConnectionLost, "与调试器的连接已断开"},
    {kErrBadRegisterReply, "寄存器应答有误"},
    {kErrStepFailed, "单步执行失败"},
    {kErrCannotRun, "调试器无法让目标运行（{0}），目标仍停着"},
    {kErrResetFailed, "复位失败"},
    {kErrNoFreeBreakpoint, "没有空闲的断点单元"},
    {kErrServerRefused, "调试器拒绝了（{0}）"},
    {kErrTargetRunning, "目标正在运行"},
    {kErrNoFlashDriver, "调试器没有此芯片的 Flash 驱动：请用 Settings（Utilities 或 Debug 页）里的“上传算法”上传它的 FLM"},
    {kErrNothingInFlash, "镜像中没有位于 Flash 中的内容"},
    {kErrOutsideFlash, "{0} - {1} 没有 Flash 算法：调试器里的算法不覆盖这段地址（Settings > 上传算法）"},
    {kErrEraseFailed, "擦除 {0} 失败"},
    {kErrProgramFailed, "编程 {0} 失败"},
    {kErrFinishFailed, "结束编程失败"},
    {kErrReadBackFailed, "回读 {0} 失败"},
    {kErrCannotResolve, "无法解析 {0}"},
    {kErrCannotConnect, "无法连接到 {0}"},
    {kErrNoHttpAnswer, "{0} 上的 Web 服务器没有应答"},
    {kErrHttpStatus, "调试器返回 HTTP {0}"},
    {kErrBadHttpAnswer, "无法解析调试器的应答"},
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
