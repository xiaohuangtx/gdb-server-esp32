#ifndef CMSIS_DAP_H
#define CMSIS_DAP_H

#include "probe.h"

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
 * One instance per transport, each with the state of its own host: USB
 * (UsbDap) and the network (ElaphureLink). Every packet that touches the
 * target takes the probe from the GDB and RTT servers (see
 * Probe::BeginExternal) until DAP_Disconnect; while one host has it, the
 * other one's packets are refused.
 */
class CmsisDap {
public:
    // USB: the bulk endpoint size, one packet per USB transfer
    static constexpr size_t kUsbPacketSize = 64;
    // Network: larger, every round trip over Wi-Fi takes milliseconds. The
    // elaphureLink Keil driver ignores DAP_Info and assumes 1400 bytes: with
    // "Cache Code" (on by default) it reads code in 1 KB blocks, a 1028-byte
    // DAP_TransferBlock response, e.g. for the instruction at PC on every
    // step. Its proxy takes each response from a single TCP read, so it must
    // also fit in one segment (CONFIG_LWIP_TCP_MSS, 1440).
    static constexpr size_t kNetworkPacketSize = 1400;
    static constexpr size_t kMaxPacketSize = 1400;

    static CmsisDap& Usb();
    static CmsisDap& Network();
    CmsisDap(const CmsisDap&) = delete;
    CmsisDap& operator=(const CmsisDap&) = delete;

    // Response buffers need this many bytes
    size_t GetPacketSize() const { return packet_size_; }
    // Length of the command at "request" if all of it is within "length",
    // else 0 (more bytes needed). For a byte stream that carries commands
    // back to back (elaphureLink). Unsupported commands, whose length is not
    // known, take all of "length".
    static size_t CommandLength(const uint8_t* request, size_t length);
    // One command (a packet); returns the response length
    size_t Process(const uint8_t* request, size_t length, uint8_t* response);
    // DAP_TransferAbort: must be called as soon as the packet arrives, not
    // queued behind the transfer it is meant to abort
    void Abort() { abort_ = true; }
    // The host went away (USB detached, connection closed)
    void Reset();

    // Shown on the admin page
    uint32_t GetPacketCount() const { return packets_; }
    bool IsConnected() const { return connected_; }

private:
    CmsisDap(Probe::Host host, size_t packet_size) : host_(host), packet_size_(packet_size) {}

    // Each returns the response length; *consumed is set to the request length
    size_t Command(const uint8_t* request, size_t length, uint8_t* response, size_t capacity, size_t* consumed);
    // capacity: at least kMinCommandRoom - 1
    size_t Info(uint8_t id, uint8_t* response, size_t capacity);
    size_t Transfer(const uint8_t* request, size_t length, uint8_t* response, size_t capacity, size_t* consumed);
    size_t TransferBlock(const uint8_t* request, size_t length, uint8_t* response, size_t capacity,
                         size_t* consumed);
    size_t SwdSequence(const uint8_t* request, size_t length, uint8_t* response, size_t capacity,
                       size_t* consumed);
    // One SWD transfer: retries WAIT, idle cycles after OK
    uint8_t SwdTransfer(uint8_t request, uint32_t* data);

    const Probe::Host host_;
    const size_t packet_size_;
    // Packets the host may send before reading a response
    static constexpr uint8_t kPacketCount = 4;
    bool refused_ = false;  // Another host had the probe: logged once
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
