#pragma once

// 提供 std::array。
#include <array>

// 提供 std::size_t。
#include <cstddef>

// 提供固定宽度整数类型。
#include <cstdint>

// 提供 std::vector。
#include <vector>

// 引入 Record 和 kEncodedRecordSize。
#include "tsdb/record.h"

namespace tsdb {

// 表示一条记录编码后的固定长度字节数组。
using EncodedRecord = std::array<
    std::uint8_t,
    kEncodedRecordSize
>;

// 将一条 Record 编码为 16 字节小端字节数组。
EncodedRecord encode_record(const Record& record);

// 从字节数组中解码一条 Record。
// data 指向输入字节，size 必须等于 16。
// 成功返回 true，失败返回 false。
// 解码失败时不得修改 record。
bool decode_record(
    const std::uint8_t* data,
    std::size_t size,
    Record& record
);

// 将多条记录连续编码到一个字节缓冲区。
std::vector<std::uint8_t> encode_batch(
    const std::vector<Record>& records
);

}  // namespace tsdb
