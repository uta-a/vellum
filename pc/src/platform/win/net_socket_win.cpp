#include "platform/net_socket.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>

#include <algorithm>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace qvdp::net {
namespace {

struct WinsockInit {
    WinsockInit() {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~WinsockInit() {
        if (ok) {
            WSACleanup();
        }
    }
    bool ok = false;
};

SOCKET ToNative(SocketHandle sock) {
    return sock == kInvalidSocket ? INVALID_SOCKET : static_cast<SOCKET>(sock);
}

SocketHandle FromNative(SOCKET sock) {
    return sock == INVALID_SOCKET ? kInvalidSocket : static_cast<SocketHandle>(sock);
}

}  // namespace

bool EnsureInit() {
    static WinsockInit init;
    return init.ok;
}

void CloseSocket(SocketHandle sock) {
    if (sock != kInvalidSocket) {
        closesocket(ToNative(sock));
    }
}

void ShutdownSocket(SocketHandle sock) {
    if (sock != kInvalidSocket) {
        shutdown(ToNative(sock), SD_BOTH);
    }
}

bool IsTimeoutError(int err) { return err == WSAETIMEDOUT; }

bool IsRetryableAcceptError(int err) {
    switch (err) {
        case WSAECONNRESET:
        case WSAECONNABORTED:
        case WSAEMFILE:
        case WSAENOBUFS:
        case WSAEINTR:
        case WSAEWOULDBLOCK:
        case WSAETIMEDOUT:
        case WSAENETDOWN:
            return true;
        default:
            return false;
    }
}

SocketHandle CreateTcpListenSocket(const std::string& bindAddress, uint16_t port,
                                   std::string* error) {
    if (!EnsureInit()) {
        *error = "WSAStartup failed";
        return kInvalidSocket;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, bindAddress.c_str(), &addr.sin_addr) != 1) {
        *error = "invalid bind address: " + bindAddress;
        return kInvalidSocket;
    }

    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        *error = "socket failed: " + std::to_string(WSAGetLastError());
        return kInvalidSocket;
    }

    // 他プロセスに同じポートを奪われないよう排他指定にする
    BOOL exclusive = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
               sizeof(exclusive));

    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        *error = "bind failed on " + bindAddress + ":" + std::to_string(port) + ": " +
                 std::to_string(WSAGetLastError());
        closesocket(s);
        return kInvalidSocket;
    }

    if (listen(s, 1) == SOCKET_ERROR) {
        *error = "listen failed: " + std::to_string(WSAGetLastError());
        closesocket(s);
        return kInvalidSocket;
    }

    return FromNative(s);
}

SocketHandle CreateUdpBoundSocket(const std::string& bindAddress, uint16_t port,
                                  uint16_t* boundPort, std::string* error) {
    if (!EnsureInit()) {
        *error = "WSAStartup failed";
        return kInvalidSocket;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, bindAddress.c_str(), &addr.sin_addr) != 1) {
        *error = "invalid bind address: " + bindAddress;
        return kInvalidSocket;
    }

    const SOCKET udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp == INVALID_SOCKET) {
        *error = "socket failed: " + std::to_string(WSAGetLastError());
        return kInvalidSocket;
    }

    BOOL exclusive = TRUE;
    setsockopt(udp, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
               sizeof(exclusive));

    // ICMP port unreachable を受けた次の recvfrom が WSAECONNRESET で失敗するのを抑止する
    BOOL reportReset = FALSE;
    DWORD returned = 0;
    WSAIoctl(udp, SIO_UDP_CONNRESET, &reportReset, sizeof(reportReset), nullptr, 0, &returned,
             nullptr, nullptr);

    if (bind(udp, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        *error = "bind failed: " + std::to_string(WSAGetLastError());
        closesocket(udp);
        return kInvalidSocket;
    }

    if (boundPort != nullptr) {
        sockaddr_in bound{};
        int boundLength = sizeof(bound);
        if (getsockname(udp, reinterpret_cast<sockaddr*>(&bound), &boundLength) == 0) {
            *boundPort = ntohs(bound.sin_port);
        } else {
            *boundPort = port;
        }
    }

    return FromNative(udp);
}

int PollReadable(SocketHandle sock, int timeoutMs, int* err) {
    if (err != nullptr) {
        *err = 0;
    }
    const SOCKET s = ToNative(sock);
    if (s == INVALID_SOCKET) {
        if (err != nullptr) {
            *err = WSAENOTSOCK;
        }
        return -1;
    }
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(s, &readSet);
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    const int ready = select(0, &readSet, nullptr, nullptr, &tv);
    if (ready == SOCKET_ERROR) {
        if (err != nullptr) {
            *err = WSAGetLastError();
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
    int peerLen = sizeof(peer);
    const SOCKET client = accept(ToNative(listenSock), reinterpret_cast<sockaddr*>(&peer), &peerLen);
    if (client == INVALID_SOCKET) {
        if (err != nullptr) {
            *err = WSAGetLastError();
        }
        return kInvalidSocket;
    }

    BOOL nodelay = TRUE;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay),
               sizeof(nodelay));

    const DWORD timeout = static_cast<DWORD>(ioTimeoutMs);
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
               sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout),
               sizeof(timeout));

    if (peerIp != nullptr) {
        char ipBuf[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &peer.sin_addr, ipBuf, sizeof(ipBuf));
        *peerIp = ipBuf;
    }
    if (peerPort != nullptr) {
        *peerPort = ntohs(peer.sin_port);
    }

    return FromNative(client);
}

int SendBytes(SocketHandle sock, const uint8_t* data, size_t len, int* err) {
    if (err != nullptr) {
        *err = 0;
    }
    const int chunk = static_cast<int>(std::min<size_t>(len, 1024 * 1024));
    const int n = send(ToNative(sock), reinterpret_cast<const char*>(data), chunk, 0);
    if (n < 0 && err != nullptr) {
        *err = WSAGetLastError();
    }
    return n;
}

int RecvBytes(SocketHandle sock, uint8_t* buf, size_t len, int* err) {
    if (err != nullptr) {
        *err = 0;
    }
    const int chunk = static_cast<int>(std::min<size_t>(len, 64 * 1024));
    const int n = recv(ToNative(sock), reinterpret_cast<char*>(buf), chunk, 0);
    if (n < 0 && err != nullptr) {
        *err = WSAGetLastError();
    }
    return n;
}

int RecvFromIPv4(SocketHandle sock, uint8_t* buf, size_t len, uint32_t* peerIpHostOrder,
                 uint16_t* peerPortHostOrder, int* err) {
    if (err != nullptr) {
        *err = 0;
    }
    sockaddr_in peer{};
    int peerLen = sizeof(peer);
    const int n = recvfrom(ToNative(sock), reinterpret_cast<char*>(buf), static_cast<int>(len), 0,
                           reinterpret_cast<sockaddr*>(&peer), &peerLen);
    if (n < 0) {
        if (err != nullptr) {
            *err = WSAGetLastError();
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
    return n;
}

bool SendToIPv4(SocketHandle sock, const uint8_t* data, size_t len, uint32_t peerIpHostOrder,
                uint16_t peerPortHostOrder) {
    sockaddr_in peer{};
    peer.sin_family = AF_INET;
    peer.sin_addr.s_addr = htonl(peerIpHostOrder);
    peer.sin_port = htons(peerPortHostOrder);
    const int n = sendto(ToNative(sock), reinterpret_cast<const char*>(data), static_cast<int>(len),
                         0, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
    return n == static_cast<int>(len);
}

}  // namespace qvdp::net
