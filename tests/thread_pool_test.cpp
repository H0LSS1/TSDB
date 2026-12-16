// 引入线程池接口。
#include "tsdb/thread_pool.h"

// 提供原子计数器。
#include <atomic>
// 提供条件变量和 future。
#include <condition_variable>
// 提供标准错误输出。
#include <iostream>
// 提供互斥量。
#include <mutex>
// 提供线程休眠。
#include <thread>

// 输出测试失败信息。
bool report_failure(const char* name) {
    // 输出失败测试名称。
    std::cerr << "FAILED: " << name << '\n';

    // 返回失败状态。
    return false;
}

// 线程池测试入口。
int main() {
    // 累计测试结果。
    bool all_tests_passed = true;

    // 验证非法线程池参数会被拒绝。
    try {
        // 工作线程数量为 0 应当抛出异常。
        tsdb::ThreadPool invalid_pool(0, 1);
        (void)invalid_pool;
        all_tests_passed = report_failure(
            "reject zero worker count"
        ) && all_tests_passed;
    } catch (const std::invalid_argument&) {
        // 预期异常，测试通过。
    }

    // 创建一个只有一个工作线程、队列容量为 1 的线程池。
    tsdb::ThreadPool pool(1, 1);

    // 用条件变量阻塞第一个任务，使队列状态可控。
    std::mutex gate_mutex;
    std::condition_variable gate_condition;
    bool release_first_task = false;

    // 用于确认任务执行数量。
    std::atomic<int> completed_tasks{0};

    // 提交一个会暂时阻塞的任务，占用唯一工作线程。
    if (!pool.submit([&]() {
        // 等待测试线程释放第一个任务。
        std::unique_lock<std::mutex> lock(gate_mutex);
        gate_condition.wait(lock, [&]() {
            return release_first_task;
        });

        // 记录任务完成。
        ++completed_tasks;
    })) {
        all_tests_passed = report_failure(
            "submit first blocking task"
        ) && all_tests_passed;
    }

    // 等待工作线程开始执行第一个任务。
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // 第二个任务应当进入有界队列。
    if (!pool.submit([&]() {
        // 记录队列任务完成。
        ++completed_tasks;
    })) {
        all_tests_passed = report_failure(
            "submit task into bounded queue"
        ) && all_tests_passed;
    }

    // 第三个任务应当因为队列已满而立即失败。
    if (pool.submit([&]() {
        // 该任务预期不会被执行。
        ++completed_tasks;
    })) {
        all_tests_passed = report_failure(
            "reject task when queue is full"
        ) && all_tests_passed;
    }

    // 释放第一个任务，使工作线程继续执行队列中的第二个任务。
    {
        const std::lock_guard<std::mutex> lock(gate_mutex);
        release_first_task = true;
    }
    gate_condition.notify_one();

    // 关闭线程池；已经提交的两个任务必须执行完成。
    pool.shutdown();

    // 检查两个任务均已执行。
    if (completed_tasks.load() != 2) {
        all_tests_passed = report_failure(
            "execute accepted tasks before shutdown"
        ) && all_tests_passed;
    }

    // 关闭后的线程池不应继续接受任务。
    if (pool.submit([]() {}) || pool.pending_tasks() != 0) {
        all_tests_passed = report_failure(
            "reject task after shutdown"
        ) && all_tests_passed;
    }

    // 根据累计结果返回退出码。
    return all_tests_passed ? 0 : 1;
}
