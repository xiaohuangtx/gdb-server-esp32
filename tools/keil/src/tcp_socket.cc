#include "tcp_socket.h"
#include "i18n.h"
#include "mdns.h"

#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

#ifdef _WIN32
struct WinsockInit {
    WinsockInit() {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
    }
};

void EnsureNetwork() {
    static WinsockInit init;
}

void CloseHandle(SocketHandle fd) {
    closesocket(fd);
}

bool SetBlocking(SocketHandle fd, bool blocking) {
    u_long mode = blocking ? 0 : 1;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
}

bool ConnectInProgress() {
    return WSAGetLastError() == WSAEWOULDBLOCK;
}

int PollOne(SocketHandle fd, short events, int timeout_ms) {
    WSAPOLLFD pfd = {};
    pfd.fd = fd;
    pfd.events = events;
    int n = WSAPoll(&pfd, 1, timeout_ms);
    if (n > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) && !(pfd.revents & events)) {
        return -1;
    }
    return n;
}
#else
void EnsureNetwork() {}

void CloseHandle(SocketHandle fd) {
    close(fd);
}

bool SetBlocking(SocketHandle fd, bool blocking) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    flags = blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK);
    return fcntl(fd, F_SETFL, flags) == 0;
}

bool ConnectInProgress() {
    return errno == EINPROGRESS;
}

int PollOne(SocketHandle fd, short events, int timeout_ms) {
    struct pollfd pfd = {};
    pfd.fd = fd;
    pfd.events = events;
    int n;
    do {
        n = poll(&pfd, 1, timeout_ms);
    } while (n < 0 && errno == EINTR);
    if (n > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) && !(pfd.revents & events)) {
        return -1;
    }
    return n;
}
#endif

// ".local" names: asked for by mDNS first (some Windows PCs do not resolve
// them, others take seconds), then the system's resolver. mDNS answers are
// remembered.
std::mutex cache_mutex;
std::map<std::string, std::string> mdns_cache;  // ".local" name -> IPv4

std::string LocalName(const std::string& host) {
    std::string lower = host;
    for (char& c : lower) {
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    }
    while (!lower.empty() && lower.back() == '.') {
        lower.pop_back();
    }
    return lower.size() > 6 && lower.compare(lower.size() - 6, 6, ".local") == 0 ? lower : std::string();
}

int Resolve(const std::string& host, const std::string& service, const struct addrinfo* hints,
            struct addrinfo** list) {
    std::string lower = LocalName(host);
    if (!lower.empty()) {
        std::string address;
        {
            std::lock_guard<std::mutex> lock(cache_mutex);
            auto it = mdns_cache.find(lower);
            if (it != mdns_cache.end()) {
                address = it->second;
            }
        }
        if (address.empty() && mdns::Resolve(lower, 1500, &address)) {
            std::lock_guard<std::mutex> lock(cache_mutex);
            mdns_cache[lower] = address;
        }
        if (!address.empty() && getaddrinfo(address.c_str(), service.c_str(), hints, list) == 0 && *list != nullptr) {
            return 0;
        }
    }
    return getaddrinfo(host.c_str(), service.c_str(), hints, list) == 0 && *list != nullptr ? 0 : -1;
}

} // namespace

void EnsureNetworkStarted() {
    EnsureNetwork();
}

TcpSocket::~TcpSocket() {
    Close();
}

bool TcpSocket::Connect(const std::string& host, int port, int timeout_ms, std::string* error) {
    Close();
    EnsureNetwork();

    struct addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    struct addrinfo* list = nullptr;
    std::string service = std::to_string(port);
    if (Resolve(host, service, &hints, &list) != 0) {
        *error = i18n::Format(i18n::kErrCannotResolve, {host});
        return false;
    }

    *error = i18n::Format(i18n::kErrCannotConnect, {host + ":" + service});
    for (struct addrinfo* ai = list; ai != nullptr; ai = ai->ai_next) {
        SocketHandle fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd == kInvalid) {
            continue;
        }
        bool ok = false;
        if (SetBlocking(fd, false)) {
            if (connect(fd, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0) {
                ok = true;
            } else if (ConnectInProgress() && PollOne(fd, POLLOUT, timeout_ms) > 0) {
                int so_error = 0;
                socklen_t len = sizeof(so_error);
                ok = getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &len) == 0 &&
                     so_error == 0;
            }
        }
        if (ok && SetBlocking(fd, true)) {
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
            setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&one), sizeof(one));
            fd_ = fd;
            break;
        }
        CloseHandle(fd);
    }
    freeaddrinfo(list);
    if (fd_ == kInvalid) {
        // The debugger may have a new address: ask mDNS again next time
        std::lock_guard<std::mutex> lock(cache_mutex);
        mdns_cache.erase(LocalName(host));
        return false;
    }
    error->clear();
    return true;
}

void TcpSocket::Close() {
    if (fd_ != kInvalid) {
        CloseHandle(fd_);
        fd_ = kInvalid;
    }
}

bool TcpSocket::IsOpen() const {
    return fd_ != kInvalid;
}

bool TcpSocket::SendAll(const void* data, size_t length) {
    const char* p = static_cast<const char*>(data);
    while (length > 0) {
        if (fd_ == kInvalid) {
            return false;
        }
#ifdef _WIN32
        int n = send(fd_, p, static_cast<int>(length), 0);
#else
        ssize_t n = send(fd_, p, length, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
#endif
        if (n <= 0) {
            return false;
        }
        p += n;
        length -= static_cast<size_t>(n);
    }
    return true;
}

int TcpSocket::Receive(void* buffer, size_t length, int timeout_ms) {
    if (fd_ == kInvalid) {
        return -1;
    }
    int ready = PollOne(fd_, POLLIN, timeout_ms);
    if (ready == 0) {
        return 0;
    }
    if (ready < 0) {
        return -1;
    }
#ifdef _WIN32
    int n = recv(fd_, static_cast<char*>(buffer), static_cast<int>(length), 0);
#else
    ssize_t n;
    do {
        n = recv(fd_, buffer, length, 0);
    } while (n < 0 && errno == EINTR);
#endif
    return n > 0 ? static_cast<int>(n) : -1;
}
