#include "udp_io.h"
#include "protocol.h"

#include <array>
#include <chrono>
#include <stdexcept>
#include <system_error>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace lab3 {
namespace {

using Clock = std::chrono::steady_clock;
#ifdef _WIN32
using AddressLength = int;
#else
using AddressLength = socklen_t;
#endif

// 读取上一次原生 Socket 错误：Windows 的 WSAGetLastError 与 POSIX 的 errno 在此统一。
int socket_error() noexcept {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

// 为 system_error 提供固定英文错误文字和原生错误码。
// 避免 Windows 系统错误字符串使用本地 ANSI 编码，与程序 UTF-8 输出混用造成乱码。
class SocketErrorCategory final : public std::error_category {
public:
    const char* name() const noexcept override { return "native_socket"; }
    std::string message(int code) const override {
        return "native socket error " + std::to_string(code);
    }
};

// 抛带操作名和系统码的 system_error；noreturn 表示函数不正常返回。
// category 使用 static，确保异常引用的错误分类对象始终有效。
[[noreturn]] void fail(const char* operation, int code) {
    static const SocketErrorCategory category;
    throw std::system_error(code, category, operation);
}

// 判断错误是否为系统调用被中断；这种中断通常可以在原截止时间内重试。
bool interrupted(int code) noexcept {
#ifdef _WIN32
    return code == WSAEINTR;
#else
    return code == EINTR;
#endif
}

// 判断非阻塞接收是否暂时没有数据；Windows 与 POSIX 错误码不同。
bool would_block(int code) noexcept {
#ifdef _WIN32
    return code == WSAEWOULDBLOCK;
#else
    return code == EAGAIN || code == EWOULDBLOCK;
#endif
}

// 仅检查句柄不是本项目定义的无效值，不向系统探测句柄是否还被其他地方关闭。
void require_socket(UdpSocket socket) {
    if (socket == kInvalidUdpSocket)
        throw std::invalid_argument("invalid UDP socket handle");
}

// 将 UdpEndpoint 的字符串 IP、普通整数端口转换成系统 sockaddr_in。
// {} 先清零，AF_INET 表示 IPv4；htons 把端口转网络序，inet_pton 解析数字 IPv4。
// 本函数只转换地址，不创建 Socket、不做 DNS、不连接远程机器。
sockaddr_in native_endpoint(const UdpEndpoint& endpoint) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    // 系统 sockaddr_in 的端口要求网络字节序，返回给程序时用 ntohs 还原。
    address.sin_port = htons(endpoint.port);
    if (inet_pton(AF_INET, endpoint.ip.c_str(), &address.sin_addr) != 1)
        throw std::invalid_argument("invalid numeric IPv4 endpoint: " + endpoint.ip);
    return address;
}
// native_endpoint 的反方向：inet_ntop 将二进制地址转成字符串，ntohs 还原端口。
// 结果用于本地端点日志，或 recvfrom 收到的来源端点检查。
UdpEndpoint public_endpoint(const sockaddr_in& address) {
    std::array<char, INET_ADDRSTRLEN> ip{};
    if (!inet_ntop(AF_INET, &address.sin_addr, ip.data(),
                   static_cast<AddressLength>(ip.size())))
        fail("inet_ntop", socket_error());
    return {ip.data(), ntohs(address.sin_port)};
}

} 

void udp_initialize() {
#ifdef _WIN32
    WSADATA data{};
    //完成初始化，并将相关信息写入 data。MAKEWORD(2, 2)表示请求 Winsock 2.2 版本。
    const int code = WSAStartup(MAKEWORD(2, 2), &data);
    if (code != 0) fail("WSAStartup", code);
    if (data.wVersion != MAKEWORD(2, 2)) {
        WSACleanup();
        throw std::runtime_error("Winsock 2.2 is unavailable");
    }
#endif
}

void udp_cleanup() noexcept {
#ifdef _WIN32
    WSACleanup();
#endif
}

void udp_close(UdpSocket& socket) noexcept {
    //已经无效，就直接结束
    if (socket == kInvalidUdpSocket) return;
#ifdef _WIN32
    closesocket(socket);
#else
    close(socket);
#endif
    socket = kInvalidUdpSocket;
}

// 创建并绑定非阻塞 UDP Socket，返回句柄
UdpSocket udp_open_bound(const UdpEndpoint& local) {
    const auto address = native_endpoint(local);
    UdpSocket handle = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (handle == kInvalidUdpSocket) fail("socket", socket_error());
    try {
#ifdef _WIN32
        // 开关值，表示开启独占选项
        const BOOL exclusive = TRUE;
        if (setsockopt(handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) != 0)
            fail("setsockopt(SO_EXCLUSIVEADDRUSE)", socket_error());
        // 值 1 通过 ioctlsocket 设置非阻塞
        u_long nonblocking = 1;
        if (ioctlsocket(handle, FIONBIO, &nonblocking) != 0)
            fail("ioctlsocket(FIONBIO)", socket_error());
#else
        // POSIX 平台用 fcntl 读取并保留原标志，再增加 O_NONBLOCK，作用对应 Windows 的设置。
        const int flags = fcntl(handle, F_GETFL, 0);
        if (flags == -1 || fcntl(handle, F_SETFL, flags | O_NONBLOCK) == -1)
            fail("fcntl(O_NONBLOCK)", socket_error());
#endif
        //让这个 Socket 使用指定的本地 IP 和端口
        if (::bind(handle, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
            fail("bind", socket_error());
    } catch (...) {
        udp_close(handle);
        throw;
    }
    return handle;
}


// 通过 getsockname 读取系统实际绑定地址；不是查询对方地址。
// 若底层接口使用本地端口 0，系统会分配临时端口，也能由此查到；命令行配置要求非零端口。
UdpEndpoint udp_local_endpoint(UdpSocket socket) {
    require_socket(socket);
    sockaddr_in address{};
    AddressLength length = sizeof(address);
    if (getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) != 0)
        fail("getsockname", socket_error());
    return public_endpoint(address);
}
// 发送一个完整 UDP 数据报
void udp_send(UdpSocket socket, const UdpEndpoint& destination,
              const std::vector<std::uint8_t>& data) {
    //先检查确认句柄不是我们定义的无效值
    require_socket(socket);
    //检查报文长度和目标端口
    if (data.size() > kRouterMaxPacketBytes)
        throw std::invalid_argument("UDP datagram exceeds router limit of 15000 bytes");
    if (destination.port == 0)
        throw std::invalid_argument("UDP destination port must not be zero");
    const auto address = native_endpoint(destination);
    // sendto 需要 char 指针，因此把字节数组地址转换成该类型，不改变数据内容。
    // 空数据使用有效空字符串指针，允许底层 API 发送零长度 UDP 数据报。
    const char* buffer = data.empty() ? "" : reinterpret_cast<const char*>(data.data());
    for (;;) {
        //真正发送
        const auto sent = sendto(socket, buffer, static_cast<int>(data.size()), 0,
                                 reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        //检查返回值
        if (sent < 0) {
            const int code = socket_error();
            // 仅系统中断会在此重新调用 sendto；发送缓冲区暂不可用等其他错误也会抛出。
            if (interrupted(code)) continue;
            fail("sendto", code);
        }
        // UDP 按整份数据报提交，不能像 TCP 字节流那样把“剩余部分”另发一包，所以短发送直接报错。
        if (static_cast<std::size_t>(sent) != data.size())
            throw std::runtime_error("sendto did not accept the complete UDP datagram");
        return;
    }
}



// 带超时接收一个数据报：select 等可读 → 非阻塞 recvfrom 读取。
// timeout_ms>0 限时等待，=0 立即轮询，<0 拒绝；返回状态区分接收、超时、超大报文。
// 只负责原始字节及来源地址，不解协议首部、不验证 session，也不自动回复 ACK。
UdpReceiveResult udp_receive(UdpSocket socket, int timeout_ms) {
    require_socket(socket);
    if (timeout_ms < 0) throw std::invalid_argument("UDP timeout must not be negative");
#ifndef _WIN32
    // POSIX 的 fd_set 用描述符作索引，先防止超出可表示范围；Windows 语义不同。
    if (socket >= FD_SETSIZE)
        throw std::invalid_argument("UDP socket exceeds select FD_SETSIZE");
#endif
    // 保存绝对截止时间；收到中断或暂不可读后只等剩余时间，不能重开一整段超时。
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    // 缓冲区比允许上限多 1 字节，便于识别超过协议限制的报文。
    std::array<char, kRouterMaxPacketBytes + 1> buffer{};
    for (;;) {
        const auto now = Clock::now();
        //每轮重新计算，而不是每次重新等待完整的 1000ms。
        const auto remaining = now < deadline
            ? std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count()
            : 0;
        timeval timeout{};
        //超时参数由“秒”和“微秒”两部分组成
        timeout.tv_sec = static_cast<long>(remaining / 1000000);
        timeout.tv_usec = static_cast<long>(remaining % 1000000);
        // select 每次可能修改集合和超时值，因此每轮重新初始化这两个对象。
        fd_set readable;
        //清空要监视的集合
        FD_ZERO(&readable);
        //把当前Socket放进去
        FD_SET(socket, &readable);
#ifdef _WIN32
        // Windows 忽略第一个参数；readable 监视可读，两个 nullptr 表示不监视写入和异常集合。
        const int ready = select(0, &readable, nullptr, nullptr, &timeout);
#else
        // POSIX 要求第一个参数为监视的最大描述符加 1，其余集合与 Windows 分支相同。
        const int ready = select(socket + 1, &readable, nullptr, nullptr, &timeout);
#endif
        //小于 0系统调用错误
        if (ready < 0) {
            const int code = socket_error();
            if (interrupted(code) && Clock::now() < deadline) continue;
            // 中断后原等待期限已经到达，就返回默认 Timeout；还有剩余时间的情况已在上一行重试。
            if (interrupted(code)) return {};
            fail("select", code);
        }
        //等于0等待超时
        if (ready == 0) return {};

        sockaddr_in source{};
        AddressLength source_length = sizeof(source);
        // recvfrom 同时填写报文字节和 source 来源地址；来源是实际 UDP 发件端点，通常为 Router。
        const auto received = recvfrom(socket, buffer.data(), static_cast<int>(buffer.size()), 0,
                                       reinterpret_cast<sockaddr*>(&source), &source_length);
        if (received < 0) {
            const int code = socket_error();
#ifdef _WIN32
            // Windows 表示收到的数据报超过缓冲区；不把截断内容交给协议模块，直接标记 Oversized。
            if (code == WSAEMSGSIZE)
                return {UdpReceiveStatus::Oversized, {}, {}};
#endif
            // 即使 select 报可读，非阻塞 recvfrom 仍可能暂时无数据；仅在原截止时间内重试。
            if (interrupted(code) || would_block(code)) {
                if (Clock::now() >= deadline) return {};
                continue;
            }
            fail("recvfrom", code);
        }
        if (static_cast<std::size_t>(received) > kRouterMaxPacketBytes)
            return {UdpReceiveStatus::Oversized, {}, {}};
        //将收到的数据整理成返回结果
        UdpReceiveResult result;
        // 接收成功状态由系统调用结果决定，不能用 data.empty() 判断是否超时。
        result.status = UdpReceiveStatus::Received;
        result.source = public_endpoint(source);
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(buffer.data());
        // 复制本次真实接收的字节范围到返回数组；received=0 仍是 Received，不是 Timeout。
        result.data.assign(bytes, bytes + received);
        return result;
    }
}

} // namespace lab3
