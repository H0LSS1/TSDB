// 本文件提供单连接阻塞式 TCP 服务的命令行入口。

// 引入服务端接口。
#include "tsdb/tcp_server.h"

// 提供整数文本解析。
#include <charconv>
// 提供标准错误输出。
#include <iostream>
// 提供字符串类型。
#include <string>

// 输出服务启动用法。
void print_usage(const char* program_name) {
    // 打印数据目录和端口参数。
    std::cout << "Usage: " << program_name
              << " <data_dir> <port>\n";
}

// 解析 1 到 65535 范围内的 TCP 端口。
bool parse_port(
    const std::string& text,
    std::uint16_t& port
) {
    // 保存 from_chars 的无符号解析结果。
    unsigned int parsed = 0;

    // 解析文本。
    const auto result = std::from_chars(
        text.data(),
        text.data() + text.size(),
        parsed
    );

    // 检查完整消费、解析成功和端口范围。
    if (result.ec != std::errc{} ||
        result.ptr != text.data() + text.size() ||
        parsed == 0 ||
        parsed > 65535) {
        return false;
    }

    // 转换为 16 位端口。
    port = static_cast<std::uint16_t>(parsed);

    // 报告解析成功。
    return true;
}

// 单连接服务入口。
int main(int argc, char* argv[]) {
    // 服务需要数据目录和端口两个参数。
    if (argc != 3) {
        print_usage(argv[0]);
        return 2;
    }

    // 解析端口。
    std::uint16_t port = 0;
    if (!parse_port(argv[2], port)) {
        std::cerr << "invalid port\n";
        return 2;
    }

    // 创建服务对象。
    tsdb::BlockingQueryServer server(argv[1]);

    // 监听并处理一个客户端连接。
    if (!server.serve_once(port)) {
        std::cerr << "server failed to handle one connection\n";
        return 1;
    }

    // 服务成功处理一个请求后退出。
    return 0;
}
