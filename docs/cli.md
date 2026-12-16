# tsdb_cli 使用说明

## 构建

```bash
cmake -S . -B build
cmake --build build --parallel
```

可执行文件位于：

```text
build/tsdb_cli
```

## 批量写入

```bash
build/tsdb_cli data append sensor_01 \
    1000 1 25 \
    2000 1 26 \
    3000 1 27
```

每条记录由三个字段组成：

```text
时间戳 点位编号 采样值
```

同一批记录的时间戳必须非递减。

## 查询

查询区间是半开区间 `[begin_ms, end_ms)`：

```bash
build/tsdb_cli data query sensor_01 1500 3000
```

该命令返回时间戳为 2000 的记录，不返回时间戳为 3000 的记录。

## 检查文件

```bash
build/tsdb_cli data inspect sensor_01
```

该命令显示设备文件路径、字节数、记录数和稀疏索引间隔。

## 验证重启恢复

每次执行 `tsdb_cli` 都会重新打开设备文件，因此可以连续执行：

```bash
build/tsdb_cli data append sensor_01 1000 1 25 2000 1 26
build/tsdb_cli data query sensor_01 0 3000
```

第二条命令会重新构造 `DeviceFile`，触发尾部恢复和内存索引重建。

## 启动 epoll 查询服务

```bash
build/tsdb_epoll_server data 9000
```

可选参数依次为最大响应数、工作线程数、线程池队列上限和空闲超时毫秒数：

```bash
build/tsdb_epoll_server data 9000 1000 4 256 30000
```

其中最大响应数为 `0` 时持续运行。线程池队列满时，服务返回 `Busy` 状态；客户端断开写端后，服务端仍会完成已经收到的请求。

## 自动测试

```bash
ctest --test-dir build --output-on-failure
```

压力测试会验证 8 个客户端、每个连接 8 个连续请求，并输出粗略的请求吞吐量；超时测试会验证空闲连接回收后服务仍能处理正常查询。
