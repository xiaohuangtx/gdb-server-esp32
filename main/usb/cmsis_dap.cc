#include "cmsis_dap.h"
#include "probe.h"
#include "swd.h"

#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>

#include <algorithm>
#include <cstring>

#define TAG "CmsisDap"

// Commands
static constexpr uint8_t kDapInfo = 0x00;
static constexpr uint8_t kDapHostStatus = 0x01;
static constexpr uint8_t kDapConnect = 0x02;
static constexpr uint8_t kDapDisconnect = 0x03;
static constexpr uint8_t kDapTransferConfigure = 0x04;
static constexpr uint8_t kDapTransfer = 0x05;
static constexpr uint8_t kDapTransferBlock = 0x06;
static constexpr uint8_t kDapTransferAbort = 0x07;
static constexpr uint8_t kDapWriteAbort = 0x08;
static constexpr uint8_t kDapDelay = 0x09;
static constexpr uint8_t kDapResetTarget = 0x0A;
static constexpr uint8_t kDapSwjPins = 0x10;
static constexpr uint8_t kDapSwjClock = 0x11;
static constexpr uint8_t kDapSwjSequence = 0x12;
static constexpr uint8_t kDapSwdConfigure = 0x13;
static constexpr uint8_t kDapSwdSequence = 0x1D;
static constexpr uint8_t kDapQueueCommands = 0x7E;
static constexpr uint8_t kDapExecuteCommands = 0x7F;
static constexpr uint8_t kDapInvalid = 0xFF;

static constexpr uint8_t kDapOk = 0x00;
static constexpr uint8_t kDapError = 0xFF;

// Transfer request bits beyond the SWD request (APnDP, RnW, A2, A3)
static constexpr uint8_t kMatchValue = 1 << 4;
static constexpr uint8_t kMatchMask = 1 << 5;
// Transfer response bits beyond the SWD acknowledge
static constexpr uint8_t kMismatch = 1 << 4;

static constexpr uint8_t kDpRdbuffRead = kSwdRead | 0x0C;
static constexpr uint8_t kDpAbortWrite = 0x00;
// DAP_SWJ_Pins: longest wait for the pins to settle
static constexpr uint32_t kMaxPinWaitUs = 3 * 1000 * 1000;

// DAP_ExecuteCommands: response room needed to run one more command
static constexpr size_t kMinCommandRoom = 4;

static uint16_t GetU16(const uint8_t* p) {
    return p[0] | (p[1] << 8);
}

static uint32_t GetU32(const uint8_t* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void PutU32(uint8_t* p, uint32_t value) {
    memcpy(p, &value, 4);
}

CmsisDap& CmsisDap::Usb() {
    static CmsisDap instance(Probe::Host::kUsb, kUsbPacketSize);
    return instance;
}

CmsisDap& CmsisDap::Network() {
    static CmsisDap instance(Probe::Host::kNetwork, kNetworkPacketSize);
    return instance;
}

void CmsisDap::Reset() {
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());
    connected_ = false;
    clock_khz_ = 0;
    turnaround_ = 1;
    data_phase_ = false;
    refused_ = false;
    probe.EndExternal(host_);
}

size_t CmsisDap::CommandLength(const uint8_t* request, size_t length) {
    if (length == 0) {
        return 0;
    }
    // n if that much is there, else 0
    auto whole = [length](size_t n) {
        return length >= n ? n : 0;
    };
    switch (request[0]) {
        case kDapDisconnect:
        case kDapTransferAbort:
        case kDapResetTarget:
            return 1;
        case kDapInfo:
        case kDapConnect:
        case kDapSwdConfigure:
            return whole(2);
        case kDapHostStatus:
        case kDapDelay:
            return whole(3);
        case kDapSwjClock:
            return whole(5);
        case kDapTransferConfigure:
        case kDapWriteAbort:
            return whole(6);
        case kDapSwjPins:
            return whole(7);
        case kDapSwjSequence: {
            if (length < 2) {
                return 0;
            }
            int bits = request[1] == 0 ? 256 : request[1];
            return whole(2 + (bits + 7) / 8);
        }
        case kDapTransfer: {
            if (length < 3) {
                return 0;
            }
            size_t end = 3;
            for (uint8_t i = 0; i < request[2]; i++) {
                if (end >= length) {
                    return 0;
                }
                uint8_t r = request[end++];
                if (!(r & kSwdRead) || (r & kMatchValue)) {
                    end += 4;
                }
            }
            return whole(end);
        }
        case kDapTransferBlock: {
            if (length < 5) {
                return 0;
            }
            bool read = request[4] & kSwdRead;
            return whole(5 + (read ? 0 : GetU16(request + 2) * 4));
        }
        case kDapSwdSequence: {
            if (length < 2) {
                return 0;
            }
            size_t end = 2;
            for (uint8_t i = 0; i < request[1]; i++) {
                if (end >= length) {
                    return 0;
                }
                uint8_t info = request[end++];
                if (!(info & 0x80)) {
                    int bits = (info & 0x3F) == 0 ? 64 : info & 0x3F;
                    end += (bits + 7) / 8;
                }
            }
            return whole(end);
        }
        case kDapQueueCommands:
        case kDapExecuteCommands: {
            if (length < 2) {
                return 0;
            }
            size_t end = 2;
            for (uint8_t i = 0; i < request[1]; i++) {
                // Not nested (as in the reference implementation): each level
                // would recurse, a few bytes each, until the stack overflows.
                // Its length is unknown: takes the rest like an unsupported
                // command (0 would wait for more bytes that never make it whole)
                if (end < length && (request[end] == kDapQueueCommands || request[end] == kDapExecuteCommands)) {
                    return length;
                }
                size_t n = CommandLength(request + end, length - end);
                if (n == 0) {
                    return 0;
                }
                end += n;
            }
            return end;
        }
        default:
            return length;
    }
}

size_t CmsisDap::Process(const uint8_t* request, size_t length, uint8_t* response) {
    if (length == 0) {
        return 0;
    }
    packets_++;
    abort_ = false;
    auto& probe = Probe::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(probe.GetMutex());

    // Probe enumeration (DAP_Info) leaves GDB and RTT alone
    uint8_t command = request[0];
    bool uses_target = command != kDapInfo && command != kDapHostStatus && command != kDapDisconnect;
    if (uses_target) {
        swd_ = probe.BeginExternal(host_);
        if (swd_ == nullptr) {
            if (!refused_) {
                refused_ = true;
                ESP_LOGW(TAG, "%s: refused, the target is in use by %s", Probe::GetHostName(host_),
                         Probe::GetHostName(probe.GetExternalHost()));
            }
            response[0] = command;
            if (command == kDapConnect) {
                response[1] = 0;  // Failed
                return 2;
            }
            response[0] = kDapInvalid;
            return 1;
        }
        refused_ = false;
        // GDB / RTT may have run in between with their own settings
        swd_->SetClock(clock_khz_ != 0 ? clock_khz_ : probe.GetClock());
        swd_->Configure(turnaround_, data_phase_);
    }
    size_t consumed = 0;
    size_t n = Command(request, length, response, packet_size_, &consumed);
    swd_ = nullptr;
    return n;
}

size_t CmsisDap::Command(const uint8_t* request, size_t length, uint8_t* response, size_t capacity,
                         size_t* consumed) {
    // Every command needs at least 2 response bytes; checked per command below
    // against "length" for the request
    uint8_t command = request[0];
    response[0] = command;
    *consumed = 1;
    auto need = [&](size_t bytes) {
        return length >= bytes;
    };

    switch (command) {
        case kDapInfo:
            if (!need(2)) {
                break;
            }
            *consumed = 2;
            return 1 + Info(request[1], response + 1, capacity - 1);

        case kDapHostStatus:
            *consumed = 3;
            response[1] = kDapOk;
            return 2;

        case kDapConnect: {
            if (!need(2)) {
                break;
            }
            *consumed = 2;
            uint8_t port = request[1];
            // 0 = default, 1 = SWD; no JTAG
            if (port == 0 || port == 1) {
                if (!connected_) {
                    ESP_LOGI(TAG, "%s host connected (SWD)", Probe::GetHostName(host_));
                }
                connected_ = true;
                swd_->SetPins(Swd::kPinSwclk | Swd::kPinSwdio, Swd::kPinSwclk | Swd::kPinSwdio);
                response[1] = 1;
            } else {
                response[1] = 0;
            }
            return 2;
        }

        case kDapDisconnect:
            if (connected_) {
                ESP_LOGI(TAG, "%s host disconnected", Probe::GetHostName(host_));
            }
            connected_ = false;
            Probe::GetInstance().EndExternal(host_);
            response[1] = kDapOk;
            return 2;

        case kDapTransferConfigure:
            if (!need(6)) {
                break;
            }
            *consumed = 6;
            idle_cycles_ = request[1];
            wait_retry_ = GetU16(request + 2);
            match_retry_ = GetU16(request + 4);
            response[1] = kDapOk;
            return 2;

        case kDapTransfer:
            return Transfer(request, length, response, capacity, consumed);

        case kDapTransferBlock:
            return TransferBlock(request, length, response, capacity, consumed);

        case kDapTransferAbort:
            // Normally handled by the transport when it arrives; no response
            abort_ = true;
            return 0;

        case kDapWriteAbort: {
            if (!need(6)) {
                break;
            }
            *consumed = 6;
            uint32_t value = GetU32(request + 2);
            response[1] = SwdTransfer(kDpAbortWrite, &value) == kSwdAckOk ? kDapOk : kDapError;
            return 2;
        }

        case kDapDelay:
            if (!need(3)) {
                break;
            }
            *consumed = 3;
            esp_rom_delay_us(GetU16(request + 1));
            response[1] = kDapOk;
            return 2;

        case kDapResetTarget:
            // No device specific reset sequence: hosts use DAP_SWJ_Pins or SYSRESETREQ
            response[1] = kDapOk;
            response[2] = 0;
            return 3;

        case kDapSwjPins: {
            if (!need(7)) {
                break;
            }
            *consumed = 7;
            uint8_t value = request[1];
            uint8_t select = request[2];
            uint32_t wait_us = std::min(GetU32(request + 3), kMaxPinWaitUs);
            swd_->SetPins(value, select);
            if (wait_us > 0) {
                int64_t start = esp_timer_get_time();
                while ((swd_->GetPins() & select) != (value & select) && esp_timer_get_time() - start < wait_us) {
                }
            }
            response[1] = swd_->GetPins();
            return 2;
        }

        case kDapSwjClock: {
            if (!need(5)) {
                break;
            }
            *consumed = 5;
            uint32_t hz = GetU32(request + 1);
            if (hz == 0) {
                response[1] = kDapError;
                return 2;
            }
            clock_khz_ = std::max<uint32_t>(1, hz / 1000);
            swd_->SetClock(clock_khz_);
            response[1] = kDapOk;
            return 2;
        }

        case kDapSwjSequence: {
            if (!need(2)) {
                break;
            }
            int bits = request[1] == 0 ? 256 : request[1];
            size_t bytes = (bits + 7) / 8;
            if (!need(2 + bytes)) {
                break;
            }
            *consumed = 2 + bytes;
            swd_->WriteSequence(request + 2, bits);
            response[1] = kDapOk;
            return 2;
        }

        case kDapSwdConfigure:
            if (!need(2)) {
                break;
            }
            *consumed = 2;
            turnaround_ = (request[1] & 3) + 1;
            data_phase_ = request[1] & 4;
            swd_->Configure(turnaround_, data_phase_);
            response[1] = kDapOk;
            return 2;

        case kDapSwdSequence:
            return SwdSequence(request, length, response, capacity, consumed);

        case kDapExecuteCommands: {
            if (!need(2)) {
                break;
            }
            uint8_t count = request[1];
            size_t in = 2;
            size_t out = 2;
            uint8_t done = 0;
            // Room for the largest fixed response (and the headers of the
            // others, which check the rest themselves)
            while (done < count && in < length && capacity - out >= kMinCommandRoom) {
                if (request[in] == kDapQueueCommands || request[in] == kDapExecuteCommands) {
                    break;  // Not nested, see CommandLength()
                }
                size_t used = 0;
                out += Command(request + in, length - in, response + out, capacity - out, &used);
                in += used;
                done++;
            }
            response[1] = done;
            *consumed = in;
            return out;
        }

        default:
            break;
    }
    // Unknown, unsupported (JTAG, SWO, UART, QueueCommands) or truncated
    response[0] = kDapInvalid;
    return 1;
}

size_t CmsisDap::Info(uint8_t id, uint8_t* response, size_t capacity) {
    // response[0]: length of what follows
    auto string = [&](const char* text) {
        size_t length = std::min({strlen(text) + 1, packet_size_ - 3, capacity - 1});
        memcpy(response + 1, text, length);
        response[length] = '\0';
        response[0] = length;
        return 1 + length;
    };
    switch (id) {
        case 0x01:  // Vendor name
            return string("gdb-server-esp32");
        case 0x02:  // Product name
            return string("CMSIS-DAP");
        case 0x03: {  // Serial number
            uint8_t mac[6] = {0};
            esp_efuse_mac_get_default(mac);
            char serial[13];
            snprintf(serial, sizeof(serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4],
                     mac[5]);
            return string(serial);
        }
        case 0x04:  // CMSIS-DAP protocol version
            return string("2.1.1");
        case 0x09:  // Firmware version
            return string(esp_app_get_description()->version);
        case 0xF0:  // Capabilities: SWD only
            response[0] = 1;
            response[1] = 0x01;
            return 2;
        case 0xFE:  // Packet count
            response[0] = 1;
            response[1] = kPacketCount;
            return 2;
        case 0xFF:  // Packet size
            response[0] = 2;
            response[1] = packet_size_ & 0xFF;
            response[2] = packet_size_ >> 8;
            return 3;
        default:  // Target device / board names, SWO, UART, timer: not provided
            response[0] = 0;
            return 1;
    }
}

uint8_t CmsisDap::SwdTransfer(uint8_t request, uint32_t* data) {
    uint8_t ack;
    uint32_t retry = wait_retry_;
    do {
        ack = swd_->Transfer(request, data);
    } while (ack == kSwdAckWait && retry-- > 0 && !abort_);
    if (ack == kSwdAckOk && idle_cycles_ > 0) {
        swd_->Idle(idle_cycles_);
    }
    return ack;
}

// [0x05, index, count, {request, [data]}...] -> [0x05, count, ack, {data}...]
// AP reads are posted: a read's value comes with the next AP read, or from
// RDBUFF when anything else follows (as in the reference implementation).
size_t CmsisDap::Transfer(const uint8_t* request, size_t length, uint8_t* response, size_t capacity,
                          size_t* consumed) {
    uint8_t count = length >= 3 ? request[2] : 0;
    // Request length, needed by DAP_ExecuteCommands
    size_t end = 3;
    for (uint8_t i = 0; i < count && end < length; i++) {
        uint8_t r = request[end++];
        if (!(r & kSwdRead) || (r & kMatchValue)) {
            end += 4;
        }
    }
    *consumed = std::min(end, length);

    size_t pos = 3;
    size_t out = 3;
    uint8_t done = 0;
    uint8_t ack = 0;
    bool post_read = false;
    bool check_write = false;
    uint32_t data = 0;
    auto put = [&](uint32_t value) {
        if (out + 4 <= capacity) {
            PutU32(response + out, value);
            out += 4;
        }
    };
    auto get = [&](uint32_t* value) {
        if (pos + 4 > length) {
            return false;
        }
        *value = GetU32(request + pos);
        pos += 4;
        return true;
    };

    while (done < count && pos < length) {
        uint8_t r = request[pos++];
        uint8_t swd_request = r & 0x0F;
        if (r & kSwdRead) {
            if (post_read) {
                if ((r & (kSwdAp | kMatchValue)) == kSwdAp) {
                    // Next AP read: returns the previous one
                    ack = SwdTransfer(swd_request, &data);
                } else {
                    post_read = false;
                    ack = SwdTransfer(kDpRdbuffRead, &data);
                }
                if (ack != kSwdAckOk) {
                    break;
                }
                put(data);
            }
            if (r & kMatchValue) {
                uint32_t match = 0;
                if (!get(&match)) {
                    break;
                }
                if (r & kSwdAp) {
                    ack = SwdTransfer(swd_request, nullptr);  // Post the first read
                    if (ack != kSwdAckOk) {
                        break;
                    }
                }
                uint32_t retry = match_retry_;
                do {
                    ack = SwdTransfer(swd_request, &data);
                    if (ack != kSwdAckOk) {
                        break;
                    }
                } while ((data & match_mask_) != match && retry-- > 0 && !abort_);
                if (ack != kSwdAckOk) {
                    break;
                }
                if ((data & match_mask_) != match) {
                    ack |= kMismatch;
                    break;
                }
            } else if (r & kSwdAp) {
                if (!post_read) {
                    ack = SwdTransfer(swd_request, nullptr);
                    if (ack != kSwdAckOk) {
                        break;
                    }
                    post_read = true;
                }
            } else {
                ack = SwdTransfer(swd_request, &data);
                if (ack != kSwdAckOk) {
                    break;
                }
                put(data);
            }
            check_write = false;
        } else {
            if (post_read) {
                ack = SwdTransfer(kDpRdbuffRead, &data);
                if (ack != kSwdAckOk) {
                    break;
                }
                put(data);
                post_read = false;
            }
            if (!get(&data)) {
                break;
            }
            if (r & kMatchMask) {
                match_mask_ = data;
                ack = kSwdAckOk;
            } else {
                ack = SwdTransfer(swd_request, &data);
                if (ack != kSwdAckOk) {
                    break;
                }
                check_write = true;
            }
        }
        done++;
        if (abort_) {
            break;
        }
    }

    // Collect the last posted read, or make sure the last write went through
    if (ack == kSwdAckOk) {
        if (post_read) {
            ack = SwdTransfer(kDpRdbuffRead, &data);
            if (ack == kSwdAckOk) {
                put(data);
            }
        } else if (check_write) {
            ack = SwdTransfer(kDpRdbuffRead, nullptr);
        }
    }
    response[1] = done;
    response[2] = ack;
    return out;
}

// [0x06, index, count (u16), request, {data}...] -> [0x06, count (u16), ack, {data}...]
size_t CmsisDap::TransferBlock(const uint8_t* request, size_t length, uint8_t* response, size_t capacity,
                               size_t* consumed) {
    if (length < 5) {
        *consumed = length;
        response[0] = kDapInvalid;
        return 1;
    }
    uint16_t count = GetU16(request + 2);
    uint8_t r = request[4] & 0x0F;
    bool read = r & kSwdRead;
    *consumed = read ? 5 : std::min<size_t>(5 + count * 4, length);

    size_t out = 4;
    uint16_t done = 0;
    uint8_t ack = 0;
    uint32_t data = 0;
    if (count > 0) {
        if (read) {
            ack = kSwdAckOk;
            if (r & kSwdAp) {
                ack = SwdTransfer(r, nullptr);  // Post the first read
            }
            while (ack == kSwdAckOk && done < count && out + 4 <= capacity && !abort_) {
                // The last AP read's value comes from RDBUFF
                uint8_t this_request = (done + 1 == count && (r & kSwdAp)) ? kDpRdbuffRead : r;
                ack = SwdTransfer(this_request, &data);
                if (ack != kSwdAckOk) {
                    break;
                }
                PutU32(response + out, data);
                out += 4;
                done++;
            }
        } else {
            size_t pos = 5;
            ack = kSwdAckOk;
            while (done < count && pos + 4 <= length && !abort_) {
                data = GetU32(request + pos);
                pos += 4;
                ack = SwdTransfer(r, &data);
                if (ack != kSwdAckOk) {
                    break;
                }
                done++;
            }
            if (ack == kSwdAckOk) {
                ack = SwdTransfer(kDpRdbuffRead, nullptr);  // Last write went through
            }
        }
    }
    response[1] = done & 0xFF;
    response[2] = done >> 8;
    response[3] = ack;
    return out;
}

// [0x1D, count, {info, [data]}...] -> [0x1D, status, {data}...]
// info: bits 0-5 clock cycles (0 = 64), bit 7 input
size_t CmsisDap::SwdSequence(const uint8_t* request, size_t length, uint8_t* response, size_t capacity,
                             size_t* consumed) {
    uint8_t count = length >= 2 ? request[1] : 0;
    size_t pos = 2;
    size_t out = 2;
    uint8_t status = kDapOk;
    for (uint8_t i = 0; i < count; i++) {
        if (pos >= length) {
            status = kDapError;
            break;
        }
        uint8_t info = request[pos++];
        int bits = (info & 0x3F) == 0 ? 64 : info & 0x3F;
        size_t bytes = (bits + 7) / 8;
        if (info & 0x80) {
            if (out + bytes > capacity) {
                status = kDapError;
                break;
            }
            swd_->ReadSequence(response + out, bits);
            out += bytes;
        } else {
            if (pos + bytes > length) {
                status = kDapError;
                break;
            }
            swd_->WriteSequence(request + pos, bits);
            pos += bytes;
        }
    }
    *consumed = pos;
    response[1] = status;
    return out;
}
