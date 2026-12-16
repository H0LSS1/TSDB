// 引入设备文件，用于预先写入服务端查询数据。
#include "tsdb/device_file.h"
// 引入协议编解码接口。
#include "tsdb/protocol.h"
// 引入单连接 TCP 服务。
#include "tsdb/tcp_server.h"

// 提供原子变量。
#include <atomic>
// 提供时间间隔。
#include <chrono>
// 提供 errno。
#include <cerrno>
// 提供文件路径操作。
#include <filesystem>
// 提供 std::cerr。
#include <iostream>
// 提供 strerror()。
#include <cstring>
// 提供 std::thread。
#include <thread>
// 提供 sleep_for 等线程工具。
#include <vector>

// 提供网络地址结构和字节序转换。
#include <arpa/inet.h>
// 提供 socket、bind、connect、getsockname。
#include <sys/socket.h>
// 提供 close()。
#include <unistd.h>

// 将测试辅助函数限制在当前文件内。
namespace {

// 输出失败测试名称。
bool report_failure(const char* name) {
    // 输出错误信息。
    std::cerr << "FAILED: " << name << '\n';

    // 返回失败状态。
    return false;
}

// 获取一个由操作系统分配的本机临时 TCP 端口。
bool find_free_port(std::uint16_t& port) {
    // 创建临时 TCP socket。
    const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd == -1) {
        std::cerr << "socket failed: " << std::strerror(errno) << '\n';
        return false;
    }

    // 请求绑定到回环地址和端口 0，让内核自动分配端口。
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(0);

    // 绑定临时 socket。
    if (::bind(
            socket_fd,
            reinterpret_cast<const sockaddr*>(&address),
            sizeof(address)
        ) == -1) {
        std::cerr << "bind failed: " << std::strerror(errno) << '\n';
        (void)::close(socket_fd);
        return false;
    }

    // 读取内核分配的实际端口。
    sockaddr_in bound_address{};
    socklen_t address_length = sizeof(bound_address);
    if (::getsockname(
            socket_fd,
            reinterpret_cast<sockaddr*>(&bound_address),
            &address_length
        ) == -1) {
        std::cerr << "getsockname failed: "
                  << std::strerror(errno) << '\n';
        (void)::close(socket_fd);
        return false;
    }

    // 保存端口号。
    port = ntohs(bound_address.sin_port);

    // 释放临时 socket。
    (void)::close(socket_fd);

    // 报告端口获取成功。
    return true;
}

// 连接到本机 TCP 服务，并允许服务线程有短暂启动时间。
int connect_with_retry(std::uint16_t port) {
    // 最多尝试 100 次，每次间隔 5 毫秒。
    for (int attempt = 0; attempt < 100; ++attempt) {
        // 创建客户端 socket。
        const int client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (client_fd == -1) {
            return -1;
        }

        // 构造本机回环地址。
        sockaddr_in server_address{};
        server_address.sin_family = AF_INET;
        server_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        server_address.sin_port = htons(port);

        // 尝试建立连接。
        if (::connect(
                client_fd,
                reinterpret_cast<const sockaddr*>(&server_address),
                sizeof(server_address)
            ) == 0) {
            return client_fd;
        }

        // 当前尝试失败，关闭 socket 后等待服务启动。
        (void)::close(client_fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // 多次尝试仍未连接成功。
    return -1;
}

// 向测试客户端 socket 完整发送一个缓冲区。
bool send_all(
    int client_fd,
    const std::vector<std::uint8_t>& data
) {
    // 记录已经发送的字节数。
    std::size_t total_sent = 0;

    // 循环处理 TCP 短写。
    while (total_sent < data.size()) {
        // 发送剩余字节。
        const ssize_t sent = ::send(
            client_fd,
            data.data() + total_sent,
            data.size() - total_sent,
            MSG_NOSIGNAL
        );

        // 正数表示发送成功一部分。
        if (sent > 0) {
            total_sent += static_cast<std::size_t>(sent);
            continue;
        }

        // 被信号中断时继续发送。
        if (sent == -1 && errno == EINTR) {
            continue;
        }

        // 其他情况表示发送失败。
        return false;
    }

    // 全部字节发送完成。
    return true;
}

// 从测试客户端接收一个完整协议帧。
bool receive_one_frame(
    int client_fd,
    std::vector<std::uint8_t>& frame
) {
    // 创建增量帧解析器。
    tsdb::FrameDecoder decoder;

    // 保存解析出的完整帧。
    std::vector<std::vector<std::uint8_t>> frames;

    // 准备接收缓冲区。
    std::array<std::uint8_t, 4096> buffer{};

    // 反复接收直到得到完整帧。
    while (true) {
        // 从服务端读取 TCP 字节流。
        const ssize_t received = ::recv(
            client_fd,
            buffer.data(),
            buffer.size(),
            0
        );

        // 处理收到的字节。
        if (received > 0) {
            if (!decoder.feed(
                    buffer.data(),
                    static_cast<std::size_t>(received),
                    frames
                )) {
                return false;
            }

            // 单连接服务只返回一帧响应。
            if (!frames.empty()) {
                frame = std::move(frames.front());
                return true;
            }

            continue;
        }

        // 服务端提前关闭且没有完整响应。
        if (received == 0) {
            return false;
        }

        // 被信号中断时继续接收。
        if (errno == EINTR) {
            continue;
        }

        // 其他错误表示接收失败。
        return false;
    }
}

// 结束匿名命名空间。
}  // namespace

// TCP 服务集成测试入口。
int main() {
    // 创建当前进程独有的临时数据目录。
    const std::filesystem::path data_directory =
        std::filesystem::temp_directory_path() /
        "tsdb_tcp_server_test";

    // 确保测试从干净目录开始。
    std::error_code filesystem_error;
    std::filesystem::remove_all(data_directory, filesystem_error);
    std::filesystem::create_directories(
        data_directory,
        filesystem_error
    );
    if (filesystem_error) {
        return report_failure("create tcp test directory") ? 0 : 1;
    }

    // 预先写入服务端要查询的设备文件。
    const std::filesystem::path device_path =
        data_directory / "sensor_01.tsdb";
    {
        // 打开设备文件并写入两条记录。
        tsdb::DeviceFile device_file(device_path.string());
        if (!device_file.is_open() ||
            !device_file.append_records({
                {1000, 1U, 25},
                {2000, 1U, 26},
                {3000, 1U, 27}
            })) {
            std::filesystem::remove_all(data_directory, filesystem_error);
            return report_failure("prepare tcp device data") ? 0 : 1;
        }
    }

    // 获取一个可用回环端口。
    std::uint16_t port = 0;
    if (!find_free_port(port)) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("find free tcp port") ? 0 : 1;
    }

    // 创建单连接服务。
    tsdb::BlockingQueryServer server(data_directory);

    // 保存服务线程执行结果。
    std::atomic<bool> server_success{false};

    // 在后台启动阻塞式服务。
    std::thread server_thread([&server, port, &server_success]() {
        // 服务线程只应处理一个客户端连接。
        server_success.store(server.serve_once(port));
    });

    // 连接服务端。
    const int client_fd = connect_with_retry(port);
    if (client_fd == -1) {
        server_thread.join();
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("connect to tcp server") ? 0 : 1;
    }

    // 构造查询请求。
    const tsdb::QueryRequest request{
        42,
        "sensor_01",
        1000,
        3000
    };

    // 编码请求帧。
    std::vector<std::uint8_t> request_frame;
    if (!tsdb::encode_query_request(request, request_frame)) {
        (void)::close(client_fd);
        server_thread.join();
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("encode tcp request") ? 0 : 1;
    }

    // 将请求拆成两段发送，验证服务端能处理 TCP 分片。
    const std::size_t split_position = 2;
    const ssize_t first_sent = ::send(
        client_fd,
        request_frame.data(),
        split_position,
        MSG_NOSIGNAL
    );
    const bool first_part_ok =
        first_sent == static_cast<ssize_t>(split_position);

    // 发送剩余部分。
    std::vector<std::uint8_t> remaining_bytes(
        request_frame.begin() + split_position,
        request_frame.end()
    );
    const bool second_part_ok =
        first_part_ok && send_all(client_fd, remaining_bytes);

    // 接收服务端响应。
    std::vector<std::uint8_t> response_frame;
    const bool receive_ok =
        second_part_ok && receive_one_frame(client_fd, response_frame);

    // 客户端已经完成本次测试，关闭连接。
    (void)::close(client_fd);

    // 等待服务线程退出。
    server_thread.join();

    // 服务端和客户端收发流程都必须成功。
    if (!server_success.load() || !receive_ok) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("tcp request response flow") ? 0 : 1;
    }

    // 解码服务端响应。
    tsdb::QueryResponse response{};
    if (!tsdb::decode_query_response(
            response_frame.data(),
            response_frame.size(),
            response
        )) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("decode tcp response") ? 0 : 1;
    }

    // 检查响应请求 ID、状态和记录数量。
    if (response.request_id != request.request_id ||
        response.status != tsdb::ResponseStatus::Ok ||
        response.records.size() != 2) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("tcp response metadata") ? 0 : 1;
    }

    // 检查半开区间 [1000, 3000) 的结果不包含时间戳 3000。
    if (response.records[0].timestamp_ms != 1000 ||
        response.records[1].timestamp_ms != 2000) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("tcp response records") ? 0 : 1;
    }

    // 删除测试目录。
    std::filesystem::remove_all(data_directory, filesystem_error);

    // 报告测试成功。
    return 0;
}
