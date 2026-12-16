#pragma once

// 提供 std::shared_mutex。
#include <shared_mutex>
// 提供 std::string。
#include <string>
// 提供 std::vector。
#include <vector>

// 引入单设备文件存储实现。
#include "tsdb/device_file.h"

// 将并发访问封装放入 tsdb 命名空间。
namespace tsdb {

// 为单个设备文件提供基础的线程安全访问边界。
//
// 当前并发模型是：
// 1. 同一设备允许一个写线程；
// 2. 同一设备允许多个读线程；
// 3. 写入之间互斥；
// 4. 查询只在捕获快照时短暂加锁，实际读取阶段不持有外部锁；
// 5. 快照捕获和索引重建期间不能有其他线程修改 DeviceFile。
//
// 当前版本在短暂锁内获取查询快照，随后在锁外执行实际查询。
// 快照阶段使用独占锁，以便在索引失效时安全地重建索引。
class ConcurrentDeviceFile {
public:
    // 打开或创建指定路径对应的设备文件。
    explicit ConcurrentDeviceFile(const std::string& path);

    // 禁止复制，避免复制底层文件和互斥量。
    ConcurrentDeviceFile(const ConcurrentDeviceFile&) = delete;

    // 禁止复制赋值，理由与禁止复制构造相同。
    ConcurrentDeviceFile& operator=(
        const ConcurrentDeviceFile& other
    ) = delete;

    // 判断底层设备文件是否打开成功。
    bool is_open() const noexcept;

    // 在独占写锁保护下校验并追加一批记录。
    bool append_records(const std::vector<Record>& records);

    // 在共享读锁保护下查询时间范围。
    bool query(
        std::int64_t begin_ms,
        std::int64_t end_ms,
        std::vector<Record>& records
    ) const;

private:
    // 底层文件对象，负责实际文件、恢复和索引操作。
    DeviceFile device_file_;

    // 保护 device_file_ 的读写访问。
    mutable std::shared_mutex mutex_;
};

// 结束 tsdb 命名空间。
}  // namespace tsdb
