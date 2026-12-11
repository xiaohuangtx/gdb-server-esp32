#ifndef TCP_SOCKET_H
#define TCP_SOCKET_H

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
using SocketHandle = SOCKET;
#else
using SocketHandle = int;
#endif

struct addrinfo;

// Winsock needs starting once (nothing elsewhere)
void EnsureNetworkStarted();

/**
 * Blocking TCP client socket with timeouts, on Winsock and POSIX alike.
 */
class TcpSocket {
public:
    TcpSocket() = default;
    ~TcpSocket();
    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    // Tries every address the host resolves to (IPv4 and IPv6). ".local"
    // names the system cannot resolve are asked for by mDNS.
    bool Connect(const std::string& host, int port, int timeout_ms, std::string* error);
    void Close();
    bool IsOpen() const;

    bool SendAll(const void* data, size_t length);
    // Bytes read (> 0), 0 on timeout, -1 when the connection failed or closed
    int Receive(void* buffer, size_t length, int timeout_ms);

private:
    // Tries each address; fd_ set on success
    bool ConnectTo(const struct addrinfo* list, int timeout_ms);
    SocketHandle fd_ = kInvalid;

#ifdef _WIN32
    static constexpr SocketHandle kInvalid = INVALID_SOCKET;
#else
    static constexpr SocketHandle kInvalid = -1;
#endif
};

#endif // TCP_SOCKET_H
