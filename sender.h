#ifndef LAB3_SENDER_H
#define LAB3_SENDER_H

#include "connection.h"
#include "stats.h"

#include <filesystem>

namespace lab3 {



// 发送阶段异常类型，继承标准异常的消息构造方法；run 最终输出失败并清理资源。
class SenderError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// run 建立连接后调用的可靠发送入口。
// socket 是已绑定本地的 UDP 句柄，router 是转发目标，connection 必须为 Established 发送端。
// file 是源文件路径，options 是 RTO/重传上限/日志；Connection 按引用传递以便异常更新状态。
// 成功返回 SenderStats，表示所有 DATA 已确认；连接尚未关闭，run 还需调用 close_sender。
// 不直接执行系统 Socket 关闭；文件、网络或超时错误抛异常并尽力通知对方 RST。
SenderStats send_file(UdpSocket socket, const UdpEndpoint& router, Connection& connection,
                      const std::filesystem::path& file, const ConnectionOptions& options);

} // namespace lab3

#endif // LAB3_SENDER_H
