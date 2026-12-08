#include "logger.h"

#include <algorithm>
#include <cwctype>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace lab3 {

// 把配置字符串转换成日志枚举
LogLevel parse_log_level(const std::string& value) {
    if (value == "debug") return LogLevel::Debug;
    if (value == "info") return LogLevel::Info;
    if (value == "warning") return LogLevel::Warning;
    if (value == "error") return LogLevel::Error;
    throw std::invalid_argument("--log-level must be debug, info, warning or error");
}

// 枚举转可读大写文字用于日志前缀；不执行输出，也不修改当前日志阈值。
const char* log_level_name(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Warning: return "WARNING";
    case LogLevel::Error: return "ERROR";
    }
    return "UNKNOWN";
}

// 只检查路径形式、已有对象类型与父目录；空路径表示不启用文件日志。
// 允许已有普通文件，后面会追加；不在检查时创建文件，真正打开时仍可能失败。
void validate_log_file_path(const std::filesystem::path& path) {
    if (path.empty()) return;
    if (path.filename().empty()) throw std::invalid_argument("log path must name a file");
    if (std::filesystem::exists(path) && !std::filesystem::is_regular_file(path))
        throw std::invalid_argument("existing log path must be a regular file");
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    if (!std::filesystem::is_directory(parent))
        throw std::invalid_argument("log parent directory does not exist");
}

// config.cpp 用此函数防止日志路径指向发送/接收文件。
// 两个对象都存在时用 equivalent 比较实际文件（也能发现硬链接），否则规范化路径比较。
// Windows 额外统一大小写；空路径表示未指定，直接认为不同。
bool same_file_path(const std::filesystem::path& a, const std::filesystem::path& b) {
    if (a.empty() || b.empty()) return false;
    if (std::filesystem::exists(a) && std::filesystem::exists(b) && std::filesystem::equivalent(a, b))
        return true;
    auto left = std::filesystem::weakly_canonical(a).native();
    auto right = std::filesystem::weakly_canonical(b).native();
#ifdef _WIN32
    std::transform(left.begin(), left.end(), left.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    std::transform(right.begin(), right.end(), right.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
#endif
    return left == right;
}

// run 创建日志对象时调用，console 是借用的输出流，threshold 控制终端级别。
// role 标记 SEND/RECV；path 非空就按 binary|app 打开，不截断以前的记录。
// 成员初始化列表保存引用/配置，std::move(role) 转移字符串；打开失败向上抛异常。
// 构造完成输出 LOG_START；run_id 来自单调时钟计数，用于区分运行，不是日期时间戳。
Logger::Logger(std::ostream& console, LogLevel threshold, std::string role,
               const std::filesystem::path& path)
    : console_(console), threshold_(threshold), role_(std::move(role)) {
    validate_log_file_path(path);
    if (!path.empty()) {
        file_.open(path, std::ios::binary | std::ios::app);
        if (!file_) throw std::runtime_error("cannot open log file for appending: " + path.u8string());
    }
    info("[LOG_START] run_id=" + std::to_string(started_.time_since_epoch().count()) +
         " console_level=" + log_level_name(threshold_));
}

// 对象离开作用域时主动刷新剩余日志；文件流成员随后自动关闭。
Logger::~Logger() { (void)flush(); }

// 仅在已打开的文件流出现错误时执行降级：记录不健康状态、关闭文件、提示终端。
// 关闭后后续 log 不再重复写此文件；网络和文件传输本身继续，不伪造传输失败。
// 调用者已经持有 mutex_，此函数不再次加同一个锁，避免死锁。
void Logger::check_file() {
    if (file_.is_open() && !file_) {
        file_healthy_ = false;
        file_.close();
        console_ << "[LOGGER_ERROR] file logging failed; transfer continues without file logging\n";
        console_.flush();
    }
}

// 各模块共用的实际输出函数：加锁 → 算相对时间 → 拼整行 → 分别写终端和文件。
// message 是借用的 string_view，只在调用期间使用，不保存这个视图。
// 格式化和写入均在同一个锁内，保证同一 Logger 的多线程调用不会交错拆行。
void Logger::log(LogLevel level, std::string_view message) {
    // RAII 锁在作用域结束自动释放，保证一条日志输出完整，避免并发交错。
    std::lock_guard<std::mutex> guard(mutex_);
    // steady_clock 当前值减对象创建时刻，转成 double 毫秒，避免系统日期调整影响相对时间。
    const auto elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started_).count();
    // 内存字符串流先拼完整一行；fixed/setprecision(3) 让相对毫秒显示三位小数。
    std::ostringstream line;
    line << "[+" << std::fixed << std::setprecision(3) << elapsed << "ms] ["
         << log_level_name(level) << "] [" << role_ << "] " << message << '\n';
    // str() 得到本条完整日志；终端与文件使用同一文本，便于对照。
    const auto text = line.str();
    // 只对终端应用阈值，例如 Info 会显示 Info/Warning/Error，隐藏 Debug；随后立即刷新终端。
    if (level >= threshold_) {
        console_ << text;
        console_.flush();
    }
    // 文件不按终端阈值过滤，保存本次调用的全部级别；Warning 及以上立即刷新，再检查写入状态。
    if (file_.is_open()) {
        file_ << text;
        // 警告及错误立即刷新，普通日志可缓冲，减少频繁磁盘刷新开销。
        if (level >= LogLevel::Warning) file_.flush();
        check_file();
    }
}

// run 收尾和析构时调用：刷新终端以及已打开的文件，并检查文件健康状态。
// 返回 false 说明文件日志曾失败；调用方可用 (void) 明确忽略此返回值。
// 这不是传输成功判据，传输完成还要看收发和连接模块结果。
bool Logger::flush() {
    // RAII 锁在作用域结束自动释放，保证一条日志输出完整，避免并发交错。
    std::lock_guard<std::mutex> guard(mutex_);
    console_.flush();
    // 文件不按终端阈值过滤，保存本次调用的全部级别；Warning 及以上立即刷新，再检查写入状态。
    if (file_.is_open()) { file_.flush(); check_file(); }
    return file_healthy_;
}

} // namespace lab3
