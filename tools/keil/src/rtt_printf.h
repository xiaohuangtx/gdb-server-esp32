#ifndef RTT_PRINTF_H
#define RTT_PRINTF_H

#include "tcp_socket.h"

#include <atomic>
#include <functional>
#include <string>
#include <thread>

/**
 * The target's RTT output as text for µVision's Debug (printf) Viewer: drops
 * what the viewer cannot show, i.e. the virtual terminal switches (0xFF and
 * '0'..'9' / 'A'..'F', SEGGER_RTT_SetTerminal) and ANSI escape sequences
 * (RTT_CTRL_TEXT_xxx colours). Keeps its state between pieces, so a sequence
 * may be split across them.
 */
class RttFilter {
public:
    std::string Filter(const char* data, size_t length);

private:
    enum class State { kText, kTerminal, kEscape, kCsi };
    State state_ = State::kText;
};

/**
 * Reads RTT channel 0 from the debugger's RTT port (TCP) on a thread of its
 * own and hands the filtered output to a sink. The debugger takes one RTT
 * client at a time: when another one connects, this connection is closed and
 * not opened again (it would take the RTT back from it).
 */
class RttPrintf {
public:
    // On the reader's thread
    using Sink = std::function<void(const std::string& text)>;
    // RTT closed by the debugger (another client, or the connection was lost)
    using Closed = std::function<void()>;

    RttPrintf() = default;
    ~RttPrintf();
    RttPrintf(const RttPrintf&) = delete;
    RttPrintf& operator=(const RttPrintf&) = delete;

    // Connects (blocking, briefly) and starts reading; false with the reason
    // when it cannot connect
    bool Start(const std::string& host, int port, Sink sink, Closed closed, std::string* error);
    // Ends the reader and waits for it. 'waiting' is called repeatedly while
    // it waits: the sink may wait for the caller's thread (µVision's window).
    void Stop(const std::function<void()>& waiting = nullptr);
    bool IsRunning() const { return thread_.joinable(); }

private:
    void Run();

    TcpSocket socket_;
    RttFilter filter_;
    Sink sink_;
    Closed closed_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> done_{false};
};

#endif // RTT_PRINTF_H
