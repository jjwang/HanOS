# 保留端点 Slot Context 并用 PIT 驱动 HID 轮询

## 问题

USB HID 指针不稳定。framebuffer 路径上指针事件有时到不了合成器。

两个原因：

- `configure_endpoint`、`msc_configure`、`ch340_configure_ep` 先 `input_clear()`，只补了 Context Entries。Configure Endpoint 命令把输入 Slot Context 拷进活动设备上下文。Speed、根端口、route string、地址被清零。Speed 为 0 非法。
- HID 排空线程用定时 `sched_sleep` 轮询。负载下唤醒不可靠：观测到线程数十秒未运行，而已完成的传输停在事件环里。QEMU trace 确认控制器已排入完成事件。

## 改动

- 配置端点时保留活动 Slot Context：把 `dcbaa[slot]` 拷进输入 Slot Context，只改 Context Entries（第 31:27 位）。三个配置函数都照此处理。
- HID 的 DCI 由端点地址推算（`2 * 编号 + 方向`），不再假定为 3。轮询期间用 interval 1，关闭 interrupter。
- 不再单独 spawn `usbhid` 线程。让 `usb_init_thread` 接着做排空循环。由 PIT tick（250 Hz）通过 `sched_wake_key` 唤醒它。这是 PS/2 键盘和 IPC 服务所用的可靠路径，替代定时 `sched_sleep`。
- `compositor.c`、`wlclient.c`、`wltest.c`、`sysfunc.c` 变化时重建 ports 的 `compositor` 包。此前的构建只比较包脚本时间戳，源码改动不会重编。

## 验证

`scripts/wl-test.sh` 加 `-device qemu-xhci -device usb-mouse` 跑 16 次，指针都送达，无丢失指针事件的运行，无客户端卡死或 `dispatch FAIL`。固件与内核枚举正常。

其余偶发失败来自 Wayland 客户端未启动（登录被重新拉起）和缺少 `B keyboard focus` 标记。这两类在去掉 USB 设备后也能复现，与指针无关。

另有一个独立的 QEMU 缺陷：xHCI 中断端点偶尔不被服务，导致没有完成事件入队。客机驱动无法从事件环修正这一点。
