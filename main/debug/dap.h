#ifndef DAP_H
#define DAP_H

#include "swd.h"

#include <cstddef>
#include <cstdint>

// DP registers (A[3:2], SELECT.DPBANKSEL = 0)
static constexpr uint8_t kDpIdcode = 0x0;    // Read
static constexpr uint8_t kDpAbort = 0x0;     // Write
static constexpr uint8_t kDpCtrlStat = 0x4;
static constexpr uint8_t kDpSelect = 0x8;    // Write
static constexpr uint8_t kDpRdbuff = 0xC;    // Read

// MEM-AP registers
static constexpr uint8_t kApCsw = 0x00;
static constexpr uint8_t kApTar = 0x04;
static constexpr uint8_t kApDrw = 0x0C;
static constexpr uint8_t kApIdr = 0xFC;

/**
 * ADIv5 debug port over SWD, with memory access through the MEM-AP 0
 * (the AHB-AP / system bus of a Cortex-M).
 *
 * Every method returns false on failure: no response, a FAULT (the sticky
 * errors are cleared again), or WAIT for too long. After a failure the
 * caller should assume the connection is lost and call Connect() again.
 *
 * Not thread-safe: Probe serializes all access.
 */
class Dap {
public:
    explicit Dap(Swd& swd) : swd_(swd) {}

    // Switches the target to SWD, reads IDCODE and powers up the debug and
    // system domains. Does not touch the core.
    bool Connect();
    // Withdraws the power-up requests of Connect(): the target may power the
    // debug domain down (low-power modes). Connect() again before any access.
    bool PowerDown();
    uint32_t GetIdcode() const { return idcode_; }
    uint32_t GetApIdr() const { return ap_idr_; }
    // Acknowledge of the last transfer. After a failed access, kSwdAckFault
    // means the target answered but the access itself failed (e.g. no memory
    // at that address): the connection is fine.
    uint8_t GetLastAck() const { return last_ack_; }
    bool LastFailedWithFault() const { return last_ack_ == kSwdAckFault; }

    bool ReadDp(uint8_t reg, uint32_t* value);
    bool WriteDp(uint8_t reg, uint32_t value);
    // AP 0, reg = full register address (bank in bits 4-7)
    bool ReadAp(uint8_t reg, uint32_t* value);
    bool WriteAp(uint8_t reg, uint32_t value);

    // Memory, addr 4-aligned
    bool Read32(uint32_t addr, uint32_t* value);
    bool Write32(uint32_t addr, uint32_t value);
    bool ReadBlock32(uint32_t addr, uint32_t* data, size_t count);
    bool WriteBlock32(uint32_t addr, const uint32_t* data, size_t count);
    // Halfword accesses, addr 2-aligned. WriteBlock16 auto-increments: for
    // flash that stalls the bus while programming
    bool Write16(uint32_t addr, uint16_t value);
    // pace_us: idle time after each halfword (flash that does not stall the
    // bus while programming drops writes that come too early)
    bool WriteBlock16(uint32_t addr, const uint16_t* data, size_t count, uint32_t pace_us = 0);
    // Any alignment and length: words where possible, bytes at the edges
    bool ReadMemory(uint32_t addr, uint8_t* data, size_t length);
    bool WriteMemory(uint32_t addr, const uint8_t* data, size_t length);

private:
    enum Size : uint32_t { kSize8 = 0, kSize16 = 1, kSize32 = 2 };

    // Retries WAIT; on FAULT clears the sticky errors
    bool Transfer(uint8_t request, uint32_t* data);
    bool SelectApBank(uint8_t reg);
    bool SetCsw(Size size);
    bool ReadBytes(uint32_t addr, uint8_t* data, size_t length);
    bool WriteBytes(uint32_t addr, const uint8_t* data, size_t length);
    void ClearErrors();

    Swd& swd_;
    uint32_t idcode_ = 0;
    uint32_t ap_idr_ = 0;
    uint8_t last_ack_ = kSwdAckOk;
    // Cached registers, invalid after Connect() or an error
    bool select_valid_ = false;
    uint32_t select_ = 0;
    bool csw_valid_ = false;
    uint32_t csw_ = 0;
};

#endif // DAP_H
