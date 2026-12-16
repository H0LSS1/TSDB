# TSDB

一个使用 C++17 实现的定长二进制时序存储组件，包含本地文件存储、稀疏索引、并发访问控制、TCP 查询协议、epoll 服务和有界线程池。

## 功能特性

- 每个设备对应一个独立的时序数据文件。
- 使用 16 字节定长二进制记录保存时间戳、点位编号和采样值。
- 支持批量追加、尾部残记录恢复和重启后索引重建。
- 使用稀疏索引定位查询起点，并通过连续块读取优化查询性能。
- 支持线程安全的并发读写访问。
- 提供长度前缀二进制 TCP 协议和增量帧解码器。
- 基于 epoll + 有界线程池实现多客户端查询服务。
- 支持长连接、多请求、TCP 半关闭和空闲连接超时。
- 提供 CLI、功能测试、压力测试和百万级存储基准。

## 构建

要求：

- Linux
- CMake 3.20+
- 支持 C++17 的编译器

```bash
cmake -S . -B build
cmake --build build --parallel
```

## 自动化测试

```bash
ctest --test-dir build --output-on-failure
```

当前测试覆盖记录编解码、文件恢复、并发读写、协议分帧、TCP 服务、epoll 长连接、线程池、压力测试和超时回收。

## CLI 使用

批量写入：

```bash
build/tsdb_cli data append sensor_01 \
    1000 1 25 \
    2000 1 26 \
    3000 1 27
```

查询半开区间 `[begin_ms, end_ms)`：

```bash
build/tsdb_cli data query sensor_01 1000 3000
```

检查设备文件：

```bash
build/tsdb_cli data inspect sensor_01
```

## 启动 epoll 查询服务

```bash
build/tsdb_epoll_server data 9000
```

完整参数格式：

```text
tsdb_epoll_server <data_dir> <port> [max_requests] \
    [worker_count] [max_queue_size] [idle_timeout_ms]
```

示例：

```bash
build/tsdb_epoll_server data 9000 0 4 256 30000
```

其中 `max_requests` 为 `0` 时持续运行；线程池队列满时返回 `Busy` 状态。

## 性能基准

按 10 台设备、累计 100 万条记录、256 条/批的口径运行存储基准：

```bash
build/tsdb_storage_benchmark
```

运行 10 客户端、100 个 TCP 查询请求的压力测试：

```bash
build/tsdb_epoll_stress_test
```

当前本地测试结果和测试限制见：[docs/test_results.md](docs/test_results.md)。

## 项目文档

- [存储和协议设计](docs/spec.md)
- [CLI 使用说明](docs/cli.md)
- [完整测试结果](docs/test_results.md)

## 目录结构

```text
include/tsdb/   公共头文件
src/            核心实现
tests/          单元测试和集成测试
tools/          CLI、服务端和性能基准
docs/           设计及测试文档
```
