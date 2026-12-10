#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// Winsock2 / POSIX ソケットの薄い抽象化層。
// Server（TCP）と DiscoveryResponder（UDP）から OS 固有ヘッダを取り除くために使う。

namespace qvdp::net {

using SocketHandle = uintptr_t;
constexpr SocketHandle kInvalidSocket = ~static_cast<SocketHandle>(0);

// プロセス内で 1 回だけネットワークスタックを初期化する（Windows: WSAStartup、POSIX: no-op）
bool EnsureInit();

// ソケットを閉じる。kInvalidSocket なら no-op
void CloseSocket(SocketHandle sock);

// 送受信を止めてブロック中の recv/send を起こす（ソケット自体は閉じない）
void ShutdownSocket(SocketHandle sock);

// エラーコードがタイムアウトか / accept を続行できる一過性エラーか
bool IsTimeoutError(int err);
bool IsRetryableAcceptError(int err);

// TCP listen ソケットを作成・bind・listen する。失敗時は kInvalidSocket を返し *error に理由を入れる
SocketHandle CreateTcpListenSocket(const std::string& bindAddress, uint16_t port,
                                   std::string* error);

// UDP ソケットを作成・bind する。boundPort が非 null なら実際に bind したポートを入れる
SocketHandle CreateUdpBoundSocket(const std::string& bindAddress, uint16_t port,
                                  uint16_t* boundPort, std::string* error);

// 受信可能になるまで最大 timeoutMs 待つ。>0: 受信可能、0: タイムアウト、<0: エラー（*err に詳細）
int PollReadable(SocketHandle sock, int timeoutMs, int* err);

// TCP クライアントを accept し、タイムアウト・TCP_NODELAY 等を設定して返す。
// 失敗時は kInvalidSocket（*err にエラーコード）
SocketHandle AcceptClient(SocketHandle listenSock, int ioTimeoutMs, std::string* peerIp,
                          uint16_t* peerPort, int* err);

// TCP 送信・受信。>0: バイト数、0: 相手が閉じた、<0: エラー（*err にエラーコード）
int SendBytes(SocketHandle sock, const uint8_t* data, size_t len, int* err);
int RecvBytes(SocketHandle sock, uint8_t* buf, size_t len, int* err);

// UDP 受信・送信（IPv4、アドレスとポートはホストバイトオーダー）
int RecvFromIPv4(SocketHandle sock, uint8_t* buf, size_t len, uint32_t* peerIpHostOrder,
                 uint16_t* peerPortHostOrder, int* err);
bool SendToIPv4(SocketHandle sock, const uint8_t* data, size_t len, uint32_t peerIpHostOrder,
                uint16_t peerPortHostOrder);

}  // namespace qvdp::net
