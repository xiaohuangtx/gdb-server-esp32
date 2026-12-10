// Tests of the driver's protocol layer (DebugSession, GdbClient, DriverConfig, RttPrintf),
// natively, against tests/fake_gdb_server.py. Run by tests/run_tests.py.

#include "debug_session.h"
#include "driver_config.h"
#include "i18n.h"
#include "mdns.h"
#include "rtt_printf.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

int failures = 0;
int checks = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                    \
    } while (0)

#define CHECK_EQ(a, b)                                                                                  \
    do {                                                                                                \
        checks++;                                                                                       \
        auto va = (a);                                                                                  \
        auto vb = (b);                                                                                  \
        if (!(va == vb)) {                                                                              \
            failures++;                                                                                 \
            fprintf(stderr, "%s:%d: CHECK_EQ failed: %s == %s (0x%llx vs 0x%llx)\n", __FILE__, __LINE__, #a, #b, \
                    static_cast<unsigned long long>(va), static_cast<unsigned long long>(vb));          \
        }                                                                                               \
    } while (0)

constexpr uint32_t kFlash = 0x08000000;
constexpr uint32_t kRam = 0x20000000;
constexpr uint32_t kCounter = kRam + 0x100;
// fake_gdb_server.py's test-only addresses
constexpr uint32_t kControl = 0xDEAD2000;  // Write 2: refuse the next z, 3: fail the next vFlashWrite
constexpr uint32_t kLoadOpen = 0xDEAD3004;  // 1 while a flash load is unfinished

void TestConfig() {
    DriverConfig c = DriverConfig::Parse("-Hgdb-1a2b3c.local -P4444 -R0 -FE1 -FP0 -FV1 -FR0");
    CHECK(c.host == "gdb-1a2b3c.local");
    CHECK_EQ(c.port, 4444);
    CHECK(!c.reset_after_connect);
    CHECK(c.erase_all && !c.program && c.verify && !c.reset_run);
    DriverConfig round = DriverConfig::Parse(c.Format().c_str());
    CHECK(round.Format() == c.Format());

    DriverConfig d = DriverConfig::Parse("junk -U12345 -O78 -H192.168.1.9");  // Other drivers' leftovers
    CHECK(d.host == "192.168.1.9");
    CHECK_EQ(d.port, 3333);
    CHECK(d.reset_after_connect && !d.erase_all && d.program && d.verify && d.reset_run);
    CHECK(DriverConfig::Parse(nullptr).host.empty());
    CHECK_EQ(DriverConfig::Parse("-P99999").port, 3333);

    // RTT to the printf viewer: off by default, on the debugger's RTT port
    CHECK(!d.rtt_printf);
    CHECK_EQ(d.rtt_port, 19021);
    DriverConfig r = DriverConfig::Parse("-Hx -P4444 -R1 -T1 -TP19555");
    CHECK(r.rtt_printf);
    CHECK_EQ(r.rtt_port, 19555);
    CHECK_EQ(r.port, 4444);
    CHECK(r.reset_after_connect);
    CHECK(r.Format().find(" -T1 -TP19555") != std::string::npos);
    CHECK(DriverConfig::Parse(r.Format().c_str()).Format() == r.Format());
    CHECK_EQ(DriverConfig::Parse("-T1 -TP0").rtt_port, 19021);
    CHECK(!DriverConfig::Parse("-T0 -TP19555").rtt_printf);
}

// What the printf viewer cannot show is dropped, also when split across pieces
void TestRttFilter() {
    auto filter = [](RttFilter& f, const std::string& text) { return f.Filter(text.data(), text.size()); };
    RttFilter f;
    CHECK(filter(f, "a\x1b[1;31mred\x1b[0m b") == "ared b");
    CHECK(filter(f, "\xff" "1one\xff" "0zero\r\n") == "onezero\r\n");
    std::string all = "x\x1b[2Jy\xff" "Fz";
    for (size_t split = 0; split <= all.size(); split++) {
        RttFilter g;
        std::string out = filter(g, all.substr(0, split));  // In order: the filter keeps state
        out += filter(g, all.substr(split));
        CHECK(out == "xyz");
    }
    RttFilter esc;
    CHECK(filter(esc, "\x1b" "7k") == "k");  // ESC 7: two bytes
    RttFilter broken;
    CHECK(filter(broken, "\x1b[1\nok") == "\nok");  // Broken off: the rest is text
    RttFilter other;
    CHECK(filter(other, "\xd6\xd0\xce\xc4") == "\xd6\xd0\xce\xc4");  // Other code pages pass as they are
}

// The fake RTT port sends the payload, then closes (as for another client)
void TestRtt(int port) {
    RttPrintf rtt;
    std::mutex mutex;
    std::string received;
    std::atomic<bool> closed{false};
    std::string error;
    CHECK(rtt.Start(
        "127.0.0.1", port,
        [&](const std::string& text) {
            std::lock_guard<std::mutex> lock(mutex);
            received += text;
        },
        [&]() { closed = true; }, &error));
    for (int i = 0; i < 300 && !closed; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(closed);
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(received == "boot OK\r\nterm 1\r\nback\r\n");
    }
    int waits = 0;
    rtt.Stop([&]() { waits++; });
    CHECK(!rtt.IsRunning());
    rtt.Stop();  // Twice is fine

    // Nothing listening: Start says why
    RttPrintf none;
    error.clear();
    CHECK(!none.Start("127.0.0.1", 1, nullptr, nullptr, &error));
    CHECK(!error.empty());
    CHECK(!none.IsRunning());
}

// Every language has every text, English is the default
void TestTexts() {
    CHECK(i18n::LanguageCount() >= 2);
    CHECK(strcmp(i18n::LanguageCode(0), "en") == 0);
    CHECK_EQ(i18n::FindLanguage("zh"), 1u);
    CHECK_EQ(i18n::FindLanguage("xx"), 0u);
    for (size_t language = 0; language < i18n::LanguageCount(); language++) {
        for (int text = 0; text < i18n::kTextCount; text++) {
            if (!i18n::Translated(language, static_cast<i18n::Text>(text))) {
                fprintf(stderr, "language %s: text %d missing\n", i18n::LanguageCode(language), text);
                CHECK(false);
            }
        }
    }
    CHECK(i18n::Format(0, i18n::kCannotConnect, {"h:1", "{1} refused"}) == "Cannot connect to h:1: {1} refused");
    CHECK(i18n::Format(1, i18n::kFoundMany, {"3"}) == "找到 3 个调试器（在地址列表中选择）：");
    CHECK(i18n::Format(0, i18n::kMonitorInfoFailed, {""}) == "Connected, but \"monitor info\" failed.");
}

void TestParsers() {
    const uint8_t text[] = "123456789";
    CHECK_EQ(DebugSession::Crc32(0xFFFFFFFF, text, 9), 0x0376E6E7u);  // CRC-32/MPEG-2

    auto regions = DebugSession::ParseMemoryMap(
        "<memory-map><memory type=\"ram\" start=\"0x20000000\" length=\"0x5000\"/>"
        "<memory type=\"flash\" start=\"0x8000000\" length=\"0x20000\">"
        "<property name=\"blocksize\">0x800</property></memory></memory-map>");
    CHECK_EQ(regions.size(), 1u);
    if (regions.size() == 1) {
        CHECK_EQ(regions[0].start, 0x08000000u);
        CHECK_EQ(regions[0].size, 0x20000u);
        CHECK_EQ(regions[0].sector_size, 0x800u);
    }

    DebugSession::StopInfo stop;
    CHECK(DebugSession::ParseStopReply("T05watch:20000100;", &stop));
    CHECK(stop.kind == DebugSession::StopKind::kWatch);
    CHECK_EQ(stop.watch_address, 0x20000100u);
    CHECK_EQ(stop.watch_type, 2);
    CHECK(DebugSession::ParseStopReply("T02", &stop) && stop.kind == DebugSession::StopKind::kInterrupted);
    CHECK(DebugSession::ParseStopReply("T0b", &stop) && stop.kind == DebugSession::StopKind::kFault);
    CHECK(DebugSession::ParseStopReply("T05hwbreak:;", &stop) && stop.kind == DebugSession::StopKind::kBreak);
    CHECK(!DebugSession::ParseStopReply("OK", &stop));

    DebugSession::CoreInfo core;
    DebugSession::ParseInfo("Target:      STM32\nCore:        Cortex-M0+\nBreakpoints: 4\nWatchpoints: 2\n", &core);
    CHECK(core.name == "Cortex-M0+");
    CHECK(!core.mainline && !core.dsp && !core.fpu);
    CHECK_EQ(core.breakpoints, 4);
    CHECK_EQ(core.watchpoints, 2);
    core = DebugSession::CoreInfo();
    DebugSession::ParseInfo("Core:        Cortex-M33 with FPU\n", &core);
    CHECK(core.name == "Cortex-M33" && core.mainline && core.dsp && core.fpu);
}

uint32_t ReadWord(DebugSession& s, uint32_t address) {
    uint32_t value = 0xDEADBEEF;
    s.ReadMemory(address, reinterpret_cast<uint8_t*>(&value), 4);
    return value;
}

uint32_t Pc(DebugSession& s) {
    DebugSession::Registers regs;
    return s.ReadRegisters(&regs) ? regs.r[DebugSession::kPc] : 0;
}

DebugSession::Wait WaitStop(DebugSession& s, DebugSession::StopInfo* stop, int ms = 3000) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        auto w = s.WaitForStop(50, stop);
        if (w != DebugSession::Wait::kTimeout) {
            return w;
        }
    }
    return DebugSession::Wait::kTimeout;
}

void TestSession(int port) {
    DebugSession s;
    std::string output;
    s.SetOutputHandler([&output](const std::string& text) { output += text; });
    DebugSession::Options options;
    options.host = "127.0.0.1";
    options.port = port;
    std::string error;
    CHECK(s.Open(options, &error));
    if (!s.IsOpen()) {
        fprintf(stderr, "open failed: %s\n", error.c_str());
        failures++;
        return;
    }
    const auto& core = s.GetCoreInfo();
    CHECK(core.name == "Cortex-M4");
    CHECK(core.fpu && core.mainline && core.dsp);
    CHECK_EQ(core.breakpoints, 6);
    CHECK_EQ(core.watchpoints, 4);
    CHECK(s.HasWatch());
    CHECK_EQ(s.GetFlashRegions().size(), 1u);
    CHECK(s.InFlash(kFlash) && s.InFlash(kFlash + 0xFFFF) && !s.InFlash(kFlash + 0x10000) && !s.InFlash(kRam));

    // Reset and registers
    CHECK(s.Reset(true));
    DebugSession::Registers regs;
    CHECK(s.ReadRegisters(&regs));
    CHECK_EQ(regs.r[DebugSession::kPc], kFlash);
    CHECK_EQ(regs.r[DebugSession::kXpsr], 0x01000000u);
    CHECK(s.WriteRegister(0, 0x12345678));
    CHECK(s.WriteRegister(DebugSession::kD0 + 3, 0x400921FB54442D18ull));  // pi
    CHECK(s.WriteRegister(DebugSession::kFpscr, 0x03000000));
    s.InvalidateCaches();
    CHECK(s.ReadRegisters(&regs));
    CHECK_EQ(regs.r[0], 0x12345678u);
    CHECK_EQ(regs.d[3], 0x400921FB54442D18ull);
    CHECK_EQ(regs.fpscr, 0x03000000u);

    // SP is MSP or PSP: writing one of them, or CONTROL, changes the others
    // (registers cached: read again)
    CHECK(s.ReadRegisters(&regs));
    CHECK(s.WriteRegister(DebugSession::kSp, 0x2000F000));
    CHECK(s.ReadRegisters(&regs));
    CHECK_EQ(regs.r[DebugSession::kMsp], 0x2000F000u);
    CHECK(s.WriteRegister(DebugSession::kPsp, 0x2000E000));
    CHECK(s.WriteRegister(DebugSession::kControl, 2));  // SPSEL: PSP
    CHECK(s.ReadRegisters(&regs));
    CHECK_EQ(regs.r[DebugSession::kSp], 0x2000E000u);
    CHECK(s.WriteRegister(DebugSession::kMsp, 0x2000D000));
    CHECK(s.WriteRegister(DebugSession::kControl, 0));
    CHECK(s.ReadRegisters(&regs));
    CHECK_EQ(regs.r[DebugSession::kSp], 0x2000D000u);
    CHECK(s.WriteRegister(DebugSession::kSp, 0x20010000));

    // Memory: larger than one packet, unaligned, across cache pages
    std::vector<uint8_t> data(5000);
    for (size_t i = 0; i < data.size(); i++) {
        data[i] = static_cast<uint8_t>(i * 7 + 3);
    }
    CHECK(s.WriteMemory(kRam + 0x1003, data.data(), static_cast<uint32_t>(data.size())));
    std::vector<uint8_t> back(data.size());
    CHECK(s.ReadMemory(kRam + 0x1003, back.data(), static_cast<uint32_t>(back.size())));
    CHECK(back == data);
    uint32_t word = 0xA5A5A5A5;
    CHECK(s.WriteMemory(kRam + 0x1100, reinterpret_cast<uint8_t*>(&word), 4));  // Cached page updated
    CHECK_EQ(ReadWord(s, kRam + 0x1100), 0xA5A5A5A5u);
    uint32_t failed = 0;
    uint8_t buffer[8];
    CHECK(!s.ReadMemory(0x30000000, buffer, 8, &failed));  // Unmapped
    CHECK_EQ(failed, 0x30000000u);

    // Step
    DebugSession::StopInfo stop;
    CHECK(s.Step(&stop));
    CHECK_EQ(Pc(s), kFlash + 2);

    // Breakpoint, resume, stop there
    std::set<DebugSession::Breakpoint> bps = {{0, kFlash + 0x40, 2}};
    CHECK(s.SetBreakpoints(bps));
    CHECK(s.Resume());
    CHECK(s.IsRunning());
    CHECK(!s.ReadRegisters(&regs));  // Not while running
    CHECK(WaitStop(s, &stop) == DebugSession::Wait::kStopped);
    CHECK(stop.kind == DebugSession::StopKind::kBreak);
    CHECK_EQ(Pc(s), kFlash + 0x40);

    // Breakpoint limit
    std::set<DebugSession::Breakpoint> many;
    for (uint32_t i = 0; i < 7; i++) {
        many.insert({0, kFlash + 0x80 + i * 2, 2});
    }
    DebugSession::Breakpoint refused{};
    bool removing = true;
    CHECK(!s.SetBreakpoints(many, &refused, &removing));
    CHECK_EQ(refused.type, 0);
    CHECK(!removing);
    CHECK(s.SetBreakpoints({}));  // All removed again

    // The server refuses to remove one: it counts as still installed, and is
    // removed the next time
    CHECK(s.SetBreakpoints({{0, kFlash + 0x40, 2}}));
    uint32_t code = 2;
    CHECK(s.WriteMemory(kControl, reinterpret_cast<uint8_t*>(&code), 4));
    refused = {};
    CHECK(!s.SetBreakpoints({}, &refused, &removing));
    CHECK(removing);
    CHECK_EQ(refused.address, kFlash + 0x40);
    CHECK(s.LastError().find("E01") != std::string::npos);
    CHECK(!s.IsBroken());
    CHECK(s.SetBreakpoints({}, &refused, &removing));
    CHECK(s.Step(&stop));  // Runs, nothing left at 0x40
    CHECK(s.Resume());
    CHECK(WaitStop(s, &stop, 300) == DebugSession::Wait::kTimeout);
    CHECK(s.Interrupt());
    CHECK(WaitStop(s, &stop) == DebugSession::Wait::kStopped);
    CHECK(stop.kind == DebugSession::StopKind::kInterrupted);

    // Write watchpoint on the counter
    uint32_t before = ReadWord(s, kCounter);
    CHECK(s.SetBreakpoints({{2, kCounter, 4}}));
    CHECK(s.Resume());
    CHECK(WaitStop(s, &stop) == DebugSession::Wait::kStopped);
    CHECK(stop.kind == DebugSession::StopKind::kWatch);
    CHECK_EQ(stop.watch_address, kCounter);
    CHECK_EQ(ReadWord(s, kCounter), before + 1);
    CHECK(s.SetBreakpoints({}));

    // Running: memory through the watch connection, then Ctrl-C
    CHECK(s.Resume());
    uint32_t first = ReadWord(s, kCounter);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    uint32_t second = ReadWord(s, kCounter);
    CHECK(first != 0xDEADBEEF && second != 0xDEADBEEF);
    CHECK(second > first);  // Live values
    CHECK(s.WriteMemory(kRam + 0x2000, reinterpret_cast<uint8_t*>(&word), 4));
    CHECK(s.WaitForStop(10, &stop) == DebugSession::Wait::kTimeout);
    CHECK(s.Interrupt());
    CHECK(WaitStop(s, &stop) == DebugSession::Wait::kStopped);
    CHECK(stop.kind == DebugSession::StopKind::kInterrupted);
    CHECK_EQ(ReadWord(s, kRam + 0x2000), 0xA5A5A5A5u);

    // The server cannot start the target (vCont;c answered E01): the Go
    // ends, the target stays halted, the session goes on
    std::string ignored;
    CHECK(s.Monitor("fail-continue", &ignored));
    CHECK(s.Resume());
    CHECK(WaitStop(s, &stop, 1000) == DebugSession::Wait::kError);
    CHECK(!s.IsRunning());
    CHECK(!s.IsBroken());
    CHECK(s.LastError().find("E01") != std::string::npos);
    CHECK(s.ReadRegisters(&regs));

    // Caches dropped from another thread (µVision's GUI thread) while this
    // one reads through them
    {
        std::vector<uint8_t> expected(4096);
        CHECK(s.ReadMemory(kRam + 0x1003, expected.data(), static_cast<uint32_t>(expected.size())));
        std::atomic<bool> stop_invalidating{false};
        std::thread other([&] {
            while (!stop_invalidating) {
                s.InvalidateCaches();
            }
        });
        std::vector<uint8_t> pages(4096);
        bool all = true;
        for (int i = 0; i < 50; i++) {
            all = s.ReadMemory(kRam + 0x1003, pages.data(), static_cast<uint32_t>(pages.size())) && all;
        }
        stop_invalidating = true;
        other.join();
        CHECK(all);
        CHECK(pages == expected);
    }

    // Monitor output stays out of the handler
    std::string info;
    output.clear();
    CHECK(s.Monitor("info", &info));
    CHECK(info.find("Cortex-M4") != std::string::npos);
    CHECK(output.empty());

    // Flash: an image partly outside the flash fails before anything is erased
    std::string flash_error;
    DebugSession::Image outside;
    outside[kFlash + 0x200] = std::vector<uint8_t>(16, 0x22);
    outside[kFlash + 0xFF00] = std::vector<uint8_t>(0x200, 0x11);  // The last 0x100 bytes lie outside
    CHECK(!s.ProgramFlash(outside, false, nullptr, &flash_error));
    CHECK(flash_error.find("0x8010000 - 0x80100ff") != std::string::npos);
    outside.clear();
    outside[kRam] = std::vector<uint8_t>(4, 0x22);
    CHECK(!s.ProgramFlash(outside, false, nullptr, &flash_error));
    CHECK(flash_error.find("0x20000000 - 0x20000003") != std::string::npos);
    CHECK_EQ(ReadWord(s, kFlash + 0x200), 0xFFFFFFFFu);

    // Program two blocks (one crossing a sector, one at the end of the flash)
    DebugSession::Image image;
    std::vector<uint8_t> block(3000);
    for (size_t i = 0; i < block.size(); i++) {
        block[i] = static_cast<uint8_t>(i ^ 0x5A);
    }
    block[10] = '#';  // Needs escaping
    block[11] = '}';
    block[12] = '$';
    block[13] = '*';
    image[kFlash + 0x200] = block;
    image[kFlash + 0xFF00] = std::vector<uint8_t>(0x100, 0x11);
    uint64_t last_done = 0;
    uint64_t last_total = 0;
    CHECK(s.ProgramFlash(image, false, [&](uint64_t done, uint64_t total) {
        last_done = done;
        last_total = total;
    }, &flash_error));
    CHECK_EQ(last_total, 3000u + 0x100u);
    CHECK_EQ(last_done, last_total);
    std::vector<uint8_t> flash_back(block.size());
    CHECK(s.ReadMemory(kFlash + 0x200, flash_back.data(), static_cast<uint32_t>(flash_back.size())));
    CHECK(flash_back == block);

    DebugSession::Image in_flash;
    in_flash[kFlash + 0x200] = block;
    bool match = false;
    uint32_t mismatch = 0;
    CHECK(s.VerifyImage(in_flash, nullptr, &match, &mismatch, &flash_error));
    CHECK(match);
    in_flash[kFlash + 0x200][2500] ^= 1;
    CHECK(s.VerifyImage(in_flash, nullptr, &match, &mismatch, &flash_error));
    CHECK(!match);
    CHECK_EQ(mismatch, kFlash + 0x200);  // Start of the differing CRC block

    CHECK(s.EraseAllFlash(&flash_error));
    CHECK_EQ(ReadWord(s, kFlash + 0x200), 0xFFFFFFFFu);
    CHECK_EQ(ReadWord(s, kLoadOpen), 0u);

    // Programming fails: the load is ended on the server all the same
    code = 3;
    CHECK(s.WriteMemory(kControl, reinterpret_cast<uint8_t*>(&code), 4));
    CHECK(!s.ProgramFlash(image, false, nullptr, &flash_error));
    CHECK(flash_error.find("0x8000200") != std::string::npos);
    CHECK_EQ(ReadWord(s, kLoadOpen), 0u);
    CHECK(!s.IsBroken());

    // Reset and run, halt again
    CHECK(s.Reset(true));
    CHECK_EQ(Pc(s), kFlash);

    s.SetBreakpoints({{0, kFlash + 0x20, 2}});
    s.Close();
    CHECK(!s.IsOpen());
}

// Replies held up longer than the reply timeout: the late reply must not be
// taken for the next command's
void TestTimeouts(int port) {
    constexpr uint32_t kSlow = 0xDEAD1000;  // fake_gdb_server.SLOW: answered after 0.6 s
    DebugSession s;
    DebugSession::Options options;
    options.host = "127.0.0.1";
    options.port = port;
    options.reply_timeout_ms = 300;
    std::string error;
    CHECK(s.Open(options, &error));
    CHECK(s.HasWatch());
    CHECK(s.Reset(true));

    // Watch connection: closed and opened again, reads go on with the right data
    DebugSession::StopInfo stop;
    uint32_t word = 0x5A5A1234;
    CHECK(s.WriteMemory(kRam + 0x3000, reinterpret_cast<uint8_t*>(&word), 4));
    CHECK(s.Resume());
    uint8_t buffer[4];
    CHECK(!s.ReadMemory(kSlow, buffer, 4));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));  // The late reply arrives
    CHECK_EQ(ReadWord(s, kRam + 0x3000), 0x5A5A1234u);
    CHECK_EQ(ReadWord(s, kRam + 0x3000), 0x5A5A1234u);
    CHECK(!s.IsBroken());
    CHECK(s.Interrupt());
    CHECK(WaitStop(s, &stop) == DebugSession::Wait::kStopped);

    // Control connection: the session ends with "no reply"
    CHECK(!s.ReadMemory(kSlow, buffer, 4));
    CHECK(s.IsBroken());
    CHECK(s.LastError().find("no reply") != std::string::npos);
    DebugSession::Registers regs;
    CHECK(!s.ReadRegisters(&regs));
    s.Close();
}

// A flash whose size is not a whole number of sectors (0xFE00, 1 KB
// sectors): the last sector is erased only up to the end of the flash
void TestOddFlash(int port) {
    DebugSession s;
    DebugSession::Options options;
    options.host = "127.0.0.1";
    options.port = port;
    std::string error;
    CHECK(s.Open(options, &error));
    CHECK(s.Reset(true));
    CHECK(s.InFlash(kFlash + 0xFDFF) && !s.InFlash(kFlash + 0xFE00));
    DebugSession::Image image;
    image[kFlash + 0xFD00] = std::vector<uint8_t>(0x100, 0x3C);
    CHECK(s.ProgramFlash(image, false, nullptr, &error));
    CHECK_EQ(ReadWord(s, kFlash + 0xFDFC), 0x3C3C3C3Cu);
    s.Close();
}

void TestNoTarget(int port) {
    DebugSession s;
    DebugSession::Options options;
    options.host = "127.0.0.1";
    options.port = port;
    std::string error;
    CHECK(!s.Open(options, &error));
    CHECK(error.find("cannot reach the target") != std::string::npos);

    // The driver's language: the errors follow it
    i18n::SetCurrent(i18n::FindLanguage("zh"));
    DebugSession again;
    CHECK(!again.Open(options, &error));
    CHECK(error == "调试器连接不到目标（请检查接线和目标供电）");
    i18n::SetCurrent(0);
}

void TestNoServer() {
    DebugSession s;
    DebugSession::Options options;
    options.host = "127.0.0.1";
    options.port = 1;  // Nothing listens
    options.connect_timeout_ms = 1000;
    std::string error;
    CHECK(!s.Open(options, &error));
    CHECK(!error.empty());
}

void TestMdns(int mdns_port, int gdb_port) {
    // Every mDNS query goes to the fake responder
    std::string target = "127.0.0.1:" + std::to_string(mdns_port);
#ifdef _WIN32
    _putenv_s("GDBESP32_MDNS", target.c_str());
#else
    setenv("GDBESP32_MDNS", target.c_str(), 1);
#endif
    auto start = std::chrono::steady_clock::now();
    auto devices = mdns::Browse(mdns::kGdbService, 1500);
    auto took = std::chrono::steady_clock::now() - start;
    CHECK(took < std::chrono::milliseconds(2000));
    CHECK_EQ(devices.size(), 3u);
    if (devices.size() == 3) {
        // Sorted by host
        CHECK(devices[0].host == "bench-probe.local");  // No A record: the responder's address
        CHECK(devices[0].instance == "bench");
        CHECK(devices[0].address == "127.0.0.1");
        CHECK_EQ(devices[0].port, 3333);
        CHECK(devices[1].host == "gdb-aaaa01.local");  // Everything in one answer
        CHECK(devices[1].instance == "GDB-AAAA01");
        CHECK(devices[1].address == "127.0.0.1");
        CHECK(devices[2].host == "gdb-bbbb02.local");  // SRV and A asked for separately
        CHECK(devices[2].address == "10.1.2.3");
        CHECK_EQ(devices[2].port, 4444);
    }
    std::string address;
    CHECK(mdns::Resolve("GDB-BBBB02.local", 1000, &address));
    CHECK(address == "10.1.2.3");
    CHECK(!mdns::Resolve("nobody.local", 300, &address));

    // A ".local" name the system cannot resolve: the connection asks mDNS
    GdbClient client;
    std::string error;
    start = std::chrono::steady_clock::now();
    CHECK(client.Connect("gdb-aaaa01.local", gdb_port, 3000, &error));
    printf("connect by .local name: %lld ms\n", static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::steady_clock::now() - start).count()));
    client.Close();
    CHECK(!client.Connect("nobody.local", gdb_port, 1000, &error));
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr,
                "usage: session_test <port> [<port without target> [<mDNS port> [<RTT port> [<port, odd flash>]]]]\n");
        return 2;
    }
    TestConfig();
    TestRttFilter();
    TestTexts();
    TestParsers();
    TestSession(atoi(argv[1]));
    TestTimeouts(atoi(argv[1]));
    if (argc > 2) {
        TestNoTarget(atoi(argv[2]));
    }
    TestNoServer();
    if (argc > 3) {
        TestMdns(atoi(argv[3]), atoi(argv[1]));
    }
    if (argc > 4) {
        TestRtt(atoi(argv[4]));
    }
    if (argc > 5) {
        TestOddFlash(atoi(argv[5]));
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
