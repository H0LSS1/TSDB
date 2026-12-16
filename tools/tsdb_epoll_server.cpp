// 本文件提供 epoll 多连接服务的命令行入口。

// 引入 epoll 服务接口。
#include "tsdb/epoll_server.h"

// 提供整数文本解析。
#include <charconv>
// 提供超时时间类型。
#include <chrono>
// 提供标准错误输出。
#include <iostream>
// 提供字符串类型。
#include <string>

// 输出 epoll 服务使用说明。
void print_usage(const char* program_name) {
    // max_requests 为 0 时表示持续运行。
    std::cout << "Usage: " << program_name
              << " <data_dir> <port> [max_requests]"
              << " [worker_count] [max_queue_size] [idle_timeout_ms]\n";
}

// 解析端口或请求数量。
bool parse_unsigned(
    const std::string& text,
    unsigned int& value
) {
    // 使用 from_chars 解析无符号整数。
    const auto result = std::from_chars(
        text.data(),
        text.data() + text.size(),
        value
    );

    // 要求解析成功并完整消费输入。
    return result.ec == std::errc{} &&
           result.ptr == text.data() + text.size();
}

// epoll 服务入口。
int main(int argc, char* argv[]) {
    // 至少需要数据目录和端口，后续参数均为可选调优项。
    if (argc < 3 || argc > 7) {
        print_usage(argv[0]);
        return 2;
    }

    // 解析端口。
    unsigned int port_value = 0;
    if (!parse_unsigned(argv[2], port_value) ||
        port_value == 0 ||
        port_value > 65535) {
        std::cerr << "invalid port\n";
        return 2;
    }

    // 默认持续运行；测试时可以传入请求上限。
    unsigned int max_requests_value = 0;
    if (argc >= 4 &&
        !parse_unsigned(argv[3], max_requests_value)) {
        std::cerr << "invalid max_requests\n";
        return 2;
    }

    // 默认使用 4 个工作线程。
    unsigned int worker_count_value = 4;
    if (argc >= 5 &&
        (!parse_unsigned(argv[4], worker_count_value) ||
         worker_count_value == 0)) {
        std::cerr << "invalid worker_count\n";
        return 2;
    }

    // 默认允许排队 256 个任务。
    unsigned int max_queue_size_value = 256;
    if (argc >= 6 &&
        (!parse_unsigned(argv[5], max_queue_size_value) ||
         max_queue_size_value == 0)) {
        std::cerr << "invalid max_queue_size\n";
        return 2;
    }

    // 默认连接空闲超时为 30 秒。
    unsigned int idle_timeout_ms_value = 30000;
    if (argc >= 7 &&
        (!parse_unsigned(argv[6], idle_timeout_ms_value) ||
         idle_timeout_ms_value == 0)) {
        std::cerr << "invalid idle_timeout_ms\n";
        return 2;
    }

    // 创建 epoll 服务对象。
    tsdb::EpollQueryServer server(
        argv[1],
        worker_count_value,
        max_queue_size_value,
        std::chrono::milliseconds(idle_timeout_ms_value)
    );

    // 启动服务。
    if (!server.serve(
            static_cast<std::uint16_t>(port_value),
            static_cast<std::size_t>(max_requests_value)
        )) {
        std::cerr << "epoll server failed\n";
        return 1;
    }

    // 服务正常退出。
    return 0;
}
