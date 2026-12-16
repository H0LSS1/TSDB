// 本文件实现时序存储组件的命令行入口。
//
// CLI 相关知识：
// 1. 命令行参数通过 argc 和 argv 传入，argv[0] 是程序名，后续元素是用户参数。
// 2. 本程序不直接操作二进制文件，而是通过 DeviceFile 使用统一的存储逻辑，
//    因此每次启动 CLI 都会自动执行尾部恢复和稀疏索引重建。
// 3. append 命令一次接收一批三元组：timestamp_ms、point_id、value，
//    由 DeviceFile::append_records() 检查时间顺序后统一写入。
// 4. query 命令使用半开区间 [begin_ms, end_ms)，其中 begin_ms 包含，
//    end_ms 不包含。
// 5. 设备 ID 不能直接作为任意路径使用，必须先通过白名单校验，
//    再拼接到预设数据目录中，避免目录穿越和路径歧义。

// 引入设备文件和记录类型。
#include "tsdb/device_file.h"

// 提供整数文本解析函数 std::from_chars。
#include <charconv>
// 提供字符分类函数 std::isalnum。
#include <cctype>
// 提供文件路径和目录操作。
#include <filesystem>
// 提供标准错误输出和标准输出。
#include <iostream>
// 提供 std::string。
#include <string>
// 提供 std::vector。
#include <vector>

// 将 CLI 的操作函数限制在当前文件内。
namespace {

// 输出命令行使用说明。
void print_usage(const char* program_name) {
    // 打印程序的基本调用格式。
    std::cout << "Usage:\n"
              << "  " << program_name
              << " <data_dir> append <device_id>"
              << " <timestamp_ms> <point_id> <value>"
              << " [<timestamp_ms> <point_id> <value> ...]\n"
              << "  " << program_name
              << " <data_dir> query <device_id>"
              << " <begin_ms> <end_ms>\n"
              << "  " << program_name
              << " <data_dir> inspect <device_id>\n\n"
              << "Examples:\n"
              << "  " << program_name
              << " data append sensor_01 1000 1 25"
              << " 2000 1 26\n"
              << "  " << program_name
              << " data query sensor_01 1000 3000\n"
              << "  " << program_name
              << " data inspect sensor_01\n";
}

// 解析一个整数文本，要求整个字符串都必须是合法整数。
template <typename Integer>
bool parse_integer(
    const std::string& text,
    Integer& value
) {
    // 空字符串不可能表示有效整数。
    if (text.empty()) {
        return false;
    }

    // 获取待解析文本的首地址和尾后地址。
    const char* begin = text.data();
    const char* end = begin + text.size();

    // 使用 C++17 from_chars 进行不分配内存的整数解析。
    const auto result = std::from_chars(
        begin,
        end,
        value
    );

    // 只有没有错误且完整消费文本时才算解析成功。
    return result.ec == std::errc{} && result.ptr == end;
}

// 检查设备 ID 是否符合白名单格式。
bool is_valid_device_id(const std::string& device_id) {
    // 限制长度，避免生成异常长的文件名。
    if (device_id.empty() || device_id.size() > 64) {
        return false;
    }

    // 只允许 ASCII 字母、数字、下划线和短横线。
    for (const char character : device_id) {
        // 转换为 unsigned char，避免负 char 传给 isalnum() 导致未定义行为。
        const unsigned char unsigned_character =
            static_cast<unsigned char>(character);

        // 判断当前字符是否属于白名单。
        const bool allowed =
            std::isalnum(unsigned_character) != 0 ||
            character == '_' ||
            character == '-';

        // 遇到任意非法字符时立即拒绝设备 ID。
        if (!allowed) {
            return false;
        }
    }

    // 所有字符都通过白名单检查。
    return true;
}

// 创建数据目录，并确认它确实是一个目录。
bool ensure_data_directory(
    const std::filesystem::path& data_directory
) {
    // 使用 error_code 版本，避免目录错误直接抛出异常。
    std::error_code error;

    // 目录不存在时创建目录；目录已经存在时不会报错。
    std::filesystem::create_directories(
        data_directory,
        error
    );

    // 创建过程出错时输出原因。
    if (error) {
        std::cerr << "failed to create data directory: "
                  << error.message() << '\n';
        return false;
    }

    // 如果路径存在但不是目录，也不能作为数据根目录。
    if (!std::filesystem::is_directory(data_directory, error) ||
        error) {
        std::cerr << "data path is not a directory\n";
        return false;
    }

    // 数据目录可以正常使用。
    return true;
}

// 根据白名单设备 ID 生成设备文件路径。
std::filesystem::path make_device_path(
    const std::filesystem::path& data_directory,
    const std::string& device_id
) {
    // 每个设备对应一个独立的 .tsdb 文件。
    return data_directory / (device_id + ".tsdb");
}

// 执行 append 命令。
int run_append(
    const std::filesystem::path& data_directory,
    int argc,
    char* argv[]
) {
    // append 后至少需要设备 ID 和一组三字段记录。
    if (argc < 7 || (argc - 4) % 3 != 0) {
        std::cerr << "append requires one or more record triples\n";
        return 2;
    }

    // 读取设备 ID。
    const std::string device_id = argv[3];

    // 校验设备 ID，防止路径穿越。
    if (!is_valid_device_id(device_id)) {
        std::cerr << "invalid device id\n";
        return 2;
    }

    // 保存本次命令要写入的记录批次。
    std::vector<tsdb::Record> records;

    // 预先知道记录数量，可以减少 vector 扩容。
    records.reserve(static_cast<std::size_t>((argc - 4) / 3));

    // 每三个参数解析一条记录。
    for (int index = 4; index < argc; index += 3) {
        // 准备三个字段的解析结果。
        std::int64_t timestamp_ms = 0;
        std::uint32_t point_id = 0;
        std::int32_t value = 0;

        // 解析时间戳。
        if (!parse_integer(argv[index], timestamp_ms)) {
            std::cerr << "invalid timestamp_ms: "
                      << argv[index] << '\n';
            return 2;
        }

        // 解析点位编号。
        if (!parse_integer(argv[index + 1], point_id)) {
            std::cerr << "invalid point_id: "
                      << argv[index + 1] << '\n';
            return 2;
        }

        // 解析采样值。
        if (!parse_integer(argv[index + 2], value)) {
            std::cerr << "invalid value: "
                      << argv[index + 2] << '\n';
            return 2;
        }

        // 将解析后的字段组装成一条记录。
        records.push_back(tsdb::Record{
            timestamp_ms,
            point_id,
            value
        });
    }

    // 打开设备文件；构造过程会自动恢复残尾并重建索引。
    tsdb::DeviceFile device_file(
        make_device_path(data_directory, device_id).string()
    );

    // 检查文件是否成功打开和恢复。
    if (!device_file.is_open()) {
        std::cerr << "failed to open or recover device file\n";
        return 1;
    }

    // 进行时间顺序校验、批量编码和追加写入。
    if (!device_file.append_records(records)) {
        std::cerr << "append rejected or failed\n";
        return 1;
    }

    // 输出本次成功写入的记录数量。
    std::cout << "appended=" << records.size() << '\n';

    // 表示命令执行成功。
    return 0;
}

// 执行 query 命令。
int run_query(
    const std::filesystem::path& data_directory,
    int argc,
    char* argv[]
) {
    // query 必须接收设备 ID、起始时间和结束时间。
    if (argc != 6) {
        std::cerr << "query requires device_id begin_ms end_ms\n";
        return 2;
    }

    // 读取并校验设备 ID。
    const std::string device_id = argv[3];
    if (!is_valid_device_id(device_id)) {
        std::cerr << "invalid device id\n";
        return 2;
    }

    // 准备时间区间字段。
    std::int64_t begin_ms = 0;
    std::int64_t end_ms = 0;

    // 解析查询起点。
    if (!parse_integer(argv[4], begin_ms)) {
        std::cerr << "invalid begin_ms: " << argv[4] << '\n';
        return 2;
    }

    // 解析查询终点。
    if (!parse_integer(argv[5], end_ms)) {
        std::cerr << "invalid end_ms: " << argv[5] << '\n';
        return 2;
    }

    // 打开设备文件；每次运行都会重建内存索引。
    tsdb::DeviceFile device_file(
        make_device_path(data_directory, device_id).string()
    );

    // 检查文件打开、尾部恢复和索引重建是否成功。
    if (!device_file.is_open()) {
        std::cerr << "failed to open or recover device file\n";
        return 1;
    }

    // 保存查询结果。
    std::vector<tsdb::Record> records;

    // 执行半开区间查询。
    if (!device_file.query(begin_ms, end_ms, records)) {
        std::cerr << "query failed\n";
        return 1;
    }

    // 输出查询条件和结果数量。
    std::cout << "begin_ms=" << begin_ms << '\n'
              << "end_ms=" << end_ms << '\n'
              << "count=" << records.size() << '\n';

    // 按文件顺序输出每条查询记录。
    for (const tsdb::Record& record : records) {
        std::cout << record.timestamp_ms << ' '
                  << record.point_id << ' '
                  << record.value << '\n';
    }

    // 表示命令执行成功。
    return 0;
}

// 执行 inspect 命令。
int run_inspect(
    const std::filesystem::path& data_directory,
    int argc,
    char* argv[]
) {
    // inspect 必须接收设备 ID。
    if (argc != 4) {
        std::cerr << "inspect requires device_id\n";
        return 2;
    }

    // 读取并校验设备 ID。
    const std::string device_id = argv[3];
    if (!is_valid_device_id(device_id)) {
        std::cerr << "invalid device id\n";
        return 2;
    }

    // 打开设备文件并触发恢复与索引重建。
    tsdb::DeviceFile device_file(
        make_device_path(data_directory, device_id).string()
    );

    // 检查设备文件是否可用。
    if (!device_file.is_open()) {
        std::cerr << "failed to open or recover device file\n";
        return 1;
    }

    // 读取文件全部字节，用于计算当前完整记录数量。
    std::vector<std::uint8_t> bytes;
    if (!device_file.read_all(bytes)) {
        std::cerr << "failed to read device file\n";
        return 1;
    }

    // 输出文件检查结果。
    std::cout << "device_id=" << device_id << '\n'
              << "file="
              << make_device_path(data_directory, device_id).string()
              << '\n'
              << "bytes=" << bytes.size() << '\n'
              << "records="
              << bytes.size() / tsdb::kEncodedRecordSize << '\n'
              << "index_stride="
              << tsdb::kSparseIndexStride << '\n';

    // 表示命令执行成功。
    return 0;
}

// 结束当前 CLI 文件私有的匿名命名空间。
}  // namespace

// CLI 程序入口。
int main(int argc, char* argv[]) {
    // 至少需要数据目录和命令名称。
    if (argc < 3) {
        print_usage(argv[0]);
        return 2;
    }

    // 第一个参数是设备数据根目录。
    const std::filesystem::path data_directory = argv[1];

    // 确保数据目录存在且确实是目录。
    if (!ensure_data_directory(data_directory)) {
        return 1;
    }

    // 第二个参数决定执行哪种操作。
    const std::string command = argv[2];

    // 处理批量追加命令。
    if (command == "append") {
        return run_append(data_directory, argc, argv);
    }

    // 处理时间范围查询命令。
    if (command == "query") {
        return run_query(data_directory, argc, argv);
    }

    // 处理文件检查命令。
    if (command == "inspect") {
        return run_inspect(data_directory, argc, argv);
    }

    // 未知命令返回用法错误。
    std::cerr << "unknown command: " << command << '\n';
    print_usage(argv[0]);
    return 2;
}
