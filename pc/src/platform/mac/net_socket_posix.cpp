#include "platform/net_socket.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace qvdp::net {
namespace {

int ToFd(SocketHandle sock) {
    return sock == kInvalidSocket ? -1 : static_cast<int>(sock);
}

SocketHandle FromFd(int fd) {
    return fd < 0 ? kInvalidSocket : static_cast<SocketHandle>(fd);
}

void SuppressSigPipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

}  // namespace

bool EnsureInit() { return true; }

void CloseSocket(SocketHandle sock) {
    const int fd = ToFd(sock);
    if (fd >= 0) {
        close(fd);
    }
}

void ShutdownSocket(SocketHandle sock) {
    const int fd = ToFd(sock);
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
}

bool IsTimeoutError(int err) {
    return err == EAGAIN || err == EWOULDBLOCK || err == ETIMEDOUT;
}

bool IsRetryableAcceptError(int err) {
    switch (err) {
        case ECONNABORTED:
        case ECONNRESET:
        case EINTR:
        case EAGAIN:
        case EWOULDBLOCK:
        case EMFILE:
        case ENFILE:
        case ENOBUFS:
        case ENOMEM:
        case ETIMEDOUT:
        case ENETDOWN:
            return true;
        default:
            return false;
    }
}

SocketHandle CreateTcpListenSocket(const std::string& bindAddress, uint16_t port,
                                   std::string* error) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, bindAddress.c_str(), &addr.sin_addr) != 1) {
        *error = "invalid bind address: " + bindAddress;
        return kInvalidSocket;
    }

    const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        *error = "socket failed: " + std::string(std::strerror(errno));
        return kInvalidSocket;
    }

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    SuppressSigPipe(fd);

    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        *error = "bind failed on " + bindAddress + ":" + std::to_string(port) + ": " +
                 std::strerror(errno);
        close(fd);
        return kInvalidSocket;
    }

    if (listen(fd, 1) != 0) {
        *error = "listen failed: " + std::string(std::strerror(errno));
        close(fd);
        return kInvalidSocket;
    }

    return FromFd(fd);
}

SocketHandle CreateUdpBoundSocket(const std::string& bindAddress, uint16_t port,
                                  uint16_t* boundPort, std::string* error) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, bindAddress.c_str(), &addr.sin_addr) != 1) {
        *error = "invalid bind address: " + bindAddress;
        return kInvalidSocket;
    }

    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        *error = "socket failed: " + std::string(std::strerror(errno));
        return kInvalidSocket;
    }

    // UDP は TIME_WAIT がないため SO_REUSEADDR を付けずポート排他を保つ
    SuppressSigPipe(fd);

    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        *error = "bind failed: " + std::string(std::strerror(errno));
        close(fd);
        return kInvalidSocket;
    }

    if (boundPort != nullptr) {
        sockaddr_in bound{};
        socklen_t boundLen = sizeof(bound);
        if (getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0) {
            *boundPort = ntohs(bound.sin_port);
        } else {
            *boundPort = port;
        }
    }

    return FromFd(fd);
}

int PollReadable(SocketHandle sock, int timeoutMs, int* err) {
    if (err != nullptr) {
        *err = 0;
    }
    const int fd = ToFd(sock);
    if (fd < 0) {
        if (err != nullptr) {
            *err = EBADF;
        }
        return -1;
    }
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int clampedTimeout = std::max(0, timeoutMs);
    const int ready = poll(&pfd, 1, clampedTimeout);
    if (ready < 0) {
        if (errno == EINTR) {
            return 0;
        }
        if (err != nullptr) {
            *err = errno;
        }
        return -1;
    }
    if (ready > 0 && (pfd.revents & POLLNVAL) != 0) {
        if (err != nullptr) {
            *err = EBADF;
        }
        return -1;
    }
    return ready;
}

SocketHandle AcceptClient(SocketHandle listenSock, int ioTimeoutMs, std::string* peerIp,
                          uint16_t* peerPort, int* err) {
    if (err != nullptr) {
        *err = 0;
    }
    sockaddr_in peer{};
    socklen_t peerLen = sizeof(peer);
    int client = -1;
    do {
        client = accept(ToFd(listenSock), reinterpret_cast<sockaddr*>(&peer), &peerLen);
    } while (client < 0 && errno == EINTR);
    if (client < 0) {
        if (err != nullptr) {
            *err = errno;
        }
        return kInvalidSocket;
    }

    int one = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    SuppressSigPipe(client);

    const int safeTimeoutMs = std::max(0, ioTimeoutMs);
    timeval tv{};
    tv.tv_sec = safeTimeoutMs / 1000;
    tv.tv_usec = (safeTimeoutMs % 1000) * 1000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (peerIp != nullptr) {
        char ipBuf[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &peer.sin_addr, ipBuf, sizeof(ipBuf));
        *peerIp = ipBuf;
    }
    if (peerPort != nullptr) {
        *peerPort = ntohs(peer.sin_port);
    }

    return FromFd(client);
}

int SendBytes(SocketHandle sock, const uint8_t* data, size_t len, int* err) {
    if (err != nullptr) {
        *err = 0;
    }
    const size_t chunk = std::min<size_t>(len, 1024 * 1024);
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    ssize_t n = 0;
    do {
        n = send(ToFd(sock), data, chunk, flags);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && err != nullptr) {
        *err = errno;
    }
    return static_cast<int>(n);
}

int RecvBytes(SocketHandle sock, uint8_t* buf, size_t len, int* err) {
    if (err != nullptr) {
        *err = 0;
    }
    const size_t chunk = std::min<size_t>(len, 64 * 1024);
    ssize_t n = 0;
    do {
        n = recv(ToFd(sock), buf, chunk, 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && err != nullptr) {
        *err = errno;
    }
    return static_cast<int>(n);
}

int RecvFromIPv4(SocketHandle sock, uint8_t* buf, size_t len, uint32_t* peerIpHostOrder,
                 uint16_t* peerPortHostOrder, int* err) {
    if (err != nullptr) {
        *err = 0;
    }
    sockaddr_in peer{};
    socklen_t peerLen = sizeof(peer);
    ssize_t n = 0;
    do {
        n = recvfrom(ToFd(sock), buf, len, 0, reinterpret_cast<sockaddr*>(&peer), &peerLen);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        if (err != nullptr) {
            *err = errno;
        }
        return -1;
    }
    if (peer.sin_family != AF_INET || peer.sin_port == 0) {
        return -1;
    }
    if (peerIpHostOrder != nullptr) {
        *peerIpHostOrder = ntohl(peer.sin_addr.s_addr);
    }
    if (peerPortHostOrder != nullptr) {
        *peerPortHostOrder = ntohs(peer.sin_port);
    }
    return static_cast<int>(n);
}

bool SendToIPv4(SocketHandle sock, const uint8_t* data, size_t len, uint32_t peerIpHostOrder,
                uint16_t peerPortHostOrder) {
    sockaddr_in peer{};
    peer.sin_family = AF_INET;
    peer.sin_addr.s_addr = htonl(peerIpHostOrder);
    peer.sin_port = htons(peerPortHostOrder);
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    ssize_t n = 0;
    do {
        n = sendto(ToFd(sock), data, len, flags, reinterpret_cast<sockaddr*>(&peer), sizeof(peer));
    } while (n < 0 && errno == EINTR);
    return n == static_cast<ssize_t>(len);
}

}  // namespace qvdp::net
