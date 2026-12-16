// 引入编解码模块的公共接口和相关类型。
#include "tsdb/codec.h"

// 将实现放入 tsdb 命名空间，和头文件中的声明保持一致。
namespace tsdb {

// 匿名命名空间中的函数只在当前 codec.cpp 文件内可见。
namespace {

// 将一个 32 位无符号整数按照小端顺序写入 4 个字节。
void write_u32_le(
    std::uint8_t* destination,
    std::uint32_t value
) {
    // 依次处理 value 的第 0、1、2、3 个字节。
    for (std::size_t i = 0; i < 4; ++i) {
        // 右移取出当前字节，并截取最低 8 位写入目标缓冲区。
        destination[i] = static_cast<std::uint8_t>(
            (value >> (i * 8)) & 0xFFU
        );
    }
}

// 从 4 个小端字节中还原一个 32 位无符号整数。
std::uint32_t read_u32_le(
    const std::uint8_t* source
) {
    // 用于逐步累积最终的 32 位整数。
    std::uint32_t value = 0;

    // 依次读取低位字节到高位字节。
    for (std::size_t i = 0; i < 4; ++i) {
        // 必须先将 source[i] 转成 uint32_t，再执行左移。
        // 这样可以避免 uint8_t 先提升为 int 后发生有符号溢出。
        value |= static_cast<std::uint32_t>(source[i]) << (i * 8);
    }

    // 返回组合完成的整数。
    return value;
}

// 将一个 64 位无符号整数按照小端顺序写入 8 个字节。
void write_u64_le(
    std::uint8_t* destination,
    std::uint64_t value
) {
    // 依次处理 value 的第 0 到第 7 个字节。
    for (std::size_t i = 0; i < 8; ++i) {
        // 右移取出当前字节，并截取最低 8 位写入目标缓冲区。
        destination[i] = static_cast<std::uint8_t>(
            (value >> (i * 8)) & 0xFFULL
        );
    }
}

// 从 8 个小端字节中还原一个 64 位无符号整数。
std::uint64_t read_u64_le(
    const std::uint8_t* source
) {
    // 用于逐步累积最终的 64 位整数。
    std::uint64_t value = 0;

    // 依次读取低位字节到高位字节。
    for (std::size_t i = 0; i < 8; ++i) {
        // 先转换成 uint64_t，再左移到对应的字节位置。
        value |= static_cast<std::uint64_t>(source[i])
                 << (i * 8);
    }

    // 返回组合完成的整数。
    return value;
}

// 结束当前源文件私有的匿名命名空间。
}  // namespace

// 将一条 Record 编码成固定 16 字节的小端字节数组。
EncodedRecord encode_record(const Record& record) {
    // 创建并初始化输出缓冲区。
    EncodedRecord data{};

    // 将有符号时间戳转换为对应的 64 位无符号位模式。
    // 时间戳占用记录的第 0 到第 7 个字节。
    write_u64_le(
        data.data(),
        static_cast<std::uint64_t>(record.timestamp_ms)
    );

    // 写入点位编号。
    // 点位编号占用记录的第 8 到第 11 个字节。
    write_u32_le(
        data.data() + 8,
        record.point_id
    );

    // 将有符号采样值转换为对应的 32 位无符号位模式。
    // 采样值占用记录的第 12 到第 15 个字节。
    write_u32_le(
        data.data() + 12,
        static_cast<std::uint32_t>(record.value)
    );

    // 返回已经填充好的 16 字节编码结果。
    return data;
}

bool decode_record(
    const std::uint8_t* data,
    std::size_t size,
    Record& record
    ) {
    // 拒绝空指针，避免后续读取无效内存。
    if (data == nullptr) {
        return false;
    }

    // 只有完整的 16 字节记录才允许解码。
    if (size != kEncodedRecordSize) {
        return false;
    }

    // 使用局部变量保存解码结果，保证失败时不修改调用者的 record。
    Record decoded{};

    // 从第 0 个字节开始读取 8 字节时间戳。
    decoded.timestamp_ms = static_cast<std::int64_t>(
        read_u64_le(data)
    );

    // 从第 8 个字节开始读取 4 字节点位编号。
    decoded.point_id = read_u32_le(data + 8);

    // 从第 12 个字节开始读取 4 字节采样值。
    decoded.value = static_cast<std::int32_t>(
        read_u32_le(data + 12)
    );

    // 所有字段都成功解码后，再一次性更新输出参数。
    record = decoded;

    // 表示解码成功。
    return true;
}

// 将多条 Record 编码并连续存放到一个字节缓冲区中。
std::vector<std::uint8_t> encode_batch(
    const std::vector<Record>& records
) {
    // 创建最终的连续字节缓冲区。
    std::vector<std::uint8_t> result;

    // 提前分配所需容量，减少 vector 扩容和内存复制次数。
    result.reserve(records.size() * kEncodedRecordSize);

    // 按输入顺序遍历所有记录。
    for (const auto& record : records) {
        // 复用单条记录编码逻辑，避免重复实现字段编码。
        const EncodedRecord data = encode_record(record);

        // 将当前记录的 16 字节编码结果追加到连续缓冲区末尾。
        result.insert(result.end(), data.begin(), data.end());
    }

    // 空输入会自然返回空 vector，非空输入返回 records.size() * 16 字节。
    return result;
}

// 结束 tsdb 命名空间。
}  // namespace tsdb
