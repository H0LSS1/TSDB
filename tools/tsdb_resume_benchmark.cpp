// 本文件按照简历中的口径执行一次可复现的本地存储基准。
//
// 基准口径：
// 1. 创建 10 个设备文件，每个设备写入 100000 条记录，总计 1000000 条。
// 2. 每次以 256 条记录组成一个批次追加。
// 3. 在单设备 100000 条数据上，对同一个时间区间分别执行顺序扫描和索引查询。
// 4. 重复查询并输出 p50、p95，避免只观察一次偶然耗时。
//
// 注意：本程序测量的是当前实现和当前机器上的结果；没有启用 fsync，
// 因此写入速度不能直接等同于物理磁盘持久化速度。

// 引入编解码和设备文件接口。
#include "tsdb/codec.h"
#include "tsdb/device_file.h"

// 提供排序和百分位计算所需算法。
#include <algorithm>
// 提供时间测量。
#include <chrono>
// 提供文件路径和临时目录。
#include <filesystem>
// 提供标准输出和错误输出。
#include <iostream>
// 提供数值类型。
#include <limits>
// 提供字符串。
#include <string>
// 提供 std::move。
#include <utility>
// 提供 vector。
#include <vector>

// 将基准辅助函数限制在当前文件内。
namespace {

// 基准数据规模：10 台设备，每台 100000 条记录。
constexpr std::size_t kDeviceCount = 10;
constexpr std::size_t kRecordsPerDevice = 100000;
constexpr std::size_t kBatchSize = 256;

// 记录当前查询耗时的毫秒值。
using Milliseconds = std::chrono::duration<double, std::milli>;

// 计算一组耗时的百分位数。
double percentile(
    std::vector<double> samples,
    double percentile_value
) {
    // 空样本没有可定义的百分位数。
    if (samples.empty()) {
        return std::numeric_limits<double>::quiet_NaN();
    }

    // 排序后按最近秩方法取百分位。
    std::sort(samples.begin(), samples.end());
    const double rank = percentile_value * samples.size();
    const std::size_t index = rank <= 1.0
        ? 0
        : static_cast<std::size_t>(rank - 1.0);
    return samples[std::min(index, samples.size() - 1)];
}

// 不使用索引，读取完整文件并顺序过滤时间区间。
bool sequential_query(
    const tsdb::DeviceFile& device_file,
    std::int64_t begin_ms,
    std::int64_t end_ms,
    std::vector<tsdb::Record>& records
) {
    // 读取当前文件的完整字节快照。
    std::vector<std::uint8_t> bytes;
    if (!device_file.read_all(bytes) ||
        bytes.size() % tsdb::kEncodedRecordSize != 0) {
        return false;
    }

    // 暂存结果，成功后再提交给调用者。
    std::vector<tsdb::Record> result;
    for (std::size_t offset = 0;
         offset < bytes.size();
         offset += tsdb::kEncodedRecordSize) {
        // 解码当前定长记录。
        tsdb::Record record{};
        if (!tsdb::decode_record(
                bytes.data() + offset,
                tsdb::kEncodedRecordSize,
                record
            )) {
            return false;
        }

        // 文件按时间戳递增保存，达到右端点即可结束扫描。
        if (record.timestamp_ms >= end_ms) {
            break;
        }
        if (record.timestamp_ms >= begin_ms) {
            result.push_back(record);
        }
    }

    // 提交完整结果。
    records = std::move(result);
    return true;
}

// 生成一个批次的连续记录。
std::vector<tsdb::Record> make_batch(
    std::size_t start,
    std::size_t count,
    std::uint32_t point_id
) {
    // 预先分配批次数量。
    std::vector<tsdb::Record> records;
    records.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        records.push_back(tsdb::Record{
            static_cast<std::int64_t>(start + index),
            point_id,
            static_cast<std::int32_t>(start + index)
        });
    }
    return records;
}

// 基准入口。
int run_benchmark() {
    // 使用独立目录，避免污染项目已有数据。
    const std::filesystem::path data_directory =
        std::filesystem::temp_directory_path() /
        "tsdb_resume_benchmark";
    std::error_code filesystem_error;
    std::filesystem::remove_all(data_directory, filesystem_error);
    std::filesystem::create_directories(
        data_directory,
        filesystem_error
    );
    if (filesystem_error) {
        std::cerr << "failed to create benchmark directory: "
                  << filesystem_error.message() << '\n';
        return 1;
    }

    // 测量 10 个设备按 256 条/批写入 100 万条记录的总耗时。
    const auto write_begin = std::chrono::steady_clock::now();
    for (std::size_t device_index = 0;
         device_index < kDeviceCount;
         ++device_index) {
        const std::string device_name =
            "sensor_" + std::to_string(device_index);
        tsdb::DeviceFile device_file(
            (data_directory / (device_name + ".tsdb")).string()
        );
        if (!device_file.is_open()) {
            std::cerr << "failed to open " << device_name << '\n';
            std::filesystem::remove_all(data_directory, filesystem_error);
            return 1;
        }

        // 按简历中的批大小循环追加。
        for (std::size_t start = 0;
             start < kRecordsPerDevice;
             start += kBatchSize) {
            const std::size_t count = std::min(
                kBatchSize,
                kRecordsPerDevice - start
            );
            const std::vector<tsdb::Record> batch = make_batch(
                start,
                count,
                static_cast<std::uint32_t>(device_index)
            );
            const std::vector<std::uint8_t> encoded =
                tsdb::encode_batch(batch);
            if (!device_file.append(encoded)) {
                std::cerr << "failed to append " << device_name << '\n';
                std::filesystem::remove_all(data_directory, filesystem_error);
                return 1;
            }
        }
    }
    const auto write_end = std::chrono::steady_clock::now();

    // 重新打开第一台设备，确认重启恢复和索引重建路径也参与测试。
    tsdb::DeviceFile device_file(
        (data_directory / "sensor_0.tsdb").string()
    );
    if (!device_file.is_open()) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return 1;
    }

    // 查询 100000 条设备数据中的中间 10000 条记录。
    constexpr std::int64_t kQueryBegin = 45000;
    constexpr std::int64_t kQueryEnd = 55000;
    constexpr std::size_t kQueryIterations = 30;
    std::vector<double> sequential_samples;
    std::vector<double> indexed_samples;
    sequential_samples.reserve(kQueryIterations);
    indexed_samples.reserve(kQueryIterations);

    // 先预热一次文件缓存，避免把首次冷缓存单独当作稳定结果。
    std::vector<tsdb::Record> warmup_records;
    if (!sequential_query(
            device_file,
            kQueryBegin,
            kQueryEnd,
            warmup_records
        ) ||
        warmup_records.size() != 10000) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return 1;
    }

    // 重复测量顺序扫描和稀疏索引查询。
    for (std::size_t iteration = 0;
         iteration < kQueryIterations;
         ++iteration) {
        std::vector<tsdb::Record> result;

        const auto sequential_begin = std::chrono::steady_clock::now();
        if (!sequential_query(
                device_file,
                kQueryBegin,
                kQueryEnd,
                result
            ) ||
            result.size() != 10000) {
            std::filesystem::remove_all(data_directory, filesystem_error);
            return 1;
        }
        const auto sequential_end = std::chrono::steady_clock::now();
        sequential_samples.push_back(
            Milliseconds(sequential_end - sequential_begin).count()
        );

        result.clear();
        const auto indexed_begin = std::chrono::steady_clock::now();
        if (!device_file.query(
                kQueryBegin,
                kQueryEnd,
                result
            ) ||
            result.size() != 10000) {
            std::filesystem::remove_all(data_directory, filesystem_error);
            return 1;
        }
        const auto indexed_end = std::chrono::steady_clock::now();
        indexed_samples.push_back(
            Milliseconds(indexed_end - indexed_begin).count()
        );
    }

    // 输出与简历指标一一对应的结果。
    const double write_seconds =
        std::chrono::duration<double>(write_end - write_begin).count();
    const double total_records =
        static_cast<double>(kDeviceCount * kRecordsPerDevice);
    const double write_rate =
        write_seconds > 0.0 ? total_records / write_seconds : 0.0;
    std::cout << "devices=" << kDeviceCount
              << " total_records=" << total_records
              << " batch_size=" << kBatchSize
              << " write_seconds=" << write_seconds
              << " write_records_per_second=" << write_rate
              << '\n';
    std::cout << "sequential_query_p50_ms="
              << percentile(sequential_samples, 0.50)
              << " sequential_query_p95_ms="
              << percentile(sequential_samples, 0.95)
              << '\n';
    std::cout << "indexed_query_p50_ms="
              << percentile(indexed_samples, 0.50)
              << " indexed_query_p95_ms="
              << percentile(indexed_samples, 0.95)
              << '\n';

    // 清理基准数据目录。
    std::filesystem::remove_all(data_directory, filesystem_error);
    return 0;
}

// 结束匿名命名空间。
}  // namespace

// 程序入口。
int main() {
    return run_benchmark();
}
