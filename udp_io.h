#ifndef LAB3_UDP_IO_H
#define LAB3_UDP_IO_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Winsock2 must precede windows.h to avoid the old Winsock declarations.
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

namespace lab3 {

#ifdef _WIN32
// Windows 原生 Socket 句柄的类型别名，不是自定义网络框架；POSIX 分支使用整数描述符。
using UdpSocket = SOCKET;
inline constexpr UdpSocket kInvalidUdpSocket = INVALID_SOCKET;
#else
using UdpSocket = int;
inline constexpr UdpSocket kInvalidUdpSocket = -1;
#endif
// 一个 IPv4 地址和端口；用于本地绑定、Router 目的地址，或保存 recvfrom 的实际来源。
struct UdpEndpoint {
    std::string ip;
    std::uint16_t port = 0;
};

// 接收结果明确分 Received、Timeout、Oversized；零字节数据报属于 Received，不能看数组是否为空。
enum class UdpReceiveStatus { Received, Timeout, Oversized };

// udp_receive 的返回值，只有 Received 时 source/data 表示实际收到的来源和字节。
struct UdpReceiveResult {
    UdpReceiveStatus status = UdpReceiveStatus::Timeout;
    UdpEndpoint source;
    std::vector<std::uint8_t> data;
};

// run 首先调用：Windows 请求 Winsock 2.2；不创建Socket，不发送报文。
void udp_initialize();
// 清理成功初始化的网络环境；Windows 对应 WSACleanup，不代替关闭 Socket。
void udp_cleanup() noexcept;
// 创建非阻塞 UDP Socket 并绑定 local，成功返回句柄；失败抛异常并清理半初始化资源。
UdpSocket udp_open_bound(const UdpEndpoint& local);
// 按引用关闭并置无效句柄，可安全对无效句柄调用；不执行本协议的 FIN 交互。
void udp_close(UdpSocket& socket) noexcept;
// 用 getsockname 查询本地实际绑定结果，不是获取对端地址。
UdpEndpoint udp_local_endpoint(UdpSocket socket);
// 一次 sendto 发送一份字节数组到 destination；不保证送达、不等 ACK，出错抛异常。
void udp_send(UdpSocket socket, const UdpEndpoint& destination,
              const std::vector<std::uint8_t>& data);
// 在 timeout_ms 内用 select/recvfrom 收一个数据报；0为立即轮询，不解析自定义协议。
UdpReceiveResult udp_receive(UdpSocket socket, int timeout_ms);
} 

#endif // LAB3_UDP_IO_H
