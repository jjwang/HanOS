# 让 Wayland 指针测试全程存活并读取单写者标记

## 问题

`scripts/wl-test.sh` 有三处偶发失败。

- 两个客户端都往共享串口控制台打印。并发写会把一行的字节拆开，`wlc: B keyboard enter` 或 `wlc: A done` 这种精确匹配就会失败，尽管事件或退出确实发生。
- `screendump` 只取一帧。有些运行抓到尚未合成的帧，像素检查失败，几乎看不到窗口像素。
- 客户端跑固定帧数。帧跑得快时，客户端在指针驱动结束前就退出，点击、焦点、按键检查都落空。

## 改动

- `wlclient` 在帧数跑完后继续绘制，直到经过十秒墙钟下限。无论帧率快慢，客户端在整段驱动期间都存活。
- 测试对 `screendump` 最多重试三次，直到截到的帧同时包含两个窗口。
- 焦点与退出检查改读 compositor 与 wltest 的行。这两个进程是单写者，其行不会被拆开。click-focus 行证明焦点分配；`wltest: A/B exited status=0` 证明客户端干净退出。发给 B 的按键仍证明端到端键盘通路。
- 客户端帧数提到 120 与 100。

## 验证

加 `-device qemu-xhci -device usb-mouse` 反复运行，不再出现 `B keyboard focus` 缺失，也不再出现截图像素检查失败：click-focus 标记由 compositor 写入，重试的截图总能抓到两个窗口。

还剩两类更少见的失败，与测试时序无关：

- 客户端偶发在 Wayland 连接上报 `dispatch FAIL`。
- init 启动时偶发找不到 `/bin/bash`，回退到 `/bin/hansh`。串口桥等的是 `/bin/login`，所以没有喂入测试命令。
