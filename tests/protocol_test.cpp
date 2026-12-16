// 引入协议编解码接口。
#include "tsdb/protocol.h"

// 提供 std::array，用于保存固定测试字节。
#include <array>
// 提供 std::cerr。
#include <iostream>
// 提供 std::vector。
#include <vector>

// 将测试辅助函数限制在当前文件内。
namespace {

// 比较两条记录的所有字段。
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
    return left.value == right.value;
}

// 输出测试失败信息。
bool report_failure(const char* name) {
    // 输出失败测试名称。
    std::cerr << "FAILED: " << name << '\n';

    // 表示当前测试失败。
    return false;
}

// 结束匿名命名空间。
}  // namespace

// 协议测试入口。
int main() {
    // 累计测试结果。
    bool all_tests_passed = true;

    // 构造一个查询请求。
    const tsdb::QueryRequest request{
        123456789ULL,
        "sensor_01",
        1000,
        3000
    };

    // 编码查询请求。
    std::vector<std::uint8_t> request_frame;
    if (!tsdb::encode_query_request(request, request_frame)) {
        all_tests_passed = report_failure(
            "encode query request"
        ) && all_tests_passed;
    }

    // 验证长度前缀使用小端编码，且与实际帧长度一致。
    if (request_frame.size() < tsdb::kFrameLengthPrefixSize) {
        all_tests_passed = report_failure(
            "request frame minimum size"
        ) && all_tests_passed;
    } else {
        const std::uint32_t payload_size =
            static_cast<std::uint32_t>(request_frame[0]) |
            static_cast<std::uint32_t>(request_frame[1]) << 8 |
            static_cast<std::uint32_t>(request_frame[2]) << 16 |
            static_cast<std::uint32_t>(request_frame[3]) << 24;

        if (payload_size != request_frame.size() - 4) {
            all_tests_passed = report_failure(
                "request frame length prefix"
            ) && all_tests_passed;
        }
    }

    // 解码查询请求。
    tsdb::QueryRequest decoded_request{};
    if (!tsdb::decode_query_request(
            request_frame.data(),
            request_frame.size(),
            decoded_request
        )) {
        all_tests_passed = report_failure(
            "decode query request"
        ) && all_tests_passed;
    }

    // 检查请求字段在编码解码后保持一致。
    if (decoded_request.request_id != request.request_id ||
        decoded_request.device_id != request.device_id ||
        decoded_request.begin_ms != request.begin_ms ||
        decoded_request.end_ms != request.end_ms) {
        all_tests_passed = report_failure(
            "query request round trip"
        ) && all_tests_passed;
    }

    // 构造包含两条记录的成功响应。
    const tsdb::QueryResponse response{
        request.request_id,
        tsdb::ResponseStatus::Ok,
        {
            {1000, 1U, 25},
            {2000, 1U, 26}
        }
    };

    // 编码查询响应。
    std::vector<std::uint8_t> response_frame;
    if (!tsdb::encode_query_response(response, response_frame)) {
        all_tests_passed = report_failure(
            "encode query response"
        ) && all_tests_passed;
    }

    // 解码查询响应。
    tsdb::QueryResponse decoded_response{};
    if (!tsdb::decode_query_response(
            response_frame.data(),
            response_frame.size(),
            decoded_response
        )) {
        all_tests_passed = report_failure(
            "decode query response"
        ) && all_tests_passed;
    }

    // 检查响应头字段和记录数量。
    if (decoded_response.request_id != response.request_id ||
        decoded_response.status != response.status ||
        decoded_response.records.size() != response.records.size()) {
        all_tests_passed = report_failure(
            "query response header round trip"
        ) && all_tests_passed;
    }

    // 检查响应记录内容。
    for (std::size_t i = 0;
         i < response.records.size() &&
         i < decoded_response.records.size();
         ++i) {
        if (!same_record(
                response.records[i],
                decoded_response.records[i]
            )) {
            all_tests_passed = report_failure(
                "query response record round trip"
            ) && all_tests_passed;
            break;
        }
    }

    // Busy 状态也必须能够正常编码和解码，供服务过载时返回。
    const tsdb::QueryResponse busy_response{
        77,
        tsdb::ResponseStatus::Busy,
        {}
    };
    std::vector<std::uint8_t> busy_frame;
    tsdb::QueryResponse decoded_busy_response{};
    if (!tsdb::encode_query_response(busy_response, busy_frame) ||
        !tsdb::decode_query_response(
            busy_frame.data(),
            busy_frame.size(),
            decoded_busy_response
        ) ||
        decoded_busy_response.request_id != busy_response.request_id ||
        decoded_busy_response.status != tsdb::ResponseStatus::Busy ||
        !decoded_busy_response.records.empty()) {
        all_tests_passed = report_failure(
            "busy response round trip"
        ) && all_tests_passed;
    }

    // 构造非法区间请求，编码必须失败。
    const tsdb::QueryRequest invalid_interval{
        1,
        "sensor_01",
        3000,
        1000
    };
    if (tsdb::encode_query_request(
            invalid_interval,
            request_frame
        )) {
        all_tests_passed = report_failure(
            "reject invalid request interval"
        ) && all_tests_passed;
    }

    // 构造一个带哨兵内容的请求，验证非法帧不会修改输出对象。
    const tsdb::QueryRequest sentinel_request{
        999,
        "sentinel",
        10,
        20
    };
    tsdb::QueryRequest unchanged_request = sentinel_request;

    // 截断合法帧，解码应当失败。
    if (tsdb::decode_query_request(
            request_frame.data(),
            2,
            unchanged_request
        ) ||
        unchanged_request.request_id != sentinel_request.request_id ||
        unchanged_request.device_id != sentinel_request.device_id) {
        all_tests_passed = report_failure(
            "reject truncated request frame"
        ) && all_tests_passed;
    }

    // 构造一个错误响应状态，错误响应不能携带记录。
    const tsdb::QueryResponse invalid_response{
        1,
        tsdb::ResponseStatus::InvalidRequest,
        {{1000, 1U, 1}}
    };
    if (tsdb::encode_query_response(
            invalid_response,
            response_frame
        )) {
        all_tests_passed = report_failure(
            "reject records in error response"
        ) && all_tests_passed;
    }

    // 创建一个新的增量帧解析器。
    tsdb::FrameDecoder decoder;

    // 保存解析器输出的完整帧。
    std::vector<std::vector<std::uint8_t>> decoded_frames;

    // 将请求帧拆成只有两个字节的第一段。
    if (!decoder.feed(
            request_frame.data(),
            2,
            decoded_frames
        ) ||
        !decoded_frames.empty() ||
        decoder.buffered_bytes() != 2) {
        all_tests_passed = report_failure(
            "fragmented frame first part"
        ) && all_tests_passed;
    }

    // 追加请求帧的剩余字节，应该得到一帧完整输出。
    if (!decoder.feed(
            request_frame.data() + 2,
            request_frame.size() - 2,
            decoded_frames
        ) ||
        decoded_frames.size() != 1 ||
        decoded_frames[0] != request_frame ||
        decoder.buffered_bytes() != 0) {
        all_tests_passed = report_failure(
            "fragmented frame completion"
        ) && all_tests_passed;
    }

    // 清空输出列表，准备测试一次收到多帧。
    decoded_frames.clear();

    // 将两个完整帧连续拼接，模拟一次 recv() 收到多帧。
    std::vector<std::uint8_t> combined_frames = request_frame;
    combined_frames.insert(
        combined_frames.end(),
        response_frame.begin(),
        response_frame.end()
    );

    // 一次 feed() 应该提取两个完整帧，并保留正确顺序。
    if (!decoder.feed(
            combined_frames.data(),
            combined_frames.size(),
            decoded_frames
        ) ||
        decoded_frames.size() != 2 ||
        decoded_frames[0] != request_frame ||
        decoded_frames[1] != response_frame ||
        decoder.buffered_bytes() != 0) {
        all_tests_passed = report_failure(
            "multiple frames in one input"
        ) && all_tests_passed;
    }

    // 构造长度小于公共帧头的非法帧。
    const std::array<std::uint8_t, 4> short_length{
        1, 0, 0, 0
    };

    // 非法长度必须使解析器进入错误状态。
    if (decoder.feed(
            short_length.data(),
            short_length.size(),
            decoded_frames
        ) ||
        !decoder.has_error()) {
        all_tests_passed = report_failure(
            "reject frame shorter than header"
        ) && all_tests_passed;
    }

    // 重置解析器，准备测试超过最大长度限制的帧。
    decoder.reset();

    // 65537 以小端形式表示，超过当前 64 KiB 帧体限制。
    const std::array<std::uint8_t, 4> oversized_length{
        0x01, 0x00, 0x01, 0x00
    };

    // 超过最大长度的帧必须被拒绝。
    if (decoder.feed(
            oversized_length.data(),
            oversized_length.size(),
            decoded_frames
        ) ||
        !decoder.has_error()) {
        all_tests_passed = report_failure(
            "reject oversized frame"
        ) && all_tests_passed;
    }

    // 错误状态下继续 feed() 不能继续解析数据。
    if (decoder.feed(
            request_frame.data(),
            request_frame.size(),
            decoded_frames
        )) {
        all_tests_passed = report_failure(
            "latched frame decoder error"
        ) && all_tests_passed;
    }

    // reset() 后解析器应恢复正常。
    decoder.reset();
    decoded_frames.clear();
    if (!decoder.feed(
            request_frame.data(),
            request_frame.size(),
            decoded_frames
        ) ||
        decoder.has_error() ||
        decoded_frames.size() != 1) {
        all_tests_passed = report_failure(
            "reset frame decoder"
        ) && all_tests_passed;
    }

    // 空指针加非零长度输入必须被拒绝。
    decoder.reset();
    if (!decoder.feed(nullptr, 0, decoded_frames) ||
        decoder.has_error() ||
        decoder.feed(nullptr, 1, decoded_frames) ||
        !decoder.has_error()) {
        all_tests_passed = report_failure(
            "reject null input"
        ) && all_tests_passed;
    }

    // 根据累计测试结果返回退出码。
    return all_tests_passed ? 0 : 1;
}
