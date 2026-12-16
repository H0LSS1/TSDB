// 本文件验证 epoll 服务在多个连接和连续请求下的基本吞吐能力。
//
// 压力测试知识说明：
// 1. 一个 TCP 连接可以连续发送多个协议帧，服务端必须保持帧边界和请求顺序。
// 2. 多个客户端线程同时发送请求，可以验证 epoll 线程、线程池和完成队列的协作。
// 3. 测试记录请求总数和耗时，给出一个可重复的粗粒度吞吐指标。
// 4. 该指标用于发现明显回归，不等同于生产环境的专业性能基准。

// 引入设备文件，用于准备查询数据。
#include "tsdb/device_file.h"
// 引入 epoll 服务接口。
#include "tsdb/epoll_server.h"
// 引入协议编解码接口。
#include "tsdb/protocol.h"

// 提供原子变量。
#include <atomic>
// 提供固定数组。
#include <array>
// 提供排序和百分位计算。
#include <algorithm>
// 提供时间测量。
#include <chrono>
// 提供 errno 和 EINTR。
#include <cerrno>
// 提供文件路径。
#include <filesystem>
// 提供标准输出和错误输出。
#include <iostream>
// 提供互斥量。
#include <mutex>
// 提供线程。
#include <thread>
// 提供 vector。
#include <vector>

// 提供网络地址和字节序转换。
#include <arpa/inet.h>
// 提供 socket、bind、connect 和 getsockname。
#include <sys/socket.h>
// 提供 close()。
#include <unistd.h>

// 将测试辅助函数限制在当前文件内。
namespace {

// 输出失败测试名称。
bool report_failure(const char* name) {
    // 输出具体失败原因。
    std::cerr << "FAILED: " << name << '\n';

    // 返回失败状态。
    return false;
}

// 获取一个由系统分配的本机回环端口。
bool find_free_port(std::uint16_t& port) {
    // 创建临时 socket。
    const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd == -1) {
        return false;
    }

    // 请求内核分配临时端口。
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

    // 读取内核分配的端口号。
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

    // 保存端口并关闭临时 socket。
    port = ntohs(bound_address.sin_port);
    (void)::close(socket_fd);
    return true;
}

// 重试连接，等待服务端完成监听。
int connect_with_retry(std::uint16_t port) {
    // 最多等待约 500 毫秒。
    for (int attempt = 0; attempt < 100; ++attempt) {
        // 创建客户端 socket。
        const int client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (client_fd == -1) {
            return -1;
        }

        // 构造回环地址。
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);

        // 连接服务端。
        if (::connect(
                client_fd,
                reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)
            ) == 0) {
            return client_fd;
        }

        // 连接失败时释放 socket 并短暂重试。
        (void)::close(client_fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // 达到重试上限仍未连接成功。
    return -1;
}

// 循环处理短写，直到完整发送一个或多个协议帧。
bool send_all(
    int client_fd,
    const std::vector<std::uint8_t>& bytes
) {
    // 保存已经发送的字节数。
    std::size_t sent_total = 0;
    while (sent_total < bytes.size()) {
        // 发送剩余字节。
        const ssize_t sent = ::send(
            client_fd,
            bytes.data() + sent_total,
            bytes.size() - sent_total,
            MSG_NOSIGNAL
        );

        // 正数表示发送成功一部分。
        if (sent > 0) {
            sent_total += static_cast<std::size_t>(sent);
            continue;
        }

        // 被信号中断时重试。
        if (sent == -1 && errno == EINTR) {
            continue;
        }

        // 其他情况表示发送失败。
        return false;
    }

    // 所有字节发送完成。
    return true;
}

// 使用一个持续存在的 FrameDecoder 接收指定数量的响应。
bool receive_frames(
    int client_fd,
    std::size_t expected_count,
    std::vector<std::vector<std::uint8_t>>& frames,
    std::vector<double>& latency_samples,
    std::chrono::steady_clock::time_point send_begin
) {
    // 一个连接必须复用同一个解码器，避免丢失一次 recv() 中的第二帧。
    tsdb::FrameDecoder decoder;
    std::array<std::uint8_t, 4096> buffer{};

    // 持续读取直到所有响应帧都被解析。
    while (frames.size() < expected_count) {
        const ssize_t received = ::recv(
            client_fd,
            buffer.data(),
            buffer.size(),
            0
        );

        // 将本次字节追加到增量解码器。
        if (received > 0) {
            // 记录本次 recv() 之前已经解析出的帧数量。
            const std::size_t previous_frame_count = frames.size();
            if (!decoder.feed(
                    buffer.data(),
                    static_cast<std::size_t>(received),
                    frames
                )) {
                return false;
            }

            // 一次 recv() 可能解析出多帧；它们都在当前时刻完成接收。
            const double elapsed_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - send_begin
            ).count();
            for (std::size_t index = previous_frame_count;
                 index < frames.size();
                 ++index) {
                latency_samples.push_back(elapsed_ms);
            }
            continue;
        }

        // 对端提前关闭且响应数量不足。
        if (received == 0) {
            return false;
        }

        // 被信号中断时重试。
        if (errno == EINTR) {
            continue;
        }

        // 其他接收错误。
        return false;
    }

    // 得到全部期望响应。
    return true;
}

// 计算延迟样本的百分位数。
double percentile(
    std::vector<double> samples,
    double percentile_value
) {
    // 没有样本时返回 0，调用方会同时看到测试失败。
    if (samples.empty()) {
        return 0.0;
    }
    std::sort(samples.begin(), samples.end());
    const std::size_t index = std::min(
        samples.size() - 1,
        static_cast<std::size_t>(
            percentile_value * samples.size()
        )
    );
    return samples[index];
}

// 结束匿名命名空间。
}  // namespace

// epoll 压力测试入口。
int main() {
    // 固定客户端和每连接请求数量，保证测试可重复。
    constexpr std::size_t kClientCount = 10;
    constexpr std::size_t kRequestsPerClient = 10;
    constexpr std::size_t kTotalRequests =
        kClientCount * kRequestsPerClient;

    // 创建独立的临时数据目录。
    const std::filesystem::path data_directory =
        std::filesystem::temp_directory_path() /
        "tsdb_epoll_stress_test";
    std::error_code filesystem_error;
    std::filesystem::remove_all(data_directory, filesystem_error);
    std::filesystem::create_directories(
        data_directory,
        filesystem_error
    );
    if (filesystem_error) {
        return report_failure("create stress data directory") ? 0 : 1;
    }

    // 准备 100 条连续时间戳记录。
    tsdb::DeviceFile device_file(
        (data_directory / "sensor_01.tsdb").string()
    );
    std::vector<tsdb::Record> records;
    records.reserve(100);
    for (std::int64_t timestamp = 0; timestamp < 100; ++timestamp) {
        records.push_back(tsdb::Record{
            timestamp,
            1U,
            static_cast<std::int32_t>(timestamp)
        });
    }
    if (!device_file.is_open() ||
        !device_file.append_records(records)) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("prepare stress records") ? 0 : 1;
    }

    // 获取测试端口。
    std::uint16_t port = 0;
    if (!find_free_port(port)) {
        std::filesystem::remove_all(data_directory, filesystem_error);
        return report_failure("find stress port") ? 0 : 1;
    }

    // 使用足够大的任务队列，避免本测试把重点变成 Busy 策略测试。
    tsdb::EpollQueryServer server(
        data_directory,
        4,
        256,
        std::chrono::seconds(10)
    );
    std::atomic<bool> server_success{false};
    std::thread server_thread([
        &server,
        port,
        kTotalRequests,
        &server_success
    ]() {
        server_success.store(server.serve(port, kTotalRequests));
    });

    // 保存任意客户端失败状态。
    std::atomic<bool> client_failed{false};
    // 汇总每个响应从批量发送开始到接收完成的端到端延迟。
    std::mutex latency_mutex;
    std::vector<double> latency_samples;
    latency_samples.reserve(kTotalRequests);
    std::vector<std::thread> clients;
    clients.reserve(kClientCount);

    // 启动多个并发客户端。
    const auto start_time = std::chrono::steady_clock::now();
    for (std::size_t client_index = 0;
         client_index < kClientCount;
         ++client_index) {
        clients.emplace_back([
            port,
            client_index,
            kRequestsPerClient,
            &latency_mutex,
            &latency_samples,
            &client_failed
        ]() {
            // 建立连接。
            const int client_fd = connect_with_retry(port);
            if (client_fd == -1) {
                client_failed.store(true);
                return;
            }

            // 连续编码多个请求并一次发送，模拟粘包。
            std::vector<tsdb::QueryRequest> requests;
            std::vector<std::uint8_t> request_bytes;
            requests.reserve(kRequestsPerClient);
            for (std::size_t request_index = 0;
                 request_index < kRequestsPerClient;
                 ++request_index) {
                const tsdb::QueryRequest request{
                    client_index * 1000 + request_index,
                    "sensor_01",
                    10,
                    90
                };
                requests.push_back(request);

                std::vector<std::uint8_t> encoded_request;
                if (!tsdb::encode_query_request(
                        request,
                        encoded_request
                    )) {
                    client_failed.store(true);
                    (void)::close(client_fd);
                    return;
                }
                request_bytes.insert(
                    request_bytes.end(),
                    encoded_request.begin(),
                    encoded_request.end()
                );
            }

            const auto send_begin = std::chrono::steady_clock::now();
            if (!send_all(client_fd, request_bytes)) {
                client_failed.store(true);
                (void)::close(client_fd);
                return;
            }

            // 接收同一连接上的全部响应。
            std::vector<std::vector<std::uint8_t>> response_frames;
            std::vector<double> client_latencies;
            if (!receive_frames(
                    client_fd,
                    kRequestsPerClient,
                    response_frames,
                    client_latencies,
                    send_begin
                )) {
                client_failed.store(true);
                (void)::close(client_fd);
                return;
            }

            // 验证响应数量、顺序、状态和记录数量。
            for (std::size_t request_index = 0;
                 request_index < requests.size();
                 ++request_index) {
                tsdb::QueryResponse response{};
                const std::vector<std::uint8_t>& response_frame =
                    response_frames[request_index];
                if (!tsdb::decode_query_response(
                        response_frame.data(),
                        response_frame.size(),
                        response
                    ) ||
                    response.request_id !=
                        requests[request_index].request_id ||
                    response.status != tsdb::ResponseStatus::Ok ||
                    response.records.size() != 80) {
                    client_failed.store(true);
                }
            }

            // 将当前客户端的延迟样本合并到统计容器。
            {
                const std::lock_guard<std::mutex> lock(latency_mutex);
                latency_samples.insert(
                    latency_samples.end(),
                    client_latencies.begin(),
                    client_latencies.end()
                );
            }

            // 测试客户端释放连接。
            (void)::close(client_fd);
        });
    }

    // 等待所有客户端结束。
    for (std::thread& client : clients) {
        client.join();
    }
    server_thread.join();

    // 计算并输出粗粒度吞吐指标。
    const auto elapsed = std::chrono::steady_clock::now() - start_time;
    const double elapsed_seconds =
        std::chrono::duration<double>(elapsed).count();
    const double requests_per_second =
        elapsed_seconds > 0.0
            ? static_cast<double>(kTotalRequests) / elapsed_seconds
            : 0.0;
    std::cout << "epoll stress: requests=" << kTotalRequests
              << " elapsed_seconds=" << elapsed_seconds
              << " requests_per_second=" << requests_per_second
              << " latency_p50_ms=" << percentile(latency_samples, 0.50)
              << " latency_p95_ms=" << percentile(latency_samples, 0.95)
              << '\n';

    // 服务端和客户端都必须成功。
    const bool success = !client_failed.load() &&
                         server_success.load() &&
                         latency_samples.size() == kTotalRequests;
    std::filesystem::remove_all(data_directory, filesystem_error);
    return success ? 0 : (report_failure("epoll stress flow") ? 0 : 1);
}
