#ifndef TCP_LISTENER_H
#define TCP_LISTENER_H

#include <string>

// Non-blocking listening socket on every interface, IPv4 and IPv6 (dual
// stack: mDNS answers with both addresses, and clients may pick either).
// -1 on failure.
int OpenTcpListener(int port);

// Accepts a pending connection: a blocking socket, or -1 if there is none.
// peer: the client address ("192.168.1.10", or an IPv6 address).
int AcceptTcpClient(int listen_fd, std::string* peer);

#endif // TCP_LISTENER_H
