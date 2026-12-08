// Lab 3: configuration parsing, validation and display.
#include "config.h"
#include "file_io.h"
#include "logger.h"

#include <charconv>
#include <iostream>
#include <sstream>
#include <unordered_map>

namespace fs = std::filesystem;

namespace lab3 {

// print_help（main 调用）：输出使用方法，不解析参数、不启动网络。
void print_help() {
    std::cout << R"HELP(Lab 3 - Reliable UDP file transfer: configuration module

Usage:
  lab3.exe send --file PATH [options]
  lab3.exe receive --output PATH [options]
  lab3.exe --help

Options (use separate option and value, e.g. --window 16):
  --bind-ip IPv4          Local IPv4 address (default: 127.0.0.1)
  --bind-port PORT        Local port (send: 9001, receive: 9002)
  --router-ip IPv4        Router IPv4 address (default: 127.0.0.1)
  --router-port PORT      Router port (default: 9000)
  --file PATH            Input file; required for send mode
  --output PATH          New output file; required for receive mode
  --window N             Fixed window, packets, 1..1024 (default: 16)
  --payload N            Data bytes per packet, 1..14976 (default: 1200)
  --rto-ms N             Retransmission timeout, 1..3600000 (default: 1000)
  --max-retries N        Retransmissions per packet, 0..10000 (default: 20)
  --idle-timeout-ms N    No-progress timeout, >= RTO, <= 86400000
                        (default: 120000)
  --log-level LEVEL      debug, info, warning or error (console; default: info)
  --log-file PATH        Append ALL levels to a UTF-8 file (optional)
  --check                Validate and print config; do not start transfer
  --connection-test      Establish/close an empty test session; no file transfer
  --help, -h             Show help

Both peers must use the same window and payload settings for now.
Loss and delay are configured in the teacher's Router.exe.
Router server address must match the receiver's bind address and port.
--check performs no socket operations and never creates output files.
)HELP";
}

// 匿名命名空间内的函数仅供本文件使用。
namespace {
// 整数转换辅助函数；key 用于错误提示，value 是原字符串，minimum/maximum 是合法区间。
// 成功返回 uint32_t；出现空值、溢出、非数字或越界时抛 ConfigError，由 main 报告。
// const string& 只借用字符串，避免复制；number 不会修改输入。
std::uint32_t number(const std::string& key, const std::string& value,
                     std::uint32_t minimum, std::uint32_t maximum) {
    std::uint32_t result = 0;
    // from_chars 转整数；ec 表示错误，ptr 指向第一个未转换字符。
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    // 要求非空、转换成功、整个字符串被解析且数值在范围内；7abc 也会被拒绝。
    if (value.empty() || parsed.ec != std::errc{} ||
        parsed.ptr != value.data() + value.size() ||
        result < minimum || result > maximum) {
        throw ConfigError(key + " must be an integer in [" +
                          std::to_string(minimum) + ", " +
                          std::to_string(maximum) + "]");
    }
    return result;
}
// 检查点分十进制 IPv4 地址，成功返回原字符串；不做 DNS 查询、不测试地址是否在线。
// 循环要求恰好四段，每段交给 number 检查 0..255，还拒绝前导零。
// 如 127.0.0.1 合法，127..1、256.0.0.1、localhost 都不符合本函数要求。
std::string ipv4(const std::string& key, const std::string& value) {
    std::size_t begin = 0;
    for (int part = 0; part < 4; ++part) {
        // 查找点号，npos 表示未找到；IPv4 前三段后必须有点，第四段后不能有点。
        const auto end = value.find('.', begin);
        //检查点号数量是否正确
        if ((part < 3 && end == std::string::npos) ||
            (part == 3 && end != std::string::npos)) {
            throw ConfigError(key + " must be a numeric IPv4 address");
        }
        //截取当前段
        // 截取当前段；长度为 npos 时取到结尾。
        const auto octet = value.substr(begin, end == std::string::npos
                                                 ? end : end - begin);
        // 拒绝 01 这样的前导零形式，避免地址表示歧义。
        if (octet.size() > 1 && octet.front() == '0') {
            throw ConfigError(key + " must not contain leading-zero octets");
        }
        // 每段必须是 0..255 的整数；空段、负数或字母同样会报错。
        number(key + " octet", octet, 0, 255);
        if (part < 3) begin = end + 1;
    }
    return value;
}

} // namespace

// parse_config（main 调用）：命令行字符串列表 → 校验后的 Config 对象。
// args 不包含程序名；如 {"send","--file","1.jpg","--window","7"}。
// 先使用默认值，再收集选项，最后转换数值并检查文件路径；不建立连接、不发送文件。
Config parse_config(const std::vector<std::string>& args) {
    if (args.empty()) throw ConfigError("first argument must be send or receive");
    // 使用 config.h 中的默认值，未指定的参数保留默认设置。
    Config config;
    //检查第一个参数
    if (args.front() == "send") {
        config.mode = Mode::Send;
    } else if (args.front() == "receive") {
        config.mode = Mode::Receive;
        // 发送端默认 9001，接收端默认 9002，避免两端默认占用同一端口。
        config.bind_port = 9002;
    } else {
        throw ConfigError("first argument must be send or receive");
    }

    // 这些选项必须带值；--check 和 --connection-test 是无值开关。
    const std::vector<std::string> value_options = {
        "--bind-ip", "--bind-port", "--router-ip", "--router-port",
        "--file", "--output", "--window", "--payload", "--rto-ms",
        "--max-retries", "--idle-timeout-ms", "--log-level", "--log-file"
    };
    //逐项识别选项，将带值的参数存入 options
    // 键是选项名，值还是字符串，例如 --window 对应 7，后续再转换为整数。
    std::unordered_map<std::string, std::string> options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        // 下标从 1 开始：args[0] 已用于确定 send / receive。
        const auto& key = args[i];
        // 无值开关只记录布尔值；continue 跳过本轮余下逻辑，不消耗下一项。
        if (key == "--connection-test") {
            if (config.connection_test) throw ConfigError("duplicate option: --connection-test");
            config.connection_test = true;
            continue;
        }
        if (key == "--check") {
            if (config.check_only) throw ConfigError("duplicate option: --check");
            config.check_only = true;
            continue;
        }
        // 拒绝未知和重复选项，避免拼写错误或参数设置歧义。
        bool known = false;
        for (const auto& option : value_options) known = known || key == option;
        if (!known) throw ConfigError("unknown option: " + key);
        if (options.count(key)) throw ConfigError("duplicate option: " + key);
        // 没有下一项或下一项以 -- 开头，说明缺少值；rfind(...,0)==0 检查前缀。
        if (i + 1 >= args.size() || args[i + 1].rfind("--", 0) == 0) {
            throw ConfigError("missing value for " + key);
        }
        // ++i 消耗选项值；循环末尾再递增后，下一轮读取下一个选项。
        const auto value = args[++i];
        if (value.empty()) throw ConfigError("empty value for " + key);
        // 把本轮的选项名和值加入映射；emplace 构造键值对，尚不做窗口等数值转换。
        // 重复键已在前面拒绝，因此这里不会出现同名选项覆盖旧值的歧义。
        options.emplace(key, value);
    }

    // Lambda 的 [&] 引用外部 options；找到参数就转换校验，否则采用 fallback 默认值。
    const auto get_number = [&](const char* key, std::uint32_t fallback,
                                std::uint32_t low, std::uint32_t high) {
        // find 返回迭代器；end 表示没有此选项，继续采用默认值。
        // it->second 取出值字符串，再调用上面的 number 检查整数和范围。
        const auto it = options.find(key);
        return it == options.end() ? fallback : number(key, it->second, low, high);
    };
    // count 判断是否存在，at 取得对应值；用户提供的合法值才覆盖默认地址。
    if (options.count("--bind-ip"))
        config.bind_ip = ipv4("--bind-ip", options.at("--bind-ip"));
    if (options.count("--router-ip"))
        config.router_ip = ipv4("--router-ip", options.at("--router-ip"));
    // Router 是发送目的地址，这里排除首段为 0 或 >=224 的范围。
    const auto router_first_octet = std::stoi(config.router_ip.substr(0, config.router_ip.find('.')));
    if (router_first_octet == 0 || router_first_octet >= 224)
        throw ConfigError("--router-ip must be a unicast destination address");
    // 先校验端口范围 1..65535，再转换为 16 位整数，避免溢出截断。
    config.bind_port = static_cast<std::uint16_t>(
        get_number("--bind-port", config.bind_port, 1, 65535));
    config.router_port = static_cast<std::uint16_t>(
        get_number("--router-port", config.router_port, 1, 65535));
    // 0.0.0.0 监听所有本地 IPv4 接口，也可能占用 Router 使用的端口。
    // A wildcard bind would also occupy the router's port on this computer.
    if (config.bind_port == config.router_port &&
        (config.bind_ip == config.router_ip || config.bind_ip == "0.0.0.0"))
        throw ConfigError("local and router endpoints must not conflict");

    // window 单位是包；payload 单位是文件数据字节，上限要扣除自定义协议首部。
    config.window = get_number("--window", config.window, 1, kMaxWindow);
    config.payload = get_number("--payload", config.payload, 1,
                                kRouterMaxPacketBytes - kHeaderBytes);
    // RTO 是单包重传等待时间；max_retries 不包含首次发送，0 表示不允许重传。
    config.rto_ms = get_number("--rto-ms", config.rto_ms, 1, 3600000);
    config.max_retries = get_number("--max-retries", config.max_retries, 0, 10000);
    // idle_timeout 是长期没有新进展的退出时间，与单包 RTO 不同。
    config.idle_timeout_ms = get_number("--idle-timeout-ms", config.idle_timeout_ms,
                                       1, 86400000);
    // 防止尚未等到一次重传超时，就先被无进展超时终止。
    if (config.idle_timeout_ms < config.rto_ms)
        throw ConfigError("--idle-timeout-ms must be at least --rto-ms");
    if (options.count("--log-level")) config.log_level = options.at("--log-level");
    // 复用日志模块校验级别；(void) 忽略返回值，将异常统一转成 ConfigError。
    try { (void)parse_log_level(config.log_level); }
    catch (const std::invalid_argument& error) { throw ConfigError(error.what()); }

    // 按模式处理文件：发送端只接受 --file，接收端只接受 --output。
    // 输入检查借助 file_io.cpp；这里只读取元信息或验证路径，不创建接收文件。
    if (config.mode == Mode::Send) {
        if (options.count("--output")) throw ConfigError("--output is for receive mode only");
        if (!options.count("--file")) throw ConfigError("send mode requires --file PATH");
        // u8path 解释 UTF-8 中文路径；absolute 转绝对路径；lexically_normal 规整 . 和 ..。
        config.file = fs::absolute(fs::u8path(options.at("--file"))).lexically_normal();
        try {
            // 检查文件存在、可读和分组数量可表示，并记录文件大小；这里尚未开始传输。
            config.file_bytes = input_file_metadata(config.file, static_cast<std::uint16_t>(config.payload)).file_bytes;
        } catch (const FileIoError& error) {
            throw ConfigError(error.what());
        }
    } else {
        if (options.count("--file")) throw ConfigError("--file is for send mode only");
        if (!options.count("--output")) throw ConfigError("receive mode requires --output PATH");
        config.output = fs::absolute(fs::u8path(options.at("--output"))).lexically_normal();
        // 要求输出文件不存在、父目录存在；不创建文件，实际写权限由运行时创建操作检查。
        try { validate_output_path(config.output); }
        catch (const FileIoError& error) { throw ConfigError(error.what()); }
    }
    // 日志允许追加写入；此处仅验证路径，不创建日志文件。
    if (options.count("--log-file")) {
        config.log_file = fs::absolute(fs::u8path(options.at("--log-file"))).lexically_normal();
        try {
            // 调用 logger.cpp 的路径检查：父目录存在，已有路径必须是普通文件。
            // 日志可追加，但不能与源文件或接收文件为同一文件，避免日志内容污染传输数据。
            validate_log_file_path(config.log_file);
            // 日志不能指向输入/输出文件，避免破坏数据；比较考虑路径规范化和文件等价性。
            if (same_file_path(config.log_file, config.file) || same_file_path(config.log_file, config.output))
                throw ConfigError("log file must differ from input and output files");
        } catch (const std::invalid_argument& error) { throw ConfigError(error.what()); }
    }
    // 检查通过后返回配置；主函数据此执行 --check 或启动实际通信。
    return config;
}

// print_config：展示 Config 中最终生效的值，不改变配置。
void print_config(const Config& config, Logger* logger) {
    // 先在内存中拼接文本，再交给 Logger 或终端。
    std::ostringstream text;
    text << "[CONFIG] mode=" << (config.mode == Mode::Send ? "send" : "receive")
              << "\n[CONFIG] local=" << config.bind_ip << ':' << config.bind_port
              << "\n[CONFIG] router=" << config.router_ip << ':' << config.router_port
              << "\n[CONFIG] window_packets=" << config.window
              << " payload_bytes=" << config.payload
              << " max_data_datagram_bytes=" << config.payload + kHeaderBytes
              << "\n[CONFIG] rto_ms=" << config.rto_ms
              << " max_retries=" << config.max_retries
              << " idle_timeout_ms=" << config.idle_timeout_ms
              << "\n[CONFIG] log_level=" << config.log_level << '\n';
    // 按模式处理文件：发送端只接受 --file，接收端只接受 --output。
    // 输入检查借助 file_io.cpp；这里只读取元信息或验证路径，不创建接收文件。
    if (config.mode == Mode::Send) {
        // 向上取整：整除商 + 有余数时额外的一包；空文件包数为 0。
        const auto packets = config.file_bytes / config.payload +
                             (config.file_bytes % config.payload != 0);
        text << "[CONFIG] input=" << config.file.u8string()
                  << "\n[CONFIG] file_bytes=" << config.file_bytes
                  << " data_packets=" << packets << '\n';
    } else {
        text << "[CONFIG] output=" << config.output.u8string() << '\n';
    }
    text << "[CONFIG] loss and delay: configure Router.exe separately\n";
    text << "[CONFIG] log_file=" << (config.log_file.empty() ? "disabled" : config.log_file.u8string()) << '\n';
    // 有 Logger 时逐行按 Info 级别输出；否则直接打印到终端。
    if (logger) {
        std::istringstream lines(text.str());
        for (std::string line; std::getline(lines, line);) logger->info(line);
    } else {
        std::cout << text.str();
    }
}

} // namespace lab3
