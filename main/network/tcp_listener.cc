#include "tcp_listener.h"

#include <fcntl.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>

#include <cstring>

int OpenTcpListener(int port) {
#if CONFIG_LWIP_IPV6
    int fd = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in6 addr = {};
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_any;  // Also accepts IPv4 (IPV6_V6ONLY is off)
    addr.sin6_port = htons(port);
#else
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
#endif
    if (fd < 0) {
        return -1;
    }
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(fd, 1) < 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}

static std::string AddressText(const struct sockaddr_storage& addr) {
    char text[48] = "";
    if (addr.ss_family == AF_INET) {
        inet_ntoa_r(((struct sockaddr_in*)&addr)->sin_addr, text, sizeof(text));
#if CONFIG_LWIP_IPV6
    } else if (addr.ss_family == AF_INET6) {
        auto* in6 = &((struct sockaddr_in6*)&addr)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(in6)) {
            struct in_addr in4;
            memcpy(&in4, &in6->s6_addr[12], 4);
            inet_ntoa_r(in4, text, sizeof(text));
        } else {
            inet6_ntoa_r(*in6, text, sizeof(text));
        }
#endif
    }
    return text;
}

int AcceptTcpClient(int listen_fd, std::string* peer) {
    struct sockaddr_storage addr = {};
    socklen_t addr_length = sizeof(addr);
    int fd = accept(listen_fd, (struct sockaddr*)&addr, &addr_length);
    if (fd < 0) {
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);
    *peer = AddressText(addr);
    return fd;
}

std::string GetPeerAddress(int fd) {
    struct sockaddr_storage addr = {};
    socklen_t addr_length = sizeof(addr);
    if (getpeername(fd, (struct sockaddr*)&addr, &addr_length) != 0) {
        return "";
    }
    return AddressText(addr);
}
