# 两个 shm client 的窗口管理与指针操作

## 问题

旧合成器只处理一个表面。它把最近提交的 buffer 画在固定位置。焦点取最后一次提交。它没有指针。单 client 测试能过。双 client、窗口摆放、点击焦点、拖动都测不出来。

## 改动

合成器（`userspace/compositor/compositor.c`）：

- 用表按 z 序保存表面。按创建顺序分配窗口槽位。窗口按层叠摆放。
- 把每个提交的 `wl_shm` buffer 拷进各自的 memfd。即时释放 client buffer。按 z 序逐窗口矩形呈现。移动或销毁时用纯色背景填旧矩形。窗口钳制在桌面内。
- 从鼠标增量推算指针位置。起点是桌面中心。左键按下时取最上层窗口。将其提升并聚焦。开始拖动。拖动按指针偏移移动窗口。释放结束拖动。
- 每个 client 保存一个键盘和一个指针资源。切焦点时给旧 client 发 `wl_keyboard.leave`。给新 client 发 `wl_keyboard.enter`。按键只发给焦点 client。
- `wl_surface.frame` 请求即时回 `wl_callback.done` 并销毁回调。client 自定节奏。

指针链路（PS/2 到合成器）：

- 输入服务在 `INPUT_MOUSE_TAG` 的 `words[2]` 带按键位（`include/bootinfo.h` 布局，`include/protocol.h` 的 `TTY_MOUSE`）。
- 内核输入线程调 `gpu_cursor_move()` 与 `tty_server_deliver_pointer()`。
- tty 服务把 `TTY_MOUSE` 转给按键订阅者。合成器与 `TTY_KEY` 一起读取。

client：

- `userspace/compositor/wlclient.c` 是单个 client。它连接后绑定 `wl_compositor`、`wl_shm`、`wl_seat`。创建表面与 `wl_shm` buffer。画一条移动的竖条。跑 frame callback 循环。
- `userspace/compositor/wltest.c` 是启动器。先起 A。用管道等合成器处理完 A 的 `create_surface`。再起 B。A 占第一个槽位。最后等待两者并打印退出状态。

## 验证

`scripts/wl-test.sh` 启动 ports 镜像。登录后运行 `/data/bin/wltest 80 50`。经 QEMU 监视器注入 PS/2 指针移动与按键。运行输出 `wl: PASS`：

- 两个 client 都连接。打印 `wlc: A ready` 与 `wlc: B ready`。
- 先对 A 打出 `compositor: click focus`。再对 B 打出。随后出现 `wlc: A keyboard enter` 与 `wlc: B keyboard enter`。
- `compositor: drag end at 190,140` 说明 A 被拖动。
- 点 B 之后的按键到达 B（`wlc: B key code=55`）。
- B 打印 `wlc: B done frames=50`。A 继续运行并打印 `wlc: A done frames=80`。启动器打印 `wltest: launcher done`。

`make` 生成 ISO。`scripts/ci-boot-test.sh` 报 `boot test PASS`。selftest、misc、signalfd、mm 检查通过。串口无 panic。

QEMU 固件 framebuffer 下每次呈现拷贝窗口。帧率偏低。测试用小帧数。client 的 frame callback 循环与断连路径都跑到。加大帧数时加长等待。
