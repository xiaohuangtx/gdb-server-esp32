#include "gdb_client.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace {

int HexDigit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

bool GdbClient::Connect(const std::string& host, int port, int timeout_ms, std::string* error) {
    rx_.clear();
    no_ack_ = false;
    return socket_.Connect(host, port, timeout_ms, error);
}

void GdbClient::Close() {
    socket_.Close();
    rx_.clear();
}

bool GdbClient::Handshake(bool watch, std::string* features) {
    std::string request = "qSupported:multiprocess-;swbreak+;hwbreak+";
    if (watch) {
        request += ";gdbs-watch+";
    }
    if (!Command(request, features)) {
        return false;
    }
    size_t pos = features->find("PacketSize=");
    if (pos != std::string::npos) {
        size_t size = strtoul(features->c_str() + pos + 11, nullptr, 16);
        if (size >= 256) {
            max_packet_size_ = size;
        }
    }
    if (features->find("QStartNoAckMode+") != std::string::npos) {
        std::string reply;
        if (!Command("QStartNoAckMode", &reply)) {
            return false;
        }
        no_ack_ = reply == "OK";
    }
    return true;
}

bool GdbClient::SendPacket(const std::string& payload) {
    uint8_t sum = 0;
    for (char c : payload) {
        sum = static_cast<uint8_t>(sum + static_cast<uint8_t>(c));
    }
    char trailer[4];
    snprintf(trailer, sizeof(trailer), "#%02x", sum);
    std::string frame;
    frame.reserve(payload.size() + 4);
    frame += '$';
    frame += payload;
    frame += trailer;
    return socket_.SendAll(frame.data(), frame.size());
}

bool GdbClient::SendInterrupt() {
    const char ctrl_c = 0x03;
    return socket_.SendAll(&ctrl_c, 1);
}

bool GdbClient::TakePacket(std::string* payload) {
    while (true) {
        size_t start = rx_.find('$');
        if (start == std::string::npos) {
            rx_.clear();  // Acks and noise only
            return false;
        }
        size_t hash = rx_.find('#', start + 1);
        if (hash == std::string::npos || hash + 2 >= rx_.size()) {
            rx_.erase(0, start);
            return false;
        }
        std::string body = rx_.substr(start + 1, hash - start - 1);
        int high = HexDigit(rx_[hash + 1]);
        int low = HexDigit(rx_[hash + 2]);
        rx_.erase(0, hash + 3);
        uint8_t sum = 0;
        for (char c : body) {
            sum = static_cast<uint8_t>(sum + static_cast<uint8_t>(c));
        }
        if (!no_ack_) {
            bool good = high >= 0 && low >= 0 && sum == ((high << 4) | low);
            socket_.SendAll(good ? "+" : "-", 1);
            if (!good) {
                continue;  // The server sends it again
            }
        }
        // Run-length encoding: "X*n" repeats X (n - 29) more times
        std::string expanded;
        expanded.reserve(body.size());
        for (size_t i = 0; i < body.size(); i++) {
            if (body[i] == '*' && i + 1 < body.size() && !expanded.empty()) {
                int repeat = static_cast<uint8_t>(body[++i]) - 29;
                expanded.append(repeat > 0 ? repeat : 0, expanded.back());
            } else {
                expanded += body[i];
            }
        }
        *payload = std::move(expanded);
        return true;
    }
}

GdbClient::Result GdbClient::ReadPacket(std::string* payload, int timeout_ms) {
    int64_t deadline = NowMs() + timeout_ms;
    while (true) {
        while (TakePacket(payload)) {
            // Console output: "O" + hex text. A lone "OK" is a reply.
            if (payload->size() > 1 && (*payload)[0] == 'O' && *payload != "OK") {
                std::string text;
                if (HexDecode(payload->substr(1), &text)) {
                    if (output_) {
                        output_(text);
                    }
                    continue;
                }
            }
            return Result::kPacket;
        }
        int64_t left = deadline - NowMs();
        if (left <= 0) {
            return Result::kTimeout;
        }
        char buffer[4096];
        int n = socket_.Receive(buffer, sizeof(buffer), static_cast<int>(left));
        if (n < 0) {
            socket_.Close();
            return Result::kError;
        }
        rx_.append(buffer, static_cast<size_t>(n));
    }
}

bool GdbClient::Command(const std::string& payload, std::string* reply, int timeout_ms) {
    timed_out_ = false;
    if (!SendPacket(payload)) {
        socket_.Close();
        return false;
    }
    switch (ReadPacket(reply, timeout_ms > 0 ? timeout_ms : reply_timeout_ms_)) {
        case Result::kPacket:
            return true;
        case Result::kTimeout:
            timed_out_ = true;
            Close();
            return false;
        case Result::kError:
            break;
    }
    return false;
}

void GdbClient::AppendEscaped(std::string* out, const uint8_t* data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        char c = static_cast<char>(data[i]);
        if (c == '$' || c == '#' || c == '}' || c == '*') {
            *out += '}';
            *out += static_cast<char>(c ^ 0x20);
        } else {
            *out += c;
        }
    }
}

std::string GdbClient::Unescape(const std::string& data) {
    std::string out;
    out.reserve(data.size());
    for (size_t i = 0; i < data.size(); i++) {
        if (data[i] == '}' && i + 1 < data.size()) {
            out += static_cast<char>(data[++i] ^ 0x20);
        } else {
            out += data[i];
        }
    }
    return out;
}

std::string GdbClient::HexEncode(const uint8_t* data, size_t length) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(length * 2);
    for (size_t i = 0; i < length; i++) {
        out += kDigits[data[i] >> 4];
        out += kDigits[data[i] & 0x0F];
    }
    return out;
}

std::string GdbClient::HexEncode(const std::string& text) {
    return HexEncode(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

bool GdbClient::HexDecode(const std::string& hex, std::string* out) {
    if (hex.size() % 2 != 0) {
        return false;
    }
    out->clear();
    out->reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int high = HexDigit(hex[i]);
        int low = HexDigit(hex[i + 1]);
        if (high < 0 || low < 0) {
            return false;
        }
        *out += static_cast<char>((high << 4) | low);
    }
    return true;
}
