#include "connection.h"

#include <algorithm>
#include <chrono>
#include <random>

namespace lab3 {
namespace {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;

// 本模块的日志入口：有 Logger 指针就转调 Logger::log，否则不输出。
// 默认 Info；重传可传 Warning；Logger 的创建和销毁由 run 负责。
void log(const ConnectionOptions& options, const std::string& text, LogLevel level = LogLevel::Info) {
    if (options.logger) options.logger->log(level, text);
}

// 统一执行状态转换：先打印旧状态 → 新状态，再修改 c.state。
// connection_state_name 把枚举变成可读文字，方便把日志与握手/挥手流程对应。
void state(Connection& c, ConnectionState next, const ConnectionOptions& options) {
    log(options, std::string("[STATE] ") + connection_state_name(c.state) + " -> " +
        connection_state_name(next) + " session=" + std::to_string(c.session_id));
    c.state = next;
}


// 把绝对截止时刻换算成 udp_receive 需要的相对毫秒数。
// 负数截为 0，过大值限制到 int 上限；到期后进行立即轮询，不重新等待完整 RTO。
int remaining_ms(Time deadline) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return static_cast<int>(std::min<std::int64_t>(std::max<std::int64_t>(remaining, 0), 2147483647));
}


//把类型、会话、窗口等填入 Packet，再把文件元信息编码到载荷中
Packet control(const Connection& c, std::uint8_t flags, std::uint32_t ack = 0) {
    Packet packet;
    packet.header.flags = flags;
    packet.header.session_id = c.session_id;
    packet.header.window = c.window;
    packet.header.ack = ack;
    if (flags == kFlagSyn || flags == (kFlagSyn | kFlagAck))
        packet.payload = encode_file_metadata(c.metadata);
    return packet;
}

// 控制报文发送辅助函数：encode_packet 编码/加校验和 → udp_send 发往 Router。
// 发送成功后累计控制报文次数；retry 为 true 时累计控制重传并输出 Warning。
void send(UdpSocket socket, const UdpEndpoint& router, Connection& c,
          const ConnectionOptions& options, const Packet& packet, bool retry = false) {
    udp_send(socket, router, encode_packet(packet));
    ++c.control_sent;
    if (retry) ++c.retransmissions;
    log(options, std::string(retry ? "[RETRANS] " : "[SEND] ") + packet_summary(packet),
        retry ? LogLevel::Warning : LogLevel::Info);
}

// 接收第一层：udp_receive 等待报文，检查实际来源必须是配置的 Router。
// 调用 decode_packet 做长度/校验和/字段检查；ProtocolError 只记录并丢弃。
// 成功返回 optional<Packet>，超时返回 nullopt；不在此绑定某个 session。
// 始终使用原 deadline，不能因坏包或无关包到来而重新延长等待。
std::optional<Packet> receive_raw(UdpSocket socket, const UdpEndpoint& router,
                                  const ConnectionOptions& options, Time deadline) {
    // first 保证即使截止时间已到，也至少进行一次非阻塞接收尝试。
    // 之后的无关包处理只在原截止时间内循环，避免无关输入拖延超时。
    bool first = true;
    while (first || Clock::now() < deadline) {
        first = false;
        const auto result = udp_receive(socket, remaining_ms(deadline));
        if (result.status == UdpReceiveStatus::Timeout) return std::nullopt;
        if (result.status == UdpReceiveStatus::Oversized) {
            log(options, "[DROP] oversized datagram");
            continue;
        }
        if (result.source.ip != router.ip || result.source.port != router.port) {
            log(options, "[DROP] unexpected UDP source");
            continue;
        }
        try {
            auto packet = decode_packet(result.data);
            log(options, "[RECV] " + packet_summary(packet),
                (packet.header.flags == kFlagData ||
                 (packet.header.flags == kFlagAck && packet.header.ack != kCloseAck))
                    ? LogLevel::Debug : LogLevel::Info);
            return packet;
        } catch (const ProtocolError& error) {
            log(options, std::string("[DROP] ") + error.what());
        }
    }
    return std::nullopt;
}

// 把当前元信息重新编码，与收到的握手载荷逐字节比较。
// 保证重复握手没有改变文件长度或块大小；会话和窗口另由 matching 检查。
bool same_metadata(const Packet& packet, const Connection& c) {
    return packet.payload == encode_file_metadata(c.metadata);
}

// 设置 Failed 并抛 ConnectionError；noreturn 表示不会正常返回。
// 此函数本身不发送 RST、不关闭 Socket，异常由外层接口或 run 继续处理。
[[noreturn]] void failed(Connection& c, const ConnectionOptions& options, const std::string& reason) {
    state(c, ConnectionState::Failed, options);
    throw ConnectionError(reason);
}


struct RetryTimer {
    Time next;
    std::uint32_t retries = 0;
    // 构造时将下一次重传设为当前时间+RTO；explicit 避免把 options 隐式转成定时器。
    explicit RetryTimer(const ConnectionOptions& o)
        : next(Clock::now() + std::chrono::milliseconds(o.rto_ms)) {}
   
    // 检查重传次数上限 → 累计一次重传 → 调 send 发控制报文 → 更新 next。
    void resend(UdpSocket socket, const UdpEndpoint& router, Connection& c,
                const ConnectionOptions& o, const Packet& packet) {
        if (retries >= o.max_retries) failed(c, o, "control packet retry limit exceeded");
        ++retries;
        send(socket, router, c, o, packet, true);
        next = Clock::now() + std::chrono::milliseconds(o.rto_ms);
    }
};

// 接收第二层：在 receive_raw 基础上匹配当前 session 和固定 window。
std::optional<Packet> matching(UdpSocket socket, const UdpEndpoint& router, Connection& c,
                               const ConnectionOptions& o, Time deadline) {
    // first 保证即使截止时间已到，也至少进行一次非阻塞接收尝试。
    // 之后的无关包处理只在原截止时间内循环，避免无关输入拖延超时。
    bool first = true;
    while (first || Clock::now() < deadline) {
        first = false;
        auto packet = receive_raw(socket, router, o, deadline);
        if (!packet) return std::nullopt;
        if (packet->header.session_id != c.session_id) {
            log(o, "[DROP] foreign session");
            continue;
        }
        if (packet->header.flags == kFlagRst) failed(c, o, "peer reset the connection");
        if (packet->header.window != c.window) {
            log(o, "[DROP] window mismatch");
            continue;
        }
        return packet;
    }
    return std::nullopt;
}

// 检查连接状态和本端角色；sender=true 表示要求发送端，false 表示要求接收端。
// 关闭流程不能对一个未建立或角色不对的连接直接执行。
void require_established(const Connection& c, bool sender) {
    if (c.state != ConnectionState::Established || c.sender != sender)
        throw ConnectionError("operation requires an established connection with the correct role");
}
} // namespace

// 把枚举状态转换为日志字符串，不改变连接；noexcept 表示不抛异常。
const char* connection_state_name(ConnectionState s) noexcept {
    switch (s) {
    case ConnectionState::Closed: return "CLOSED";
    case ConnectionState::Listen: return "LISTEN";
    case ConnectionState::SynSent: return "SYN_SENT";
    case ConnectionState::SynReceived: return "SYN_RECEIVED";
    case ConnectionState::Established: return "ESTABLISHED";
    case ConnectionState::FinWait1: return "FIN_WAIT_1";
    case ConnectionState::FinWait2: return "FIN_WAIT_2";
    case ConnectionState::CloseWait: return "CLOSE_WAIT";
    case ConnectionState::LastAck: return "LAST_ACK";
    case ConnectionState::TimeWait: return "TIME_WAIT";
    case ConnectionState::Failed: return "FAILED";
    }
    return "UNKNOWN";
}


Connection connect_sender(UdpSocket socket, const UdpEndpoint& router, std::uint16_t window,
                          const FileMetadata& metadata, const ConnectionOptions& o) {
    Connection c;
    c.sender = true;
    c.window = window;
    c.metadata = metadata;
    // 生成会话 ID
    std::random_device random;
    do { c.session_id = static_cast<std::uint32_t>(random()); } while (c.session_id == 0);

    const auto syn = control(c, kFlagSyn);
    //把状态改为 SYN_SENT
    state(c, ConnectionState::SynSent, o);
    send(socket, router, c, o, syn);
    RetryTimer timer(o);
    const auto idle = Clock::now() + std::chrono::milliseconds(o.idle_timeout_ms);
    for (;;) {
        if (Clock::now() >= idle) failed(c, o, "handshake made no progress before idle timeout");
        //从当前 Socket 等待一份符合本次连接条件的报文，保存到 packet 中
        auto packet = matching(socket, router, c, o, std::min(timer.next, idle));
        if (packet && packet->header.flags == (kFlagSyn | kFlagAck)) {
            if (!same_metadata(*packet, c)) {
                abort_connection(socket, router, c, o, "peer changed file parameters");
                throw ConnectionError("peer changed file parameters");
            }
            send(socket, router, c, o, control(c, kFlagAck));
            //把发送端状态改为 Established，返回连接对象
            state(c, ConnectionState::Established, o);
            return c;
        }
        if (Clock::now() >= timer.next) timer.resend(socket, router, c, o, syn);
    }
}


Connection accept_receiver(UdpSocket socket, const UdpEndpoint& router,
                           std::uint16_t expected_window, std::uint16_t expected_payload,
                           const ConnectionOptions& o) {
    Connection c;
    state(c, ConnectionState::Listen, o);
    const auto listen_deadline = Clock::now() + std::chrono::milliseconds(o.idle_timeout_ms);
    for (;;) {
        auto packet = receive_raw(socket, router, o, listen_deadline);
        if (!packet) failed(c, o, "no SYN received before idle timeout");
        if (packet->header.flags != kFlagSyn) continue;
        c.session_id = packet->header.session_id;
        c.window = packet->header.window;
        c.metadata = decode_file_metadata(packet->payload);
        // 两端配置必须完全一致
        if (c.window != expected_window || c.metadata.payload_bytes != expected_payload) {
            abort_connection(socket, router, c, o, "sender/receiver window or payload mismatch");
            throw ConnectionError("sender/receiver window or payload mismatch");
        }
        break;
    }
    const auto syn_ack = control(c, kFlagSyn | kFlagAck);
    state(c, ConnectionState::SynReceived, o);
    send(socket, router, c, o, syn_ack);
    RetryTimer timer(o);
    const auto idle = Clock::now() + std::chrono::milliseconds(o.idle_timeout_ms);
    for (;;) {
        if (Clock::now() >= idle) failed(c, o, "third handshake step timed out");
        auto packet = matching(socket, router, c, o, std::min(timer.next, idle));
        if (packet) {
            const auto flags = packet->header.flags;
            // 第三次握手 ACK 的确认号为 0
            if (flags == kFlagAck && packet->header.ack == 0) {
                state(c, ConnectionState::Established, o);
                return c;
            }
            if (flags == kFlagData || (flags == kFlagFin && c.metadata.file_bytes == 0)) {
                if (flags == kFlagData && (c.metadata.file_bytes == 0 ||
                    packet->header.seq >= file_packet_count(c.metadata) ||
                    packet->payload.size() > c.metadata.payload_bytes)) continue;
                // 保存已取出的首包，交给数据/关闭阶段继续处理，避免握手阶段把有效包吞掉。
                c.pending_packet = *packet;
                log(o, "[IMPLICIT_HANDSHAKE] preserve first DATA/empty-file FIN");
                state(c, ConnectionState::Established, o);
                return c;
            }
            if (flags == kFlagSyn) {
                if (!same_metadata(*packet, c)) {
                    abort_connection(socket, router, c, o, "duplicate SYN changed metadata");
                    throw ConnectionError("duplicate SYN changed metadata");
                }
                timer.resend(socket, router, c, o, syn_ack);
            }
        }
        if (Clock::now() >= timer.next) timer.resend(socket, router, c, o, syn_ack);
    }
}


std::optional<Packet> receive_connection_packet(UdpSocket socket, const UdpEndpoint& router,
    Connection& c, const ConnectionOptions& o, int timeout_ms) {
    if (timeout_ms < 0) throw ConnectionError("negative connection receive timeout");
    if (c.pending_packet) {
        auto packet = std::move(c.pending_packet);
        c.pending_packet.reset();
        return packet;
    }
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        auto packet = matching(socket, router, c, o, deadline);
        if (!packet) return std::nullopt;
        const auto flags = packet->header.flags;
        if ((c.sender && flags == (kFlagSyn | kFlagAck)) || (!c.sender && flags == kFlagSyn)) {
            if (!same_metadata(*packet, c)) {
                abort_connection(socket, router, c, o, "duplicate handshake changed metadata");
                throw ConnectionError("duplicate handshake changed metadata");
            }
            send(socket, router, c, o, control(c, c.sender ? kFlagAck : kFlagSyn | kFlagAck), true);
            if (Clock::now() >= deadline) return std::nullopt;
            continue;
        }
        return packet;
    }
}

// 异常终止入口：设置 Failed，记录原因，尽力发送 RST 通知对端。
// RST 发送失败只记录，不替换原失败原因；Socket 仍交给 run 统一关闭。
void abort_connection(UdpSocket socket, const UdpEndpoint& router, Connection& c,
                      const ConnectionOptions& o, const std::string& reason) {
    state(c, ConnectionState::Failed, o);
    log(o, "[ABORT] " + reason, LogLevel::Error);
    // Best-effort notification; preserve the original reason if the network fails.
    try { if (c.session_id) send(socket, router, c, o, control(c, kFlagRst)); }
    catch (const std::exception& error) { log(o, std::string("[RST_SEND_FAILED] ") + error.what(), LogLevel::Error); }
}


void close_sender(UdpSocket socket, const UdpEndpoint& router, Connection& c,
                  const ConnectionOptions& o, bool all_data_confirmed) {
    require_established(c, true);
    if (!all_data_confirmed) {
        abort_connection(socket, router, c, o, "unconfirmed data prevents normal close");
        throw ConnectionError("unconfirmed data prevents normal close");
    }
    const auto fin = control(c, kFlagFin);
    state(c, ConnectionState::FinWait1, o);
    send(socket, router, c, o, fin);
    RetryTimer timer(o);
    auto idle = Clock::now() + std::chrono::milliseconds(o.idle_timeout_ms);
    for (;;) {
        if (Clock::now() >= idle) failed(c, o, "waiting for peer FIN timed out");

        const auto wait_until = c.state == ConnectionState::FinWait1 ? std::min(timer.next, idle) : idle;
        auto packet = receive_connection_packet(socket, router, c, o, remaining_ms(wait_until));
        if (packet && packet->header.flags == kFlagAck && packet->header.ack == kCloseAck &&
            c.state == ConnectionState::FinWait1) {
            state(c, ConnectionState::FinWait2, o);
            idle = Clock::now() + std::chrono::milliseconds(o.idle_timeout_ms);
        }
       
        if (packet && packet->header.flags == kFlagFin) {
            send(socket, router, c, o, control(c, kFlagAck, kCloseAck));
            state(c, ConnectionState::TimeWait, o);
            break;
        }
        if (c.state == ConnectionState::FinWait1 && Clock::now() >= timer.next)
            timer.resend(socket, router, c, o, fin);
    }
    //(最大重传次数 + 1) × RTO
    const auto linger_ms = (static_cast<std::uint64_t>(o.max_retries) + 1) * o.rto_ms;
    const auto linger = Clock::now() + std::chrono::milliseconds(linger_ms);
    log(o, "[TIME_WAIT] duration_ms=" + std::to_string(linger_ms));
    while (Clock::now() < linger) {
        auto packet = receive_connection_packet(socket, router, c, o, remaining_ms(linger));
        // TIME_WAIT 中对方重发 FIN，说明最终 ACK 可能丢失；再次回复关闭 ACK。
        if (packet && packet->header.flags == kFlagFin)
            send(socket, router, c, o, control(c, kFlagAck, kCloseAck), true);
    }
    state(c, ConnectionState::Closed, o);
}


void close_receiver(UdpSocket socket, const UdpEndpoint& router, Connection& c,
                    const ConnectionOptions& o, bool file_complete) {
    require_established(c, false);
    if (!file_complete) {
        abort_connection(socket, router, c, o, "incomplete file prevents normal close");
        throw ConnectionError("incomplete file prevents normal close");
    }
    const auto idle = Clock::now() + std::chrono::milliseconds(o.idle_timeout_ms);
    for (;;) {
        auto packet = receive_connection_packet(socket, router, c, o, remaining_ms(idle));
        if (!packet) failed(c, o, "waiting for sender FIN timed out");
        if (packet->header.flags == kFlagFin) break;
    }
    state(c, ConnectionState::CloseWait, o);
    send(socket, router, c, o, control(c, kFlagAck, kCloseAck));
    const auto fin = control(c, kFlagFin);
    send(socket, router, c, o, fin);
    state(c, ConnectionState::LastAck, o);
    RetryTimer timer(o);
    const auto finish_deadline = Clock::now() + std::chrono::milliseconds(o.idle_timeout_ms);
    for (;;) {
        if (Clock::now() >= finish_deadline) failed(c, o, "final close ACK timed out");
        auto packet = receive_connection_packet(socket, router, c, o,
                                                remaining_ms(std::min(timer.next, finish_deadline)));
        if (packet && packet->header.flags == kFlagAck && packet->header.ack == kCloseAck) {
            state(c, ConnectionState::Closed, o);
            return;
        }
        // LAST_ACK 中又收到对方 FIN，可能是之前关闭 ACK 丢失；补 ACK 并重发自己的 FIN。
        if (packet && packet->header.flags == kFlagFin) {
            send(socket, router, c, o, control(c, kFlagAck, kCloseAck), true);
            timer.resend(socket, router, c, o, fin);
        }
        if (Clock::now() >= timer.next) timer.resend(socket, router, c, o, fin);
    }
}

} // namespace lab3
