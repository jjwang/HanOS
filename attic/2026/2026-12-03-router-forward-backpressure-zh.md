# 目标邮箱满时退避重试

## 问题

客户端偶尔在 Wayland 连接上报 `dispatch FAIL`。早先的观测显示读失败为 EIO。

读路径是：客户端 `read` -> `net_recvfrom` -> `router_forward_timeout(SVC_NET, ...)`。目标服务端邮箱瞬时满时，`ipc_send_objs` 立即失败，转发返回 false，`net_recvfrom` 返回 -1，syscall 把它映射成 EIO。`wl_display_dispatch` 把读错误当作致命。

## 改动

`router_forward_timeout` 在目标邮箱满时以 1 毫秒退避重试发送，上限 2 秒，再放弃。阻塞转发改为等待服务端，不再因瞬时满队列失败。非阻塞转发（`timeout_ms == 0`）仍然立即放弃。

## 验证

先前的进程 wait 与 init 修复之后，该错误已不复现：带 errno 打点与 USB 设备跑 24 次，没有 `dispatch FAIL`。本次改动后再跑 6 次，均通过且无 `dispatch FAIL`。
