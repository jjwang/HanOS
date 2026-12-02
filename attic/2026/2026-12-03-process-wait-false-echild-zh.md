# 进程服务端繁忙时不再误报 ECHILD

## 问题

带 USB 设备时，测试经常记录到 `/bin/login` 执行两次。第一个 shell 还在运行，init 就 fork 了第二个 login。

追查 wait 路径发现：`wait(-1)` 对一个仍有存活子进程的父进程返回了 ECHILD。进程服务端可达，但 `process_wait` 用的是默认 1 秒的 `router_forward` 超时。新启动的 Wayland 客户端制造了大量 fork 与 fd 请求，服务端处理繁忙时，wait 请求偶尔超时，`process_wait` 返回 -1。`k_waitpid` 把任何不是 `PROC_WAIT_BLOCK` 的负返回当作 ECHILD。init 误以为 shell 已退出，fork 了第二个 login。shell 自己遇到相同超时，也从 wait 提前返回。

USB 栈带来的负载改变了时序，让这个竞态更常出现。

## 改动

`process_wait` 改为自行构造请求，并用 `router_forward_timeout` 给出 30 秒预算。wait 是阻塞查询，要容忍进程服务端短暂繁忙，不能把传输超时当成 ECHILD。其它进程调用仍用默认超时。

## 验证

加 `-device qemu-xhci -device usb-mouse` 跑 8 次，`/bin/login` 第二次执行为 0，wait 路径的 ECHILD 为 0。此前约 8 次里有 3 次记录到第二个 login。指针在 8 次里都送达合成器。
