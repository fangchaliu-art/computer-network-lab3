#include "config.h"
#include "udp_io.h"
#include "connection.h"
#include "sender.h"
#include "receiver.h"
#include "logger.h"
#include "stats.h"

#include <iostream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace fs = std::filesystem;

namespace lab3 {

int run(const Config& config) {
    if (config.check_only) {
        print_config(config);
        std::cout << "[CHECK] configuration valid; no socket or output file created\n";
        return 0;
    }

    Logger logger(std::cout, parse_log_level(config.log_level),
                  config.mode == Mode::Send ? "SEND" : "RECV", config.log_file);
    print_config(config, &logger);

    // socket 保存操作系统的 Socket 句柄，先设为无效值
    UdpSocket socket = kInvalidUdpSocket;    
    bool initialized = false;
    try {
        // 初始化网络环境，调用 WSAStartup 请求 Winsock 2.2；
        udp_initialize();
        initialized = true;
        // 创建原生 UDP Socket
        socket = udp_open_bound({config.bind_ip, config.bind_port});
        // 查询实际绑定的 IP 和端口。
        const auto local = udp_local_endpoint(socket);
        logger.info("[UDP_READY] local=" + local.ip + ":" + std::to_string(local.port) +
                    " router=" + config.router_ip + ":" + std::to_string(config.router_port));

        const UdpEndpoint router{config.router_ip, config.router_port};
        const ConnectionOptions options{config.rto_ms, config.max_retries,
                                        config.idle_timeout_ms, &logger};

        if (config.connection_test) {
            logger.info("[CONNECTION_TEST] empty session only; selected file is not transferred");
            if (config.mode == Mode::Send) {
                // {0, payload} 构造 FileMetadata：文件长度为 0，块大小仍使用配置值。
                auto connection = connect_sender(socket, router, static_cast<std::uint16_t>(config.window),
                    {0, static_cast<std::uint16_t>(config.payload)}, options);
                close_sender(socket, router, connection, options, true);
                logger.info(format_control_stats(connection.control_sent, connection.retransmissions));
            } else {
                auto connection = accept_receiver(socket, router, static_cast<std::uint16_t>(config.window),
                                                   static_cast<std::uint16_t>(config.payload), options);
                close_receiver(socket, router, connection, options, true);
                logger.info(format_control_stats(connection.control_sent, connection.retransmissions));
            }
            logger.info("[CONNECTION_TEST_OK] closed; no file transferred or created");

        } else if (config.mode == Mode::Send) {
            const FileMetadata metadata{static_cast<std::uint64_t>(config.file_bytes),
                                        static_cast<std::uint16_t>(config.payload)};
            auto connection = connect_sender(socket, router, static_cast<std::uint16_t>(config.window),
                                              metadata, options);
            const auto stats = send_file(socket, router, connection, config.file, options);
            // 只有已确认包数等于总包数，才允许正常关闭，否则关闭函数会拒绝。
            close_sender(socket, router, connection, options,
                         stats.acknowledged_packets == stats.total_packets);
            logger.info(format_control_stats(connection.control_sent, connection.retransmissions));
            logger.info("[TRANSFER_COMPLETE] all file bytes acknowledged; connection closed");

        } else {
            auto connection = accept_receiver(socket, router, static_cast<std::uint16_t>(config.window),
                                               static_cast<std::uint16_t>(config.payload), options);
            const auto stats = receive_file(socket, router, connection, config.output, options);
            close_receiver(socket, router, connection, options, stats.file_complete);
            logger.info(format_control_stats(connection.control_sent, connection.retransmissions));
            // u8string 以 UTF-8 形式显示路径；written_bytes 是实际按序写入的字节数。
            logger.info("[RECEIVE_COMPLETE] output=" + config.output.u8string() +
                        " bytes=" + std::to_string(stats.written_bytes) + "; connection closed");
        }
    } catch (const std::exception& error) {
      
        udp_close(socket);
        if (initialized) udp_cleanup();
        logger.error(std::string("[TRANSFER_FAILED] ") + error.what());
        (void)logger.flush();
        return 3;
    }


    udp_close(socket);
    udp_cleanup();
    (void)logger.flush();
    return 0;
}

} // namespace lab3

// main 的参数整理辅助函数，返回不包含程序名的 UTF-8 字符串列表。
std::vector<std::string> command_line_args(int argc, char* argv[]) {
    std::vector<std::string> args;
#ifdef _WIN32
    (void)argc;
    (void)argv;
    int count = 0;
    // CommandLineToArgvW 按 Windows 引号规则拆分 Unicode 命令行；返回内存需 LocalFree 释放。
    auto* wide_args = CommandLineToArgvW(GetCommandLineW(), &count);
    //获取失败
    if (!wide_args) throw std::runtime_error("cannot read Windows command line");
    try {
        //从 1 开始，跳过第 0 个参数程序名
        for (int i = 1; i < count; ++i) {
            // 第一次转换只查询缓冲区大小，大小包含字符串末尾的空字符。
            const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                                wide_args[i], -1, nullptr, 0, nullptr, nullptr);
            if (!size) throw std::runtime_error("cannot encode command line as UTF-8");
            //分配空间
            std::string value(static_cast<std::size_t>(size), '\0');
            // 第二次 WideCharToMultiByte 才写入已分配缓冲区；失败抛异常，外层 catch 负责先释放参数内存。
            if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide_args[i], -1,
                                     value.data(), size, nullptr, nullptr))
                throw std::runtime_error("cannot encode command line as UTF-8");
            //移除转换结果里额外包含的末尾空字符
            value.pop_back();
            //把转换后的参数加入列表
            args.push_back(value);
        }
    } catch (...) {
        LocalFree(wide_args);
        throw;
    }
    // 正常解析完成后释放 Windows 分配的数组；此前异常分支也释放后重新抛出。
    LocalFree(wide_args);
#else
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
#endif
    return args;
}

// 操作系统进入程序的入口。
int main(int argc, char* argv[]) {
#ifdef _WIN32
    // 设置 Windows 控制台输出为 UTF-8，配合路径与日志字符串，减少中文乱码。
    SetConsoleOutputCP(CP_UTF8);
#endif
    try {
        //负责整理参数，返回字符串列表
        const auto args = command_line_args(argc, argv);
        if (args.empty()) {
            lab3::print_help();
            return 0;
        }
        // 任意位置出现 --help/-h 就显示帮助，不要求用户同时提供完整发送/接收参数。
        for (const auto& arg : args) {
            if (arg == "--help" || arg == "-h") {
                lab3::print_help();
                return 0;
            }
        }
        // 先解析并校验全部参数，再进入运行流程；ConfigError 对应退出码 2。
        return lab3::run(lab3::parse_config(args));
    // 配置错误通常来自参数缺失或不合法；返回 2，和运行中网络/文件错误区分。
    } catch (const lab3::ConfigError& error) {
        std::cerr << "[CONFIG_ERROR] " << error.what() << "\nUse --help for usage.\n";
        return 2;
    // 专门显示文件系统异常；run 内部传输阶段的异常已经由 run 统一清理处理。
    } catch (const fs::filesystem_error& error) {
        std::cerr << "[FILESYSTEM_ERROR] " << error.what() << '\n';
        return 3;
    } catch (const std::exception& error) {
        std::cerr << "[ERROR] " << error.what() << '\n';
        return 3;
    }
}
