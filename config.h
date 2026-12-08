#ifndef LAB3_CONFIG_H
#define LAB3_CONFIG_H

#include "protocol.h"

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace lab3 {
// 前置声明：这里只声明 Logger 类型，print_config 使用指针即可，不必在此包含完整日志实现。
class Logger;

// 强类型枚举：同一个 lab3.exe 根据 Mode 选择发送或接收，不需要编译两个程序。
enum class Mode { Send, Receive };

// Config 保存一次运行的静态配置，parse_config 根据命令行填写并返回，run 读取。
// 成员默认值用于省略的选项；接收模式会把默认本地端口改为 9002。
// 它不保存运行中的窗口边界、逐包确认状态；那些属于 Connection 和收发模块。
struct Config {
    //当前程序是发送端还是接收端
    Mode mode = Mode::Send;
    //程序自己使用的地址和端口
    std::string bind_ip = "127.0.0.1";
    // 本地 Socket 绑定端口；发送默认 9001、接收默认 9002，不是报文目的端口。
    std::uint16_t bind_port = 9001;
    //报文要发往的路由程序地址和端口
    std::string router_ip = "127.0.0.1";
    // 发包目的 Router 的监听端口，需与 Router.exe 的路由器设置一致。
    std::uint16_t router_port = 9000;
    //发送端读取哪个文件
    std::filesystem::path file;
    //接收端把文件保存在哪里
    std::filesystem::path output;
    //一次最多允许多少个数据包处于发送窗口内
    std::uint32_t window = 16;
    //每个数据包最多放多少字节的文件内容
    std::uint32_t payload = 1200;
    //发出数据包后，等待确认多久才判定超时
    std::uint32_t rto_ms = 1000;
    //首次发送之外，最多允许重传多少次
    std::uint32_t max_retries = 20;
    //多长时间没有进展就结束等待
    std::uint32_t idle_timeout_ms = 120000;
    // 此级别只控制控制台；若启用日志文件，文件仍记录所有级别。
    std::string log_level = "info";
    // 可选日志路径，空值表示关闭文件日志；启用后追加全部日志级别，不截断旧记录。
    std::filesystem::path log_file; // Optional append-only full-detail log.
    //是否只检查配置
    bool check_only = false;
    // Exercise an empty connection only; no selected file is transferred.
    // 只进行零字节会话的建立和关闭，不实际传输所选文件。
    bool connection_test = false;
    // 配置解析时查询的源文件字节数，用于 SYN 元信息；不是已发送字节数。
    std::uintmax_t file_bytes = 0;
};

// 配置错误异常，继承 runtime_error 的消息构造方法；main 捕获后返回 2。
class ConfigError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// 由 main 在无参数或 --help/-h 时调用，只显示用法。
void print_help();
// 输入是不含程序名的字符串列表；解析模式、选项并检查地址、范围及文件路径。
// 返回完整 Config；错误抛异常，不创建 Socket、不进行传输。
Config parse_config(const std::vector<std::string>& args);
// 只展示配置；logger 默认为 nullptr，此时直接 cout；传日志指针时逐行按 Info 输出。
void print_config(const Config& config, Logger* logger = nullptr);

} 

#endif // LAB3_CONFIG_H
