#include "file_io.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace lab3 {
namespace {

std::uint64_t checked_file_size(const std::filesystem::path& path) {
    if (!std::filesystem::is_regular_file(path))
        throw FileIoError("input is not an existing regular file: " + path.u8string());
    const auto size = std::filesystem::file_size(path);
    if (size > std::numeric_limits<std::uint64_t>::max())
        throw FileIoError("input size exceeds 64-bit file length");
    return static_cast<std::uint64_t>(size);
}

// 复用 protocol.cpp 的 file_packet_count 检查块大小与包数，不重复定义限制。
// 捕获 ProtocolError 并转成 FileIoError，让文件模块对外统一报告文件相关错误。
void validate_metadata(const FileMetadata& metadata) {
    try { (void)file_packet_count(metadata); }
    catch (const ProtocolError& error) { throw FileIoError(error.what()); }
}
} // namespace

// 配置解析时调用：检查输入文件并生成 FileMetadata{长度,块大小}。
// 临时 ifstream 只检查能否按二进制打开，离开函数就自动关闭，不读入整文件。
// 实际传输时 FileReader 会重新打开并核对长度，防止两阶段之间发生变化。
FileMetadata input_file_metadata(const std::filesystem::path& path, std::uint16_t payload_bytes) {
    FileMetadata metadata{checked_file_size(path), payload_bytes};
    validate_metadata(metadata);
    std::ifstream input(path, std::ios::binary);
    if (!input) throw FileIoError("input file cannot be opened for reading");
    return metadata;
}

// 只读检查：输出名不能为空，文件不能已存在，父目录必须存在。
// 允许直接接口传相对文件名，父目录默认当前目录；不主动创建目录或文件。
// 检查不能消除竞态，FileWriter 创建时仍用独占方式防止覆盖。
void validate_output_path(const std::filesystem::path& path) {
    if (path.filename().empty() || std::filesystem::exists(path))
        throw FileIoError("output must name a new file (overwrite is disabled)");
    // Permit relative filenames in direct API use, not only absolute CLI paths.
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    if (!std::filesystem::is_directory(parent))
        throw FileIoError("output parent directory does not exist");
}

// 构造输入读取器，保存路径和握手元信息；成员初始化列表先填成员再执行函数体。
// 复用元信息检查并重新比较文件大小，再用 ifstream 以 binary 模式打开。
// binary 保留图片和文本文件的原始字节，避免系统按文本模式转换换行。
FileReader::FileReader(const std::filesystem::path& path, const FileMetadata& expected)
    : path_(path), expected_(expected) {
    validate_metadata(expected_);
    if (checked_file_size(path_) != expected_.file_bytes)
        throw FileIoError("file size changed since connection metadata was created");
    input_.open(path_, std::ios::binary);
    if (!input_) throw FileIoError("cannot open input file for binary reading");
}

std::vector<std::uint8_t> FileReader::read_next_block() {
    if (finished_) throw FileIoError("input stream is already finished");
    const auto length = std::min<std::uint64_t>(expected_.payload_bytes,
                                               expected_.file_bytes - bytes_read_);
    if (length == 0) return {};
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
    // vector 已分配 length 字节；转换为 char* 是适配输入流接口，字节值本身不变。
    // gcount 查询这次实际读取量，bad 判断底层严重错误；不足预期说明不能完成这块。
    input_.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(length));
    // gcount 是实际读取字节数；短读意味着文件被截断或读取失败，不能把缺失数据继续发送。
    if (input_.gcount() != static_cast<std::streamsize>(length) || input_.bad())
        throw FileIoError("file read failed or input was truncated during transfer");
    bytes_read_ += length;
    return bytes;
}

// 发送端全部 DATA 确认后调用，要求已读完声明长度，并且实际文件末尾一致。
// peek 检查是否还有多余字节；再次查询路径长度以发现增长/截断。
// 这里只做长度/读取状态检查，不计算哈希，无法发现所有等长度内容修改。
void FileReader::finish() {
    if (finished_) throw FileIoError("input stream is already finished");
    if (bytes_read_ != expected_.file_bytes)
        throw FileIoError("input closed before all declared file bytes were read");
    if (input_.peek() != std::char_traits<char>::eof() || input_.bad() ||
        checked_file_size(path_) != expected_.file_bytes)
        throw FileIoError("file size changed or read failed during transfer");
    // peek 到 EOF 会设置流状态；先清掉预期 EOF 标志，才能单独检查后续 close 是否失败。
    input_.clear();
    input_.close();
    if (input_.fail()) throw FileIoError("input file close failed");
    finished_ = true;
}

// 构造输出写入器：保存期望字节数，独占创建新文件，交给 FILE 流写入。
// Windows 的 _wopen 使用宽字符路径支持中文，_O_BINARY 防止文本转换。
// _O_EXCL 与 _O_CREAT 组合保证同名文件已存在时失败，即使它刚在配置检查后才出现。
FileWriter::FileWriter(const std::filesystem::path& path, std::uint64_t expected_bytes)
    : expected_bytes_(expected_bytes) {
    validate_output_path(path);
#ifdef _WIN32
    // 宽字符路径支持中文；O_EXCL 保证文件存在时失败，避免检查与创建之间的竞态覆盖。
    const int descriptor = _wopen(path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                                  _S_IREAD | _S_IWRITE);
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
#endif
    if (descriptor == -1)
        throw FileIoError("cannot exclusively create output file (errno=" + std::to_string(errno) + ")");
#ifdef _WIN32
    // 将已有文件描述符包装成 FILE*，不是再次打开路径；成功后由 FILE 流负责最终关闭。
    file_ = _fdopen(descriptor, "wb");
#else
    file_ = ::fdopen(descriptor, "wb");
#endif
    // 包装流失败时还没有 FILE* 管理 descriptor，因此必须手动关描述符再报告错误。
    if (!file_) {
        const int code = errno;
#ifdef _WIN32
        _close(descriptor);
#else
        ::close(descriptor);
#endif
        throw FileIoError("cannot open binary output stream (errno=" + std::to_string(code) + ")");
    }
}

// 析构仅负责关闭尚未关闭的流，不能代替 finish 的完整性和刷新检查。
// 传输中途异常时保留部分文件供检查，下次接收要使用新文件名或先处理旧文件。
FileWriter::~FileWriter() { if (file_) std::fclose(file_); }

// receiver.cpp 已经排序去重后调用；本函数只按调用顺序追加原始字节。
// 先防止超过声明长度，再 fwrite；检查实际写入量，短写也属于失败。
// bytes_written_ 累计实际写入量，不因调用请求了更多字节就直接按请求数累计。
void FileWriter::write(const std::vector<std::uint8_t>& data) {
    if (!file_) throw FileIoError("output stream is already closed");
    if (data.size() > expected_bytes_ - bytes_written_)
        throw FileIoError("output exceeds declared file length");
    if (data.empty()) return;
    const auto written = std::fwrite(data.data(), 1, data.size(), file_);
    bytes_written_ += written;
    if (written != data.size()) throw FileIoError("binary output write failed");
}

// 文件完成入口：必须恰好写满声明字节，再 fflush 刷缓冲、fclose 关闭并检查返回值。
// 即使刷新失败也尝试关闭；关闭后置 nullptr，避免析构重复关闭。
// 两步均成功才设 finished_；这里不承诺断电持久化，也不进行 SHA-256 内容比较。
void FileWriter::finish() {
    if (!file_) throw FileIoError("output stream is already closed");
    if (bytes_written_ != expected_bytes_)
        throw FileIoError("output length does not match declared file length");
    const int flush_result = std::fflush(file_);
    const int close_result = std::fclose(file_);
    file_ = nullptr;
    if (flush_result != 0 || close_result != 0) throw FileIoError("output flush or close failed");
    finished_ = true;
}

} // namespace lab3
