#ifndef LAB3_STATS_H
#define LAB3_STATS_H

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>

namespace lab3 {

// 轻量计时器，sender/receiver 创建对象即记录起点，elapsed_seconds 查询累计秒数。
// 使用 steady_clock，时间不会因修改系统日期而倒退；不启动线程、不主动等待。
class Stopwatch {
public:
    using Clock = std::chrono::steady_clock;
    // 只返回起点供 last_progress 初始化，不重启计时；const 表示查询不修改计时器。
    Clock::time_point started_at() const noexcept { return started_; }
    // duration<double> 将两个时刻的差转换为浮点秒，保留不足一秒的精度。
    double elapsed_seconds() const noexcept {
        return std::chrono::duration<double>(Clock::now() - started_).count();
    }
private:
    Clock::time_point started_ = Clock::now();
};

// 公共有效吞吐率公式：unique_bytes*8/seconds/1000000，输出十进制 Mbps。
inline double effective_goodput_mbps(std::uint64_t unique_bytes, double seconds) noexcept {
    if (!std::isfinite(seconds) || seconds <= 0) return 0;
    return static_cast<double>(unique_bytes) * 8.0 / seconds / 1000000.0;
}

// 保存 RTT 的样本数、总和、最小/最大值；数据包确认时调用 observe。
class RttAccumulator {
public:
    // milliseconds 是本包发送到确认的时长；retransmitted=true 时采用 Karn 规则排除。
    void observe(double milliseconds, bool retransmitted) noexcept {
        if (retransmitted || !std::isfinite(milliseconds) || milliseconds < 0) return;
        // 首个合法样本同时初始化最小/最大值；后续样本再与已有极值比较。
        if (samples_ == 0) minimum_ = maximum_ = milliseconds;
        else { minimum_ = std::min(minimum_, milliseconds); maximum_ = std::max(maximum_, milliseconds); }
        sum_ += milliseconds;
        ++samples_;
    }
    // 查询有效样本个数，0 个样本时平均值函数返回 0，而日志会显示 N/A。
    std::uint64_t samples() const noexcept { return samples_; }
    // 平均 RTT=累计毫秒/样本数；条件表达式防止除零。
    double average_ms() const noexcept { return samples_ ? sum_ / static_cast<double>(samples_) : 0; }
    double minimum_ms() const noexcept { return minimum_; }
    double maximum_ms() const noexcept { return maximum_; }
private:
    std::uint64_t samples_ = 0;
    double sum_ = 0, minimum_ = 0, maximum_ = 0;
};

// sender.cpp 返回给 run 的发送端统计。
struct SenderStats {
    // 握手元信息声明的整个文件长度，单位字节。
    std::uint64_t file_bytes = 0;
    // 根据文件长度和块大小预计的唯一 DATA 数量，空文件为 0。
    std::uint64_t total_packets = 0;
    // 已首次确认的数据包数；重复 ACK 不增加这个值。
    std::uint64_t acknowledged_packets = 0;
    std::uint64_t acknowledged_bytes = 0; // Unique file bytes, not wire traffic.
    std::uint64_t data_transmissions = 0; // Includes retransmissions.
    std::uint64_t data_retransmissions = 0;
    // 被忽略的重复、过期、未来或不适用确认等计数。
    std::uint64_t ignored_acks = 0;
    // 发送窗口队列占用的最大条目数，包含暂时无法移出的已确认项，不超过 W。
    std::uint64_t peak_window_entries = 0;
    std::uint64_t rtt_samples = 0; // Never-retransmitted packets only.
    double average_rtt_ms = 0;
    double minimum_rtt_ms = 0;
    double maximum_rtt_ms = 0;
    double data_seconds = 0; // Excludes handshake, close and TIME_WAIT.
    double goodput_mbps = 0; // Decimal Mbps, not MB/s.
};

// receiver.cpp 返回的接收端统计；unique 是首次接受，written 是按序写入。
// 乱序包已收到却还不能写时 unique_bytes 会大于 written_bytes，不能混为一个进度。
// file_complete 仅在文件长度/包数和刷新关闭都成功后设 true。
struct ReceiverStats {
    // 握手元信息声明的整个文件长度，单位字节。
    std::uint64_t file_bytes = 0;
    // 根据文件长度和块大小预计的唯一 DATA 数量，空文件为 0。
    std::uint64_t total_packets = 0;
    std::uint64_t unique_packets = 0;
    std::uint64_t unique_bytes = 0;
    std::uint64_t written_bytes = 0;
    // 重复 DATA 次数，包括已写入的历史包和仍在缓存中的重复包。
    std::uint64_t duplicate_packets = 0;
    // 文件范围内但超过当前接收窗口右边界的包数；不缓存、不回成功 ACK。
    std::uint64_t out_of_window_packets = 0;
    // 序号不属于文件或载荷长度错误的 DATA 数；解码前丢弃的坏包不在这里计数。
    std::uint64_t invalid_data_packets = 0;
    // 数据 ACK 实际发送成功次数，也包含重复包的补 ACK，不包含握手/关闭 ACK。
    std::uint64_t acknowledgments_sent = 0;
    // 已缓存尚未写入的数据包峰值，用于观察乱序缓存占用，不超过 W。
    std::uint64_t peak_buffered_packets = 0;
    bool file_complete = false;
    double data_seconds = 0; // Through flush/close, excluding the wait for FIN.
    double goodput_mbps = 0;
};

// 把统计值转成 SEND_RESULT 文本，由 Logger 加时间/角色前缀输出。
// 保留三位小数；RTT 无样本显示 N/A，避免误把没有测量理解为 RTT 为零。
// 只格式化结果，不在此计时、计算窗口或关闭连接。
inline std::string format_sender_stats(const SenderStats& stats) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(3)
        << "[SEND_RESULT] bytes=" << stats.acknowledged_bytes << " packets=" << stats.acknowledged_packets
        << " transmissions=" << stats.data_transmissions << " retransmissions=" << stats.data_retransmissions
        << " ignored_acks=" << stats.ignored_acks << " peak_window_entries=" << stats.peak_window_entries
        << " data_seconds=" << stats.data_seconds << " goodput_Mbps=" << stats.goodput_mbps
        << " rtt_samples=" << stats.rtt_samples;
    if (stats.rtt_samples)
        out << " avg_rtt_ms=" << stats.average_rtt_ms << " min_rtt_ms=" << stats.minimum_rtt_ms
            << " max_rtt_ms=" << stats.maximum_rtt_ms;
    else out << " avg_rtt_ms=N/A";
    return out.str();
}

// 把接收统计拼成 RECEIVE_RESULT 文本；数据计时截止文件刷新关闭，不包含后续等待 FIN。
inline std::string format_receiver_stats(const ReceiverStats& stats) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(3)
        << "[RECEIVE_RESULT] bytes=" << stats.written_bytes << " packets=" << stats.unique_packets
        << " duplicates=" << stats.duplicate_packets << " out_of_window=" << stats.out_of_window_packets
        << " invalid_data=" << stats.invalid_data_packets << " acks_sent=" << stats.acknowledgments_sent
        << " peak_buffered_packets=" << stats.peak_buffered_packets << " data_seconds=" << stats.data_seconds
        << " goodput_Mbps=" << stats.goodput_mbps;
    return out.str();
}

// 格式化连接控制阶段发送与重传次数；DATA 和数据 ACK 使用各自收发统计。
inline std::string format_control_stats(std::uint64_t sent, std::uint64_t retransmissions) {
    return "[CONTROL_RESULT] sent=" + std::to_string(sent) +
           " retransmissions=" + std::to_string(retransmissions);
}

} // namespace lab3

#endif // LAB3_STATS_H
