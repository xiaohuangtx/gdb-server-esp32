#ifndef GDB_CONNECTION_H
#define GDB_CONNECTION_H

#include <cstddef>
#include <cstdint>
#include <string>

/**
 * Framing of the GDB remote serial protocol on a TCP socket:
 * "$<payload>#<checksum>", the +/- acknowledgements until no-ack mode is
 * on, and the out-of-band interrupt (0x03) GDB sends for Ctrl-C.
 */
class GdbConnection {
public:
    // Largest payload GDB may send (advertised as PacketSize)
    static constexpr size_t kMaxPacketSize = 4096;

    enum class Event { kPacket, kInterrupt, kTimeout, kClosed };

    explicit GdbConnection(int fd) : fd_(fd) {}

    // timeout_ms < 0 waits forever. The payload is left as received: binary
    // data (X, vFlashWrite) still has its escapes, see Unescape.
    Event Read(std::string& payload, int timeout_ms);
    bool Send(const std::string& payload);
    // Turned on after answering QStartNoAckMode
    void SetNoAck(bool no_ack) { no_ack_ = no_ack; }
    int GetFd() const { return fd_; }
    // Received bytes not read yet, or a send failed: select() on the socket
    // will not show them, Read reports them (the failure as kClosed)
    bool HasBufferedData() const { return failed_ || buffer_pos_ < buffer_len_; }

    // "}" x  ->  x ^ 0x20, in place
    static void Unescape(std::string& data, size_t from);
    // For binary data in replies (qXfer)
    static std::string Escape(const char* data, size_t length);

private:
    // -1 timeout, -2 closed / error
    int ReadByte(int timeout_ms);
    bool WriteAll(const char* data, size_t length);

    int fd_;
    bool no_ack_ = false;
    // A send failed (timed out): the connection is done, the session is closed
    bool failed_ = false;
    uint8_t buffer_[512];
    size_t buffer_pos_ = 0;
    size_t buffer_len_ = 0;
};

#endif // GDB_CONNECTION_H
