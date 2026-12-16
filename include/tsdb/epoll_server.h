#pragma once

// 提供固定宽度整数类型。
#include <cstdint>
// 提供文件路径类型。
#include <filesystem>
// 提供 std::size_t。
#include <cstddef>
// 提供连接空闲超时的时间类型。
#include <chrono>

// 引入有界线程池，用于执行可能访问磁盘的查询。
#include "tsdb/thread_pool.h"

// 将 epoll 服务相关类型放入 tsdb 命名空间。
namespace tsdb {

// 基于水平触发 epoll 的多连接查询服务。
//
// 当前阶段的职责：
// 1. 创建非阻塞监听 socket；
// 2. 接收多个客户端连接；
// 3. 为每个连接保存独立的收发状态；
// 4. 使用 FrameDecoder 处理 TCP 分片和粘包；
// 5. 将磁盘查询提交给有界线程池；
// 6. 使用 eventfd 把工作线程的完成通知交回 epoll 线程；
// 7. 一个连接可以连续发送多个请求；同一连接同时只执行一个查询任务。
// 8. 长时间没有网络活动的连接会被自动清理。
class EpollQueryServer {
public:
    // 使用指定数据目录创建服务对象。
    explicit EpollQueryServer(
        std::filesystem::path data_directory,
        std::size_t worker_count = 4,
        std::size_t max_queue_size = 256,
        std::chrono::milliseconds idle_timeout =
            std::chrono::seconds(30)
    );

    // 禁止复制，避免复制服务状态和文件目录。
    EpollQueryServer(const EpollQueryServer&) = delete;

    // 禁止复制赋值。
    EpollQueryServer& operator=(
        const EpollQueryServer& other
    ) = delete;

    // 启动 epoll 服务。
    // max_requests 为 0 时持续运行；非 0 时处理指定数量响应后退出。
    bool serve(
        std::uint16_t port,
        std::size_t max_requests = 0
    );

private:
    // 保存设备文件根目录。
    std::filesystem::path data_directory_;

    // 执行可能访问磁盘的查询任务，避免阻塞 epoll 事件循环。
    ThreadPool thread_pool_;

    // 连接连续无读写活动超过该时长后关闭。
    std::chrono::milliseconds idle_timeout_;
};

// 结束 tsdb 命名空间。
}  // namespace tsdb
