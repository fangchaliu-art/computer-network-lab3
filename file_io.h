#ifndef LAB3_FILE_IO_H
#define LAB3_FILE_IO_H

#include "protocol.h"

#include <cstdio>
#include <filesystem>
#include <fstream>

namespace lab3 {

// 文件检查和读写失败异常；收发模块捕获后中止会话，run 最终记录失败。
class FileIoError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// 配置阶段验证普通文件、可读性、大小和块数，返回用于 SYN 的长度/块大小，不加载整文件。
FileMetadata input_file_metadata(const std::filesystem::path& path, std::uint16_t payload_bytes);
// 只验证新文件名和父目录，不创建文件；实际创建还要用独占方式防止竞态覆盖。
void validate_output_path(const std::filesystem::path& path);

// 流式二进制输入器，sender 每次需要一个新包时调用 read_next_block，不把整文件装入内存。
class FileReader {
public:
    // 保存期望元信息，复查实际长度并打开二进制输入；长度改变就拒绝发送。
    FileReader(const std::filesystem::path& path, const FileMetadata& expected);
    // 禁止复制文件流及读取进度；一个输入器管理一次读取，避免重复共享状态。
    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;

    // 返回最多 payload_bytes 字节，末块不补零；声明数据读完返回空数组，读取错误抛异常。
    std::vector<std::uint8_t> read_next_block();
    // 显式完成检查后关闭；finished() 为 true 才表示验证通过，析构释放资源本身不等同于成功。
    void finish();
    // 查询累计实际读取量，只读接口，不推动输入流。
    std::uint64_t bytes_read() const noexcept { return bytes_read_; }
    bool finished() const noexcept { return finished_; }
private:
    std::filesystem::path path_;
    FileMetadata expected_;
    std::ifstream input_;
    std::uint64_t bytes_read_ = 0;
    bool finished_ = false;
};

// 输出器只按调用顺序追加字节，不按报文序号排序，也不去重；这些由 receiver 完成。
class FileWriter {
public:
    // 以独占二进制方式创建新文件，保存 expected_bytes 用于写入上限和最终检查。
    FileWriter(const std::filesystem::path& path, std::uint64_t expected_bytes);
    // 禁止复制，避免多个对象重复关闭同一个 FILE*；写入器独自管理此资源。
    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;
    // 析构时关闭尚未关闭的流，中途失败的部分文件保留；正常完成必须另调用 finish。
    ~FileWriter();

    // 追加一份已经按序整理的数据，检查不超总长度和 fwrite 完整写入。
    void write(const std::vector<std::uint8_t>& data);
    // 显式完成检查后关闭；finished() 为 true 才表示验证通过，析构释放资源本身不等同于成功。
    void finish();
    // 查询实际累计写入字节，不包含重复 DATA；const 查询不改变文件位置。
    std::uint64_t bytes_written() const noexcept { return bytes_written_; }
    bool finished() const noexcept { return finished_; }
private:
    // FILE* 管理已创建的二进制文件；nullptr 表示尚未打开或已经关闭。
    std::FILE* file_ = nullptr;
    std::uint64_t expected_bytes_ = 0;
    std::uint64_t bytes_written_ = 0;
    bool finished_ = false;
};

} // namespace lab3

#endif // LAB3_FILE_IO_H
