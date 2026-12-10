#ifndef GDB_CLIENT_H
#define GDB_CLIENT_H

#include "tcp_socket.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

/**
 * Client side of the GDB remote serial protocol over TCP.
 *
 * Console output ("O" packets) that arrives before a reply goes to the
 * output handler instead of being returned as the reply.
 */
class GdbClient {
public:
    enum class Result { kPacket, kTimeout, kError };

    // How long a reply may take by default (ms)
    static constexpr int kReplyTimeoutMs = 5000;

    bool Connect(const std::string& host, int port, int timeout_ms, std::string* error);
    void Close();
    bool IsOpen() const { return socket_.IsOpen(); }

    // qSupported (with "gdbs-watch+" for a watch connection) and no-ack mode.
    // The server's qSupported reply goes to *features.
    bool Handshake(bool watch, std::string* features);

    bool SendPacket(const std::string& payload);
    // Waits for the next packet other than console output
    Result ReadPacket(std::string* payload, int timeout_ms);
    // Sends a packet and waits for its reply (timeout_ms 0: the reply
    // timeout). No reply in time closes the connection: a late reply would
    // otherwise be taken for the next command's.
    bool Command(const std::string& payload, std::string* reply, int timeout_ms = 0);
    // The last Command failed for want of a reply in time
    bool TimedOut() const { return timed_out_; }
    void SetReplyTimeout(int timeout_ms) { reply_timeout_ms_ = timeout_ms; }
    // Ctrl-C: stops a running target; the stop reply follows
    bool SendInterrupt();

    void SetOutputHandler(std::function<void(const std::string&)> handler) { output_ = std::move(handler); }
    // Largest packet the server accepts (from qSupported PacketSize)
    size_t GetMaxPacketSize() const { return max_packet_size_; }

    // Escapes binary data for X / vFlashWrite packets
    static void AppendEscaped(std::string* out, const uint8_t* data, size_t length);
    // Undoes the escaping of binary replies (qXfer)
    static std::string Unescape(const std::string& data);
    static std::string HexEncode(const uint8_t* data, size_t length);
    static std::string HexEncode(const std::string& text);
    // false when the text is not an even number of hex digits
    static bool HexDecode(const std::string& hex, std::string* out);

private:
    // One packet from rx_, if it holds a complete one
    bool TakePacket(std::string* payload);

    TcpSocket socket_;
    std::string rx_;
    bool no_ack_ = false;
    bool timed_out_ = false;
    int reply_timeout_ms_ = kReplyTimeoutMs;
    size_t max_packet_size_ = 1024;
    std::function<void(const std::string&)> output_;
};

#endif // GDB_CLIENT_H
