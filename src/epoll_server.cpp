// 本文件实现基于水平触发 epoll 的多连接 TCP 查询服务。
//
// epoll 知识说明：
// 1. 监听 socket 和客户端 socket 都设置为非阻塞模式，I/O 线程不会因为单个连接停顿。
// 2. epoll_wait() 返回“当前哪些文件描述符有事件”，程序再针对事件执行 accept、recv 或 send。
// 3. 水平触发模式只要缓冲区仍有数据，就会持续报告事件，逻辑比边沿触发更容易验证。
// 4. 每个连接必须保存自己的 FrameDecoder 和发送缓冲区，不能把所有客户端数据混在一起。
// 5. epoll 线程只负责 socket 状态，查询任务交给有界线程池。
// 6. 工作线程不能直接操作 socket，而是通过 eventfd 通知 epoll 线程发送结果。
// 7. 一个连接当前只处理一个请求，响应发送完成后关闭连接，暂不实现长连接请求队列。

// 引入 epoll 服务公共接口。
#include "tsdb/epoll_server.h"

// 引入线程安全设备文件和协议接口。
#include "tsdb/concurrent_device_file.h"
#include "tsdb/protocol.h"

// 提供 std::array。
#include <array>
// 提供 steady_clock 和时间间隔。
#include <chrono>
// 提供 errno 和 EINTR。
#include <cerrno>
// 提供字符分类函数。
#include <cctype>
// 提供 fcntl()、F_GETFL、F_SETFL 和 O_NONBLOCK。
#include <fcntl.h>
// 提供 std::move。
#include <utility>
// 提供 std::unordered_map。
#include <unordered_map>
// 提供 std::deque。
#include <deque>
// 提供 std::mutex。
#include <mutex>
// 提供 std::invalid_argument。
#include <stdexcept>

// 提供网络字节序转换。
#include <arpa/inet.h>
// 提供 epoll 接口。
#include <sys/epoll.h>
// 提供 eventfd，用于唤醒 epoll 线程处理异步查询结果。
#include <sys/eventfd.h>
// 提供 socket、bind、listen、accept、recv、send。
#include <sys/socket.h>
// 提供 close()。
#include <unistd.h>

// 将实现放入 tsdb 命名空间。
namespace tsdb {

// 当前服务允许同时保存的最大连接数。
constexpr std::size_t kMaxEpollConnections = 128;

// 单个连接最多缓存的完整请求帧数量，防止客户端无限制占用内存。
constexpr std::size_t kMaxPendingRequestsPerConnection = 64;

// 定期唤醒 epoll_wait() 检查空闲连接的时间间隔。
constexpr int kIdleSweepIntervalMs = 100;

// 保存一个客户端连接的全部 I/O 状态。
struct ConnectionState {
    // 客户端 socket 文件描述符。
    int fd;

    // 连接代数，防止旧任务完成后误投递到复用同一 fd 的新连接。
    std::uint64_t generation;

    // 保存尚未组成完整帧的接收字节。
    FrameDecoder decoder;

    // 保存待发送的完整响应帧。
    std::vector<std::uint8_t> output;

    // 已经发送的响应字节数。
    std::size_t output_offset{0};

    // 尚未提交给线程池的完整请求帧。
    std::deque<std::vector<std::uint8_t>> pending_requests;

    // true 表示查询已经提交给线程池，当前连接正在等待结果。
    bool request_in_flight{false};

    // true 表示客户端已经关闭写端，不会再发送新的请求。
    bool peer_write_closed{false};

    // 最近一次网络或查询完成活动的时间，用于空闲超时清理。
    std::chrono::steady_clock::time_point last_activity{
        std::chrono::steady_clock::now()
    };
};

// 工作线程完成一次查询后交给 epoll 线程的结果。
struct QueryCompletion {
    // 产生该结果的客户端 fd。
    int fd;

    // 提交任务时记录的连接代数。
    std::uint64_t generation;

    // 已经编码好的完整响应帧。
    std::vector<std::uint8_t> response;
};

// 只在当前源文件内使用的辅助函数。
namespace {

// 检查设备 ID 是否可以安全映射到文件名。
bool valid_device_id(const std::string& device_id) {
    // 设备 ID 必须非空且长度有限。
    if (device_id.empty() || device_id.size() > 64) {
        return false;
    }

    // 只允许 ASCII 字母、数字、下划线和短横线。
    for (const char character : device_id) {
        // 转换为 unsigned char，满足 isalnum() 的参数要求。
        const unsigned char unsigned_character =
            static_cast<unsigned char>(character);

        // 拒绝白名单之外的字符。
        if (std::isalnum(unsigned_character) == 0 &&
            character != '_' &&
            character != '-') {
            return false;
        }
    }

    // 设备 ID 合法。
    return true;
}

// 将错误状态编码为不携带记录的响应帧。
bool make_error_frame(
    std::uint64_t request_id,
    ResponseStatus status,
    std::vector<std::uint8_t>& frame
) {
    // 构造错误响应对象。
    const QueryResponse response{
        request_id,
        status,
        {}
    };

    // 复用协议层编码函数。
    return encode_query_response(response, frame);
}

// 根据请求帧执行查询并生成响应帧。
bool make_response_frame(
    const std::filesystem::path& data_directory,
    const std::vector<std::uint8_t>& request_frame,
    std::vector<std::uint8_t>& response_frame
) {
    // 解码请求结构。
    QueryRequest request{};
    if (!decode_query_request(
            request_frame.data(),
            request_frame.size(),
            request
        )) {
        // 无法解码时没有可靠的请求 ID，使用 0 返回错误。
        return make_error_frame(
            0,
            ResponseStatus::InvalidRequest,
            response_frame
        );
    }

    // 再次检查设备 ID，防止协议层调用者绕过路径安全规则。
    if (!valid_device_id(request.device_id)) {
        return make_error_frame(
            request.request_id,
            ResponseStatus::InvalidRequest,
            response_frame
        );
    }

    // 将设备 ID 映射到数据目录下的单独文件。
    const std::filesystem::path device_path =
        data_directory / (request.device_id + ".tsdb");

    // 不为不存在的设备创建文件。
    std::error_code path_error;
    if (!std::filesystem::is_regular_file(device_path, path_error) ||
        path_error) {
        return make_error_frame(
            request.request_id,
            ResponseStatus::DeviceNotFound,
            response_frame
        );
    }

    // 打开设备文件，构造过程会完成恢复和索引重建。
    ConcurrentDeviceFile device_file(device_path.string());
    if (!device_file.is_open()) {
        return make_error_frame(
            request.request_id,
            ResponseStatus::InternalError,
            response_frame
        );
    }

    // 执行时间范围查询。
    std::vector<Record> records;
    if (!device_file.query(
            request.begin_ms,
            request.end_ms,
            records
        )) {
        return make_error_frame(
            request.request_id,
            ResponseStatus::InternalError,
            response_frame
        );
    }

    // 构造成功响应。
    const QueryResponse response{
        request.request_id,
        ResponseStatus::Ok,
        std::move(records)
    };

    // 编码完整响应帧。
    return encode_query_response(response, response_frame);
}

// 修改客户端 socket 关注的 epoll 事件。
bool modify_client_events(
    int epoll_fd,
    int client_fd,
    std::uint32_t events
) {
    // 构造修改事件。
    epoll_event event{};
    event.events = events;
    event.data.fd = client_fd;

    // 更新 epoll 中的客户端事件。
    return ::epoll_ctl(
        epoll_fd,
        EPOLL_CTL_MOD,
        client_fd,
        &event
    ) == 0;
}

// 根据连接当前状态重新设置 epoll 关注的事件。
bool refresh_client_events(
    int epoll_fd,
    const ConnectionState& connection
) {
    // 错误和完整挂断始终需要被观察。
    std::uint32_t events = EPOLLERR | EPOLLHUP;

    // 写端尚未关闭时继续接收后续请求。
    if (!connection.peer_write_closed) {
        events |= EPOLLIN | EPOLLRDHUP;
    }

    // 发送缓冲区有数据时监听可写事件。
    if (connection.output_offset < connection.output.size()) {
        events |= EPOLLOUT;
    }

    // 将新的状态一次性提交给 epoll。
    return modify_client_events(
        epoll_fd,
        connection.fd,
        events
    );
}

// 从 epoll 和连接表中删除客户端。
void close_client(
    int epoll_fd,
    std::unordered_map<int, ConnectionState>& connections,
    int client_fd
) {
    // 从 epoll 监视集合中删除 socket。
    (void)::epoll_ctl(
        epoll_fd,
        EPOLL_CTL_DEL,
        client_fd,
        nullptr
    );

    // 关闭文件描述符。
    (void)::close(client_fd);

    // 删除连接状态和接收发送缓存。
    connections.erase(client_fd);
}

// 从连接队列中提交下一个请求。
bool submit_next_request(
    int epoll_fd,
    ConnectionState& connection,
    const std::filesystem::path& data_directory,
    ThreadPool& thread_pool,
    std::mutex& completion_mutex,
    std::deque<QueryCompletion>& completions,
    int completion_fd
) {
    // 没有请求或已有任务/响应时，不应重复提交。
    if (connection.pending_requests.empty() ||
        connection.request_in_flight ||
        !connection.output.empty()) {
        return refresh_client_events(epoll_fd, connection);
    }

    // 取出队首请求，保持同一连接内的请求顺序。
    std::vector<std::uint8_t> request_frame =
        std::move(connection.pending_requests.front());
    connection.pending_requests.pop_front();

    // 保存任务所需的值，工作线程不直接访问连接表。
    const int task_fd = connection.fd;
    const std::uint64_t task_generation = connection.generation;
    const std::filesystem::path task_directory = data_directory;

    // 把磁盘查询提交到有界线程池。
    const bool submitted = thread_pool.submit(
        [
            task_fd,
            task_generation,
            task_directory,
            request_frame = std::move(request_frame),
            &completion_mutex,
            &completions,
            completion_fd
        ]() mutable {
            // 保存查询结果响应帧。
            std::vector<std::uint8_t> response_frame;

            // 查询失败时仍然生成一个内部错误响应，避免客户端永久等待。
            if (!make_response_frame(
                    task_directory,
                    request_frame,
                    response_frame
                )) {
                (void)make_error_frame(
                    0,
                    ResponseStatus::InternalError,
                    response_frame
                );
            }

            // 结果队列由互斥量保护，防止多个工作线程同时修改。
            {
                const std::lock_guard<std::mutex> lock(completion_mutex);
                completions.push_back(QueryCompletion{
                    task_fd,
                    task_generation,
                    std::move(response_frame)
                });
            }

            // eventfd 只负责唤醒 epoll 线程，具体响应保存在结果队列中。
            const std::uint64_t notification = 1;
            while (true) {
                const ssize_t written = ::write(
                    completion_fd,
                    &notification,
                    sizeof(notification)
                );
                if (written ==
                    static_cast<ssize_t>(sizeof(notification))) {
                    break;
                }
                if (written == -1 && errno == EINTR) {
                    continue;
                }
                // eventfd 已经有通知或出现错误时，epoll 仍会读取队列。
                break;
            }
        }
    );

    // 任务队列满时返回明确的 Busy 响应。
    if (!submitted) {
        QueryRequest request{};
        const std::uint64_t request_id = decode_query_request(
            request_frame.data(),
            request_frame.size(),
            request
        ) ? request.request_id : 0;

        if (!make_error_frame(
                request_id,
                ResponseStatus::Busy,
                connection.output
            )) {
            return false;
        }

        // Busy 响应已经在 epoll 线程中生成，不需要等待工作线程。
        connection.output_offset = 0;
        connection.request_in_flight = false;
        connection.last_activity = std::chrono::steady_clock::now();
        return refresh_client_events(epoll_fd, connection);
    }

    // 标记为进行中；后续完成结果必须匹配这个状态。
    connection.request_in_flight = true;
    connection.last_activity = std::chrono::steady_clock::now();
    return refresh_client_events(epoll_fd, connection);
}

// 读取一个客户端的非阻塞输入，并在得到完整帧后生成响应。
bool handle_client_read(
    int epoll_fd,
    std::unordered_map<int, ConnectionState>& connections,
    int client_fd,
    const std::filesystem::path& data_directory,
    ThreadPool& thread_pool,
    std::mutex& completion_mutex,
    std::deque<QueryCompletion>& completions,
    int completion_fd,
    bool peer_half_closed
) {
    // 找到对应的连接状态。
    auto connection_iterator = connections.find(client_fd);
    if (connection_iterator == connections.end()) {
        return false;
    }

    // 保存连接状态引用；当前函数不会删除它。
    ConnectionState& connection = connection_iterator->second;

    // 事件中带有 RDHUP 时，客户端不会再发送新字节。
    if (peer_half_closed) {
        connection.peer_write_closed = true;
    }

    // 一次读取多个字节片段，直到暂时没有更多数据。
    std::array<std::uint8_t, 4096> buffer{};
    while (true) {
        // 非阻塞接收客户端数据。
        const ssize_t received = ::recv(
            client_fd,
            buffer.data(),
            buffer.size(),
            0
        );

        // 收到数据后交给增量帧解析器。
        if (received > 0) {
            // 记录网络活动，避免正常持续传输被误判为空闲。
            connection.last_activity = std::chrono::steady_clock::now();

            std::vector<std::vector<std::uint8_t>> frames;
            if (!connection.decoder.feed(
                    buffer.data(),
                    static_cast<std::size_t>(received),
                    frames
                )) {
                return false;
            }

            // 一次 recv 可能包含多个完整帧，需要全部加入连接自己的队列。
            if (connection.pending_requests.size() + frames.size() >
                kMaxPendingRequestsPerConnection) {
                // 超过上限时关闭连接，防止恶意客户端无限占用内存。
                return false;
            }

            for (std::vector<std::uint8_t>& frame : frames) {
                connection.pending_requests.push_back(std::move(frame));
            }

            // 继续读取，尽可能一次性排空当前内核接收缓冲区。
            continue;
        }

        // 对端关闭连接；如果此前已有完整请求，仍允许它们完成。
        if (received == 0) {
            connection.peer_write_closed = true;
            break;
        }

        // 非阻塞 socket 暂时没有更多数据，等待下一次 EPOLLIN。
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            // 已经读完本轮可用字节，跳出接收循环，统一提交队首请求。
            break;
        }

        // 被信号中断时继续读取。
        if (errno == EINTR) {
            continue;
        }

        // 其他接收错误关闭连接。
        return false;
    }

    // 当前没有输出响应时，提交该连接队首的一个请求。
    if (!connection.request_in_flight &&
        connection.output.empty() &&
        !connection.pending_requests.empty()) {
        if (!submit_next_request(
                epoll_fd,
                connection,
                data_directory,
                thread_pool,
                completion_mutex,
                completions,
                completion_fd
            )) {
            return false;
        }
    }

    // 半关闭且没有任何待处理工作时，可以安全关闭连接。
    if (connection.peer_write_closed &&
        !connection.request_in_flight &&
        connection.pending_requests.empty() &&
        connection.output.empty()) {
        return false;
    }

    // 保持长连接所需的读写事件关注状态。
    return refresh_client_events(epoll_fd, connection);
}

// 把工作线程完成的查询结果交回 epoll 线程。
bool handle_query_completions(
    int epoll_fd,
    std::unordered_map<int, ConnectionState>& connections,
    std::mutex& completion_mutex,
    std::deque<QueryCompletion>& completions,
    int completion_fd
) {
    // 先清空 eventfd 计数器；一次唤醒可能对应多个完成结果。
    while (true) {
        std::uint64_t notification = 0;
        const ssize_t read_size = ::read(
            completion_fd,
            &notification,
            sizeof(notification)
        );

        // 成功读取一个计数值后继续尝试排空 eventfd。
        if (read_size == static_cast<ssize_t>(sizeof(notification))) {
            continue;
        }

        // 非阻塞 eventfd 暂时没有更多通知，开始处理结果队列。
        if (read_size == -1 &&
            (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }

        // 被信号中断时重试读取。
        if (read_size == -1 && errno == EINTR) {
            continue;
        }

        // 其他读取错误表示通知通道不可用。
        return false;
    }

    // 把结果批量移动到 epoll 线程的局部队列，缩短互斥量持有时间。
    std::deque<QueryCompletion> ready_completions;
    {
        const std::lock_guard<std::mutex> lock(completion_mutex);
        ready_completions.swap(completions);
    }

    // 逐个把响应放入仍然有效的连接发送缓冲区。
    while (!ready_completions.empty()) {
        QueryCompletion completion = std::move(ready_completions.front());
        ready_completions.pop_front();

        // 连接可能已经断开；此时丢弃迟到结果即可。
        const auto connection_iterator = connections.find(completion.fd);
        if (connection_iterator == connections.end()) {
            continue;
        }

        // fd 可能已被系统复用，必须同时校验连接代数。
        ConnectionState& connection = connection_iterator->second;
        if (connection.generation != completion.generation ||
            !connection.request_in_flight) {
            continue;
        }

        // 只有 epoll 线程可以修改连接发送状态。
        connection.output = std::move(completion.response);
        connection.output_offset = 0;
        connection.request_in_flight = false;
        connection.last_activity = std::chrono::steady_clock::now();

        // 结果就绪后重新计算读写事件，允许客户端继续发送后续请求。
        if (!refresh_client_events(epoll_fd, connection)) {
            return false;
        }
    }

    // 本轮完成结果处理成功。
    return true;
}

// 发送客户端连接中尚未发送完的响应。
bool handle_client_write(
    int epoll_fd,
    std::unordered_map<int, ConnectionState>& connections,
    int client_fd,
    std::size_t& completed_requests,
    const std::filesystem::path& data_directory,
    ThreadPool& thread_pool,
    std::mutex& completion_mutex,
    std::deque<QueryCompletion>& completions,
    int completion_fd
) {
    // 找到连接状态。
    auto connection_iterator = connections.find(client_fd);
    if (connection_iterator == connections.end()) {
        return false;
    }

    // 保存连接状态引用。
    ConnectionState& connection = connection_iterator->second;

    // 循环发送直到完成或 socket 暂时不可写。
    while (connection.output_offset < connection.output.size()) {
        // 计算待发送数据。
        const std::uint8_t* current_data =
            connection.output.data() + connection.output_offset;
        const std::size_t remaining =
            connection.output.size() - connection.output_offset;

        // 尝试发送一部分响应。
        const ssize_t sent = ::send(
            client_fd,
            current_data,
            remaining,
            MSG_NOSIGNAL
        );

        // 正数表示发送成功一部分。
        if (sent > 0) {
            connection.output_offset +=
                static_cast<std::size_t>(sent);
            connection.last_activity = std::chrono::steady_clock::now();
            continue;
        }

        // 非阻塞 socket 暂时不可写，等待 EPOLLOUT。
        if (sent == -1 &&
            (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return true;
        }

        // 被信号中断时继续发送。
        if (sent == -1 && errno == EINTR) {
            continue;
        }

        // 其他发送错误关闭连接。
        return false;
    }

    // 一个请求的响应已经完整发送。
    ++completed_requests;

    // 清空当前响应，准备发送同一连接上的下一个响应。
    connection.output.clear();
    connection.output_offset = 0;

    // 如果队列中还有请求，继续按顺序提交下一个查询。
    if (!connection.pending_requests.empty()) {
        if (!submit_next_request(
                epoll_fd,
                connection,
                data_directory,
                thread_pool,
                completion_mutex,
                completions,
                completion_fd
            )) {
            return false;
        }
        return true;
    }

    // 写端已经关闭且没有后续任务时，连接生命周期正式结束。
    if (connection.peer_write_closed) {
        close_client(epoll_fd, connections, client_fd);
        return true;
    }

    // 没有后续响应时继续保持长连接，等待新的请求。
    if (!refresh_client_events(epoll_fd, connection)) {
        return false;
    }

    // 告知事件循环连接仍然有效。
    return true;
}

// 清理超过空闲时限的连接。
void close_idle_connections(
    int epoll_fd,
    std::unordered_map<int, ConnectionState>& connections,
    std::chrono::milliseconds idle_timeout
) {
    // 使用单调时钟，避免系统时间回拨影响超时判断。
    const auto now = std::chrono::steady_clock::now();

    // 先收集 fd，再调用 close_client 修改连接表。
    std::vector<int> expired_fds;
    for (const auto& entry : connections) {
        if (now - entry.second.last_activity >= idle_timeout) {
            expired_fds.push_back(entry.first);
        }
    }

    // 逐个关闭超时连接；迟到的工作线程结果会因连接代数校验被丢弃。
    for (const int client_fd : expired_fds) {
        close_client(epoll_fd, connections, client_fd);
    }
}

// 结束当前源文件私有的匿名命名空间。
}  // namespace

// 构造 epoll 查询服务。
EpollQueryServer::EpollQueryServer(
    std::filesystem::path data_directory,
    std::size_t worker_count,
    std::size_t max_queue_size,
    std::chrono::milliseconds idle_timeout
)
    // 保存设备文件根目录。
    : data_directory_(std::move(data_directory)),
      thread_pool_(worker_count, max_queue_size),
      idle_timeout_(idle_timeout) {
    // 非正超时没有实际意义，直接拒绝错误配置。
    if (idle_timeout_.count() <= 0) {
        throw std::invalid_argument(
            "idle_timeout must be greater than zero"
        );
    }
}

// 启动服务并处理多个客户端连接。
bool EpollQueryServer::serve(
    std::uint16_t port,
    std::size_t max_requests
) {
    // 数据根目录必须存在且是目录。
    std::error_code directory_error;
    if (!std::filesystem::is_directory(
            data_directory_,
            directory_error
        ) || directory_error) {
        return false;
    }

    // 创建 IPv4 TCP 监听 socket。
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd == -1) {
        return false;
    }

    // 设置地址复用，便于测试时快速重启服务。
    const int reuse_address = 1;
    if (::setsockopt(
            listen_fd,
            SOL_SOCKET,
            SO_REUSEADDR,
            &reuse_address,
            sizeof(reuse_address)
        ) == -1) {
        (void)::close(listen_fd);
        return false;
    }

    // 构造只监听本机回环地址的服务地址。
    sockaddr_in server_address{};
    server_address.sin_family = AF_INET;
    server_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    server_address.sin_port = htons(port);

    // 绑定监听地址。
    if (::bind(
            listen_fd,
            reinterpret_cast<const sockaddr*>(&server_address),
            sizeof(server_address)
        ) == -1) {
        (void)::close(listen_fd);
        return false;
    }

    // 开始监听连接。
    if (::listen(listen_fd, 128) == -1) {
        (void)::close(listen_fd);
        return false;
    }

    // 将监听 socket 设置为非阻塞。
    const int listener_flags = ::fcntl(listen_fd, F_GETFL, 0);
    if (listener_flags == -1 ||
        ::fcntl(listen_fd, F_SETFL, listener_flags | O_NONBLOCK) == -1) {
        (void)::close(listen_fd);
        return false;
    }

    // 创建 epoll 实例。
    const int epoll_fd = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd == -1) {
        (void)::close(listen_fd);
        return false;
    }

    // 创建非阻塞 eventfd，工作线程通过它唤醒 epoll_wait()。
    const int completion_fd = ::eventfd(
        0,
        EFD_NONBLOCK | EFD_CLOEXEC
    );
    if (completion_fd == -1) {
        (void)::close(epoll_fd);
        (void)::close(listen_fd);
        return false;
    }

    // 退出函数时释放 epoll 和监听 socket。
    const auto close_server_fds = [&]() {
        (void)::close(completion_fd);
        (void)::close(epoll_fd);
        (void)::close(listen_fd);
    };

    // 将监听 socket 加入 epoll，只关注新连接。
    epoll_event listener_event{};
    listener_event.events = EPOLLIN;
    listener_event.data.fd = listen_fd;
    if (::epoll_ctl(
            epoll_fd,
            EPOLL_CTL_ADD,
            listen_fd,
            &listener_event
        ) == -1) {
        close_server_fds();
        return false;
    }

    // 把完成通知 fd 加入 epoll，事件循环收到后再处理结果队列。
    epoll_event completion_event{};
    completion_event.events = EPOLLIN;
    completion_event.data.fd = completion_fd;
    if (::epoll_ctl(
            epoll_fd,
            EPOLL_CTL_ADD,
            completion_fd,
            &completion_event
        ) == -1) {
        close_server_fds();
        return false;
    }

    // 保存所有活动客户端连接。
    std::unordered_map<int, ConnectionState> connections;

    // 保存工作线程产生、等待 epoll 线程接管的查询结果。
    std::mutex completion_mutex;
    std::deque<QueryCompletion> completions;

    // 每个新连接使用递增代数，避免 fd 复用导致结果错投递。
    std::uint64_t next_generation = 1;

    // 保存已经完整发送响应的请求数。
    std::size_t completed_requests = 0;

    // 事件循环持续到达到测试上限，或由外部信号终止进程。
    while (max_requests == 0 ||
           completed_requests < max_requests) {
        // 一次最多接收 64 个就绪事件。
        std::array<epoll_event, 64> events{};

        // 阻塞等待 I/O 事件。
        const int ready_count = ::epoll_wait(
            epoll_fd,
            events.data(),
            static_cast<int>(events.size()),
            kIdleSweepIntervalMs
        );

        // 被信号中断时重新等待。
        if (ready_count == -1 && errno == EINTR) {
            continue;
        }

        // epoll_wait 发生其他错误。
        if (ready_count == -1) {
            for (const auto& connection : connections) {
                (void)::close(connection.first);
            }
            // 先等待工作线程结束，确保它们不再访问本地完成队列和 eventfd。
            thread_pool_.shutdown();
            close_server_fds();
            return false;
        }

        // 即使本轮没有网络事件，也要定期清理长期无活动的连接。
        close_idle_connections(
            epoll_fd,
            connections,
            idle_timeout_
        );

        // 处理本轮所有就绪事件。
        for (int index = 0; index < ready_count; ++index) {
            // 读取当前事件对象。
            const epoll_event& event = events[index];
            const int ready_fd = event.data.fd;

            // 监听 socket 事件表示有新连接。
            if (ready_fd == listen_fd) {
                // 一次 accept 完所有当前排队连接。
                while (true) {
                    // 非阻塞接收新客户端，并自动设置 close-on-exec。
                    const int client_fd = ::accept4(
                        listen_fd,
                        nullptr,
                        nullptr,
                        SOCK_NONBLOCK | SOCK_CLOEXEC
                    );

                    // 暂时没有更多连接时结束 accept 循环。
                    if (client_fd == -1 &&
                        (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    }

                    // accept 被信号中断时继续尝试。
                    if (client_fd == -1 && errno == EINTR) {
                        continue;
                    }

                    // 其他 accept 错误结束本轮处理。
                    if (client_fd == -1) {
                        break;
                    }

                    // 连接数达到上限时立即拒绝新连接。
                    if (connections.size() >= kMaxEpollConnections) {
                        (void)::close(client_fd);
                        continue;
                    }

                    // 创建客户端连接状态。
                    connections.emplace(
                        client_fd,
                        ConnectionState{
                            client_fd,
                            next_generation++,
                            FrameDecoder{},
                            {},
                            0,
                            {},
                            false,
                            false,
                            std::chrono::steady_clock::now()
                        }
                    );

                    // 监听客户端读事件以及异常关闭事件。
                    epoll_event client_event{};
                    client_event.events =
                        EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP;
                    client_event.data.fd = client_fd;

                    // 将客户端加入 epoll。
                    if (::epoll_ctl(
                            epoll_fd,
                            EPOLL_CTL_ADD,
                            client_fd,
                            &client_event
                        ) == -1) {
                        close_client(
                            epoll_fd,
                            connections,
                            client_fd
                        );
                    }
                }

                // 监听 socket 事件处理完成。
                continue;
            }

            // 工作线程完成通知事件：读取并接管查询结果。
            if (ready_fd == completion_fd) {
                if (!handle_query_completions(
                        epoll_fd,
                        connections,
                        completion_mutex,
                        completions,
                        completion_fd
                    )) {
                    for (const auto& connection : connections) {
                        (void)::close(connection.first);
                    }
                    thread_pool_.shutdown();
                    close_server_fds();
                    return false;
                }
                continue;
            }

            // 客户端可读时优先接收数据。
            //
            // 关键点：EPOLLIN 可能与 EPOLLRDHUP 同时出现。
            // 这通常表示“数据已经发送完，同时写端关闭”，不能先关闭连接，
            // 否则服务端会丢掉仍在内核接收缓冲区中的最后一个请求帧。
            if ((event.events & EPOLLIN) != 0) {
                if (!handle_client_read(
                        epoll_fd,
                        connections,
                        ready_fd,
                        data_directory_,
                        thread_pool_,
                        completion_mutex,
                        completions,
                        completion_fd,
                        (event.events & EPOLLRDHUP) != 0
                    )) {
                    close_client(
                        epoll_fd,
                        connections,
                        ready_fd
                    );
                    continue;
                }
            }

            // 读取逻辑可能已经因为 EOF 或协议错误删除了连接。
            if (connections.find(ready_fd) == connections.end()) {
                continue;
            }

            // 客户端可写时继续发送响应。
            if ((event.events & EPOLLOUT) != 0) {
                if (!handle_client_write(
                        epoll_fd,
                        connections,
                        ready_fd,
                        completed_requests,
                        data_directory_,
                        thread_pool_,
                        completion_mutex,
                        completions,
                        completion_fd
                    )) {
                    close_client(
                        epoll_fd,
                        connections,
                        ready_fd
                    );
                }
            }

            // 写入逻辑可能已经在发送完成后主动关闭了连接。
            if (connections.find(ready_fd) == connections.end()) {
                continue;
            }

            // 处理真正的错误或完整挂断。
            if ((event.events & (EPOLLERR | EPOLLHUP)) != 0) {
                close_client(
                    epoll_fd,
                    connections,
                    ready_fd
                );
                continue;
            }

            // 半关闭只代表对端不再发送数据；如果请求已经提交或响应仍待发送，
            // 服务端必须保留连接，直到响应发送完成。
            if ((event.events & EPOLLRDHUP) != 0) {
                auto connection_iterator = connections.find(ready_fd);
                if (connection_iterator != connections.end()) {
                    ConnectionState& connection = connection_iterator->second;
                    connection.peer_write_closed = true;
                    if (!connection.request_in_flight &&
                        connection.pending_requests.empty() &&
                        connection.output.empty()) {
                        close_client(
                            epoll_fd,
                            connections,
                            ready_fd
                        );
                    } else if (!refresh_client_events(
                            epoll_fd,
                            connection
                        )) {
                        close_client(
                            epoll_fd,
                            connections,
                            ready_fd
                        );
                    }
                }
            }
        }
    }

    // 服务达到请求上限后清理所有仍然存在的连接。
    for (const auto& connection : connections) {
        (void)::epoll_ctl(
            epoll_fd,
            EPOLL_CTL_DEL,
            connection.first,
            nullptr
        );
        (void)::close(connection.first);
    }

    // 所有请求已完成，安全停止线程池后再销毁完成队列和 eventfd。
    thread_pool_.shutdown();

    // 关闭 epoll 和监听 socket。
    close_server_fds();

    // 报告服务正常结束。
    return true;
}

// 结束 tsdb 命名空间。
}  // namespace tsdb
