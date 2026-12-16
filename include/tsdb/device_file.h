#pragma once

// 提供固定宽度的字节类型。
#include <cstdint>
// 提供 std::string。
#include <string>
// 提供 std::vector。
#include <vector>

// 引入磁盘记录大小常量，用于校验追加数据是否按完整记录对齐。
#include "tsdb/record.h"

// 将文件存储相关类型放入 tsdb 命名空间。
namespace tsdb {

// 稀疏索引每隔多少条记录保存一个索引项。
// 当前取 4 便于测试跨索引间隔的查询；后续压测时可以调整。
constexpr std::size_t kSparseIndexStride = 4;

// 表示一个设备对应的数据文件。
//
// 当前版本负责：
// 1. 打开或创建设备文件；
// 2. 以追加方式写入已经编码好的记录；
// 3. 打开时删除尾部不完整记录；
// 4. 在内存中维护并重建稀疏索引；
// 5. 读取文件中的全部字节供测试和恢复逻辑使用。
//
// 当前版本暂不负责：
// 1. 校验完整记录内容；
// 2. 将索引持久化到单独文件；
// 3. 处理多个写入者之间的并发协调。
class DeviceFile {
public:
    // 保存一个索引采样点的时间戳和文件偏移。
    struct IndexEntry {
        // 该索引点对应记录的时间戳。
        std::int64_t timestamp_ms;

        // 该记录在设备文件中的字节偏移。
        std::uint64_t file_offset;
    };

    // 描述某一时刻可安全查询的文件视图。
    struct QuerySnapshot {
        // 捕获快照时已经提交的文件末尾，查询不能超过这个偏移。
        std::uint64_t committed_file_end{};

        // 捕获快照时的索引副本。
        std::vector<IndexEntry> sparse_index;
    };

    // 使用 path 指定设备文件路径，并尝试打开或创建文件。
    explicit DeviceFile(const std::string& path);

    // 析构时关闭底层文件描述符。
    ~DeviceFile();

    // 禁止复制，避免两个对象意外管理同一个文件描述符。
    DeviceFile(const DeviceFile&) = delete;

    // 禁止复制赋值，理由与禁止复制构造相同。
    DeviceFile& operator=(const DeviceFile&) = delete;

    // 允许移动构造，将文件描述符的所有权转移给新对象。
    DeviceFile(DeviceFile&& other) noexcept;

    // 允许移动赋值，将文件描述符的所有权转移给当前对象。
    DeviceFile& operator=(DeviceFile&& other) noexcept;

    // 判断文件是否成功打开。
    bool is_open() const noexcept;

    // 将已经编码好的完整记录字节追加到文件末尾。
    // data 为空时返回 true；data 长度必须是 16 的整数倍。
    // 返回 false 表示本次写入没有完整完成。
    bool append(const std::vector<std::uint8_t>& data);

    // 校验时间戳顺序、编码记录并追加到文件。
    // 同一批记录的时间戳必须非递减，且不能早于文件最后一条记录。
    // 校验失败时不会写入任何字节。
    bool append_records(const std::vector<Record>& records);

    // 读取当前文件快照中的全部字节。
    // 成功时将结果写入 data，失败时尽量保持 data 原值不变。
    bool read_all(std::vector<std::uint8_t>& data) const;

    // 按文件顺序查询半开时间区间 [begin_ms, end_ms) 内的记录。
    // 结果按文件中的原始顺序写入 records。
    // begin_ms 大于 end_ms 时返回 false，输出 records 保持不变。
    bool query(
        std::int64_t begin_ms,
        std::int64_t end_ms,
        std::vector<Record>& records
    ) const;

    // 在当前状态下捕获文件末尾和索引副本。
    // 调用者应使用外部锁保证捕获期间不会有并发写入。
    bool capture_query_snapshot(
        QuerySnapshot& snapshot
    ) const;

    // 使用已经捕获的快照执行查询，不再访问可变索引状态。
    bool query(
        const QuerySnapshot& snapshot,
        std::int64_t begin_ms,
        std::int64_t end_ms,
        std::vector<Record>& records
    ) const;

private:
    // 检查文件长度，并将尾部截断到最近的完整记录边界。
    bool recover_tail();

    // 从当前文件内容重建内存稀疏索引。
    bool rebuild_index() const;

    // 从指定文件偏移读取并解码一条完整记录。
    bool read_record_at(
        std::uint64_t file_offset,
        Record& record
    ) const;

    // 保存文件路径，便于调试和后续日志扩展。
    std::string path_;

    // Linux 文件描述符；-1 表示当前没有成功打开文件。
    int fd_;

    // 当前设备文件的内存稀疏索引。
    mutable std::vector<IndexEntry> sparse_index_;

    // 标记 sparse_index_ 是否与当前文件内容一致。
    mutable bool index_valid_;

};

// 结束 tsdb 命名空间。
}  // namespace tsdb
