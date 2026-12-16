#pragma once

// 提供固定宽度整数类型。
#include <cstdint>
// 提供文件路径类型。
#include <filesystem>

// 将 TCP 服务相关类型放入 tsdb 命名空间。
namespace tsdb {

// 第一版单连接阻塞式查询服务。
//
// 一次 serve_once() 的生命周期是：
// 1. 创建监听 socket；
// 2. 绑定本机回环地址和端口；
// 3. 监听并接受一个客户端；
// 4. 处理一个查询请求；
// 5. 发送一个查询响应；
// 6. 关闭客户端和监听 socket。
//
// 当前版本不负责：
// 1. 同时服务多个客户端；
// 2. epoll 事件循环；
// 3. 线程池；
// 4. 一个连接上的多个在途请求。
class BlockingQueryServer {
public:
    // data_directory 是所有设备文件所在的根目录。
    explicit BlockingQueryServer(
        std::filesystem::path data_directory
    );

    // 监听 loopback 地址上的 port，并处理一个客户端请求。
    // 返回 true 表示完整处理并发送了响应。
    bool serve_once(std::uint16_t port);

private:
    // 保存设备文件根目录。
    std::filesystem::path data_directory_;
};

// 结束 tsdb 命名空间。
}  // namespace tsdb
