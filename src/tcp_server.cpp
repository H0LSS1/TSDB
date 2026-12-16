// 本文件实现第一版单连接阻塞式 TCP 查询服务。
//
// TCP 服务知识说明：
// 1. socket() 创建内核中的通信端点，bind() 将它绑定到本地地址和端口，
//    listen() 将其变成监听 socket，accept() 返回一个专门服务客户端的 socket。
// 2. 监听 socket 只负责接收新连接；accept() 返回的客户端 socket 才负责收发数据。
// 3. TCP 是字节流，recv() 可能只收到半个帧，也可能一次收到多个帧，
//    所以本服务使用 FrameDecoder 保留接收缓存并提取完整帧。
// 4. send() 也可能只发送部分字节，send_all() 必须循环处理短写和 EINTR。
// 5. 当前版本绑定 127.0.0.1，只允许本机测试访问，避免服务意外暴露到网络。
// 6. 一个连接只处理一个请求，响应发送完成后关闭连接；多连接和 epoll 将在后续阶段实现。

// 引入 TCP 服务公共接口。
#include "tsdb/tcp_server.h"

// 引入线程安全设备文件和协议接口。
#include "tsdb/concurrent_device_file.h"
#include "tsdb/protocol.h"

// 提供 std::array。
#include <array>
// 提供 errno 和 EINTR。
#include <cerrno>
// 提供字符分类函数。
#include <cctype>
// 提供错误输出。
#include <iostream>
// 提供 std::move。
#include <utility>
// 提供 socket 地址结构和网络字节序转换。
#include <arpa/inet.h>
// 提供 socket、bind、listen、accept、recv、send。
#include <sys/socket.h>
// 提供 close()。
#include <unistd.h>

// 将实现放入 tsdb 命名空间。
namespace tsdb {

// 将设备 ID 校验限制在当前源文件内。
namespace {

// 检查设备 ID 是否符合服务端路径白名单。
bool valid_device_id(const std::string& device_id) {
    // 设备 ID 必须非空且长度有限。
    if (device_id.empty() || device_id.size() > 64) {
        return false;
    }

    // 只允许 ASCII 字母、数字、下划线和短横线。
    for (const char character : device_id) {
        // 转换为 unsigned char，避免传给 isalnum() 时产生未定义行为。
        const unsigned char unsigned_character =
            static_cast<unsigned char>(character);

        // 判断字符是否属于允许集合。
        if (std::isalnum(unsigned_character) == 0 &&
            character != '_' &&
            character != '-') {
            return false;
        }
    }

    // 所有字符均通过检查。
    return true;
}

// 向指定 socket 循环发送完整字节缓冲区。
bool send_all(
    int client_fd,
    const std::vector<std::uint8_t>& data
) {
    // 保存已经发送的字节数。
    std::size_t total_sent = 0;

    // 直到所有字节发送完成。
    while (total_sent < data.size()) {
        // 计算当前待发送数据的位置和长度。
        const std::uint8_t* current_data =
            data.data() + total_sent;
        const std::size_t remaining =
            data.size() - total_sent;

        // MSG_NOSIGNAL 避免对端关闭时触发进程级 SIGPIPE。
        const ssize_t sent = ::send(
            client_fd,
            current_data,
            remaining,
            MSG_NOSIGNAL
        );

        // 正数表示发送了部分或全部数据。
        if (sent > 0) {
            total_sent += static_cast<std::size_t>(sent);
            continue;
        }

        // 被信号中断时，继续发送剩余数据。
        if (sent == -1 && errno == EINTR) {
            continue;
        }

        // 返回 0 或其他错误表示发送失败。
        return false;
    }

    // 所有响应字节都已发送。
    return true;
}

// 接收并提取一个完整协议帧。
bool receive_one_frame(
    int client_fd,
    std::vector<std::uint8_t>& frame
) {
    // 创建增量帧解析器。
    FrameDecoder decoder;

    // 保存解析器提取出的完整帧。
    std::vector<std::vector<std::uint8_t>> frames;

    // 每次从 socket 读取一小段字节，模拟真实 TCP 分片。
    std::array<std::uint8_t, 4096> buffer{};

    // 持续接收直到得到一帧完整数据。
    while (true) {
        // 阻塞等待客户端发送数据。
        const ssize_t received = ::recv(
            client_fd,
            buffer.data(),
            buffer.size(),
            0
        );

        // 收到正数表示有新的字节。
        if (received > 0) {
            // 将本次字节交给帧解析器。
            if (!decoder.feed(
                    buffer.data(),
                    static_cast<std::size_t>(received),
                    frames
                )) {
                return false;
            }

            // 第一版每个连接只处理一个请求，得到一帧即可返回。
            if (!frames.empty()) {
                frame = std::move(frames.front());
                return true;
            }

            // 尚未得到完整帧，继续 recv()。
            continue;
        }

        // 对端正常关闭连接，说明没有完整请求。
        if (received == 0) {
            return false;
        }

        // 被信号中断时继续接收。
        if (errno == EINTR) {
            continue;
        }

        // 其他 socket 错误结束本次请求。
        return false;
    }
}

// 发送一个指定状态的错误响应。
bool send_error_response(
    int client_fd,
    std::uint64_t request_id,
    ResponseStatus status
) {
    // 构造不携带记录的错误响应。
    const QueryResponse response{
        request_id,
        status,
        {}
    };

    // 编码错误响应帧。
    std::vector<std::uint8_t> frame;
    if (!encode_query_response(response, frame)) {
        return false;
    }

    // 将错误响应完整发送给客户端。
    return send_all(client_fd, frame);
}

// 处理一个已经建立的客户端连接。
bool handle_client(
    int client_fd,
    const std::filesystem::path& data_directory
) {
    // 接收一个完整请求帧。
    std::vector<std::uint8_t> request_frame;
    if (!receive_one_frame(client_fd, request_frame)) {
        return false;
    }

    // 解码查询请求。
    QueryRequest request{};
    if (!decode_query_request(
            request_frame.data(),
            request_frame.size(),
            request
        )) {
        // 无法读取请求 ID 时使用 0 作为错误响应 ID。
        return send_error_response(
            client_fd,
            0,
            ResponseStatus::InvalidRequest
        );
    }

    // 再次进行设备 ID 校验，防止直接构造恶意协议请求绕过路径保护。
    if (!valid_device_id(request.device_id)) {
        return send_error_response(
            client_fd,
            request.request_id,
            ResponseStatus::InvalidRequest
        );
    }

    // 将设备 ID 安全映射到数据根目录下的单独文件。
    const std::filesystem::path device_path =
        data_directory / (request.device_id + ".tsdb");

    // 不为不存在的设备创建空文件，直接返回设备不存在。
    std::error_code path_error;
    if (!std::filesystem::is_regular_file(device_path, path_error) ||
        path_error) {
        return send_error_response(
            client_fd,
            request.request_id,
            ResponseStatus::DeviceNotFound
        );
    }

    // 打开线程安全设备文件；构造时会重建索引和恢复尾部。
    ConcurrentDeviceFile device_file(device_path.string());
    if (!device_file.is_open()) {
        return send_error_response(
            client_fd,
            request.request_id,
            ResponseStatus::InternalError
        );
    }

    // 执行本地时间范围查询。
    std::vector<Record> records;
    if (!device_file.query(
            request.begin_ms,
            request.end_ms,
            records
        )) {
        return send_error_response(
            client_fd,
            request.request_id,
            ResponseStatus::InternalError
        );
    }

    // 构造成功响应。
    const QueryResponse response{
        request.request_id,
        ResponseStatus::Ok,
        std::move(records)
    };

    // 编码响应帧。
    std::vector<std::uint8_t> response_frame;
    if (!encode_query_response(response, response_frame)) {
        return false;
    }

    // 发送完整响应。
    return send_all(client_fd, response_frame);
}

// 结束当前源文件私有的匿名命名空间。
}  // namespace

// 构造阻塞式查询服务。
BlockingQueryServer::BlockingQueryServer(
    std::filesystem::path data_directory
)
    // 保存数据目录，具体目录检查在启动服务时进行。
    : data_directory_(std::move(data_directory)) {
}

// 监听并处理一个客户端连接。
bool BlockingQueryServer::serve_once(std::uint16_t port) {
    // 确认数据目录存在且确实是目录。
    std::error_code directory_error;
    if (!std::filesystem::is_directory(
            data_directory_,
            directory_error
        ) || directory_error) {
        return false;
    }

    // 创建 IPv4 TCP socket。
    const int listen_fd = ::socket(
        AF_INET, //IPV4
        SOCK_STREAM, //TCP流式socket
        0 //默认TCP
    );
    if (listen_fd == -1) {
        return false;
    }

    // 退出函数时关闭监听 socket。
    const auto close_listen_socket = [&listen_fd]() {
        (void)::close(listen_fd);
    };

    // 允许测试服务快速重启并复用端口。
    const int reuse_address = 1;
    if (::setsockopt(
            listen_fd,
            SOL_SOCKET,
            SO_REUSEADDR,
            &reuse_address,
            sizeof(reuse_address)
        ) == -1) {
        close_listen_socket();
        return false;
    }

    // 构造只监听本机回环地址的 IPv4 地址。
    sockaddr_in server_address{}; //IPv4 地址结构体
    server_address.sin_family = AF_INET;
    server_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    server_address.sin_port = htons(port);

    // 将 socket 绑定到指定端口。
    if (::bind(
            listen_fd,
            reinterpret_cast<const sockaddr*>(&server_address),
            sizeof(server_address)
        ) == -1) {
        close_listen_socket();
        return false;
    }

    // 开始监听，暂时只需要一个连接等待位置。
    if (::listen(listen_fd, 1) == -1) {
        close_listen_socket();
        return false;
    }

    // 接收一个客户端连接；EINTR 时重新调用 accept。
    int client_fd = -1;
    while (true) {
        client_fd = ::accept(
            listen_fd,
            nullptr,
            nullptr
        );

        if (client_fd >= 0) {
            break;
        }

        if (errno != EINTR) {
            close_listen_socket();
            return false;
        }
    }

    // 当前服务只处理一个客户端，因此处理完成后立即关闭连接。
    const bool handled = handle_client(
        client_fd,
        data_directory_
    );

    // 释放客户端 socket。
    (void)::close(client_fd);

    // 释放监听 socket。
    close_listen_socket();

    // 返回本次请求是否完整处理。
    return handled;
}

// 结束 tsdb 命名空间。
}  // namespace tsdb
