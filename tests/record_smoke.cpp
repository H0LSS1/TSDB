// 引入待测试的 Record 类型定义。
#include "tsdb/record.h"

// 测试程序返回 0 表示测试通过，返回非 0 表示测试失败。
int main() {
    // 构造一条具有固定字段值的测试记录。
    const tsdb::Record record{
        // 设置时间戳字段。
        1700000000123LL,
        // 设置点位编号字段。
        42U,
        // 设置采样值字段。
        -1234
    };

    // 检查时间戳是否被正确保存。
    if (record.timestamp_ms != 1700000000123LL) {
        // 时间戳不一致，报告测试失败。
        return 1;
    }

    // 检查点位编号是否被正确保存。
    if (record.point_id != 42U) {
        // 点位编号不一致，报告测试失败。
        return 1;
    }

    // 检查采样值是否被正确保存。
    if (record.value != -1234) {
        // 采样值不一致，报告测试失败。
        return 1;
    }

    // 所有字段都符合预期，报告测试通过。
    return 0;
}
