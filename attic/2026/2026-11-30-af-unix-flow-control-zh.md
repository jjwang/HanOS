# AF_UNIX 发送加流控并尊重 MSG_DONTWAIT

## 问题

net 服务的 `sock_push()` 只拷贝到 `NET_RBUF` 为止。剩余字节被丢弃。`NET_SENDTO` 却回报全长。负载下的接收方会静默丢一部分流。`k_sendmsg()` 忽略 `MSG_DONTWAIT`。libwayland 的 flush 可能阻塞。`NET_POLL` 对已连接的 unix 流恒报可写，即使对端队列已满。连续 Wayland 更新下，这些路径让合成器停住或破坏协议流（`wl_display: error 0: invalid object 0`）。

## 改动

- unix 流的 `NET_SENDTO` 只推入对端环能放的字节。回报实际数量。环满回 `-EAGAIN`。不丢字节。
- `NET_POLL` 与 poll 唤醒只在对端环有空位时报 unix 流可写。
- `k_sendmsg()` 尊重 `MSG_DONTWAIT`。非阻塞发送返回 `EAGAIN`。libwayland 保留未发字节并重试。阻塞发送等空位后重试。
- `net_sendto()` 透传 net 服务的 errno。`k_sendto()` 与 `k_sendmsg()` 做映射。`EAGAIN` 与 `EPIPE` 到达调用方，不再统一成 `EIO`。

## 验证

- `scripts/wl-test.sh` 报 `wl: PASS`。两个 client 连续更新 `wl_shm` 并按帧回调。
- 运行中无 `invalid object` 错误。无丢消息导致的停顿。
- `scripts/ci-boot-test.sh` 报 `boot test PASS`。selftest、misc、signalfd、mm 检查通过。串口无 panic。
