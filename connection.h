#ifndef LAB3_CONNECTION_H
#define LAB3_CONNECTION_H

#include "protocol.h"
#include "udp_io.h"
#include "logger.h"

#include <limits>
#include <optional>

namespace lab3 {
// UDP 的系统 Socket 不会替本协议维护这些状态，下面都是应用层逻辑状态。
// Closed/Listen 为未连或等待；SynSent/SynReceived 为握手；Established 为可传输。
// FinWait1/2、CloseWait、LastAck、TimeWait 管理关闭；Failed 表示异常结束。
enum class ConnectionState {
    Closed, Listen, SynSent, SynReceived, Established,
    FinWait1, FinWait2, CloseWait, LastAck, TimeWait, Failed
};
// 从 Config 抽取的协议运行参数，传给连接及数据收发函数。
// RTO 和最大重传次数用于恢复丢包，idle_timeout 限制无进展等待；三者单位/含义不同。
struct ConnectionOptions {
    // 重传间隔，毫秒；当前固定使用配置值，不由 RTT 统计动态调整。
    std::uint32_t rto_ms = 1000;
    // 首次发送之外允许的最大重传次数；为0表示不重传。
    std::uint32_t max_retries = 20;
    // 无有效进展的最长等待，毫秒，至少为 RTO；重复无效包不能无限续期。
    std::uint32_t idle_timeout_ms = 120000;
    // 借用 run 创建的 Logger；nullptr 表示不记录，本结构不负责删除对象。
    Logger* logger = nullptr; // Optional logger owned by caller.
};

// 关闭 ACK 专用值 UINT32_MAX，合法 DATA 最大序号只有 UINT32_MAX-1，因此不会冲突。
inline constexpr std::uint32_t kCloseAck = std::numeric_limits<std::uint32_t>::max();
// 保存一次已接受/正在建立的会话状态；由握手函数创建并返回，后续按引用传入。
// 与 Config 不同，这里 state、pending_packet 和计数会在运行中改变。
// 不拥有 Socket；Socket 和 Winsock 生命周期统一由 run 管理。
struct Connection {
    ConnectionState state = ConnectionState::Closed;
    // true 为发送端，false 为接收端；send_file/receive_file 会检查角色是否正确。
    bool sender = false;
    // 由发送端生成，接收端从 SYN 接受；过滤其他传输遗留的报文。
    std::uint32_t session_id = 0;
    std::uint16_t window = 16;
    // 两端一致的文件总字节数和块大小，决定包数、每包长度和完成条件。
    FileMetadata metadata;
    // 可空的跨阶段暂存：握手中先到的 DATA/空文件 FIN，或文件完成时收到的 FIN。
    std::optional<Packet> pending_packet;
    // 成功发出的连接控制报文总次数，含重传；不含 DATA 和数据 ACK。
    std::uint64_t control_sent = 0;
    // 连接控制报文的重复发送计数，独立于 SenderStats 的 DATA 超时重传数。
    std::uint64_t retransmissions = 0;
};

// 连接状态、参数、重传或对端 RST 引发的异常，交给调用方和 run 处理。
class ConnectionError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
//将状态变成日志文字
const char* connection_state_name(ConnectionState state) noexcept;


// run 的主动握手入口；传本地 Socket、Router、固定窗口、文件元信息与计时配置。
// 成功返回 Established 发送端连接，失败抛异常；不读取发送文件内容。
Connection connect_sender(UdpSocket socket, const UdpEndpoint& router,
                          std::uint16_t window, const FileMetadata& metadata,
                          const ConnectionOptions& options);
// run 的被动握手入口；等 SYN 并要求窗口/载荷大小与 expected 值相同，成功返回接收端连接。
Connection accept_receiver(UdpSocket socket, const UdpEndpoint& router,
                           std::uint16_t expected_window, std::uint16_t expected_payload,
                           const ConnectionOptions& options);

// 共享收包入口：优先交付暂存包，再检查来源/会话并应答重复握手；到期返回 nullopt。
std::optional<Packet> receive_connection_packet(
    UdpSocket socket, const UdpEndpoint& router, Connection& connection,
    const ConnectionOptions& options, int timeout_ms);

// 发送端正常关闭；all_data_confirmed 必须为真，完成最终 ACK 和 TIME_WAIT 后状态变 Closed。
void close_sender(UdpSocket socket, const UdpEndpoint& router, Connection& connection,
                  const ConnectionOptions& options, bool all_data_confirmed);
// 接收端正常关闭；file_complete 必须为真，处理 FIN/ACK 后状态变 Closed；不关闭 Socket。
void close_receiver(UdpSocket socket, const UdpEndpoint& router, Connection& connection,
                    const ConnectionOptions& options, bool file_complete);
// 异常终止：状态变 Failed并尽力发RST；reason写日志，系统 Socket 由 run 随后释放。
void abort_connection(UdpSocket socket, const UdpEndpoint& router, Connection& connection,
                      const ConnectionOptions& options, const std::string& reason);

} // namespace lab3

#endif // LAB3_CONNECTION_H
