// 本文件实现有界生产者—消费者线程池。
//
// 线程池知识说明：
// 1. 生产者调用 submit() 把任务放入队列，消费者线程从队列取出任务执行。
// 2. mutex_ 保护任务队列和 stopping_，condition_variable 避免工作线程空转。
// 3. 队列有上限是为了形成背压；任务太多时立即返回 false，调用者可以返回“服务繁忙”。
// 4. shutdown() 设置停止标志并唤醒所有工作线程；工作线程会先执行完已排队任务，
//    再退出，因此析构线程池不会丢弃已经成功提交的任务。
// 5. 任务函数内部的异常不能穿过线程入口，否则会触发 std::terminate；
//    当前实现捕获所有异常并让该任务结束，后续可以增加统一错误回传机制。

// 引入线程池公共声明。
#include "tsdb/thread_pool.h"

// 提供 std::invalid_argument。
#include <stdexcept>
// 提供 std::move。
#include <utility>

// 将实现放入 tsdb 命名空间。
namespace tsdb {

// 创建线程池和工作线程。
ThreadPool::ThreadPool(
    std::size_t worker_count,
    std::size_t max_queue_size
)
    // 保存任务队列容量上限。
    : max_queue_size_(max_queue_size) {
    // 工作线程数量为 0 时无法执行任务。
    if (worker_count == 0) {
        throw std::invalid_argument(
            "worker_count must be greater than zero"
        );
    }

    // 队列容量为 0 时无法提交任何任务。
    if (max_queue_size == 0) {
        throw std::invalid_argument(
            "max_queue_size must be greater than zero"
        );
    }

    // 预留线程容器空间，减少创建过程中的扩容。
    workers_.reserve(worker_count);

    // 创建指定数量的工作线程。
    for (std::size_t i = 0; i < worker_count; ++i) {
        // 每个线程都执行同一个工作循环。
        workers_.emplace_back(&ThreadPool::worker_loop, this);
    }
}

// 停止线程池并回收工作线程。
ThreadPool::~ThreadPool() {
    // 统一调用 shutdown()，保证异常路径也能回收线程。
    shutdown();
}

// 非阻塞地提交一个任务。
bool ThreadPool::submit(std::function<void()> task) {
    // 空任务没有执行意义，直接拒绝。
    if (!task) {
        return false;
    }

    // 保护 stopping_ 和 tasks_。
    {
        const std::lock_guard<std::mutex> lock(mutex_);

        // 停止中的线程池不再接受新任务。
        if (stopping_) {
            return false;
        }

        // 队列已满时立即返回，形成背压。
        if (tasks_.size() >= max_queue_size_) {
            return false;
        }

        // 将任务移动到队列中，避免复制 std::function 内部对象。
        tasks_.push(std::move(task));
    }

    // 唤醒一个等待任务的工作线程。
    condition_.notify_one();

    // 报告提交成功。
    return true;
}

// 请求线程池停止，并等待所有任务执行完成。
void ThreadPool::shutdown() noexcept {
    // 设置停止状态，并唤醒所有工作线程。
    {
        const std::lock_guard<std::mutex> lock(mutex_);

        // 重复调用 shutdown() 不需要重复处理。
        if (stopping_) {
            // 仍然继续执行下面的 join 检查，保证线程被回收。
        } else {
            // 设置停止标志。
            stopping_ = true;
        }
    }

    // 唤醒可能正在等待任务的所有线程。
    condition_.notify_all();

    // 等待所有工作线程结束。
    for (std::thread& worker : workers_) {
        // joinable() 防止重复 join 或处理空线程对象。
        if (worker.joinable()) {
            worker.join();
        }
    }
}

// 返回当前队列中的待执行任务数。
std::size_t ThreadPool::pending_tasks() const {
    // 读取队列大小时需要加锁。
    const std::lock_guard<std::mutex> lock(mutex_);

    // 返回当前待执行任务数量。
    return tasks_.size();
}

// 工作线程主循环。
void ThreadPool::worker_loop() {
    // 工作线程持续取任务，直到停止且队列为空。
    while (true) {
        // 保存本次要执行的任务。
        std::function<void()> task;

        // 获取任务队列锁。
        {
            std::unique_lock<std::mutex> lock(mutex_);

            // 队列为空且线程池未停止时休眠等待。
            condition_.wait(lock, [this]() {
                return stopping_ || !tasks_.empty();
            });

            // 停止且队列已经清空，线程可以退出。
            if (stopping_ && tasks_.empty()) {
                return;
            }

            // 取出队首任务。
            task = std::move(tasks_.front());
            tasks_.pop();
        }

        // 锁外执行任务，避免阻塞其他生产者和工作线程。
        try {
            task();
        } catch (...) {
            // 当前阶段没有统一异常回传通道，先隔离异常，
            // 防止单个任务导致整个进程终止。
        }
    }
}

// 结束 tsdb 命名空间。
}  // namespace tsdb
