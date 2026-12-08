#include "receiver.h"
#include "file_io.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <utility>


namespace lab3 {
namespace {
using Clock = std::chrono::steady_clock;

// 借用公共 Logger 输出接收端事件；Logger 创建和生命周期由 run 管理。
void log(const ConnectionOptions& options, const std::string& text, LogLevel level = LogLevel::Info) {
    if (options.logger) options.logger->log(level, text);
}

// 将窗口打印为 [base,base+W)；右端不包含在窗口内。
std::string bounds(std::uint64_t base, std::uint64_t size) {
    return "[" + std::to_string(base) + "," + std::to_string(base + size) + ")";
}

// 对某个 DATA 单独回 ACK；seq 参数是被确认的数据块编号。
void acknowledge(UdpSocket socket, const UdpEndpoint& router, const Connection& c,
                 const ConnectionOptions& options, std::uint32_t seq, ReceiverStats& stats) {
    Packet ack;
    ack.header.flags = kFlagAck;
    ack.header.session_id = c.session_id;
    ack.header.window = c.window;
    ack.header.ack = seq;
    udp_send(socket, router, encode_packet(ack));
    ++stats.acknowledgments_sent;
    log(options, "[DATA_ACK_SEND] seq=" + std::to_string(seq), LogLevel::Debug);
}


ReceiverStats transfer(UdpSocket socket, const UdpEndpoint& router, Connection& c,
                       const std::filesystem::path& output, const ConnectionOptions& options) {
    const auto total = file_packet_count(c.metadata);
    FileWriter file(output, c.metadata.file_bytes);
    ReceiverStats stats;
    stats.file_bytes = c.metadata.file_bytes;
    stats.total_packets = total;
    // 缓存窗口
    std::deque<std::optional<std::vector<std::uint8_t>>> slots(c.window);
    // base 是下一个要按序写入的序号， buffered 统计缓存未写入的包数
    std::uint64_t base = 0, buffered = 0;
    Stopwatch data_timer;
    const auto started = data_timer.started_at();
    auto last_progress = started;
    log(options, "[RX_WINDOW] initial=" + bounds(base, c.window) +
                 " total_packets=" + std::to_string(total));

    const auto finish_file = [&] {
        if (stats.written_bytes != stats.file_bytes || stats.unique_packets != total)
            throw ReceiverError("received file length or packet count is inconsistent");
        file.finish();
        stats.file_complete = true;
        stats.data_seconds = data_timer.elapsed_seconds();
        stats.goodput_mbps = effective_goodput_mbps(stats.written_bytes, stats.data_seconds);
        //重新开始等待 FIN 的计时
        last_progress = Clock::now();
        log(options, "[FILE_COMPLETE] bytes=" + std::to_string(stats.written_bytes) +
                     "; keep acknowledging duplicates until FIN");
    };
    // 空文件
    if (total == 0) finish_file();

    for (;;) {
        const auto deadline = last_progress + std::chrono::milliseconds(options.idle_timeout_ms);
        const auto now = Clock::now();
        if (now >= deadline)
            throw ReceiverError(stats.file_complete ? "timed out waiting for FIN after file completion"
                                                    : "no new DATA before receiver idle timeout");
        const auto wait = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
        auto packet = receive_connection_packet(socket, router, c, options, static_cast<int>(wait));
        if (!packet) continue;
        if (packet->header.flags == kFlagFin) {
            if (!stats.file_complete) throw ReceiverError("FIN arrived before file completion");
            //close_receiver()处理
            c.pending_packet = std::move(*packet);
            log(options, format_receiver_stats(stats));
            return stats;
        }
        // 除 FIN 外，只处理 DATA
        if (packet->header.flags != kFlagData) {
            log(options, "[RX_IGNORE] unexpected packet type during file reception", LogLevel::Debug);
            continue;
        }
        const std::uint64_t seq = packet->header.seq;
        if (seq >= total) {
            ++stats.invalid_data_packets;
            log(options, "[DATA_DROP] sequence outside file: " + std::to_string(seq), LogLevel::Warning);
            continue;
        }
        // 计算应有载荷
        const auto expected = std::min<std::uint64_t>(c.metadata.payload_bytes,
                                  c.metadata.file_bytes - seq * c.metadata.payload_bytes);
        if (packet->payload.size() != expected) {
            ++stats.invalid_data_packets;
            log(options, "[DATA_DROP] wrong payload length for seq=" + std::to_string(seq), LogLevel::Warning);
            continue;
        }
        
        if (seq < base) {
            ++stats.duplicate_packets;
            log(options, "[DATA_DUPLICATE] already written seq=" + std::to_string(seq), LogLevel::Debug);
            acknowledge(socket, router, c, options, packet->header.seq, stats);
            continue;
        }
        if (seq >= base + c.window) {
            ++stats.out_of_window_packets;
            log(options, "[DATA_DROP] outside receive window seq=" + std::to_string(seq), LogLevel::Warning);
            continue;
        }

        auto& slot = slots[static_cast<std::size_t>(seq - base)];
        if (slot) {
            if (*slot != packet->payload) throw ReceiverError("conflicting duplicate DATA payload");
            ++stats.duplicate_packets;
            log(options, "[DATA_DUPLICATE] already buffered seq=" + std::to_string(seq), LogLevel::Debug);
        } else {
            slot = std::move(packet->payload);
            //首次接受的分组数加1
            ++stats.unique_packets;
            //首次接受的文件字节数增加
            stats.unique_bytes += expected;
            ++buffered;
            stats.peak_buffered_packets = std::max(stats.peak_buffered_packets, buffered);
            last_progress = Clock::now();
            log(options, "[DATA_BUFFER] seq=" + std::to_string(seq) +
                         " bytes=" + std::to_string(expected) + " buffered=" + std::to_string(buffered), LogLevel::Debug);
        }
        acknowledge(socket, router, c, options, packet->header.seq, stats);
  
        const auto old_base = base;
        while (slots.front()) {
            const auto length = slots.front()->size();
            file.write(*slots.front());
            stats.written_bytes += length;
            log(options, "[FILE_WRITE] seq=" + std::to_string(base) + " bytes=" + std::to_string(length), LogLevel::Debug);
            slots.pop_front();
            slots.emplace_back(std::nullopt);
            ++base;
            --buffered;
        }
        if (base != old_base)
            log(options, "[RX_WINDOW] " + bounds(old_base, c.window) + " -> " + bounds(base, c.window));
        else
            log(options, "[RX_WINDOW] unchanged=" + bounds(base, c.window), LogLevel::Debug);
        if (base == total && !stats.file_complete) finish_file();
    }
}
} // namespace


ReceiverStats receive_file(UdpSocket socket, const UdpEndpoint& router, Connection& c,
                           const std::filesystem::path& output, const ConnectionOptions& options) {
    if (c.state != ConnectionState::Established || c.sender)
        throw ReceiverError("receive_file requires an ESTABLISHED receiver connection");
    try {
        return transfer(socket, router, c, output, options);
    } catch (const std::exception& error) {
        if (c.state != ConnectionState::Failed)
            abort_connection(socket, router, c, options, error.what());
        throw;
    }
}

} // namespace lab3
