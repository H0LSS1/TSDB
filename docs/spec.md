记录大小：16 字节
时间戳：int64，Unix 毫秒，小端
点位编号：uint32，小端
采样值：int32，小端
文件：每个设备一个文件
文件头：首版没有
查询区间：[begin, end)
设备写入：单设备单写入者

## TCP 查询协议

每个 TCP 帧由以下部分组成：

```text
uint32 payload_size       # 小端，不包含自身 4 字节
uint16 protocol_version
uint16 message_type
uint64 request_id
message_body
```

当前消息类型：

- `1`：查询请求
- `2`：查询响应

查询响应状态：

- `0`：`Ok`
- `1`：`InvalidRequest`
- `2`：`DeviceNotFound`
- `3`：`InternalError`
- `4`：`Busy`，线程池队列已满

## epoll 并发模型

`EpollQueryServer` 使用一个 epoll 线程和一个有界线程池：

1. epoll 线程负责监听、接收、帧拆包和响应发送。
2. 磁盘查询提交到线程池，同一连接同时只执行一个查询。
3. 工作线程把响应放入完成队列，并通过 `eventfd` 唤醒 epoll 线程。
4. 连接代数用于丢弃 fd 复用后迟到的查询结果。
5. 一个连接可以连续发送多个请求，服务端按顺序返回响应。
6. 连接超过空闲超时时间没有读写活动时会被清理。
