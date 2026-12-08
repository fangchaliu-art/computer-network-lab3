#include "protocol.h"

#include <limits>

//发送：Packet对象 → 检查字段 → 编码首部和载荷 → 计算校验和 → 字节数组
//接收：字节数组 → 检查长度和校验和 → 还原字段 → 检查字段 → Packet对象
namespace lab3 {
namespace {
// 把 16 位整数写入 out 从 offset 开始的两个字节：高 8 位在前，低 8 位在后。
// 例如 0x1234 编成 0x12、0x34；static_cast<uint8_t> 截取所需低 8 位。
// 此辅助函数不扩容、不检查偏移，调用者先分配完整的首部或元信息空间。
void put16(std::vector<std::uint8_t>& out, std::size_t offset, std::uint16_t value) {
    out[offset] = static_cast<std::uint8_t>(value >> 8);
    out[offset + 1] = static_cast<std::uint8_t>(value);
}

// put16 的 32 位版本：依次右移 24、16、8、0 位，写出四个字节。
// 使用显式大端编码，不依赖结构体内存布局，也不需要把整数指针强转后访问。
void put32(std::vector<std::uint8_t>& out, std::size_t offset, std::uint32_t value) {
    for (std::size_t i = 0; i < 4; ++i)
        out[offset + i] = static_cast<std::uint8_t>(value >> (24 - 8 * i));
}

// put16 的逆过程：第一个字节左移 8 位，再与第二个字节按位或，得到整数。
// 调用者先检查输入长度，保证 offset 和 offset+1 可以安全访问。
std::uint16_t get16(const std::vector<std::uint8_t>& in, std::size_t offset) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(in[offset]) << 8) | in[offset + 1]);
}

// 按大端序读取四字节；每读一个字节就把已累计的数左移 8 位，再拼入新字节。
// 结果是普通 C++ 整数，后续可以直接比较或参与算术运算。
std::uint32_t get32(const std::vector<std::uint8_t>& in, std::size_t offset) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) value = (value << 8) | in[offset + i];
    return value;
}
// 把合法标志组合变为日志文字；同时承担报文类型白名单检查。
// 虽然 flags 使用比特位，本协议只接受下列组合，并非任意组合都有效。
// 未知组合抛 ProtocolError，让上层丢弃无效报文。
const char* flag_name(std::uint8_t flags) {
    switch (flags) {
    case kFlagSyn: return "SYN";
    case kFlagSyn | kFlagAck: return "SYN|ACK";
    case kFlagAck: return "ACK";
    case kFlagFin: return "FIN";
    case kFlagData: return "DATA";
    case kFlagRst: return "RST";
    default: throw ProtocolError("unsupported packet flags");
    }
}
// 元信息检查：块大小合法且包数能用当前序号设计表示。
// 包数使用 F/L + (F%L!=0) 向上取整，避免先计算 F+L-1 造成大整数溢出。
// 包数最多 UINT32_MAX，DATA 从 0 编号，因此最大 DATA 序号为 UINT32_MAX-1。
void validate_metadata(const FileMetadata& metadata) {
    //检查数据块大小
    if (metadata.payload_bytes == 0 || metadata.payload_bytes > kMaxPayloadBytes)
        throw ProtocolError("metadata payload size must be in [1, 14976]");
    //计算需要多少个数据包
    const auto count = metadata.file_bytes / metadata.payload_bytes +
                       (metadata.file_bytes % metadata.payload_bytes != 0);
    //检查包数量是否超出当前设计的限制
    // 单次传输不允许序号回绕；最大 DATA 序号为 UINT32_MAX-1，UINT32_MAX 留给关闭确认。
    if (count > std::numeric_limits<std::uint32_t>::max())
        throw ProtocolError("file needs too many packets for a non-wrapping session");
}
// 检查逻辑 Packet 是否符合协议，编码前和解码后都会调用。
// 这里只检查类型、会话非零、窗口范围和载荷等结构性规则；
// 具体会话是否匹配、DATA 序号是否在窗口内，还要由 connection/sender/receiver 判断。
void validate_packet(const Packet& packet) {
    const auto& h = packet.header;
    // 只利用 flag_name 对类型白名单的验证，不需要它返回的名称，故用 (void) 忽略。
    // 非法类型会直接抛异常；不是通过返回 UNKNOWN 让错误报文继续传输。
    (void)flag_name(h.flags);
    if (h.session_id == 0) throw ProtocolError("session ID must not be zero");
    if (h.window == 0 || h.window > kMaxWindow)
        throw ProtocolError("window size must be in [1, 1024]");
    if (packet.payload.size() > kMaxPayloadBytes)
        throw ProtocolError("packet exceeds router datagram size limit");
    if (h.flags != kFlagData && h.seq != 0)
        throw ProtocolError("control packet seq must be zero");
    if (h.flags != kFlagAck && h.ack != 0)
        throw ProtocolError("ack field is only used by pure ACK packets");

    // SYN/SYN-ACK 的载荷必须能解码成合法 10 字节元信息。
    // DATA 必须包含文件字节；ACK、FIN、RST 均不携带文件内容，空文件不会发送空 DATA。
    if (h.flags == kFlagSyn || h.flags == (kFlagSyn | kFlagAck)) {
        (void)decode_file_metadata(packet.payload);
    } else if (h.flags == kFlagData) {
        if (packet.payload.empty()) throw ProtocolError("DATA must contain file bytes");
    } else if (!packet.payload.empty()) {
        throw ProtocolError("ACK/FIN/RST must not contain a payload");
    }
}

} // namespace
// 16 位反码校验和
std::uint16_t compute_checksum(const std::vector<std::uint8_t>& bytes) noexcept {
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < bytes.size(); i += 2) {
        // 两个字节组成一个 16 位字；奇数长度时最后字节放高 8 位，低位逻辑补零，不改原报文。
        std::uint32_t word = static_cast<std::uint32_t>(bytes[i]) << 8;
        if (i + 1 < bytes.size()) word |= bytes[i + 1];
        sum += word;
        // 反码加法：高 16 位进位折回低 16 位，而不是直接丢弃进位。
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    // 随后取反得到校验和。奇数尾字节的逻辑补零只参与计算，不实际发送。
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    // 最后逐位取反；验证含校验和的报文时，求和应为全 1，取反结果即 0。
    return static_cast<std::uint16_t>(~sum);
}



// 连接模块构造 SYN/SYN-ACK 时调用：FileMetadata → 10 字节数组。
// 先检查元信息，再按高 32 位、低 32 位写入文件长度
std::vector<std::uint8_t> encode_file_metadata(const FileMetadata& metadata) {
    validate_metadata(metadata);
    std::vector<std::uint8_t> bytes(kFileMetadataBytes, 0);
    // 64 位文件长度分成高、低两个 32 位数编码，之后追加 2 字节块大小。
    put32(bytes, 0, static_cast<std::uint32_t>(metadata.file_bytes >> 32));
    put32(bytes, 4, static_cast<std::uint32_t>(metadata.file_bytes));
    put16(bytes, 8, metadata.payload_bytes);
    return bytes;
}

// 严格要求 10 字节，再恢复文件长度与块大小。
// 解析后重新验证元信息；只有长度对但字段非法也不能接受。
FileMetadata decode_file_metadata(const std::vector<std::uint8_t>& bytes) {
    if (bytes.size() != kFileMetadataBytes)
        throw ProtocolError("SYN metadata must be exactly 10 bytes");
    FileMetadata metadata;
    metadata.file_bytes = (static_cast<std::uint64_t>(get32(bytes, 0)) << 32) |
                          get32(bytes, 4);
    metadata.payload_bytes = get16(bytes, 8);
    validate_metadata(metadata);
    return metadata;
}


std::uint64_t file_packet_count(const FileMetadata& metadata) {
    validate_metadata(metadata);
    return metadata.file_bytes / metadata.payload_bytes +
           (metadata.file_bytes % metadata.payload_bytes != 0);
}
// 发送入口：Packet → 字节数组。校验逻辑字段后分配 24 字节全零首部。
// 调用 put16/put32 按约定偏移编码，追加 payload，最后计算并填入 checksum。
// 返回值可直接交给 udp_send；该函数本身不操作 Socket。
std::vector<std::uint8_t> encode_packet(const Packet& packet) {
    validate_packet(packet);
    //创建 24 个零字节，作为首部空间
    std::vector<std::uint8_t> bytes(kHeaderBytes, 0);
    // 偏移布局：0魔数、2版本、3标志、4会话、8序号、12确认号、16窗口、18长度、20校验和、22保留。
    put16(bytes, 0, kProtocolMagic);
    bytes[2] = kProtocolVersion;
    bytes[3] = packet.header.flags;
    put32(bytes, 4, packet.header.session_id);
    put32(bytes, 8, packet.header.seq);
    put32(bytes, 12, packet.header.ack);
    put16(bytes, 16, packet.header.window);
    put16(bytes, 18, static_cast<std::uint16_t>(packet.payload.size()));
    //追加载荷
    bytes.insert(bytes.end(), packet.payload.begin(), packet.payload.end());
    // 此时校验和与保留字段仍为零；对完整首部和载荷计算后写入校验和字段。
    put16(bytes, 20, compute_checksum(bytes));
    return bytes;
}

// 接收入口：字节数组 → Packet。先检查长度，才读固定偏移，避免越界。
// 再检查载荷长度、校验和、魔数、版本和保留位，之后恢复字段并执行语义检查。
// 错误抛 ProtocolError，由 connection.cpp 捕获记录 DROP；不会为坏包发送成功 ACK。
Packet decode_packet(const std::vector<std::uint8_t>& bytes) {
    // Check bounds before reading any fixed offsets or trusting the length field.
    if (bytes.size() < kHeaderBytes) throw ProtocolError("truncated protocol header");
    if (bytes.size() > kRouterMaxPacketBytes) throw ProtocolError("oversized packet");
    if (bytes.size() != kHeaderBytes + get16(bytes, 18))
        throw ProtocolError("payload length does not match datagram length");
    if (compute_checksum(bytes) != 0) throw ProtocolError("checksum mismatch");
    if (get16(bytes, 0) != kProtocolMagic) throw ProtocolError("wrong protocol magic");
    if (bytes[2] != kProtocolVersion) throw ProtocolError("unsupported protocol version");
    if (get16(bytes, 22) != 0) throw ProtocolError("reserved field must be zero");

    Packet packet;
    packet.header.flags = bytes[3];
    packet.header.session_id = get32(bytes, 4);
    packet.header.seq = get32(bytes, 8);
    packet.header.ack = get32(bytes, 12);
    packet.header.window = get16(bytes, 16);
    // 从第 24 字节开始复制载荷；begin()+kHeaderBytes 之前都是自定义首部。
    // 首部校验完成后才交给 validate_packet 再检查类型与载荷的组合规则。
    packet.payload.assign(bytes.begin() + kHeaderBytes, bytes.end());
    validate_packet(packet);
    return packet;
}

// 只生成日志摘要，不发送报文：类型、会话、seq、ack、窗口和载荷长度。
// 连接模块把它用于 SEND/RECV 日志，文件数据本身不直接打印。
std::string packet_summary(const Packet& packet) {
    return std::string(flag_name(packet.header.flags)) +
           " session=" + std::to_string(packet.header.session_id) +
           " seq=" + std::to_string(packet.header.seq) +
           " ack=" + std::to_string(packet.header.ack) +
           " window=" + std::to_string(packet.header.window) +
           " length=" + std::to_string(packet.payload.size());
}

} // namespace lab3
