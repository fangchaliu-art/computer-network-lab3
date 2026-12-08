#include "sender.h"
#include "file_io.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <utility>

namespace lab3 {
namespace {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;

// 发送窗口条目，保存已发送但尚未从队首移出的分组。
struct OutstandingPacket {
    std::uint32_t seq = 0;
    std::uint16_t payload_bytes = 0;
    std::vector<std::uint8_t> wire;
    bool acknowledged = false;
    Time last_sent;
    std::uint32_t retries = 0;
};

void log(const ConnectionOptions& options, const std::string& message, LogLevel level = LogLevel::Info) {
    if (options.logger) options.logger->log(level, message);
}
std::string bounds(std::uint64_t base, std::uint64_t window) {
    return "[" + std::to_string(base) + "," + std::to_string(base + window) + ")";
}
// 将最早超时的绝对时刻换算成等待毫秒数
int wait_ms(Time deadline) {
    const auto now = Clock::now();
    if (now >= deadline) return 0;
    return static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count());
}

void transmit(UdpSocket socket, const UdpEndpoint& router, OutstandingPacket& entry,
              SenderStats& stats, const ConnectionOptions& options, bool retry) {
    udp_send(socket, router, entry.wire);
    entry.last_sent = Clock::now();
    ++stats.data_transmissions;
    if (retry) {
        //这个分组重传了几次
        ++entry.retries;
        //整个文件传输过程中总共重传了几次
        ++stats.data_retransmissions;
    }
    log(options, std::string(retry ? "[DATA_RETRANS] " : "[DATA_SEND] ") +
        "seq=" + std::to_string(entry.seq) + " bytes=" + std::to_string(entry.payload_bytes) +
        " retries=" + std::to_string(entry.retries), retry ? LogLevel::Warning : LogLevel::Debug);
}


SenderStats transfer(UdpSocket socket, const UdpEndpoint& router, Connection& c,
                     const std::filesystem::path& file, const ConnectionOptions& options) {
    // 计算 DATA 包数。
    const auto total = file_packet_count(c.metadata);
    // 二进制打开文件
    FileReader input(file, c.metadata);

    // 创建统计对象，记录文件基本信息
    SenderStats stats;
    stats.file_bytes = c.metadata.file_bytes;
    stats.total_packets = total;
    std::deque<OutstandingPacket> outstanding;
    std::uint64_t base = 0, next_seq = 0;
    // 开始统计数据阶段耗时
    Stopwatch data_timer;
    const auto started = data_timer.started_at();
    //多久没有新的确认
    auto last_progress = started;
    RttAccumulator rtt;
    log(options, "[TX_WINDOW] initial=" + bounds(base, c.window) +
        " total_packets=" + std::to_string(total));

    while (base < total) {
        // 长期收不到新的有效 ACK 就失败
        if (Clock::now() - last_progress >= std::chrono::milliseconds(options.idle_timeout_ms))
            throw SenderError("no new DATA acknowledgment before idle timeout");

        //连续发送当前窗口允许的新包
        while (next_seq < total && next_seq < base + c.window) {
            //构造一个 DATA 报文
            Packet packet;
            packet.header.session_id = c.session_id;
            packet.header.seq = static_cast<std::uint32_t>(next_seq);
            packet.header.window = c.window;
            packet.payload = input.read_next_block();

            //保存报文，便于之后重传，再首次发送
            OutstandingPacket entry;
            entry.seq = packet.header.seq;
            entry.payload_bytes = static_cast<std::uint16_t>(packet.payload.size());
            entry.wire = encode_packet(packet);
            //保存并发送
            outstanding.push_back(std::move(entry));
            transmit(socket, router, outstanding.back(), stats, options, false);
            ++next_seq;
            stats.peak_window_entries = std::max<std::uint64_t>(
                stats.peak_window_entries, outstanding.size());
        }

        // 决定本轮最多等待多久
        auto deadline = last_progress + std::chrono::milliseconds(options.idle_timeout_ms);
        //遍历所有未确认分组
        for (const auto& entry : outstanding) {
            if (!entry.acknowledged)
                deadline = std::min(deadline, entry.last_sent + std::chrono::milliseconds(options.rto_ms));
        }
       
        auto response = receive_connection_packet(socket, router, c, options, wait_ms(deadline));
        if (response) {
            const auto& header = response->header;
            if (header.flags == kFlagFin)
                throw SenderError("peer tried to close before all DATA was acknowledged");
            //然后筛选 ACK
            if (header.flags != kFlagAck || header.ack == kCloseAck ||
                header.ack < base || header.ack >= next_seq) {
                ++stats.ignored_acks;
                log(options, "[ACK_IGNORE] unexpected type, stale/future ACK or close ACK", LogLevel::Debug);
            } else {
                // 找到 ACK 对应的条目，并标记确认
                auto& entry = outstanding[static_cast<std::size_t>(header.ack - base)];
                //分组已经确认过
                if (entry.acknowledged) {
                    ++stats.ignored_acks;
                    log(options, "[ACK_DUPLICATE] seq=" + std::to_string(header.ack), LogLevel::Debug);
                } else {
                    entry.acknowledged = true;
                    ++stats.acknowledged_packets;
                    //累计它携带的有效文件字节
                    stats.acknowledged_bytes += entry.payload_bytes;
                    last_progress = Clock::now();
                    // 计算发送到确认的时间差
                    rtt.observe(std::chrono::duration<double, std::milli>(
                        last_progress - entry.last_sent).count(), entry.retries != 0);
                    log(options, "[DATA_ACK] seq=" + std::to_string(header.ack), LogLevel::Debug);
                    const auto old_base = base;
                    // 收到有效 ACK 后立即检查队首，移出已确认的条目并更新 base
                    while (!outstanding.empty() && outstanding.front().acknowledged) {
                        outstanding.pop_front();
                        ++base;
                    }
                    if (base != old_base)
                        log(options, "[TX_WINDOW] " + bounds(old_base, c.window) + " -> " +
                            bounds(base, c.window) + " next_seq=" + std::to_string(next_seq));
                    else
                        log(options, "[TX_WINDOW] unchanged=" + bounds(base, c.window) +
                            " waiting_for_seq=" + std::to_string(base), LogLevel::Debug);
                }
            }
        }

        // 检查各个包是否需要重传
        const auto now = Clock::now();
        for (auto& entry : outstanding) {
            // 已经确认或距离上次发送未满 RTO 就跳过；
            if (entry.acknowledged || now - entry.last_sent < std::chrono::milliseconds(options.rto_ms))
                continue;
            if (entry.retries >= options.max_retries)
                throw SenderError("DATA retry limit exceeded for seq=" + std::to_string(entry.seq));
            transmit(socket, router, entry, stats, options, true);
        }
    }
    
    input.finish();
    // 记录整个数据阶段的耗时
    stats.data_seconds = data_timer.elapsed_seconds();
    stats.rtt_samples = rtt.samples();
    stats.average_rtt_ms = rtt.average_ms();
    stats.minimum_rtt_ms = rtt.minimum_ms();
    stats.maximum_rtt_ms = rtt.maximum_ms();
    // 计算有效吞吐率
    stats.goodput_mbps = effective_goodput_mbps(stats.acknowledged_bytes, stats.data_seconds);
    log(options, format_sender_stats(stats));
    return stats;
}
} // namespace


SenderStats send_file(UdpSocket socket, const UdpEndpoint& router, Connection& c,
                      const std::filesystem::path& file, const ConnectionOptions& options) {
    if (c.state != ConnectionState::Established || !c.sender)
        throw SenderError("send_file requires an ESTABLISHED sender connection");
    try {
        //实际的发送工作
        return transfer(socket, router, c, file, options);
    } catch (const std::exception& error) {
        if (c.state != ConnectionState::Failed)
            abort_connection(socket, router, c, options, error.what());
        throw;
    }
}

} // namespace lab3
