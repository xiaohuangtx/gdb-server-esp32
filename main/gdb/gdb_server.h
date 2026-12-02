#ifndef GDB_SERVER_H
#define GDB_SERVER_H

#include "gdb_connection.h"
#include "cortex_m.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

/**
 * GDB remote serial protocol server on TCP (CONFIG_GDB_SERVER_PORT), for
 * "target extended-remote <device>:3333". One client at a time; a new
 * connection replaces the current one (e.g. after Wi-Fi dropped the old one
 * without closing it).
 *
 * The target is halted when GDB connects. On disconnect breakpoints and
 * watchpoints are removed and the target resumes.
 *
 * Supports registers (including FPU), memory, run control, hardware
 * breakpoints and watchpoints, software breakpoints in RAM, flash
 * programming (GDB "load") through the chip's flash driver, and monitor
 * commands ("monitor help").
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
        bool connected = false;
        std::string client;   // IP address
        bool running = false;  // Target resumed by GDB
    };
    Status GetStatus();

private:
    GdbServer() = default;

    void Run();
    void Serve(int fd, std::string client);
    // Returns a newly connected client, or -1
    int AcceptPending();

    // Each returns false when the session ends
    bool HandlePacket(std::string& packet);
    bool HandleQuery(const std::string& packet);
    bool HandleV(std::string& packet);
    void HandleMonitor(const std::string& command);
    void HandleBreakpoint(const std::string& packet);

    std::string ReadAllRegisters();
    bool WriteAllRegisters(const std::string& hex);
    std::string ReadOneRegister(int number);
    bool WriteOneRegister(int number, const std::string& hex);
    int GetRegisterCount() const;

    void Continue(bool step, const char* address);
    std::string StopReply();
    void SendStopReply();
    bool PollTarget();

    std::string TargetXml();
    std::string MemoryMapXml();
    void SendXfer(const std::string& data, const std::string& annex);

    bool FlashErase(uint32_t addr, uint32_t length);
    bool FlashWrite(uint32_t addr, const uint8_t* data, size_t length);
    bool FlashDone();
    bool FlashFlush(bool all);

    void Output(const std::string& text);
    // Reports a failed target access to Probe and replies "E01"
    void Fail();

    GdbConnection* connection_ = nullptr;
    int listen_fd_ = -1;
    int pending_fd_ = -1;
    std::string pending_client_;
    bool running_ = false;      // Resumed, waiting for a halt
    bool interrupted_ = false;  // Halted by Ctrl-C
    bool has_fpu_ = false;      // As told to GDB in target.xml
    // Software breakpoints: address -> original instruction
    std::map<uint32_t, uint16_t> sw_breakpoints_;
    // Flash data from vFlashWrite not programmed yet
    uint32_t flash_buffer_addr_ = 0;
    std::vector<uint8_t> flash_buffer_;
    bool flash_erased_ = false;
    size_t flash_bytes_ = 0;
    int64_t flash_start_us_ = 0;

    std::mutex status_mutex_;
    Status status_;
};

#endif // GDB_SERVER_H
