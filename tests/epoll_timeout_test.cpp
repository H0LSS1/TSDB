// 本文件验证 epoll 服务能够回收长期不发送请求的空闲连接。
//
// 超时机制知识说明：
// 1. epoll_wait() 设置有限等待时间，服务可以在没有网络事件时执行定期清理。
// 2. 每个连接记录 monotonic clock 的最近活动时间，避免系统时间回拨影响判断。
// 3. 连接超时只关闭 socket；已经提交给线程池的迟到结果会通过连接代数被丢弃。

// 引入设备文件。
#include "tsdb/device_file.h"
// 引入 epoll 服务。
#include "tsdb/epoll_server.h"
// 引入协议接口。
#include "tsdb/protocol.h"

// 提供固定数组。
#include <array>
// 提供原子变量。
#include <atomic>
// 提供时间间隔和 sleep。
#include <chrono>
// 提供 errno 和 EINTR。
#include <cerrno>
// 提供文件路径。
#include <filesystem>
// 提供标准错误输出。
#include <iostream>
// 提供线程。
#include <thread>
// 提供 std::move。
#include <utility>
// 提供 vector。
#include <vector>

// 提供网络地址和字节序转换。
#include <arpa/inet.h>
// 提供 socket、bind、connect 和 getsockname。
#include <sys/socket.h>
// 提供 close()。
#include <unistd.h>

// 将测试辅助函数放入匿名命名空间。
namespace {

// 输出测试失败名称。
bool report_failure(const char* name) {
    // 输出错误信息。
    std::cerr << "FAILED: " << name << '\n';
    return false;
}

// 获取本机回环临时端口。
bool find_free_port(std::uint16_t& port) {
    // 创建临时 socket。
    const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd == -1) {
        return false;
    }

    // 绑定端口 0，让内核自动分配端口。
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

    // 读取分配的端口。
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
    port = ntohs(bound_address.sin_port);
    (void)::close(socket_fd);
    return true;
}

// 重试连接服务端。
int connect_with_retry(std::uint16_t port) {
    // 等待服务端启动，最多重试约 500 毫秒。
    for (int attempt = 0; attempt < 100; ++attempt) {
        const int client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (client_fd == -1) {
            return -1;
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        if (::connect(
                client_fd,
                reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)
            ) == 0) {
            return client_fd;
        }

        (void)::close(client_fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return -1;
}

// 循环发送完整协议帧。
bool send_all(
    int client_fd,
    const std::vector<std::uint8_t>& bytes
) {
    std::size_t sent_total = 0;
    while (sent_total < bytes.size()) {
        const ssize_t sent = ::send(
            client_fd,
            bytes.data() + sent_total,
            bytes.size() - sent_total,
            MSG_NOSIGNAL
        );
        if (sent > 0) {
            sent_total += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent == -1 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

// 接收一个完整响应帧。
bool receive_frame(
    int client_fd,
    std::vector<std::uint8_t>& frame
) {
    tsdb::FrameDecoder decoder;
    std::vector<std::vector<std::uint8_t>> frames;
    std::array<std::uint8_t, 4096> buffer{};

    while (frames.empty()) {
        const ssize_t received = ::recv(
            client_fd,
            buffer.data(),
            buffer.size(),
            0
        );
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
        if (received == 0) {
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        return false;
    }

    frame = std::move(frames.front());
    return true;
}

// 结束匿名命名空间。
}  // namespace

// 超时测试入口。
int main() {
    // 创建测试数据目录。
    const std::filesystem::path data_directory =
        std::filesystem::temp_directory_path() /
        "tsdb_epoll_timeout_test";
    std::error_code filesystem_error;
    std::filesystem::remove_all(data_directory, filesystem_error);
    std::filesystem::create_directories(
        data_directory,
        filesystem_error
    );
    if (filesystem_error) {
        return report_failure("create timeout data directory") ? 0 : 1;
    }

    // 准备一个可查询的设备文件。
    tsdb::DeviceFile device_file(
        (data_directory / "sensor_01.tsdb").string()
    );
    if (!device_file.is_open() ||
        !device_file.append_records({{1000, 1U, 25}})) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("prepare timeout data") ? 0 : 1;
    }

    // 查找服务端口。
    std::uint16_t port = 0;
    if (!find_free_port(port)) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("find timeout port") ? 0 : 1;
    }

    // 将超时时间设置为 100ms，便于测试快速完成。
    tsdb::EpollQueryServer server(
        data_directory,
        1,
        8,
        std::chrono::milliseconds(100)
    );
    std::atomic<bool> server_success{false};
    std::thread server_thread([&server, port, &server_success]() {
        server_success.store(server.serve(port, 1));
    });

    // 建立连接但不发送任何请求，模拟异常或失联客户端。
    const int idle_fd = connect_with_retry(port);
    if (idle_fd == -1) {
        server_thread.join();
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("connect idle client") ? 0 : 1;
    }

    // 等待超过服务端配置的空闲超时时间。
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // 超时关闭后，读取应当得到 EOF。
    std::array<std::uint8_t, 1> byte{};
    const ssize_t idle_result = ::recv(idle_fd, byte.data(), byte.size(), 0);
    (void)::close(idle_fd);
    if (idle_result != 0) {
        server_thread.join();
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("close idle connection") ? 0 : 1;
    }

    // 再建立一个正常客户端，确认清理空闲连接没有停止服务。
    const int active_fd = connect_with_retry(port);
    if (active_fd == -1) {
        server_thread.join();
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("connect active client") ? 0 : 1;
    }

    const tsdb::QueryRequest request{
        1,
        "sensor_01",
        1000,
        2000
    };
    std::vector<std::uint8_t> request_frame;
    if (!tsdb::encode_query_request(request, request_frame) ||
        !send_all(active_fd, request_frame)) {
        (void)::close(active_fd);
        server_thread.join();
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("send active request") ? 0 : 1;
    }

    // 解码正常客户端响应。
    std::vector<std::uint8_t> response_frame;
    tsdb::QueryResponse response{};
    const bool response_ok =
        receive_frame(active_fd, response_frame) &&
        tsdb::decode_query_response(
            response_frame.data(),
            response_frame.size(),
            response
        ) &&
        response.request_id == request.request_id &&
        response.status == tsdb::ResponseStatus::Ok &&
        response.records.size() == 1;
    (void)::close(active_fd);

    // 等待服务处理完正常请求并退出。
    server_thread.join();
    std::filesystem::remove_all(data_directory, filesystem_error);

    if (!response_ok || !server_success.load()) {
        return report_failure("timeout cleanup and active request") ? 0 : 1;
    }

    return 0;
}
