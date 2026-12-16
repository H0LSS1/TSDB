// 引入线程安全设备文件接口。
#include "tsdb/concurrent_device_file.h"

// 提供原子变量，用于在线程之间报告失败。
#include <atomic>
// 提供文件路径操作。
#include <filesystem>
// 提供 std::cerr。
#include <iostream>
// 提供 std::string。
#include <string>
// 提供 std::thread。
#include <thread>
// 提供 std::vector。
#include <vector>
// 提供 getpid()，用于生成临时测试路径。
#include <unistd.h>

// 将测试辅助函数限制在当前文件内。
namespace {

// 检查查询结果是否按时间戳非递减排列，并且位于查询区间内。
bool is_valid_query_result(
    const std::vector<tsdb::Record>& records,
    std::int64_t begin_ms,
    std::int64_t end_ms
) {
    // 逐条检查查询结果。
    for (std::size_t i = 0; i < records.size(); ++i) {
        // 所有结果都必须满足半开区间条件。
        if (records[i].timestamp_ms < begin_ms ||
            records[i].timestamp_ms >= end_ms) {
            return false;
        }

        // 从第二条记录开始，检查时间戳是否非递减。
        if (i > 0 &&
            records[i].timestamp_ms < records[i - 1].timestamp_ms) {
            return false;
        }
    }

    // 所有记录都满足约束。
    return true;
}

// 输出失败名称，并返回 false。
bool report_failure(const char* test_name) {
    // 输出测试失败信息。
    std::cerr << "FAILED: " << test_name << '\n';

    // 表示失败。
    return false;
}

// 结束匿名命名空间。
}  // namespace

// 测试程序返回 0 表示并发测试全部通过。
int main() {
    // 构造当前进程独有的临时测试文件路径。
    const std::filesystem::path file_path =
        std::filesystem::temp_directory_path() /
        ("tsdb_concurrent_test_" +
         std::to_string(static_cast<long long>(::getpid())) +
         ".bin");

    // 删除上一次异常退出留下的测试文件。
    std::error_code remove_error;
    std::filesystem::remove(file_path, remove_error);

    // 创建线程安全的单设备文件对象。
    tsdb::ConcurrentDeviceFile device_file(file_path.string());

    // 检查文件是否成功打开并完成初始化。
    if (!device_file.is_open()) {
        return report_failure("open concurrent device file") ? 0 : 1;
    }

    // 在线程之间共享失败状态；任意线程失败后都将其设为 true。
    std::atomic<bool> worker_failed{false};

    // 启动一个写线程，模拟单写入者持续追加记录。
    std::thread writer([&device_file, &worker_failed]() {
        // 写入 100 批数据，每批 10 条记录。
        for (int batch = 0; batch < 100; ++batch) {
            // 准备当前批次的记录。
            std::vector<tsdb::Record> records;
            records.reserve(10);

            // 为当前批次生成连续时间戳。
            for (int offset = 0; offset < 10; ++offset) {
                // 总时间戳范围为 [0, 1000)。
                const std::int64_t timestamp =
                    static_cast<std::int64_t>(batch * 10 + offset);

                // 将记录加入当前批次。
                records.push_back(tsdb::Record{
                    timestamp,
                    static_cast<std::uint32_t>(offset),
                    static_cast<std::int32_t>(timestamp)
                });
            }

            // 追加失败时报告共享失败状态并停止写入。
            if (!device_file.append_records(records)) {
                worker_failed.store(true);
                return;
            }
        }
    });

    // 保存读线程对象。
    std::vector<std::thread> readers;
    readers.reserve(4);

    // 启动 4 个读线程，模拟多个并发查询者。
    for (int reader_id = 0; reader_id < 4; ++reader_id) {
        // reader_id 用于区分线程，当前逻辑中不需要额外使用。
        (void)reader_id;

        // 启动一个读线程。
        readers.emplace_back([&device_file, &worker_failed]() {
            // 每个读线程重复查询 200 次。
            for (int iteration = 0; iteration < 200; ++iteration) {
                // 保存当前查询结果。
                std::vector<tsdb::Record> records;

                // 查询当前已经提交的全部时间范围。
                if (!device_file.query(0, 1000, records)) {
                    worker_failed.store(true);
                    return;
                }

                // 查询结果必须满足区间和顺序约束。
                if (!is_valid_query_result(records, 0, 1000)) {
                    worker_failed.store(true);
                    return;
                }

                // 让出一次执行机会，增加读写交错概率。
                std::this_thread::yield();
            }
        });
    }

    // 等待写线程结束。
    writer.join();

    // 等待所有读线程结束。
    for (std::thread& reader : readers) {
        reader.join();
    }

    // 任意工作线程报告失败时，测试失败。
    if (worker_failed.load()) {
        std::filesystem::remove(file_path, remove_error);
        return report_failure("concurrent read write operations") ? 0 : 1;
    }

    // 并发执行结束后进行一次最终完整查询。
    std::vector<tsdb::Record> final_records;
    if (!device_file.query(0, 1000, final_records)) {
        std::filesystem::remove(file_path, remove_error);
        return report_failure("final concurrent query") ? 0 : 1;
    }

    // 100 批乘以每批 10 条，最终应有 1000 条记录。
    if (final_records.size() != 1000 ||
        !is_valid_query_result(final_records, 0, 1000)) {
        std::filesystem::remove(file_path, remove_error);
        return report_failure("final record count and order") ? 0 : 1;
    }

    // 删除测试文件。
    std::filesystem::remove(file_path, remove_error);

    // 报告测试成功。
    return 0;
}
