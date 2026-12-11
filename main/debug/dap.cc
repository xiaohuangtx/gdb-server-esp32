#include "dap.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <algorithm>
#include <cstring>

#define TAG "Dap"

// How long a WAIT is retried, e.g. while flash stalls the bus
static constexpr int64_t kWaitTimeoutUs = 100 * 1000;
static constexpr int64_t kPowerUpTimeoutUs = 100 * 1000;

// ABORT: clear STKCMP, STKERR, WDERR, ORUNERR
static constexpr uint32_t kAbortClearErrors = 0x1E;
// CTRL/STAT
static constexpr uint32_t kCsysPwrUpReq = 1u << 30;
static constexpr uint32_t kCdbgPwrUpReq = 1u << 28;
static constexpr uint32_t kCsysPwrUpAck = 1u << 31;
static constexpr uint32_t kCdbgPwrUpAck = 1u << 29;
// CSW: privileged debugger access (HPROT), DeviceEn, single auto-increment
static constexpr uint32_t kCswBase = 0x23000050;
// TAR auto-increment is only guaranteed within a 1 KB block
static constexpr uint32_t kAutoIncrementBlock = 0x400;

static uint8_t ApRequest(uint8_t reg, bool read) {
    return kSwdAp | (read ? kSwdRead : 0) | (reg & 0x0C);
}

static uint8_t DpRequest(uint8_t reg, bool read) {
    return (read ? kSwdRead : 0) | (reg & 0x0C);
}

// Number of units of "unit" bytes from addr up to the next 1 KB boundary
static size_t UnitsInBlock(uint32_t addr, size_t unit) {
    return (kAutoIncrementBlock - (addr & (kAutoIncrementBlock - 1))) / unit;
}

bool Dap::Transfer(uint8_t request, uint32_t* data) {
    int64_t start = 0;
    while (true) {
        uint8_t ack = swd_.Transfer(request, data);
        last_ack_ = ack;
        if (ack == kSwdAckOk) {
            return true;
        }
        if (ack == kSwdAckWait) {
            int64_t now = esp_timer_get_time();
            if (start == 0) {
                start = now;
            } else if (now - start > kWaitTimeoutUs) {
                // Cancel the stuck transfer
                uint32_t abort = 1;  // DAPABORT
                swd_.Transfer(DpRequest(kDpAbort, false), &abort);
                return false;
            }
            continue;
        }
        if (ack == kSwdAckFault) {
            ClearErrors();
        } else {
            // No response or parity error: the target may have gone away
            select_valid_ = false;
            csw_valid_ = false;
        }
        return false;
    }
}

void Dap::ClearErrors() {
    uint32_t value = kAbortClearErrors;
    swd_.Transfer(DpRequest(kDpAbort, false), &value);
}

bool Dap::Connect() {
    idcode_ = 0;
    ap_idr_ = 0;
    select_valid_ = false;
    csw_valid_ = false;

    uint32_t idcode = 0;
    swd_.JtagToSwd();
    if (!Transfer(DpRequest(kDpIdcode, true), &idcode)) {
        swd_.DormantToSwd();
        if (!Transfer(DpRequest(kDpIdcode, true), &idcode)) {
            // No target is the usual case (e.g. the admin page waiting for
            // one to be plugged in) and Probe reports it once: not every try
            if (last_ack_ == kSwdAckNoResponse) {
                ESP_LOGD(TAG, "No response to IDCODE");
            } else {
                ESP_LOGW(TAG, "No response to IDCODE (ack %d)", last_ack_);
            }
            return false;
        }
    }
    idcode_ = idcode;

    if (!WriteDp(kDpAbort, kAbortClearErrors) || !WriteDp(kDpSelect, 0) ||
        !WriteDp(kDpCtrlStat, kCsysPwrUpReq | kCdbgPwrUpReq)) {
        return false;
    }
    int64_t start = esp_timer_get_time();
    uint32_t status = 0;
    while (true) {
        if (!ReadDp(kDpCtrlStat, &status)) {
            return false;
        }
        if ((status & (kCsysPwrUpAck | kCdbgPwrUpAck)) == (kCsysPwrUpAck | kCdbgPwrUpAck)) {
            break;
        }
        if (esp_timer_get_time() - start > kPowerUpTimeoutUs) {
            ESP_LOGW(TAG, "Debug power-up not acknowledged, CTRL/STAT 0x%08lx", (unsigned long)status);
            return false;
        }
    }

    if (!ReadAp(kApIdr, &ap_idr_)) {
        return false;
    }
    if (ap_idr_ == 0) {
        ESP_LOGW(TAG, "No AP 0");
        return false;
    }
    swd_.Idle(8);
    return true;
}

bool Dap::PowerDown() {
    if (!WriteDp(kDpCtrlStat, 0)) {
        return false;
    }
    swd_.Idle(8);
    return true;
}

bool Dap::ReadDp(uint8_t reg, uint32_t* value) {
    return Transfer(DpRequest(reg, true), value);
}

bool Dap::WriteDp(uint8_t reg, uint32_t value) {
    if (!Transfer(DpRequest(reg, false), &value)) {
        if (reg == kDpSelect) {
            select_valid_ = false;
        }
        return false;
    }
    if (reg == kDpSelect) {
        select_ = value;
        select_valid_ = true;
    }
    return true;
}

bool Dap::SelectApBank(uint8_t reg) {
    uint32_t select = reg & 0xF0;  // APSEL 0, APBANKSEL, DPBANKSEL 0
    if (select_valid_ && select_ == select) {
        return true;
    }
    return WriteDp(kDpSelect, select);
}

bool Dap::ReadAp(uint8_t reg, uint32_t* value) {
    uint32_t posted = 0;
    // AP reads are posted: the result comes with the next read, here RDBUFF
    return SelectApBank(reg) && Transfer(ApRequest(reg, true), &posted) &&
           Transfer(DpRequest(kDpRdbuff, true), value);
}

bool Dap::WriteAp(uint8_t reg, uint32_t value) {
    if (!SelectApBank(reg) || !Transfer(ApRequest(reg, false), &value)) {
        if (reg == kApCsw) {
            csw_valid_ = false;
        }
        return false;
    }
    if (reg == kApCsw) {
        csw_ = value;
        csw_valid_ = true;
    }
    return true;
}

bool Dap::SetCsw(Size size) {
    uint32_t csw = kCswBase | size;
    if (csw_valid_ && csw_ == csw) {
        return true;
    }
    return WriteAp(kApCsw, csw);
}

bool Dap::Read32(uint32_t addr, uint32_t* value) {
    return ReadBlock32(addr, value, 1);
}

bool Dap::Write32(uint32_t addr, uint32_t value) {
    return WriteBlock32(addr, &value, 1);
}

bool Dap::ReadBlock32(uint32_t addr, uint32_t* data, size_t count) {
    // Unaligned, the last word of a 1 KB block would fit in none (endless
    // loop); ReadMemory() is for any address
    if ((addr & 3) != 0) {
        return false;
    }
    if (!SetCsw(kSize32)) {
        return false;
    }
    while (count > 0) {
        size_t n = std::min(count, UnitsInBlock(addr, 4));
        if (!WriteAp(kApTar, addr)) {
            return false;
        }
        // Each DRW read returns the result of the previous one
        uint32_t posted = 0;
        if (!Transfer(ApRequest(kApDrw, true), &posted)) {
            return false;
        }
        for (size_t i = 1; i < n; i++) {
            if (!Transfer(ApRequest(kApDrw, true), &data[i - 1])) {
                return false;
            }
        }
        if (!Transfer(DpRequest(kDpRdbuff, true), &data[n - 1])) {
            return false;
        }
        addr += n * 4;
        data += n;
        count -= n;
    }
    return true;
}

bool Dap::WriteBlock32(uint32_t addr, const uint32_t* data, size_t count) {
    if ((addr & 3) != 0) {
        return false;
    }
    if (!SetCsw(kSize32)) {
        return false;
    }
    while (count > 0) {
        size_t n = std::min(count, UnitsInBlock(addr, 4));
        if (!WriteAp(kApTar, addr)) {
            return false;
        }
        for (size_t i = 0; i < n; i++) {
            uint32_t value = data[i];
            if (!Transfer(ApRequest(kApDrw, false), &value)) {
                return false;
            }
        }
        addr += n * 4;
        data += n;
        count -= n;
    }
    // Clocks for the last posted write to complete
    swd_.Idle(8);
    return true;
}

bool Dap::Write16(uint32_t addr, uint16_t value) {
    return WriteBlock16(addr, &value, 1);
}

bool Dap::WriteBlock16(uint32_t addr, const uint16_t* data, size_t count, uint32_t pace_us) {
    if ((addr & 1) != 0) {
        return false;
    }
    if (!SetCsw(kSize16)) {
        return false;
    }
    while (count > 0) {
        size_t n = std::min(count, UnitsInBlock(addr, 2));
        if (!WriteAp(kApTar, addr)) {
            return false;
        }
        for (size_t i = 0; i < n; i++) {
            // On the byte lanes of the address
            uint32_t value = (uint32_t)data[i] << (((addr + i * 2) & 2) * 8);
            if (!Transfer(ApRequest(kApDrw, false), &value)) {
                return false;
            }
            if (pace_us > 0) {
                swd_.IdleUs(pace_us);
            }
        }
        addr += n * 2;
        data += n;
        count -= n;
    }
    swd_.Idle(8);
    return true;
}

bool Dap::ReadBytes(uint32_t addr, uint8_t* data, size_t length) {
    if (!SetCsw(kSize8)) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        uint32_t value = 0;
        if (!WriteAp(kApTar, addr + i) || !ReadAp(kApDrw, &value)) {
            return false;
        }
        data[i] = value >> (((addr + i) & 3) * 8);
    }
    return true;
}

bool Dap::WriteBytes(uint32_t addr, const uint8_t* data, size_t length) {
    if (!SetCsw(kSize8)) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        uint32_t value = (uint32_t)data[i] << (((addr + i) & 3) * 8);
        if (!WriteAp(kApTar, addr + i) || !WriteAp(kApDrw, value)) {
            return false;
        }
    }
    swd_.Idle(8);
    return true;
}

bool Dap::ReadMemory(uint32_t addr, uint8_t* data, size_t length) {
    size_t head = std::min<size_t>(length, (4 - (addr & 3)) & 3);
    if (head > 0) {
        if (!ReadBytes(addr, data, head)) {
            return false;
        }
        addr += head;
        data += head;
        length -= head;
    }
    uint32_t words[64];
    while (length >= 4) {
        size_t n = std::min<size_t>(length / 4, sizeof(words) / 4);
        if (!ReadBlock32(addr, words, n)) {
            return false;
        }
        memcpy(data, words, n * 4);
        addr += n * 4;
        data += n * 4;
        length -= n * 4;
    }
    return length == 0 || ReadBytes(addr, data, length);
}

bool Dap::WriteMemory(uint32_t addr, const uint8_t* data, size_t length) {
    size_t head = std::min<size_t>(length, (4 - (addr & 3)) & 3);
    if (head > 0) {
        if (!WriteBytes(addr, data, head)) {
            return false;
        }
        addr += head;
        data += head;
        length -= head;
    }
    uint32_t words[64];
    while (length >= 4) {
        size_t n = std::min<size_t>(length / 4, sizeof(words) / 4);
        memcpy(words, data, n * 4);
        if (!WriteBlock32(addr, words, n)) {
            return false;
        }
        addr += n * 4;
        data += n * 4;
        length -= n * 4;
    }
    return length == 0 || WriteBytes(addr, data, length);
}
