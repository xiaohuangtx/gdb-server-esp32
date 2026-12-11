#ifndef DEBUG_SESSION_H
#define DEBUG_SESSION_H

#include "gdb_client.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

/**
 * A debug session with the GDB server on the ESP32 debugger.
 *
 * Two connections: the control connection halts the core and drives it (GDB's
 * own role). The watch connection ("gdbs-watch+") reads and writes memory
 * while the target runs, when the control connection only waits for the stop.
 *
 * Thread use, as µVision calls a debug driver: one thread runs the target
 * (Resume, then WaitForStop until it stops), others read memory meanwhile.
 * Everything else happens while the target is halted.
 */
class DebugSession {
public:
    struct Options {
        std::string host;
        int port = 3333;
        int connect_timeout_ms = 4000;
        // No reply in time: the connection is closed (the control one ends
        // the session, the watch one is opened again)
        int reply_timeout_ms = GdbClient::kReplyTimeoutMs;
    };

    // GDB register numbers (the server's target.xml)
    enum Register {
        kR0 = 0,
        kSp = 13,
        kLr = 14,
        kPc = 15,
        kXpsr = 16,
        kMsp = 17,
        kPsp = 18,
        kPrimask = 19,
        kBasepri = 20,
        kFaultmask = 21,
        kControl = 22,
        kD0 = 23,
        kFpscr = 39,
    };

    struct Registers {
        uint32_t r[23] = {};  // r0-r15, xpsr, msp, psp, primask, basepri, faultmask, control
        uint64_t d[16] = {};  // FPU only
        uint32_t fpscr = 0;
    };

    struct CoreInfo {
        std::string name;  // "Cortex-M4", empty when unknown
        bool fpu = false;
        bool mainline = true;  // ARMv7-M / ARMv8-M mainline (not M0/M0+/M1/M23)
        bool dsp = false;      // xPSR.GE
        int breakpoints = 0;
        int watchpoints = 0;
    };

    struct FlashRegion {
        uint32_t start;
        uint32_t size;
        uint32_t sector_size;
    };

    enum class StopKind { kBreak, kWatch, kInterrupted, kFault };
    struct StopInfo {
        StopKind kind = StopKind::kBreak;
        int signal = 0;
        uint32_t watch_address = 0;
        int watch_type = 0;  // 2 write, 3 read, 4 access (as Z2/Z3/Z4)
    };

    enum class Wait { kStopped, kTimeout, kError };

    // Z0 execution, Z2 write, Z3 read, Z4 access watchpoints
    struct Breakpoint {
        int type;
        uint32_t address;
        uint32_t length;
        bool operator<(const Breakpoint& other) const {
            if (type != other.type) return type < other.type;
            if (address != other.address) return address < other.address;
            return length < other.length;
        }
        bool operator==(const Breakpoint& other) const {
            return type == other.type && address == other.address && length == other.length;
        }
    };

    // Image to program: address -> bytes, contiguous blocks
    using Image = std::map<uint32_t, std::vector<uint8_t>>;
    // Progress of a long job: done and total bytes
    using Progress = std::function<void(uint64_t done, uint64_t total)>;

    DebugSession() = default;
    ~DebugSession();
    DebugSession(const DebugSession&) = delete;
    DebugSession& operator=(const DebugSession&) = delete;

    // Connects, takes control (the core halts) and reads what the target is
    bool Open(const Options& options, std::string* error);
    // Removes the breakpoints and lets the target run on
    void Close();
    bool IsOpen() const;
    // Whether memory can be read while the target runs
    bool HasWatch() const { return watch_ok_; }
    // A connection failed: the session is unusable
    bool IsBroken() const { return broken_; }
    // A copy: the GUI and the execution thread may both set it
    std::string LastError() const;

    // Console output from the server (monitor commands, fault reports)
    void SetOutputHandler(std::function<void(const std::string&)> handler);

    const CoreInfo& GetCoreInfo() const { return core_; }

    // Registers (target halted). Cached until the target runs or is reset.
    bool ReadRegisters(Registers* registers);
    bool WriteRegister(int number, uint64_t value);

    // Memory, halted or running (then through the watch connection).
    // *error_address: first address that failed.
    bool ReadMemory(uint32_t address, uint8_t* data, uint32_t length, uint32_t* error_address = nullptr);
    bool WriteMemory(uint32_t address, const uint8_t* data, uint32_t length, uint32_t* error_address = nullptr);
    void InvalidateCaches();

    // Run control
    bool Step(StopInfo* stop);
    bool Resume();
    // While running: waits up to timeout_ms for the target to stop.
    // kError: the connection failed (IsBroken), or the target did not start.
    Wait WaitForStop(int timeout_ms, StopInfo* stop);
    // While running: asks the target to stop; WaitForStop reports it
    bool Interrupt();
    bool IsRunning() const { return running_; }
    bool Reset(bool halt);
    // Monitor command; its output goes to *output (not to the handler)
    bool Monitor(const std::string& command, std::string* output);

    // Makes the installed breakpoints exactly these (target halted).
    // *failed: the one the server refused; *removing: when removing it
    // (LastError says why), else when setting it.
    bool SetBreakpoints(const std::set<Breakpoint>& wanted, Breakpoint* failed = nullptr, bool* removing = nullptr);

    // Flash (target halted)
    const std::vector<FlashRegion>& GetFlashRegions() const { return flash_regions_; }
    bool InFlash(uint32_t address) const;
    // Erases what the image needs (or all flash), programs it, finishes
    bool ProgramFlash(const Image& image, bool erase_all, const Progress& progress, std::string* error);
    bool EraseAllFlash(std::string* error);
    // Compares the target with the image by CRC; *mismatch: start of a differing block
    bool VerifyImage(const Image& image, const Progress& progress, bool* match, uint32_t* mismatch,
                     std::string* error);
    // Whether the target holds these bytes, by CRC (target halted)
    bool Holds(uint32_t address, const uint8_t* data, uint32_t length, bool* match);

    // CRC as GDB computes it for qCRC
    static uint32_t Crc32(uint32_t crc, const uint8_t* data, size_t length);
    // Parses the server's memory map
    static std::vector<FlashRegion> ParseMemoryMap(const std::string& xml);
    // Parses a stop reply ("T05", "T05watch:20000000;" ...)
    static bool ParseStopReply(const std::string& reply, StopInfo* stop);
    // Parses "monitor info" output
    static void ParseInfo(const std::string& text, CoreInfo* core);

private:
    void SetLastError(const std::string& error);
    // Callers hold control_mutex_
    bool ControlCommand(const std::string& packet, std::string* reply, int timeout_ms = 0);
    bool ReadRegistersLocked();
    void InvalidateCachesLocked();
    bool ReadXfer(GdbClient& client, const std::string& object, std::string* data);
    bool ReadDirect(GdbClient& client, uint32_t address, uint8_t* data, uint32_t length, uint32_t* error_address);
    bool WriteDirect(GdbClient& client, uint32_t address, const uint8_t* data, uint32_t length,
                     uint32_t* error_address);
    bool ReadCached(uint32_t address, uint8_t* data, uint32_t length, uint32_t* error_address);
    bool MonitorLocked(const std::string& command, std::string* output);
    bool CrcLocked(uint32_t address, uint32_t length, uint32_t* crc);
    // Callers hold watch_mutex_: opens the watch connection again after it
    // failed, at most every kWatchRetryMs
    bool WatchReady();
    bool OpenWatch(int timeout_ms);
    void Fail(const std::string& error);

    GdbClient control_;
    GdbClient watch_;
    // Serializes the control connection; held only while halted
    std::mutex control_mutex_;
    std::mutex watch_mutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> broken_{false};
    bool watch_ok_ = false;  // The server takes watch connections
    std::chrono::steady_clock::time_point watch_retry_;
    static constexpr int kWatchRetryMs = 2000;
    Options options_;
    mutable std::mutex error_mutex_;  // Guards last_error_
    std::string last_error_;

    std::function<void(const std::string&)> output_;
    // Collects monitor output instead of passing it on
    std::string* capture_ = nullptr;

    CoreInfo core_;
    std::vector<FlashRegion> flash_regions_;

    bool registers_valid_ = false;
    Registers registers_;

    // Memory cache (halted only): page address -> page, empty when unreadable
    static constexpr uint32_t kPageSize = 1024;
    std::map<uint32_t, std::vector<uint8_t>> pages_;

    std::set<Breakpoint> installed_;
};

#endif // DEBUG_SESSION_H
