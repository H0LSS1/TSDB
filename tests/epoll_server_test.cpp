// 引入设备文件，用于准备服务端查询数据。
#include "tsdb/device_file.h"
// 引入 epoll 服务接口。
#include "tsdb/epoll_server.h"
// 引入协议编解码接口。
#include "tsdb/protocol.h"

// 提供原子变量。
#include <atomic>
// 提供时间间隔。
#include <chrono>
// 提供文件路径操作。
#include <filesystem>
// 提供标准错误输出。
#include <iostream>
// 提供线程。
#include <thread>
// 提供字符串。
#include <string>
// 提供 vector。
#include <vector>

// 提供网络地址和字节序转换。
#include <arpa/inet.h>
// 提供 socket、bind、connect、getsockname。
#include <sys/socket.h>
// 提供 close()。
#include <unistd.h>

// 将测试辅助函数限制在当前文件内。
namespace {

// 输出失败名称。
bool report_failure(const char* name) {
    // 输出错误信息。
    std::cerr << "FAILED: " << name << '\n';

    // 表示失败。
    return false;
}

// 获取一个由系统分配的本机回环端口。
bool find_free_port(std::uint16_t& port) {
    // 创建临时 TCP socket。
    const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd == -1) {
        return false;
    }

    // 绑定到回环地址和端口 0。
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(0);
    if (::bind(
            socket_fd,
            reinterpret_cast<const sockaddr*>(&address),
            sizeof(address)
        ) == -1) {
        (void)::close(socket_fd);
        return false;
    }

    // 读取内核分配的端口。
    sockaddr_in bound_address{};
    socklen_t address_length = sizeof(bound_address);
    if (::getsockname(
            socket_fd,
            reinterpret_cast<sockaddr*>(&bound_address),
            &address_length
        ) == -1) {
        (void)::close(socket_fd);
        return false;
    }

    // 保存端口号并关闭临时 socket。
    port = ntohs(bound_address.sin_port);
    (void)::close(socket_fd);
    return true;
}

// 重试连接，等待 epoll 服务线程完成 bind 和 listen。
int connect_with_retry(std::uint16_t port) {
    // 最多等待 500 毫秒。
    for (int attempt = 0; attempt < 100; ++attempt) {
        // 创建客户端 socket。
        const int client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (client_fd == -1) {
            return -1;
        }

        // 构造回环服务地址。
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);

        // 尝试连接服务。
        if (::connect(
                client_fd,
                reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)
            ) == 0) {
            return client_fd;
        }

        // 失败后关闭本次 socket，并等待服务启动。
        (void)::close(client_fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // 连接失败。
    return -1;
}

// 完整发送请求帧。
bool send_all(
    int client_fd,
    const std::vector<std::uint8_t>& bytes
) {
    // 保存已发送字节数。
    std::size_t sent_total = 0;

    // 循环处理短写。
    while (sent_total < bytes.size()) {
        // 发送剩余字节。
        const ssize_t sent = ::send(
            client_fd,
            bytes.data() + sent_total,
            bytes.size() - sent_total,
            MSG_NOSIGNAL
        );

        // 正数表示发送了一部分。
        if (sent > 0) {
            sent_total += static_cast<std::size_t>(sent);
            continue;
        }

        // 当前测试没有安装信号处理器，EINTR 仍然可以重试。
        if (sent == -1 && errno == EINTR) {
            continue;
        }

        // 其他情况表示发送失败。
        return false;
    }

    // 发送完成。
    return true;
}

// 接收指定数量的完整响应帧。
bool receive_frames(
    int client_fd,
    std::size_t expected_count,
    std::vector<std::vector<std::uint8_t>>& frames
) {
    // 创建增量帧解析器。
    tsdb::FrameDecoder decoder;

    // 创建网络接收缓冲区。
    std::array<std::uint8_t, 4096> buffer{};

    // 持续读取，直到得到指定数量的完整响应。
    while (frames.size() < expected_count) {
        // 接收服务端响应字节。
        const ssize_t received = ::recv(
            client_fd,
            buffer.data(),
            buffer.size(),
            0
        );

        // 将收到的字节追加到解析器。
        if (received > 0) {
            if (!decoder.feed(
                    buffer.data(),
                    static_cast<std::size_t>(received),
                    frames
                )) {
                return false;
            }

            continue;
        }

        // 对端关闭但没有完整响应。
        if (received == 0) {
            return false;
        }

        // 信号中断时重试。
        if (errno == EINTR) {
            continue;
        }

        // 其他接收错误。
        return false;
    }

    // 所有期望响应都已经解析完成。
    return true;
}

// 结束匿名命名空间。
}  // namespace

// epoll 多连接集成测试入口。
int main() {
    // 创建临时数据目录。
    const std::filesystem::path data_directory =
        std::filesystem::temp_directory_path() /
        "tsdb_epoll_server_test";

    // 清理旧测试目录并创建新目录。
    std::error_code filesystem_error;
    std::filesystem::remove_all(data_directory, filesystem_error);
    std::filesystem::create_directories(
        data_directory,
        filesystem_error
    );
    if (filesystem_error) {
        return report_failure("create epoll test directory") ? 0 : 1;
    }

    // 准备服务端设备数据。
    tsdb::DeviceFile device_file(
        (data_directory / "sensor_01.tsdb").string()
    );
    if (!device_file.is_open() ||
        !device_file.append_records({
            {1000, 1U, 25},
            {2000, 1U, 26},
            {3000, 1U, 27}
        })) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("prepare epoll device data") ? 0 : 1;
    }

    // 获取测试端口。
    std::uint16_t port = 0;
    if (!find_free_port(port)) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("find epoll test port") ? 0 : 1;
    }

    // 创建 epoll 服务，并让它处理 5 个响应后退出。
    // 第一个连接会连续发送 2 个请求，其余 3 个连接各发送 1 个请求。
    tsdb::EpollQueryServer server(data_directory);
    std::atomic<bool> server_success{false};
    std::thread server_thread([&server, port, &server_success]() {
        server_success.store(server.serve(port, 5));
    });

    // 保存客户端线程失败状态。
    std::atomic<bool> client_failed{false};

    // 启动 4 个并发客户端。
    std::vector<std::thread> clients;
    clients.reserve(4);
    for (std::uint64_t client_id = 0;
         client_id < 4;
         ++client_id) {
        // 每个客户端使用不同请求 ID。
        clients.emplace_back([
            port,
            client_id,
            &client_failed
        ]() {
            // 建立 TCP 连接。
            const int client_fd = connect_with_retry(port);
            if (client_fd == -1) {
                client_failed.store(true);
                return;
            }

            // 第一个连接发送两个请求，验证同一连接的请求队列和响应顺序。
            const std::size_t request_count = client_id == 0 ? 2 : 1;
            std::vector<tsdb::QueryRequest> requests;
            std::vector<std::uint8_t> request_bytes;
            requests.reserve(request_count);

            // 将多个完整帧连续拼接后一次发送，模拟 TCP 粘包。
            for (std::size_t request_index = 0;
                 request_index < request_count;
                 ++request_index) {
                const tsdb::QueryRequest request{
                    100 + client_id * 10 + request_index,
                    "sensor_01",
                    1000,
                    3000
                };
                requests.push_back(request);

                std::vector<std::uint8_t> encoded_request;
                if (!tsdb::encode_query_request(
                        request,
                        encoded_request
                    )) {
                    (void)::close(client_fd);
                    client_failed.store(true);
                    return;
                }
                request_bytes.insert(
                    request_bytes.end(),
                    encoded_request.begin(),
                    encoded_request.end()
                );
            }

            if (!send_all(client_fd, request_bytes)) {
                (void)::close(client_fd);
                client_failed.store(true);
                return;
            }

            // 第一个客户端主动关闭写端，模拟常见的 TCP 半关闭场景。
            // 服务端仍然必须读取已经发送的请求并返回完整响应。
            if (client_id == 0 && ::shutdown(client_fd, SHUT_WR) == -1) {
                (void)::close(client_fd);
                client_failed.store(true);
                return;
            }

            // 使用同一个解码器接收响应，正确处理多个响应的 TCP 粘包。
            std::vector<std::vector<std::uint8_t>> response_frames;
            if (!receive_frames(
                    client_fd,
                    request_count,
                    response_frames
                )) {
                client_failed.store(true);
                (void)::close(client_fd);
                return;
            }

            // 按请求顺序校验多个响应。
            for (std::size_t request_index = 0;
                 request_index < requests.size();
                 ++request_index) {
                const tsdb::QueryRequest& request = requests[request_index];
                const std::vector<std::uint8_t>& response_frame =
                    response_frames[request_index];
                // 解码响应。
                tsdb::QueryResponse response{};
                if (!tsdb::decode_query_response(
                        response_frame.data(),
                        response_frame.size(),
                        response
                    )) {
                    client_failed.store(true);
                    continue;
                }

                // 检查请求 ID、状态和半开区间结果。
                if (response.request_id != request.request_id ||
                    response.status != tsdb::ResponseStatus::Ok ||
                    response.records.size() != 2 ||
                    response.records[0].timestamp_ms != 1000 ||
                    response.records[1].timestamp_ms != 2000) {
                    client_failed.store(true);
                }
            }

            // 客户端完成本连接上的所有请求后关闭 socket。
            (void)::close(client_fd);
        });
    }

    // 等待所有客户端完成。
    for (std::thread& client : clients) {
        client.join();
    }

    // 等待服务处理完 5 个响应。
    server_thread.join();

    // 服务端和所有客户端都必须成功。
    if (client_failed.load() || !server_success.load()) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("epoll multi-client flow") ? 0 : 1;
    }

    // 删除测试目录。
    std::filesystem::remove_all(data_directory, filesystem_error);

    // 报告测试成功。
    return 0;
}
