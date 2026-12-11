#include "gdb_connection.h"
#include "encoding.h"
#include "wifi_service.h"

#include <esp_log.h>
#include <lwip/sockets.h>

#include <cerrno>

#define TAG "GdbConnection"

// Once a packet has started, the rest must follow within this time
static constexpr int kPacketTimeoutMs = 5000;
static constexpr int kAckTimeoutMs = 2000;
static constexpr int kMaxResends = 3;

int GdbConnection::ReadByte(int timeout_ms) {
    if (failed_) {
        return -2;
    }
    if (buffer_pos_ < buffer_len_) {
        return buffer_[buffer_pos_++];
    }
    if (timeout_ms >= 0) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd_, &fds);
        struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
        int ret = select(fd_ + 1, &fds, nullptr, nullptr, &tv);
        if (ret == 0) {
            return -1;
        }
        if (ret < 0) {
            return -2;
        }
    }
    int n = recv(fd_, buffer_, sizeof(buffer_), 0);
    if (n <= 0) {
        return -2;
    }
    WifiService::GetInstance().NoteActivity();
    buffer_pos_ = 1;
    buffer_len_ = n;
    return buffer_[0];
}

bool GdbConnection::WriteAll(const char* data, size_t length) {
    if (failed_) {
        return false;
    }
    WifiService::GetInstance().NoteActivity();
    while (length > 0) {
        int n = send(fd_, data, length, 0);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                ESP_LOGW(TAG, "Client stopped taking data, closing");
            }
            // Replies whose result is not checked must not each wait again
            failed_ = true;
            return false;
        }
        data += n;
        length -= n;
    }
    return true;
}

GdbConnection::Event GdbConnection::Read(std::string& payload, int timeout_ms) {
    while (true) {
        int c = ReadByte(timeout_ms);
        if (c == -1) {
            return Event::kTimeout;
        }
        if (c == -2) {
            return Event::kClosed;
        }
        if (c == 0x03) {
            return Event::kInterrupt;
        }
        if (c != '$') {
            continue;  // Acks, noise
        }

        payload.clear();
        uint8_t sum = 0;
        bool overflow = false;
        while (true) {
            c = ReadByte(kPacketTimeoutMs);
            if (c < 0) {
                return Event::kClosed;
            }
            if (c == '#') {
                break;
            }
            sum += c;
            if (payload.size() < kMaxPacketSize + 64) {
                payload += (char)c;
            } else {
                overflow = true;
            }
        }
        int high = ReadByte(kPacketTimeoutMs);
        int low = ReadByte(kPacketTimeoutMs);
        if (high < 0 || low < 0) {
            return Event::kClosed;
        }
        bool valid = HexDigit(high) >= 0 && HexDigit(low) >= 0 && (HexDigit(high) << 4 | HexDigit(low)) == sum;
        if (no_ack_) {
            if (overflow) {
                ESP_LOGW(TAG, "Packet too long, dropped");
                continue;
            }
            return Event::kPacket;
        }
        if (!valid || overflow) {
            ESP_LOGW(TAG, "%s, asking for it again", overflow ? "Packet too long" : "Bad checksum");
            if (!WriteAll("-", 1)) {
                return Event::kClosed;
            }
            continue;
        }
        if (!WriteAll("+", 1)) {
            return Event::kClosed;
        }
        return Event::kPacket;
    }
}

bool GdbConnection::Send(const std::string& payload) {
    uint8_t sum = 0;
    for (char c : payload) {
        sum += (uint8_t)c;
    }
    char trailer[4];
    snprintf(trailer, sizeof(trailer), "#%02x", sum);
    std::string packet;
    packet.reserve(payload.size() + 4);
    packet += '$';
    packet += payload;
    packet += trailer;

    for (int attempt = 0; attempt <= kMaxResends; attempt++) {
        if (!WriteAll(packet.data(), packet.size())) {
            return false;
        }
        if (no_ack_) {
            return true;
        }
        while (true) {
            int c = ReadByte(kAckTimeoutMs);
            if (c == '+') {
                return true;
            }
            if (c == '-' || c == -1) {
                break;  // Send again
            }
            if (c == -2) {
                return false;
            }
            // Anything else (e.g. an interrupt racing the reply) is dropped
        }
    }
    ESP_LOGW(TAG, "Reply not acknowledged");
    return false;
}

void GdbConnection::Unescape(std::string& data, size_t from) {
    size_t out = from;
    for (size_t i = from; i < data.size(); i++) {
        if (data[i] == '}' && i + 1 < data.size()) {
            data[out++] = data[++i] ^ 0x20;
        } else {
            data[out++] = data[i];
        }
    }
    data.resize(out);
}

std::string GdbConnection::Escape(const char* data, size_t length) {
    std::string out;
    out.reserve(length);
    for (size_t i = 0; i < length; i++) {
        char c = data[i];
        if (c == '#' || c == '$' || c == '}' || c == '*') {
            out += '}';
            out += (char)(c ^ 0x20);
        } else {
            out += c;
        }
    }
    return out;
}
