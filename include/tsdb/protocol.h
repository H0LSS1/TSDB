#pragma once

// 提供固定宽度整数类型。
#include <cstdint>
// 提供 std::size_t。
#include <cstddef>
// 提供 std::string。
#include <string>
// 提供 std::vector。
#include <vector>

// 引入时序记录类型。
#include "tsdb/record.h"

// 将网络协议相关类型放入 tsdb 命名空间。
namespace tsdb {

// 当前协议版本号。
constexpr std::uint16_t kProtocolVersion = 1;

// 长度前缀本身占用 4 字节，长度值不包含这 4 个字节。
constexpr std::size_t kFrameLengthPrefixSize = 4;

// 帧固定头部由版本、消息类型和请求 ID 组成。
constexpr std::size_t kFrameHeaderSize = 2 + 2 + 8;

// 限制单帧最大长度，防止恶意长度字段导致超大内存分配。
constexpr std::size_t kMaxFrameSize = 64 * 1024;

// 限制协议中的设备 ID 长度。
constexpr std::size_t kMaxProtocolDeviceIdLength = 64;

// 限制单次响应最多返回的记录数。
constexpr std::size_t kMaxResponseRecordCount = 4096;

// 协议消息类型。
enum class MessageType : std::uint16_t {
    // 查询请求消息。
    QueryRequest = 1,
    // 查询响应消息。
    QueryResponse = 2
};

// 查询响应状态码。
enum class ResponseStatus : std::uint16_t {
    // 查询成功。
    Ok = 0,
    // 请求格式或参数非法。
    InvalidRequest = 1,
    // 设备不存在或设备 ID 不合法。
    DeviceNotFound = 2,
    // 服务内部处理失败。
    InternalError = 3,
    // 服务当前负载过高，任务队列暂时无法接受新任务。
    Busy = 4
};

// 查询请求的结构化表示。
struct QueryRequest {
    // 客户端生成的请求 ID，响应必须原样返回。
    std::uint64_t request_id{};

    // 要查询的设备 ID。
    std::string device_id;

    // 查询区间左端点，包含该时间戳。
    std::int64_t begin_ms{};

    // 查询区间右端点，不包含该时间戳。
    std::int64_t end_ms{};
};

// 查询响应的结构化表示。
struct QueryResponse {
    // 对应请求的请求 ID。
    std::uint64_t request_id{};

    // 查询处理状态。
    ResponseStatus status{ResponseStatus::Ok};

    // 成功时返回的时序记录。
    std::vector<Record> records;
};

// 将一个查询请求编码成完整网络帧。
// 返回 false 表示请求字段超出协议限制。
bool encode_query_request(
    const QueryRequest& request,
    std::vector<std::uint8_t>& frame
);

// 从完整网络帧中解码查询请求。
// 解码失败时不修改 request。
bool decode_query_request(
    const std::uint8_t* data,
    std::size_t size,
    QueryRequest& request
);

// 将一个查询响应编码成完整网络帧。
// 返回 false 表示响应字段超出协议限制。
bool encode_query_response(
    const QueryResponse& response,
    std::vector<std::uint8_t>& frame
);

// 从完整网络帧中解码查询响应。
// 解码失败时不修改 response。
bool decode_query_response(
    const std::uint8_t* data,
    std::size_t size,
    QueryResponse& response
);

// 增量 TCP 帧解析器。
// 它只处理长度前缀和完整帧边界，不解析具体消息类型。
class FrameDecoder {
public:
    // 创建一个没有缓存数据和错误状态的解析器。
    FrameDecoder() = default;

    // 将一次 recv() 收到的字节追加到内部缓存。
    // frames 会接收本次输入中已经拼出的完整帧。
    // 返回 false 表示发现非法长度或空指针输入。
    bool feed(
        const std::uint8_t* data,
        std::size_t size,
        std::vector<std::vector<std::uint8_t>>& frames
    );

    // 返回当前尚未组成完整帧的缓存字节数。
    std::size_t buffered_bytes() const noexcept;

    // 返回解析器是否遇到不可恢复的协议错误。
    bool has_error() const noexcept;

    // 清空缓存并恢复到初始状态。
    void reset() noexcept;

private:
    // 保存尚未组成完整帧的 TCP 字节流。
    std::vector<std::uint8_t> buffer_;

    // 长度字段非法后锁定错误状态，避免继续解析未知边界。
    bool error_{false};
};

// 结束 tsdb 命名空间。
}  // namespace tsdb
