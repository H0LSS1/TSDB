// 本文件实现 TCP 查询协议的第一版编解码。
//
// 协议知识说明：
// 1. TCP 是字节流，没有消息边界；一次 send() 不对应一次 recv()。
//    因此每个协议帧都必须携带长度前缀，接收方才能知道一帧在哪里结束。
// 2. 本协议使用 4 字节小端长度前缀，长度值表示前缀之后的全部字节数。
//    例如 length = 20，完整帧总长度就是 4 + 20 = 24 字节。
// 3. 帧体固定以 version、message_type、request_id 开头，
//    后面跟随请求或响应自己的消息体。
// 4. 所有整数都显式按照小端编码，不能直接发送 C++ 结构体，
//    因为结构体布局、对齐和主机字节序不属于协议的一部分。
// 5. 解码时必须先检查帧长度、版本、消息类型和各字段边界，
//    再修改输出对象，避免非法网络数据破坏已有状态。
// 6. 协议层只负责字节格式和大小限制，设备路径白名单等业务安全检查
//    仍然由上层服务负责。

// 引入协议公共接口。
#include "tsdb/protocol.h"

// 引入单条记录编解码函数。
#include "tsdb/codec.h"

// 提供 std::copy。
#include <algorithm>
// 提供 std::move。
#include <utility>

// 将实现限制在 tsdb 命名空间内部。
namespace tsdb {

// 协议实现内部的字节写入和读取工具。
namespace {

// 向字节缓冲区追加一个 16 位小端整数。
void append_u16(
    std::vector<std::uint8_t>& output,
    std::uint16_t value
) {
    // 写入最低有效字节。
    output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    // 写入最高有效字节。
    output.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
}

// 向字节缓冲区追加一个 32 位小端整数。
void append_u32(
    std::vector<std::uint8_t>& output,
    std::uint32_t value
) {
    // 依次写入 4 个字节。
    for (std::size_t i = 0; i < 4; ++i) {
        output.push_back(static_cast<std::uint8_t>(
            (value >> (i * 8)) & 0xFFU
        ));
    }
}

// 向字节缓冲区追加一个 64 位小端整数。
void append_u64(
    std::vector<std::uint8_t>& output,
    std::uint64_t value
) {
    // 依次写入 8 个字节。
    for (std::size_t i = 0; i < 8; ++i) {
        output.push_back(static_cast<std::uint8_t>(
            (value >> (i * 8)) & 0xFFULL
        ));
    }
}

// 从读取游标中读取一个 16 位小端整数。
bool read_u16(
    const std::uint8_t* data,
    std::size_t size,
    std::size_t& position,
    std::uint16_t& value
) {
    // 检查剩余字节是否足够。
    if (position > size || size - position < 2) {
        return false;
    }

    // 读取低位字节和高位字节并组合。
    value = static_cast<std::uint16_t>(data[position]) |
            static_cast<std::uint16_t>(data[position + 1]) << 8;

    // 推进读取游标。
    position += 2;

    // 报告读取成功。
    return true;
}

// 从读取游标中读取一个 32 位小端整数。
bool read_u32(
    const std::uint8_t* data,
    std::size_t size,
    std::size_t& position,
    std::uint32_t& value
) {
    // 检查剩余字节是否足够。
    if (position > size || size - position < 4) {
        return false;
    }

    // 先清空结果，再将 4 个字节放到对应位段。
    value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(data[position + i])
                 << (i * 8);
    }

    // 推进读取游标。
    position += 4;

    // 报告读取成功。
    return true;
}

// 从读取游标中读取一个 64 位小端整数。
bool read_u64(
    const std::uint8_t* data,
    std::size_t size,
    std::size_t& position,
    std::uint64_t& value
) {
    // 检查剩余字节是否足够。
    if (position > size || size - position < 8) {
        return false;
    }

    // 先清空结果，再将 8 个字节放到对应位段。
    value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(data[position + i])
                 << (i * 8);
    }

    // 推进读取游标。
    position += 8;

    // 报告读取成功。
    return true;
}

// 向输出缓冲区追加一个长度前缀和帧体。
bool finish_frame(
    std::vector<std::uint8_t>& payload,
    std::vector<std::uint8_t>& frame
) {
    // 帧体不能为空，且不能超过协议最大长度。
    if (payload.empty() || payload.size() > kMaxFrameSize) {
        return false;
    }

    // 完整帧总长度还要加上 4 字节长度前缀。
    if (payload.size() > 0xFFFFFFFFULL) {
        return false;
    }

    // 创建临时输出，成功后再提交给调用者。
    std::vector<std::uint8_t> result;

    // 预留完整帧所需容量。
    result.reserve(kFrameLengthPrefixSize + payload.size());

    // 写入帧体长度。
    append_u32(
        result,
        static_cast<std::uint32_t>(payload.size())
    );

    // 追加帧体内容。
    result.insert(
        result.end(),
        payload.begin(),
        payload.end()
    );

    // 提交完整帧。
    frame = std::move(result);

    // 报告编码成功。
    return true;
}

// 检查完整帧的长度前缀和最小长度。
bool prepare_frame_reader(
    const std::uint8_t* data,
    std::size_t size,
    std::size_t& payload_end,
    std::size_t& position
) {
    // 至少需要长度前缀，且 data 不能为空。
    if (data == nullptr || size < kFrameLengthPrefixSize) {
        return false;
    }

    // 读取 4 字节小端长度前缀。
    std::uint32_t payload_size = 0;
    payload_size = static_cast<std::uint32_t>(data[0]) |
                   static_cast<std::uint32_t>(data[1]) << 8 |
                   static_cast<std::uint32_t>(data[2]) << 16 |
                   static_cast<std::uint32_t>(data[3]) << 24;

    // 检查帧体大小限制。
    if (payload_size < kFrameHeaderSize ||
        payload_size > kMaxFrameSize) {
        return false;
    }

    // 防止长度字段与实际输入长度不一致。
    if (payload_size != size - kFrameLengthPrefixSize) {
        return false;
    }

    // 保存帧体结束位置和当前读取位置。
    payload_end = size;
    position = kFrameLengthPrefixSize;

    // 报告帧边界检查成功。
    return true;
}

// 读取并校验公共帧头。
bool read_frame_header(
    const std::uint8_t* data,
    std::size_t size,
    std::size_t& position,
    MessageType expected_type,
    std::uint64_t& request_id
) {
    // 保存协议版本和消息类型。
    std::uint16_t version = 0;
    std::uint16_t message_type = 0;

    // 依次读取版本、消息类型和请求 ID。
    if (!read_u16(data, size, position, version) ||
        !read_u16(data, size, position, message_type) ||
        !read_u64(data, size, position, request_id)) {
        return false;
    }

    // 拒绝不支持的协议版本。
    if (version != kProtocolVersion) {
        return false;
    }

    // 拒绝与当前解码函数不匹配的消息类型。
    if (message_type !=
        static_cast<std::uint16_t>(expected_type)) {
        return false;
    }

    // 公共帧头读取成功。
    return true;
}

// 检查协议中的设备 ID 字节是否合法。
bool valid_device_id_bytes(
    const std::string& device_id
) {
    // 设备 ID 必须非空且不超过协议限制。
    if (device_id.empty() ||
        device_id.size() > kMaxProtocolDeviceIdLength) {
        return false;
    }

    // 不允许嵌入空字节，避免与 C 风格路径处理产生歧义。
    return device_id.find('\0') == std::string::npos;
}

// 结束协议实现内部的匿名命名空间。
}  // namespace

// 编码查询请求。
bool encode_query_request(
    const QueryRequest& request,
    std::vector<std::uint8_t>& frame
) {
    // 校验设备 ID 长度和内容。
    if (!valid_device_id_bytes(request.device_id)) {
        return false;
    }

    // 查询区间必须是合法的半开区间。
    if (request.begin_ms > request.end_ms) {
        return false;
    }

    // 创建帧体缓冲区。
    std::vector<std::uint8_t> payload;

    // 预留公共头、设备长度、设备 ID 和两个时间戳的空间。
    payload.reserve(
        kFrameHeaderSize +
        2 +
        request.device_id.size() +
        8 +
        8
    );

    // 写入协议版本。
    append_u16(payload, kProtocolVersion);
    // 写入消息类型。
    append_u16(
        payload,
        static_cast<std::uint16_t>(MessageType::QueryRequest)
    );
    // 写入请求 ID。
    append_u64(payload, request.request_id);
    // 写入设备 ID 长度。
    append_u16(
        payload,
        static_cast<std::uint16_t>(request.device_id.size())
    );
    // 写入设备 ID 字节。
    payload.insert(
        payload.end(),
        request.device_id.begin(),
        request.device_id.end()
    );
    // 写入起始时间戳的二进制位模式。
    append_u64(
        payload,
        static_cast<std::uint64_t>(request.begin_ms)
    );
    // 写入结束时间戳的二进制位模式。
    append_u64(
        payload,
        static_cast<std::uint64_t>(request.end_ms)
    );

    // 添加长度前缀并生成完整网络帧。
    return finish_frame(payload, frame);
}

// 解码查询请求。
bool decode_query_request(
    const std::uint8_t* data,
    std::size_t size,
    QueryRequest& request
) {
    // 校验帧长度并初始化读取位置。
    std::size_t payload_end = 0;
    std::size_t position = 0;
    if (!prepare_frame_reader(data, size, payload_end, position)) {
        return false;
    }

    // 使用临时对象，失败时不修改调用者的 request。
    QueryRequest decoded{};

    // 读取公共头。
    if (!read_frame_header(
            data,
            payload_end,
            position,
            MessageType::QueryRequest,
            decoded.request_id
        )) {
        return false;
    }

    // 读取设备 ID 长度。
    std::uint16_t device_id_size = 0;
    if (!read_u16(data, payload_end, position, device_id_size)) {
        return false;
    }

    // 检查设备 ID 长度限制和剩余字节数量。
    if (device_id_size == 0 ||
        device_id_size > kMaxProtocolDeviceIdLength ||
        position > payload_end ||
        payload_end - position < device_id_size) {
        return false;
    }

    // 按长度复制设备 ID。
    decoded.device_id.assign(
        reinterpret_cast<const char*>(data + position),
        device_id_size
    );
    position += device_id_size;

    // 保存两个时间戳的无符号位表示。
    std::uint64_t begin_bits = 0;
    std::uint64_t end_bits = 0;

    // 读取两个时间戳。
    if (!read_u64(data, payload_end, position, begin_bits) ||
        !read_u64(data, payload_end, position, end_bits)) {
        return false;
    }

    // 将时间戳位模式转换回有符号值。
    decoded.begin_ms = static_cast<std::int64_t>(begin_bits);
    decoded.end_ms = static_cast<std::int64_t>(end_bits);

    // 检查查询区间合法性和是否正好消费完整帧体。
    if (decoded.begin_ms > decoded.end_ms ||
        position != payload_end) {
        return false;
    }

    // 提交解码结果。
    request = std::move(decoded);

    // 报告解码成功。
    return true;
}

// 编码查询响应。
bool encode_query_response(
    const QueryResponse& response,
    std::vector<std::uint8_t>& frame
) {
    // 限制响应记录数，防止单帧过大。
    if (response.records.size() > kMaxResponseRecordCount) {
        return false;
    }

    // 非成功响应不应携带查询记录。
    if (response.status != ResponseStatus::Ok &&
        !response.records.empty()) {
        return false;
    }

    // 创建帧体缓冲区。
    std::vector<std::uint8_t> payload;

    // 写入公共头、状态、记录数和记录内容所需空间。
    payload.reserve(
        kFrameHeaderSize +
        2 +
        4 +
        response.records.size() * kEncodedRecordSize
    );

    // 写入协议版本。
    append_u16(payload, kProtocolVersion);
    // 写入消息类型。
    append_u16(
        payload,
        static_cast<std::uint16_t>(MessageType::QueryResponse)
    );
    // 写入请求 ID。
    append_u64(payload, response.request_id);
    // 写入响应状态。
    append_u16(
        payload,
        static_cast<std::uint16_t>(response.status)
    );
    // 写入记录数量。
    append_u32(
        payload,
        static_cast<std::uint32_t>(response.records.size())
    );

    // 逐条编码并追加响应记录。
    for (const Record& record : response.records) {
        // 复用存储层的定长记录编码逻辑。
        const EncodedRecord encoded_record =
            encode_record(record);

        // 将 16 字节记录追加到响应帧体。
        payload.insert(
            payload.end(),
            encoded_record.begin(),
            encoded_record.end()
        );
    }

    // 添加长度前缀并生成完整网络帧。
    return finish_frame(payload, frame);
}

// 解码查询响应。
bool decode_query_response(
    const std::uint8_t* data,
    std::size_t size,
    QueryResponse& response
) {
    // 校验帧长度并初始化读取位置。
    std::size_t payload_end = 0;
    std::size_t position = 0;
    if (!prepare_frame_reader(data, size, payload_end, position)) {
        return false;
    }

    // 使用临时对象，失败时不修改调用者的 response。
    QueryResponse decoded{};

    // 读取公共头。
    if (!read_frame_header(
            data,
            payload_end,
            position,
            MessageType::QueryResponse,
            decoded.request_id
        )) {
        return false;
    }

    // 读取状态码和记录数。
    std::uint16_t status_value = 0;
    std::uint32_t record_count = 0;
    if (!read_u16(data, payload_end, position, status_value) ||
        !read_u32(data, payload_end, position, record_count)) {
        return false;
    }

    // 检查状态码是否属于当前协议定义。
    if (status_value >
        static_cast<std::uint16_t>(ResponseStatus::Busy)) {
        return false;
    }
    decoded.status = static_cast<ResponseStatus>(status_value);

    // 检查记录数量限制和剩余长度是否足够。
    if (record_count > kMaxResponseRecordCount ||
        record_count >
            (payload_end - position) / kEncodedRecordSize) {
        return false;
    }

    // 非成功响应不应携带记录。
    if (decoded.status != ResponseStatus::Ok &&
        record_count != 0) {
        return false;
    }

    // 预留记录容器容量。
    decoded.records.reserve(record_count);

    // 逐条解码响应记录。
    for (std::uint32_t i = 0; i < record_count; ++i) {
        // 准备当前记录。
        Record record{};

        // 解码当前位置的 16 字节记录。
        if (!decode_record(
                data + position,
                kEncodedRecordSize,
                record
            )) {
            return false;
        }

        // 保存解码后的记录。
        decoded.records.push_back(record);

        // 推进到下一条记录。
        position += kEncodedRecordSize;
    }

    // 必须正好消费完整帧体，拒绝尾部多余数据。
    if (position != payload_end) {
        return false;
    }

    // 提交解码结果。
    response = std::move(decoded);

    // 报告解码成功。
    return true;
}

// 将一次 TCP 字节片段追加到帧解析器，并提取所有完整帧。
bool FrameDecoder::feed(
    const std::uint8_t* data,
    std::size_t size,
    std::vector<std::vector<std::uint8_t>>& frames
) {
    // 发生不可恢复协议错误后，必须先 reset() 才能继续使用解析器。
    if (error_) {
        return false;
    }

    // 空输入表示本次没有收到新数据，不需要修改缓存。
    if (size == 0) {
        return true;
    }

    // 非零长度输入不能使用空指针。
    if (data == nullptr && size != 0) {
        error_ = true;
        return false;
    }

    // 将本次收到的字节追加到缓存末尾。
    buffer_.insert(
        buffer_.end(),
        data,
        data + size
    );

    // 尝试从缓存中提取一个或多个完整帧。
    while (true) {
        // 长度前缀未收完整时，保留缓存等待下一次 feed()。
        if (buffer_.size() < kFrameLengthPrefixSize) {
            return true;
        }

        // 读取缓存开头的 4 字节小端长度。
        std::size_t position = 0;
        std::uint32_t payload_size = 0;
        if (!read_u32(
                buffer_.data(),
                buffer_.size(),
                position,
                payload_size
            )) {
            // 理论上缓存已经至少有 4 字节，读取失败说明状态异常。
            error_ = true;
            return false;
        }

        // 长度必须至少能容纳公共帧头，且不能超过最大帧限制。
        if (payload_size < kFrameHeaderSize ||
            payload_size > kMaxFrameSize) {
            error_ = true;
            return false;
        }

        // 计算完整帧的总长度，包括 4 字节长度前缀。
        const std::size_t frame_size =
            kFrameLengthPrefixSize + payload_size;

        // 当前缓存还不完整时，等待后续网络数据。
        if (buffer_.size() < frame_size) {
            return true;
        }

        // 将一帧完整字节复制到输出列表。
        frames.emplace_back(
            buffer_.begin(),
            buffer_.begin() + frame_size
        );

        // 删除已经输出的帧，保留后续可能属于下一帧的字节。
        buffer_.erase(
            buffer_.begin(),
            buffer_.begin() + frame_size
        );
    }
}

// 返回尚未组成完整帧的缓存字节数。
std::size_t FrameDecoder::buffered_bytes() const noexcept {
    // 返回内部缓存长度。
    return buffer_.size();
}

// 返回解析器是否已经遇到非法帧长度或空指针错误。
bool FrameDecoder::has_error() const noexcept {
    // 返回错误状态。
    return error_;
}

// 清空解析缓存并恢复可用状态。
void FrameDecoder::reset() noexcept {
    // 删除尚未完成的半帧数据。
    buffer_.clear();

    // 清除错误标志，允许解析新的连接数据。
    error_ = false;
}

// 结束 tsdb 命名空间。
}  // namespace tsdb
