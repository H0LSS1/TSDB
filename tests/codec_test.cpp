// 引入待测试的时序记录编解码接口。
#include "tsdb/codec.h"

// 提供 std::array，用于保存固定长度的测试字节。
#include <array>
// 提供固定宽度整数类型。
#include <cstdint>
// 提供 std::cerr，用于输出测试失败信息。
#include <iostream>
// 提供 std::vector，用于构造批量记录和连续字节缓冲区。
#include <vector>

// 将测试辅助函数限制在当前测试文件内。
namespace {

// 比较两条 Record 的三个字段是否完全一致。
bool same_record(
    const tsdb::Record& left,
    const tsdb::Record& right
) {
    // 比较时间戳字段。
    if (left.timestamp_ms != right.timestamp_ms) {
        return false;
    }

    // 比较点位编号字段。
    if (left.point_id != right.point_id) {
        return false;
    }

    // 比较采样值字段。
    if (left.value != right.value) {
        return false;
    }

    // 三个字段都相同。
    return true;
}

// 输出失败信息，并返回 false，方便在 main 中累计测试结果。
bool report_failure(const char* test_name) {
    // 输出失败测试的名称。
    std::cerr << "FAILED: " << test_name << '\n';

    // 表示当前测试失败。
    return false;
}

// 结束测试文件私有的匿名命名空间。
}  // namespace

// 测试程序返回 0 表示全部测试通过，返回 1 表示至少一个测试失败。
int main() {
    // 记录所有测试是否都通过。
    bool all_tests_passed = true;

    // 确认磁盘编码长度确实是规格要求的 16 字节。
    if (tsdb::kEncodedRecordSize != 16) {
        all_tests_passed = report_failure(
            "encoded record size should be 16"
        );
    }

    // 准备一条用于验证字节顺序的固定记录。
    const tsdb::Record fixed_record{
        0x0102030405060708LL,
        0x0A0B0C0DU,
        0x01020304
    };

    // 准备固定记录对应的预期小端字节序列。
    const tsdb::EncodedRecord expected_bytes{
        0x08, 0x07, 0x06, 0x05,
        0x04, 0x03, 0x02, 0x01,
        0x0D, 0x0C, 0x0B, 0x0A,
        0x04, 0x03, 0x02, 0x01
    };

    // 测试 Record 到字节数组的编码结果。
    const tsdb::EncodedRecord encoded =
        tsdb::encode_record(fixed_record);

    // 比较编码结果和预期的小端字节序列。
    if (encoded != expected_bytes) {
        all_tests_passed = report_failure(
            "encode fixed record bytes"
        ) && all_tests_passed;
    }

    // 准备一个空的 Record，用于接收解码结果。
    tsdb::Record decoded{};

    // 测试固定字节序列到 Record 的解码过程。
    const bool decode_success = tsdb::decode_record(
        expected_bytes.data(),
        expected_bytes.size(),
        decoded
    );

    // 解码本身必须成功。
    if (!decode_success) {
        all_tests_passed = report_failure(
            "decode fixed record bytes"
        ) && all_tests_passed;
    }

    // 解码结果必须和原始固定记录完全一致。
    if (!same_record(decoded, fixed_record)) {
        all_tests_passed = report_failure(
            "decoded fixed record fields"
        ) && all_tests_passed;
    }

    // 定义一个用于验证编码解码往返的测试函数。
    const auto test_round_trip = [&all_tests_passed](
        const tsdb::Record& input,
        const char* test_name
    ) {
        // 先将输入记录编码成 16 字节数据。
        const tsdb::EncodedRecord bytes =
            tsdb::encode_record(input);

        // 准备解码输出对象。
        tsdb::Record output{};

        // 将刚刚编码的字节重新解码。
        const bool success = tsdb::decode_record(
            bytes.data(),
            bytes.size(),
            output
        );

        // 检查解码是否成功，以及字段是否完全恢复。
        if (!success || !same_record(input, output)) {
            all_tests_passed = report_failure(test_name)
                               && all_tests_passed;
        }
    };

    // 测试普通正数记录的编码解码往返。
    test_round_trip(
        tsdb::Record{1700000000123LL, 42U, 1234},
        "positive record round trip"
    );

    // 测试负数时间戳和负数采样值的编码解码往返。
    test_round_trip(
        tsdb::Record{-1, 100U, -1234},
        "negative record round trip"
    );

    // 准备一个用于检查失败时是否保持不变的哨兵记录。
    const tsdb::Record sentinel{
        987654321LL,
        777U,
        -888
    };

    // 定义一个检查非法输入的测试函数。
    const auto test_invalid_input = [&all_tests_passed, &sentinel](
        const std::uint8_t* data,
        std::size_t size,
        const char* test_name
    ) {
        // 使用哨兵记录初始化输出对象。
        tsdb::Record output = sentinel;

        // 尝试解码非法输入。
        const bool success = tsdb::decode_record(
            data,
            size,
            output
        );

        // 非法输入必须失败，并且不能改变输出对象。
        if (success || !same_record(output, sentinel)) {
            all_tests_passed = report_failure(test_name)
                               && all_tests_passed;
        }
    };

    // 测试空指针输入。
    test_invalid_input(
        nullptr,
        0,
        "null input"
    );

    // 准备一个长度为 15 的不完整记录。
    const std::array<std::uint8_t, 15> short_bytes{};

    // 测试输入长度不足的情况。
    test_invalid_input(
        short_bytes.data(),
        short_bytes.size(),
        "short input"
    );

    // 准备一个长度为 17 的超长输入。
    const std::array<std::uint8_t, 17> long_bytes{};

    // 测试输入长度超出的情况。
    test_invalid_input(
        long_bytes.data(),
        long_bytes.size(),
        "long input"
    );

    // 准备一个空的记录批次。
    const std::vector<tsdb::Record> empty_batch;

    // 对空批次执行批量编码。
    const std::vector<std::uint8_t> empty_encoded =
        tsdb::encode_batch(empty_batch);

    // 空批次编码后应当得到空字节缓冲区。
    if (!empty_encoded.empty()) {
        all_tests_passed = report_failure(
            "empty batch encoding"
        ) && all_tests_passed;
    }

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

    // 分别编码两批记录。
    const std::vector<std::uint8_t> first_encoded =
        tsdb::encode_batch(first_batch);
    const std::vector<std::uint8_t> second_encoded =
        tsdb::encode_batch(second_batch);

    // 每批 3 条记录，每条记录 16 字节，因此每批应为 48 字节。
    if (first_encoded.size() != 3 * tsdb::kEncodedRecordSize) {
        all_tests_passed = report_failure(
            "first batch encoded size"
        ) && all_tests_passed;
    }

    // 检查第二批的编码长度。
    if (second_encoded.size() != 3 * tsdb::kEncodedRecordSize) {
        all_tests_passed = report_failure(
            "second batch encoded size"
        ) && all_tests_passed;
    }

    // 模拟后续文件追加：将第二批字节追加到第一批字节末尾。
    std::vector<std::uint8_t> combined_encoded = first_encoded;
    combined_encoded.insert(
        combined_encoded.end(),
        second_encoded.begin(),
        second_encoded.end()
    );

    // 保存拼接后的 6 条原始记录，供逐条解码对照。
    std::vector<tsdb::Record> expected_records = first_batch;
    expected_records.insert(
        expected_records.end(),
        second_batch.begin(),
        second_batch.end()
    );

    // 两批共 6 条记录，拼接后的总长度应为 96 字节。
    if (combined_encoded.size() !=
        expected_records.size() * tsdb::kEncodedRecordSize) {
        all_tests_passed = report_failure(
            "combined batch encoded size"
        ) && all_tests_passed;
    }

    // 逐条解码拼接后的连续缓冲区。
    for (std::size_t i = 0; i < expected_records.size(); ++i) {
        // 准备当前记录的解码输出对象。
        tsdb::Record actual{};

        // 计算当前记录在连续缓冲区中的起始偏移。
        const std::size_t offset =
            i * tsdb::kEncodedRecordSize;

        // 解码当前的 16 字节记录。
        const bool success = tsdb::decode_record(
            combined_encoded.data() + offset,
            tsdb::kEncodedRecordSize,
            actual
        );

        // 检查解码成功，并确认记录顺序和字段均未改变。
        if (!success || !same_record(actual, expected_records[i])) {
            all_tests_passed = report_failure(
                "combined batch record decoding"
            ) && all_tests_passed;
            break;
        }
    }

    // 根据全部测试结果返回最终退出码。
    return all_tests_passed ? 0 : 1;
}
