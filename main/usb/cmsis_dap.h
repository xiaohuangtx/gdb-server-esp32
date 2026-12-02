#ifndef CMSIS_DAP_H
#define CMSIS_DAP_H

#include <atomic>
#include <cstddef>
#include <cstdint>

class Swd;

/**
 * CMSIS-DAP command processor (protocol 2.1, SWD only): turns one request
 * packet into one response packet. Independent of the transport.
 *
 * Supported: DAP_Info, HostStatus, Connect / Disconnect, TransferConfigure,
 * Transfer (with value match), TransferBlock, TransferAbort, WriteABORT,
 * Delay, ResetTarget, SWJ_Pins / Clock / Sequence, SWD_Configure,
 * SWD_Sequence, ExecuteCommands. JTAG, SWO, UART and QueueCommands are
 * answered as unsupported (0xFF).
 *
 * Every packet takes the probe from the GDB and RTT servers (see
 * Probe::BeginExternal) until DAP_Disconnect.
 */
class CmsisDap {
public:
    // Also the USB bulk endpoint size: one packet per USB transfer
    static constexpr size_t kPacketSize = 64;
    // Packets the host may send before reading a response
    static constexpr uint8_t kPacketCount = 4;

    static CmsisDap& GetInstance() {
        static CmsisDap instance;
        return instance;
    }
    CmsisDap(const CmsisDap&) = delete;
    CmsisDap& operator=(const CmsisDap&) = delete;

    // Returns the response length
    size_t Process(const uint8_t* request, size_t length, uint8_t* response);
    // DAP_TransferAbort: must be called as soon as the packet arrives, not
    // queued behind the transfer it is meant to abort
    void Abort() { abort_ = true; }
    // The host went away (USB detached)
    void Reset();

    // Shown on the admin page
    uint32_t GetPacketCount() const { return packets_; }
    bool IsConnected() const { return connected_; }

private:
    CmsisDap() = default;

    // Each returns the response length; *consumed is set to the request length
    size_t Command(const uint8_t* request, size_t length, uint8_t* response, size_t capacity, size_t* consumed);
    size_t Info(uint8_t id, uint8_t* response);
    size_t Transfer(const uint8_t* request, size_t length, uint8_t* response, size_t capacity, size_t* consumed);
    size_t TransferBlock(const uint8_t* request, size_t length, uint8_t* response, size_t capacity,
                         size_t* consumed);
    size_t SwdSequence(const uint8_t* request, size_t length, uint8_t* response, size_t capacity,
                       size_t* consumed);
    // One SWD transfer: retries WAIT, idle cycles after OK
    uint8_t SwdTransfer(uint8_t request, uint32_t* data);

    Swd* swd_ = nullptr;  // Valid while processing a packet
    std::atomic<bool> abort_ = false;
    bool connected_ = false;
    uint32_t packets_ = 0;
    uint32_t clock_khz_ = 0;  // As set by the host; 0 = not set, use the probe's
    int turnaround_ = 1;
    bool data_phase_ = false;
    uint8_t idle_cycles_ = 0;
    uint16_t wait_retry_ = 100;
    uint16_t match_retry_ = 0;
    uint32_t match_mask_ = 0xFFFFFFFF;
};

#endif // CMSIS_DAP_H
