// 防止同一个头文件在同一个编译单元中被重复包含。
#pragma once

// 提供固定宽度的有符号和无符号整数类型。
#include <cstdint>
// 提供 std::size_t 类型。
#include <cstddef>

// 将项目中的类型放入 tsdb 命名空间，避免与其他库发生命名冲突。
namespace tsdb {

// 表示一条尚未编码到磁盘的时序采样记录。
struct Record {
    // Unix 毫秒时间戳，对应磁盘格式中的 8 字节有符号整数。
    std::int64_t timestamp_ms{};
    // 采样点编号，对应磁盘格式中的 4 字节无符号整数。
    std::uint32_t point_id{};
    // 采样值，对应磁盘格式中的 4 字节有符号整数。
    std::int32_t value{};
};

// 一条记录在磁盘上的固定编码长度为 16 字节。
// 这个常量描述磁盘格式，不依赖 sizeof(Record) 的结果。
constexpr std::size_t kEncodedRecordSize = 16;

// 结束 tsdb 命名空间。
}  // namespace tsdb
