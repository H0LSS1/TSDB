// 引入设备文件接口。
#include "tsdb/device_file.h"
// 引入批量编码接口，用于生成要写入文件的字节。
#include "tsdb/codec.h"

// 提供文件路径操作。
#include <filesystem>
// 提供 std::cerr。
#include <iostream>
// 提供 std::string。
#include <string>
// 提供 std::vector。
#include <vector>
// 提供 getpid()，用于生成当前测试进程独有的临时文件名。
#include <unistd.h>
// 提供 open() 及 O_WRONLY。
#include <fcntl.h>
// 提供 ftruncate() 使用的 off_t 和相关定义。
#include <sys/types.h>

// 将测试辅助函数限制在当前测试文件内。
namespace {

// 比较两条 Record 的全部字段。
bool same_record(
    const tsdb::Record& left,
    const tsdb::Record& right
) {
    // 比较时间戳。
    if (left.timestamp_ms != right.timestamp_ms) {
        return false;
    }

    // 比较点位编号。
    if (left.point_id != right.point_id) {
        return false;
    }

    // 比较采样值。
    if (left.value != right.value) {
        return false;
    }

    // 所有字段都一致。
    return true;
}

// 输出失败测试名称，并返回 false。
bool report_failure(const char* test_name) {
    // 将失败信息输出到标准错误。
    std::cerr << "FAILED: " << test_name << '\n';

    // 表示测试失败。
    return false;
}

// 将指定文件截断到 target_size 字节，用来模拟进程中断留下的残尾。
bool truncate_file(
    const std::filesystem::path& path,
    off_t target_size
) {
    // 以只写方式打开已经存在的测试文件。
    const int fd = ::open(
        path.c_str(),
        O_WRONLY
    );

    // 打开失败时无法构造残尾场景。
    if (fd == -1) {
        return false;
    }

    // 将文件截断到指定长度。
    const bool truncate_success =
        ::ftruncate(fd, target_size) == 0;

    // 关闭临时文件描述符。
    const int close_result = ::close(fd);

    // 截断和关闭都成功时才报告成功。
    return truncate_success && close_result == 0;
}

// 结束匿名命名空间。
}  // namespace

// 测试程序返回 0 表示全部测试通过。
int main() {
    // 累计所有测试是否通过。
    bool all_tests_passed = true;

    // 获取系统临时目录。
    const std::filesystem::path temp_directory =
        std::filesystem::temp_directory_path();

    // 使用当前进程 ID 构造测试文件名，降低并发测试时的冲突概率。
    const std::filesystem::path file_path =
        temp_directory /
        ("tsdb_device_file_test_" +
         std::to_string(static_cast<long long>(::getpid())) +
         ".bin");

    // 删除上一次异常退出可能留下的同名测试文件。
    std::error_code remove_error;
    std::filesystem::remove(file_path, remove_error);

    // 准备第一批 3 条记录。
    const std::vector<tsdb::Record> first_batch{
        {1000, 1U, 10},
        {2000, 2U, 20},
        {3000, 3U, 30}
    };

    // 准备第二批 3 条记录。
    const std::vector<tsdb::Record> second_batch{
        {4000, 4U, 40},
        {5000, 5U, 50},
        {6000, 6U, 60}
    };

    // 将两批记录编码成连续字节缓冲区。
    const std::vector<std::uint8_t> first_bytes =
        tsdb::encode_batch(first_batch);
    const std::vector<std::uint8_t> second_bytes =
        tsdb::encode_batch(second_batch);

    // 第一次打开文件，追加第一批记录。
    {
        // 构造 DeviceFile 时会创建或打开目标文件。
        tsdb::DeviceFile device_file(file_path.string());

        // 检查文件是否成功打开。
        if (!device_file.is_open()) {
            all_tests_passed = report_failure(
                "open device file for first batch"
            ) && all_tests_passed;
        }

        // 追加第一批连续字节。
        if (!device_file.append(first_bytes)) {
            all_tests_passed = report_failure(
                "append first batch"
            ) && all_tests_passed;
        }
    }

    // 离开上一个作用域后，DeviceFile 析构函数应当已经关闭文件。
    // 重新构造对象，模拟程序退出后再次启动。
    {
        // 重新打开同一个设备文件。
        tsdb::DeviceFile device_file(file_path.string());

        // 检查重新打开是否成功。
        if (!device_file.is_open()) {
            all_tests_passed = report_failure(
                "reopen device file for second batch"
            ) && all_tests_passed;
        }

        // 追加第二批连续字节。
        if (!device_file.append(second_bytes)) {
            all_tests_passed = report_failure(
                "append second batch"
            ) && all_tests_passed;
        }
    }

    // 读取文件中的全部字节，验证两批数据都已经保存。
    {
        // 再次打开文件用于读取。
        tsdb::DeviceFile device_file(file_path.string());

        // 准备读取结果。
        std::vector<std::uint8_t> file_bytes;

        // 读取文件快照。
        if (!device_file.read_all(file_bytes)) {
            all_tests_passed = report_failure(
                "read all device file bytes"
            ) && all_tests_passed;
        }

        // 两批各 3 条，每条 16 字节，总长度应为 96 字节。
        const std::size_t expected_size =
            6 * tsdb::kEncodedRecordSize;
        if (file_bytes.size() != expected_size) {
            all_tests_passed = report_failure(
                "device file size after two appends"
            ) && all_tests_passed;
        }

        // 拼接两批预期字节，供完整字节对照。
        std::vector<std::uint8_t> expected_bytes = first_bytes;
        expected_bytes.insert(
            expected_bytes.end(),
            second_bytes.begin(),
            second_bytes.end()
        );

        // 文件内容必须与两批编码结果逐字节一致。
        if (file_bytes != expected_bytes) {
            all_tests_passed = report_failure(
                "device file bytes after two appends"
            ) && all_tests_passed;
        }

        // 保存六条记录的预期值，用于逐条解码检查。
        std::vector<tsdb::Record> expected_records = first_batch;
        expected_records.insert(
            expected_records.end(),
            second_batch.begin(),
            second_batch.end()
        );

        // 按每 16 字节一条记录进行解码。
        for (std::size_t i = 0; i < expected_records.size(); ++i) {
            // 准备当前记录的解码结果。
            tsdb::Record actual{};

            // 计算当前记录在文件字节中的起始偏移。
            const std::size_t offset =
                i * tsdb::kEncodedRecordSize;

            // 解码当前记录。
            const bool decode_success = tsdb::decode_record(
                file_bytes.data() + offset,
                tsdb::kEncodedRecordSize,
                actual
            );

            // 检查解码成功并验证字段和顺序。
            if (!decode_success ||
                !same_record(actual, expected_records[i])) {
                all_tests_passed = report_failure(
                    "decode records from device file"
                ) && all_tests_passed;
                break;
            }
        }
    }

    // 验证非完整记录数据不会被追加。
    {
        // 打开同一个文件。
        tsdb::DeviceFile device_file(file_path.string());

        // 构造 15 字节的非法数据。
        const std::vector<std::uint8_t> invalid_bytes(15, 0);

        // 非 16 字节对齐的数据必须被拒绝。
        if (device_file.append(invalid_bytes)) {
            all_tests_passed = report_failure(
                "reject unaligned append"
            ) && all_tests_passed;
        }
    }

    // 删除本次测试创建的临时文件。
    std::filesystem::remove(file_path, remove_error);

    // 构造单独的恢复测试文件路径。
    const std::filesystem::path recovery_path =
        temp_directory /
        ("tsdb_device_file_recovery_test_" +
         std::to_string(static_cast<long long>(::getpid())) +
         ".bin");

    // 清理上一次异常退出留下的恢复测试文件。
    std::filesystem::remove(recovery_path, remove_error);

    // 先写入 3 条完整记录，文件大小应为 48 字节。
    {
        // 创建恢复测试文件。
        tsdb::DeviceFile device_file(recovery_path.string());

        // 检查文件打开成功。
        if (!device_file.is_open()) {
            all_tests_passed = report_failure(
                "open recovery test file"
            ) && all_tests_passed;
        }

        // 写入第一批记录。
        if (!device_file.append(first_bytes)) {
            all_tests_passed = report_failure(
                "write recovery test records"
            ) && all_tests_passed;
        }
    }

    // 删除最后 5 个字节，使文件留下 43 字节的残尾。
    if (!truncate_file(
        recovery_path,
        static_cast<off_t>(3 * tsdb::kEncodedRecordSize - 5)
    )) {
        all_tests_passed = report_failure(
            "truncate recovery test file"
        ) && all_tests_passed;
    }

    // 重新打开文件，构造函数应自动删除残尾。
    {
        // 重新打开动作模拟程序重启。
        tsdb::DeviceFile device_file(recovery_path.string());

        // 尾部恢复失败时，文件不应处于可用状态。
        if (!device_file.is_open()) {
            all_tests_passed = report_failure(
                "reopen truncated file"
            ) && all_tests_passed;
        }

        // 读取恢复后的文件内容。
        std::vector<std::uint8_t> recovered_bytes;
        if (!device_file.read_all(recovered_bytes)) {
            all_tests_passed = report_failure(
                "read recovered file"
            ) && all_tests_passed;
        }

        // 残尾删除后只应保留前两条完整记录，共 32 字节。
        const std::size_t expected_recovered_size =
            2 * tsdb::kEncodedRecordSize;
        if (recovered_bytes.size() != expected_recovered_size) {
            all_tests_passed = report_failure(
                "recovered file size"
            ) && all_tests_passed;
        }

        // 前两条记录的字节必须与原始第一批的前 32 字节一致。
        const std::vector<std::uint8_t> expected_recovered_bytes(
            first_bytes.begin(),
            first_bytes.begin() + expected_recovered_size
        );
        if (recovered_bytes != expected_recovered_bytes) {
            all_tests_passed = report_failure(
                "recovered complete records"
            ) && all_tests_passed;
        }

        // 追加一条新的完整记录，验证恢复后仍可继续写入。
        const std::vector<tsdb::Record> final_batch{
            {3000, 3U, 30}
        };
        const std::vector<std::uint8_t> final_bytes =
            tsdb::encode_batch(final_batch);
        if (!device_file.append(final_bytes)) {
            all_tests_passed = report_failure(
                "append after tail recovery"
            ) && all_tests_passed;
        }
    }

    // 重新打开并验证恢复后追加的第三条记录已经存在。
    {
        // 重新打开恢复测试文件。
        tsdb::DeviceFile device_file(recovery_path.string());

        // 读取最终文件内容。
        std::vector<std::uint8_t> final_file_bytes;
        if (!device_file.read_all(final_file_bytes)) {
            all_tests_passed = report_failure(
                "read file after recovery append"
            ) && all_tests_passed;
        }

        // 两条恢复保留记录加一条新记录，共 48 字节。
        if (final_file_bytes.size() !=
            3 * tsdb::kEncodedRecordSize) {
            all_tests_passed = report_failure(
                "final size after recovery append"
            ) && all_tests_passed;
        }
    }

    // 删除恢复测试文件。
    std::filesystem::remove(recovery_path, remove_error);

    // 构造顺序查询测试文件路径。
    const std::filesystem::path query_path =
        temp_directory /
        ("tsdb_device_file_query_test_" +
         std::to_string(static_cast<long long>(::getpid())) +
         ".bin");

    // 清理上一次异常退出留下的查询测试文件。
    std::filesystem::remove(query_path, remove_error);

    // 准备按时间戳非递减排列的查询测试数据。
    // 其中包含跨越索引间隔的多条相同时间戳记录。
    const std::vector<tsdb::Record> query_records{
        {1000, 1U, 10},
        {2000, 2U, 20},
        {2000, 3U, 30},
        {2000, 4U, 40},
        {2000, 5U, 50},
        {2000, 6U, 60},
        {3000, 7U, 70},
        {4000, 8U, 80},
        {5000, 9U, 90}
    };

    // 创建查询测试文件并写入全部测试记录。
    {
        // 打开或创建查询测试文件。
        tsdb::DeviceFile device_file(query_path.string());

        // 检查文件是否成功打开。
        if (!device_file.is_open()) {
            all_tests_passed = report_failure(
                "open query test file"
            ) && all_tests_passed;
        }

        // 将查询测试记录编码后追加到文件。
        if (!device_file.append(tsdb::encode_batch(query_records))) {
            all_tests_passed = report_failure(
                "write query test records"
            ) && all_tests_passed;
        }
    }

    // 执行查询测试。
    {
        // 重新打开查询文件，模拟独立的查询过程。
        tsdb::DeviceFile device_file(query_path.string());

        // 查询 [2000, 4000)，应返回五个 2000 和一个 3000。
        std::vector<tsdb::Record> middle_records;
        if (!device_file.query(2000, 4000, middle_records)) {
            all_tests_passed = report_failure(
                "query middle time range"
            ) && all_tests_passed;
        }

        // 准备该区间的预期结果。
        const std::vector<tsdb::Record> expected_middle{
            {2000, 2U, 20},
            {2000, 3U, 30},
            {2000, 4U, 40},
            {2000, 5U, 50},
            {2000, 6U, 60},
            {3000, 7U, 70}
        };

        // 检查查询数量和每条记录的顺序。
        if (middle_records.size() != expected_middle.size()) {
            all_tests_passed = report_failure(
                "middle query result count"
            ) && all_tests_passed;
        } else {
            for (std::size_t i = 0; i < expected_middle.size(); ++i) {
                if (!same_record(middle_records[i], expected_middle[i])) {
                    all_tests_passed = report_failure(
                        "middle query result order"
                    ) && all_tests_passed;
                    break;
                }
            }
        }

        // 查询 [2000, 2000)，左闭右开区间为空，应返回空结果。
        std::vector<tsdb::Record> empty_records;
        if (!device_file.query(2000, 2000, empty_records) ||
            !empty_records.empty()) {
            all_tests_passed = report_failure(
                "empty half open query"
            ) && all_tests_passed;
        }

        // 查询 [3500, 5000)，应只返回时间戳为 4000 的记录。
        std::vector<tsdb::Record> last_records;
        if (!device_file.query(3500, 5000, last_records) ||
            last_records.size() != 1 ||
            !same_record(last_records[0], query_records[7])) {
            all_tests_passed = report_failure(
                "query last time range"
            ) && all_tests_passed;
        }

        // 查询完全位于文件时间范围之前，应返回空结果。
        std::vector<tsdb::Record> before_records;
        if (!device_file.query(0, 1000, before_records) ||
            !before_records.empty()) {
            all_tests_passed = report_failure(
                "query before first record"
            ) && all_tests_passed;
        }

        // 查询完全位于文件时间范围之后，应返回空结果。
        std::vector<tsdb::Record> after_records;
        if (!device_file.query(6000, 7000, after_records) ||
            !after_records.empty()) {
            all_tests_passed = report_failure(
                "query after last record"
            ) && all_tests_passed;
        }

        // begin 大于 end 时，查询应失败且不能修改原有结果。
        std::vector<tsdb::Record> invalid_records{
            {9999, 99U, 99}
        };
        if (device_file.query(4000, 3000, invalid_records) ||
            invalid_records.size() != 1 ||
            !same_record(
                invalid_records[0],
                tsdb::Record{9999, 99U, 99}
            )) {
            all_tests_passed = report_failure(
                "invalid query interval"
            ) && all_tests_passed;
        }
    }

    // 删除查询测试文件。
    std::filesystem::remove(query_path, remove_error);

    // 构造时间顺序校验测试文件路径。
    const std::filesystem::path ordering_path =
        temp_directory /
        ("tsdb_device_file_ordering_test_" +
         std::to_string(static_cast<long long>(::getpid())) +
         ".bin");

    // 清理上一次异常退出留下的顺序测试文件。
    std::filesystem::remove(ordering_path, remove_error);

    // 测试 append_records() 的时间戳顺序约束。
    {
        // 打开或创建顺序校验测试文件。
        tsdb::DeviceFile device_file(ordering_path.string());

        // 检查文件是否成功打开。
        if (!device_file.is_open()) {
            all_tests_passed = report_failure(
                "open ordering test file"
            ) && all_tests_passed;
        }

        // 空批次不产生数据，但应当被视为成功。
        if (!device_file.append_records({})) {
            all_tests_passed = report_failure(
                "append empty record batch"
            ) && all_tests_passed;
        }

        // 第一批记录按时间递增，应当成功写入。
        const std::vector<tsdb::Record> first_ordered_batch{
            {1000, 1U, 10},
            {2000, 2U, 20}
        };
        if (!device_file.append_records(first_ordered_batch)) {
            all_tests_passed = report_failure(
                "append ordered record batch"
            ) && all_tests_passed;
        }

        // 与旧数据最后时间戳相同的记录应当允许追加。
        const std::vector<tsdb::Record> duplicate_timestamp_batch{
            {2000, 3U, 30},
            {2000, 4U, 40}
        };
        if (!device_file.append_records(duplicate_timestamp_batch)) {
            all_tests_passed = report_failure(
                "append duplicate timestamp batch"
            ) && all_tests_passed;
        }

        // 保存合法数据，用于验证非法批次不会改变文件。
        std::vector<std::uint8_t> bytes_before_invalid_batch;
        if (!device_file.read_all(bytes_before_invalid_batch)) {
            all_tests_passed = report_failure(
                "read bytes before invalid batch"
            ) && all_tests_passed;
        }

        // 同一批内部出现时间回退，应当整体拒绝。
        const std::vector<tsdb::Record> internally_unordered_batch{
            {3000, 5U, 50},
            {2500, 6U, 60}
        };
        if (device_file.append_records(internally_unordered_batch)) {
            all_tests_passed = report_failure(
                "reject internally unordered batch"
            ) && all_tests_passed;
        }

        // 读取文件并确认内部乱序批次没有产生任何写入。
        std::vector<std::uint8_t> bytes_after_internal_failure;
        if (!device_file.read_all(bytes_after_internal_failure) ||
            bytes_after_internal_failure != bytes_before_invalid_batch) {
            all_tests_passed = report_failure(
                "file unchanged after internal order failure"
            ) && all_tests_passed;
        }

        // 新批次早于文件最后时间戳，也应当被整体拒绝。
        const std::vector<tsdb::Record> older_than_file_batch{
            {1999, 7U, 70}
        };
        if (device_file.append_records(older_than_file_batch)) {
            all_tests_passed = report_failure(
                "reject batch older than file"
            ) && all_tests_passed;
        }

        // 再次确认文件内容没有被早于文件的批次改变。
        std::vector<std::uint8_t> bytes_after_file_order_failure;
        if (!device_file.read_all(bytes_after_file_order_failure) ||
            bytes_after_file_order_failure != bytes_before_invalid_batch) {
            all_tests_passed = report_failure(
                "file unchanged after file order failure"
            ) && all_tests_passed;
        }

        // 合法的新批次应当可以继续追加。
        const std::vector<tsdb::Record> final_ordered_batch{
            {3000, 8U, 80}
        };
        if (!device_file.append_records(final_ordered_batch)) {
            all_tests_passed = report_failure(
                "append valid batch after order checks"
            ) && all_tests_passed;
        }
    }

    // 删除时间顺序测试文件。
    std::filesystem::remove(ordering_path, remove_error);

    // 根据累计结果返回进程退出码。
    return all_tests_passed ? 0 : 1;
}
