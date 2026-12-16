// 本文件实现单设备文件的第一版并发访问控制。
//
// 并发知识说明：
// 1. 线程安全不是让每个函数自动安全，而是明确规定共享状态的访问边界。
//    本类把 DeviceFile 和它的索引看作一个整体状态。
// 2. std::shared_mutex 支持两种锁：
//    unique_lock 代表独占写锁，同一时刻只能有一个持有者；
//    shared_lock 代表共享读锁，多个读线程可以同时持有。
// 3. append_records() 会修改文件和内存索引，因此必须使用独占锁。
// 4. query() 当前只读取文件和索引，因此使用共享锁。
// 5. 当前版本在短暂独占锁内复制“索引快照和已提交文件末尾”，
//    随后释放锁并在锁外执行查询，从而减少读写互相阻塞的时间。
// 6. 使用独占锁是因为索引失效时需要在快照阶段重建索引。
// 7. 快照末尾限制查询读取范围；写线程之后追加的数据不会进入本次查询。

// 引入线程安全设备文件的公共声明。
#include "tsdb/concurrent_device_file.h"

// 提供 std::shared_lock 和 std::unique_lock。
#include <mutex>

// 将实现放入 tsdb 命名空间。
namespace tsdb {

// 构造线程安全设备文件包装器。
ConcurrentDeviceFile::ConcurrentDeviceFile(
    const std::string& path
)
    // 先构造底层 DeviceFile，使其完成打开、尾部恢复和索引重建。
    : device_file_(path),
      // 默认构造未加锁的共享互斥量。
      mutex_() {
}

// 判断底层文件是否成功打开。
bool ConcurrentDeviceFile::is_open() const noexcept {
    // 读取底层状态时加共享锁，保持访问规则统一。
    const std::shared_lock<std::shared_mutex> lock(mutex_);

    // 返回底层 DeviceFile 的打开状态。
    return device_file_.is_open();
}

// 在独占写锁下追加一批记录。
bool ConcurrentDeviceFile::append_records(
    const std::vector<Record>& records
) {
    // 独占锁阻止其他写入和查询同时访问 DeviceFile。
    const std::unique_lock<std::shared_mutex> lock(mutex_);

    // 将顺序校验、编码、文件追加和索引更新交给底层对象。
    return device_file_.append_records(records);
}

// 在短暂共享锁下捕获快照，再在锁外执行时间范围查询。
bool ConcurrentDeviceFile::query(
    std::int64_t begin_ms,
    std::int64_t end_ms,
    std::vector<Record>& records
) const {
    // 准备保存文件末尾和索引副本的查询快照。
    DeviceFile::QuerySnapshot snapshot;

    // 只在捕获快照期间持有共享锁。
    {
        // 独占锁保证索引重建和快照复制期间不会发生并发修改。
        const std::unique_lock<std::shared_mutex> lock(mutex_);

        // 快照捕获失败时，查询也失败。
        if (!device_file_.capture_query_snapshot(snapshot)) {
            return false;
        }
    }
    // 独占锁保存快照，查询只在快照上
    // 释放锁后，根据快照读取已经提交范围内的数据。
    return device_file_.query(
        snapshot,
        begin_ms,
        end_ms,
        records
    );
}

// 结束 tsdb 命名空间。
}  // namespace tsdb
