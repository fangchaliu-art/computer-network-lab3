#ifndef LAB3_RECEIVER_H
#define LAB3_RECEIVER_H

#include "connection.h"
#include "stats.h"

#include <filesystem>

namespace lab3 {



// 接收阶段异常类型，例如提前FIN、缓存数据冲突或无进展超时；由 run 统一记录失败。
class ReceiverError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};


// run 接受连接后调用的可靠接收入口，connection 必须为 Established 接收端。
// output 指向尚不存在的新文件；options 提供超时和日志，窗口与元信息从 connection 读取。
// 接收窗口缓存、确认及排序后交 FileWriter 写入；不在此建立连接或关闭系统 Socket。
// 写完仍等 FIN 并补发重复DATA的ACK，FIN 暂存到 connection.pending_packet 后返回统计。
// run 随后调用 close_receiver 完成关闭；失败抛异常，部分文件保留供检查。
ReceiverStats receive_file(UdpSocket socket, const UdpEndpoint& router, Connection& connection,
                           const std::filesystem::path& output, const ConnectionOptions& options);

} // namespace lab3

#endif // LAB3_RECEIVER_H
