#ifndef LAB3_LOGGER_H
#define LAB3_LOGGER_H

#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>

namespace lab3 {

// 级别按严重程度递增，支持用 >= threshold 过滤终端：Debug < Info < Warning < Error。
enum class LogLevel { Debug, Info, Warning, Error };
// 配置字符串转枚举，非法名称抛 invalid_argument；config.cpp 再统一为配置错误。
LogLevel parse_log_level(const std::string& value);
// 将枚举转成 DEBUG/INFO/WARNING/ERROR 前缀文字，不修改级别设置。
const char* log_level_name(LogLevel level) noexcept;

// 只读检查可选日志路径；空路径表示禁用，父目录需存在，已有路径需为普通文件。
void validate_log_file_path(const std::filesystem::path& path);
// 比较两个路径是否指向同一文件，供配置层避免日志破坏输入/输出文件。
bool same_file_path(const std::filesystem::path& a, const std::filesystem::path& b);

// 统一日志对象，由 run 创建，各模块借用其指针；每次 log 都同步格式化和输出，没有后台日志线程。
class Logger {
public:
    // console 是借用输出流，threshold 只控制终端；role 区分两端，file 非空时追加保存全部级别。
    Logger(std::ostream& console, LogLevel threshold, std::string role,
           const std::filesystem::path& file = {});
    // 持有文件流和互斥锁，禁止复制；外部传 Logger* 而不复制对象。
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;
    // 离开作用域时刷新日志，文件流成员自动关闭；日志故障与传输故障分别报告。
    ~Logger();

    // 统一实际入口，加时间/级别/角色前缀并按目标输出；message 仅在调用期间借用。
    void log(LogLevel level, std::string_view message);
    // 下列四个便捷接口只负责选择级别，实际都转调 log；事件发生时由业务模块主动调用。
    void debug(std::string_view text) { log(LogLevel::Debug, text); }
    void info(std::string_view text) { log(LogLevel::Info, text); }
    void warning(std::string_view text) { log(LogLevel::Warning, text); }
    void error(std::string_view text) { log(LogLevel::Error, text); }
    // 刷新输出并返回文件健康状态；run 可显式忽略返回值，不把它作为传输完成判据。
    bool flush(); // false if the file failed; network/file transfer can continue.
private:
    // 内部降级检查，调用方已加锁；文件失败时关闭文件日志并提示终端，不停止网络传输。
    void check_file(); // Caller holds mutex_. Reports a failed file sink once.
    // 借用终端流，不拥有它；引用所指对象必须在 Logger 存活时有效。
    std::ostream& console_;
    // 终端显示阈值；日志文件不使用此阈值过滤。
    LogLevel threshold_;
    // 发送/接收角色标签 SEND 或 RECV，不是连接状态。
    std::string role_;
    // 可选追加文件流；不配置日志文件时保持未打开。
    std::ofstream file_;
    // 文件日志失败后置 false；这不等同于网络传输失败。
    bool file_healthy_ = true;
    // Logger 创建时刻，日志显示相对此时的毫秒数，与 DATA 阶段计时起止范围不同。
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
    // 保护同一 Logger 的整行格式化和输出；并不表示传输模块依赖多线程实现。
    std::mutex mutex_;
};

} // namespace lab3

#endif // LAB3_LOGGER_H
