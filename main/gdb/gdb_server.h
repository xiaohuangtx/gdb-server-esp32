#ifndef GDB_SERVER_H
#define GDB_SERVER_H

#include "gdb_connection.h"
#include "cortex_m.h"
#include "flash_loader.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/**
 * GDB remote serial protocol server on TCP (CONFIG_GDB_SERVER_PORT), for
 * "target extended-remote <device>:3333".
 *
 * The first client is the primary session: it controls the target, which is
 * halted when its first packet arrives. When it disconnects breakpoints and
 * watchpoints are removed and the target resumes.
 *
 * A client may ask to watch instead, by "gdbs-watch+" among the features of
 * its qSupported (its first packet): it is then a watch session even when no
 * primary session is open, and the target keeps running. The qSupported
 * reply then has "gdbs-watch+" and "gdbs-control=1" if a primary session is
 * open, else "gdbs-control=0". Tools that only read or write memory use it
 * (tools/skill/scripts/gdbs.py).
 *
 * Clients connecting while a primary session is open are read-only watch
 * sessions (cortex-debug "liveWatch" opens a second GDB this way): the target
 * is not halted, memory can be read and written while it runs, and they are
 * told the target is stopped, with the last registers read. A watch session
 * that sends run control, breakpoints, register writes, flash programming or
 * a monitor command (but the ones that only show something: help, info, rtt,
 * speed, incremental, faultcatch without an argument) takes over as the
 * primary session, replacing the old one
 * (e.g. GDB reconnecting after Wi-Fi dropped the old connection without
 * closing it).
 *
 * Supports registers (including FPU), memory, run control, hardware
 * breakpoints and watchpoints, software breakpoints in RAM, flash
 * programming (GDB "load") through the chip's flash driver, skipping sectors
 * that already hold the data (see FlashLoader, "monitor incremental"),
 * memory CRCs for "compare-sections" (qCRC), and monitor commands
 * ("monitor help").
 *
 * Faults: while a primary session is open the core halts on entry to the
 * fault handlers ("monitor faultcatch", on by default). GDB is then told
 * SIGSEGV, after FaultAnalyzer's report on its console; so is a core found
 * in a fault handler or locked up.
 */
class GdbServer {
public:
    static GdbServer& GetInstance() {
        static GdbServer instance;
        return instance;
    }
    GdbServer(const GdbServer&) = delete;
    GdbServer& operator=(const GdbServer&) = delete;

    void Start();

    struct Status {
        bool connected = false;  // Primary session
        std::string client;      // Its IP address
        bool running = false;    // Target resumed by GDB
        int watchers = 0;        // Read-only watch sessions
    };
    Status GetStatus();

private:
    GdbServer() = default;

    struct Session {
        Session(int fd, std::string client) : client(std::move(client)), connection(fd) {}
        std::string client;  // IP address
        bool primary = false;
        // Before its first packet, which decides between watch session and
        // primary (or read-only) session
        bool pending = false;
        bool watch = false;  // Asked to watch ("gdbs-watch+")
        GdbConnection connection;
    };

    void Run();
    void AcceptClients();
    // Makes the session the primary one, closing the current primary session
    void StartPrimary(Session& session);
    // Leaves the target running, without our breakpoints
    void EndPrimary();
    void CloseSession(Session* session);
    bool HasSession(const Session* session) const;
    // Closes the sessions the access settings no longer allow, after a change
    void CheckAccess();
    void UpdateStatus();

    // Each returns false when the session ends
    bool ServeSession(Session& session, std::string& packet);
    bool HandleWatchPacket(std::string& packet);
    bool HandlePacket(std::string& packet);
    bool HandleQuery(const std::string& packet);
    bool HandleV(std::string& packet);
    void HandleMonitor(const std::string& command);
    void HandleBreakpoint(const std::string& packet);
    // Software breakpoints are kept in memory while the target is halted: GDB
    // clients that leave them in (Keil) read and write the code around them
    // Reads show the original instructions instead of the BKPTs
    void HideSwBreakpoints(uint32_t addr, uint8_t* data, size_t length) const;
    // A write over a BKPT changes the original instruction, the BKPT stays
    void KeepSwBreakpoints(uint32_t addr, uint8_t* data, size_t length);
    // Puts the original back, unless the target overwrote the BKPT meanwhile
    // (e.g. startup code copying functions to RAM). Probe locked and attached.
    bool RestoreSwBreakpoint(uint32_t addr, uint16_t original);

    std::string ReadAllRegisters();
    bool WriteAllRegisters(const std::string& hex);
    std::string ReadOneRegister(int number);
    bool WriteOneRegister(int number, const std::string& hex);
    int GetRegisterCount() const;
    // Position of a register in the "g" reply, in hex digits
    size_t GetRegisterOffset(int number) const;
    // For watch sessions: read from a halted core, else the last values read
    std::string ReadWatchRegisters();

    void Continue(bool step, const char* address);
    // check_fault: after the core ran, report a fault it stopped in.
    // lockup: it was locked up before it was halted.
    void SendStopReply(bool check_fault = false, bool lockup = false);
    // Whether the halted core is in a fault newly (caught: halted by fault
    // catch); if so prints FaultAnalyzer's report to GDB's console
    bool ReportFault(bool caught, bool lockup);
    bool PollTarget();

    std::string TargetXml();
    std::string MemoryMapXml();
    void SendXfer(const std::string& data, const std::string& annex);

    // The loader of the "load" in progress, started by its first erase or
    // write. nullptr if the target has no flash driver, or it changed since
    // the load started (target reconnected): the load then fails.
    FlashLoader* GetFlashLoader();
    bool FlashErase(uint32_t addr, uint32_t length);
    bool FlashWrite(uint32_t addr, const uint8_t* data, size_t length);
    bool FlashDone();
    // Ends a load left unfinished
    void FlashAbort();
    void ResetFlashLoader();
    // GDB's qCRC: CRC-32 of target memory. False on a target access error.
    bool ReadMemoryCrc(uint32_t addr, uint32_t length, uint32_t* crc);

    void Output(const std::string& text);
    // Reports a failed target access to Probe and replies "E01"
    void Fail();

    // Of the session whose packet is being handled
    GdbConnection* connection_ = nullptr;
    Session* current_ = nullptr;
    int listen_fd_ = -1;
    std::vector<std::unique_ptr<Session>> sessions_;
    Session* primary_ = nullptr;
    // Last "g" reply read from the core, for watch sessions
    std::string registers_cache_;
    bool running_ = false;      // Resumed, waiting for a halt
    bool interrupted_ = false;  // Halted by Ctrl-C
    bool in_fault_ = false;     // The last stop was in a fault handler
    bool has_fpu_ = false;      // As told to GDB in target.xml
    uint32_t access_generation_ = 0;  // AccessControl::GetGeneration() last checked
    // Software breakpoints: address -> original instruction
    std::map<uint32_t, uint16_t> sw_breakpoints_;
    // "load" in progress, and the generation of the flash driver it programs
    // through (Probe::GetFlashGeneration)
    std::unique_ptr<FlashLoader> flash_loader_;
    uint32_t flash_generation_ = 0;
    int64_t flash_start_us_ = 0;
    // Skip sectors that already hold the data (NVS "gdb" / "incremental")
    bool incremental_ = true;
    // Halt on entry to the fault handlers (NVS "gdb" / "faultcatch")
    bool fault_catch_ = true;

    std::mutex status_mutex_;
    Status status_;
};

#endif // GDB_SERVER_H
