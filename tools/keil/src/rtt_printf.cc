#include "rtt_printf.h"

#include <chrono>

namespace {

constexpr int kConnectTimeoutMs = 3000;
constexpr int kReceiveTimeoutMs = 100;  // How soon the reader sees Stop

} // namespace

std::string RttFilter::Filter(const char* data, size_t length) {
    std::string out;
    out.reserve(length);
    for (size_t i = 0; i < length; i++) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (state_ == State::kCsi) {
            // Parameters and intermediates (0x20..0x3F) up to the final byte
            // (0x40..0x7E); anything else ends it and is taken as text
            if (c >= 0x20 && c <= 0x3F) {
                continue;
            }
            state_ = State::kText;
            if (c >= 0x40 && c <= 0x7E) {
                continue;
            }
        }
        switch (state_) {
            case State::kText:
                if (c == 0xFF) {
                    state_ = State::kTerminal;
                } else if (c == 0x1B) {
                    state_ = State::kEscape;
                } else {
                    out += static_cast<char>(c);
                }
                break;
            case State::kTerminal:  // The terminal number: dropped with the 0xFF
                state_ = State::kText;
                break;
            case State::kEscape:
                // ESC [ ... starts a control sequence; any other ESC x is dropped whole
                state_ = c == '[' ? State::kCsi : State::kText;
                break;
            case State::kCsi:  // Handled above
                break;
        }
    }
    return out;
}

RttPrintf::~RttPrintf() {
    Stop();
}

bool RttPrintf::Start(const std::string& host, int port, Sink sink, Closed closed, std::string* error) {
    Stop();
    if (!socket_.Connect(host, port, kConnectTimeoutMs, error)) {
        return false;
    }
    filter_ = RttFilter();
    sink_ = std::move(sink);
    closed_ = std::move(closed);
    stop_ = false;
    done_ = false;
    thread_ = std::thread([this]() { Run(); });
    return true;
}

void RttPrintf::Stop(const std::function<void()>& waiting) {
    if (!thread_.joinable()) {
        return;
    }
    stop_ = true;
    while (!done_) {
        if (waiting) {
            waiting();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    thread_.join();
    socket_.Close();
}

void RttPrintf::Run() {
    char buffer[4096];
    while (!stop_) {
        int n = socket_.Receive(buffer, sizeof(buffer), kReceiveTimeoutMs);
        if (n < 0) {
            if (!stop_ && closed_) {
                closed_();
            }
            break;
        }
        if (n > 0) {
            std::string text = filter_.Filter(buffer, static_cast<size_t>(n));
            if (!text.empty() && !stop_ && sink_) {
                sink_(text);
            }
        }
    }
    done_ = true;
}
