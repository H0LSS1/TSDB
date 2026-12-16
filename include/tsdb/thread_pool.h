#pragma once

// 提供 std::size_t。
#include <cstddef>
// 提供 std::condition_variable。
#include <condition_variable>
// 提供 std::function。
#include <functional>
// 提供 std::mutex。
#include <mutex>
// 提供 std::queue。
#include <queue>
// 提供 std::thread。
#include <thread>
// 提供 std::vector。
#include <vector>

// 将线程池相关类型放入 tsdb 命名空间。
namespace tsdb {

// 一个简单的有界生产者—消费者线程池。
//
// 线程安全约束：
// 1. submit() 可以被多个生产者线程同时调用；
// 2. 工作线程从任务队列中取任务并执行；
// 3. 任务队列达到上限时，submit() 立即返回 false；
// 4. shutdown() 后不再接受新任务，但会执行队列中已经提交的任务。
class ThreadPool {
public:
    // 创建 worker_count 个工作线程和最多 max_queue_size 个待执行任务。
    // 两个参数都不能为 0，否则抛出 std::invalid_argument。
    ThreadPool(
        std::size_t worker_count,
        std::size_t max_queue_size
    );

    // 停止线程池并等待所有工作线程退出。
    ~ThreadPool();

    // 禁止复制线程池。
    ThreadPool(const ThreadPool&) = delete;

    // 禁止复制赋值线程池。
    ThreadPool& operator=(const ThreadPool&) = delete;

    // 提交一个任务。
    // 返回 false 表示线程池已停止、任务为空或队列已满。
    bool submit(std::function<void()> task);

    // 请求线程池停止接收任务，并等待已有任务执行完毕。
    void shutdown() noexcept;

    // 返回当前待执行任务数量。
    std::size_t pending_tasks() const;

private:
    // 工作线程主循环。
    void worker_loop();

    // 保护任务队列和 stopping_ 状态。
    mutable std::mutex mutex_;

    // 有新任务或停止请求时唤醒工作线程。
    std::condition_variable condition_;

    // 待执行任务队列。
    std::queue<std::function<void()>> tasks_;

    // 工作线程集合。
    std::vector<std::thread> workers_;

    // 队列允许保存的最大任务数。
    const std::size_t max_queue_size_;

    // true 表示线程池正在停止或已经停止。
    bool stopping_{false};
};

// 结束 tsdb 命名空间。
}  // namespace tsdb
