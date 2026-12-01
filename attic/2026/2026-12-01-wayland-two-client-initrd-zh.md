# 从 initrd 运行双 client 的 Wayland 演示

## 问题

在 Skylake 笔记本上，合成器只画出一个窗口。雨滴桌面也停住。GPU 窗口路径只合成一个 `window_sprite`，最大 512 像素。合成器却逐窗口 present。一帧里的第二次 present 打出 `gpu: present map failed`。GPU 服务在 `0x90001000` 用户态 page fault 被杀。第二次 `wltest` 根本没有 GPU 路径。另一处：每帧在同一固定地址 unmap 再 remap，第二次 remap 只映射到第一页，也会 fault。

Wayland 二进制和数据分区都在 U 盘上。数据分区慢或掉线时，compositor 起不来（`connect FAIL`）。login 读 `/data` 上的 shadow 也会卡住。

## 改动

- 合成器把所有窗口合进一张桌面缓冲。每帧在 (0,0) 只 present 一次。逐窗口 present 的路径删除。
- GPU 服务对被呈现的缓冲只映射一次并复用。内核比较本次与被上次呈现的 memobj。同一对象就发 `GPU_PRESENT_REUSE`（不带对象、不 remap）。只有新缓冲才重新映射。`WINDOW_MAX` 覆盖整块桌面。`GPU_INFO` 回报桌面 sprite 尺寸。合成器桌面与指针起点据此对齐硬件光标中心。
- Wayland 整套（`compositor`、`wlclient`、`wltest`、`bash`）放进 initrd，从 `/bin` 运行。AF_UNIX socket 放在 `/tmp/wl0`。bind/connect 在 net 服务里按路径名匹配，不碰 `/data`。`init` 从 initrd 启动 `/bin/compositor`，用管道等 compositor 写出就绪字节，再起 login。`/data` 上的 shadow 打不开时，login 继续进 shell，不再卡。
- `scripts/wl-test.sh` 拉起两个独立的 `wl_shm` client，并注入指针焦点与拖动。检查项：两个 surface；点击焦点先 A 后 B；拖动；按键送到焦点 client；一个 client 先退出、另一个跑完；启动器完成。

## 验证

在 Skylake 笔记本上连续运行 `wltest`。每次都出现两个窗口。没有 `gpu: present map failed`，没有 GPU page fault。client 退出后雨滴桌面恢复滚动。QEMU 上 `scripts/wl-test.sh` 报 `wl: PASS`。login 丢键的修复另见 `2026-12-01-ps2-keyboard-tick-drain`。
