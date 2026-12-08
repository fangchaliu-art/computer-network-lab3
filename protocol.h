#ifndef LAB3_PROTOCOL_H
#define LAB3_PROTOCOL_H

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace lab3 {

// 线上首部固定 24 字节，与 sizeof(PacketHeader) 无关；inline constexpr 可在多个文件包含。
inline constexpr std::uint32_t kHeaderBytes = 24;
inline constexpr std::uint32_t kRouterMaxPacketBytes = 15000;
// 文件载荷上限=15000-24=14976 字节；完整自定义报文还包括首部。
inline constexpr std::uint32_t kMaxPayloadBytes = kRouterMaxPacketBytes - kHeaderBytes;
//允许配置的窗口上限
inline constexpr std::uint32_t kMaxWindow = 1024;
//协议标识、版本和元信息长度
inline constexpr std::uint16_t kProtocolMagic = 0x4C33; // ASCII "L3"
inline constexpr std::uint8_t kProtocolVersion = 1;
inline constexpr std::uint32_t kFileMetadataBytes = 10;

// 标志按位定义：SYN 建连、ACK 确认、FIN 关闭、DATA 文件数据、RST 异常终止。
inline constexpr std::uint8_t kFlagSyn = 0x01;
//确认
inline constexpr std::uint8_t kFlagAck = 0x02;
//请求断开连接
inline constexpr std::uint8_t kFlagFin = 0x04;
//携带文件数据
inline constexpr std::uint8_t kFlagData = 0x08;
//异常终止连接
inline constexpr std::uint8_t kFlagRst = 0x10;

// 主机内存中的逻辑首部，protocol.cpp 显式序列化成24字节线上格式。
// magic/version/length/checksum/reserved 在编码时生成，不要求调用者手动维护。
// 不要直接把此结构体地址当作线上报文字节发送，编译器可能插入对齐填充。
struct PacketHeader {
    // 默认 DATA，sender 构造 Packet 后不必再赋类型；控制报文必须覆盖此默认值。
    std::uint8_t flags = kFlagData;
    // 本次逻辑连接的非零标识，两端使用同一值；不是 IP、端口或文件长度。
    std::uint32_t session_id = 0; 
    // DATA 的文件块序号，从 0 开始，不是字节序号；控制报文的 seq 固定为 0。
    std::uint32_t seq = 0;
    // 纯 ACK 使用：数据 ACK 指定单包编号，握手为0，关闭为UINT32_MAX；需结合阶段判断。
    std::uint32_t ack = 0;
    // 本次固定窗口大小（包数），收发两端必须一致；不是当前还剩多少缓存空间。
    std::uint16_t window = 16;
};

// 逻辑报文=首部对象+可变长度字节载荷；payload 能保存任意二进制字节，包括值为0的字节。
struct Packet {
    PacketHeader header;
    std::vector<std::uint8_t> payload;
};

// 握手元信息：线上固定10字节，8字节文件总长度+2字节单包最大载荷；不含文件内容和路径名。
struct FileMetadata {
    std::uint64_t file_bytes = 0;
    std::uint16_t payload_bytes = 1200;
};

// 报文编码或解析失败异常；网络接收流程捕获后记录 DROP，等待发送端重传恢复。
class ProtocolError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// 反码校验和覆盖自定义首部和载荷；发送前清零校验字段，接收时含该字段计算应为0。
std::uint16_t compute_checksum(const std::vector<std::uint8_t>& bytes) noexcept;

// Packet → 完整可发送字节数组，检查字段并计算校验和；不操作网络。
std::vector<std::uint8_t> encode_packet(const Packet& packet);
// 收到的字节 → Packet，严格检查长度、校验和及语义；失败抛 ProtocolError。
Packet decode_packet(const std::vector<std::uint8_t>& bytes);

// FileMetadata → 固定10字节握手载荷；多字节字段按大端序写入。
std::vector<std::uint8_t> encode_file_metadata(const FileMetadata& metadata);
// 10字节握手载荷 → FileMetadata，同时验证块大小和包数限制。
FileMetadata decode_file_metadata(const std::vector<std::uint8_t>& bytes);
// 校验元信息并返回向上取整包数，空文件返回0；单次传输序号不回绕。
std::uint64_t file_packet_count(const FileMetadata& metadata);

// 生成日志文字摘要，不输出实际文件内容，也不执行发送。
std::string packet_summary(const Packet& packet);

} // namespace lab3

#endif // LAB3_PROTOCOL_H
