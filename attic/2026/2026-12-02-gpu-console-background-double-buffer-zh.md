# GPU 路径把控制台背景放到窗口之下双缓冲

## 问题

GPU 路径上 console 直接写 console 精灵。合成器窗口叠进同一块精灵。console 写完之后 GPU 再重贴窗口。console 每重绘一次就盖住窗口，直到下次重贴。雨滴和终端更新反复触发重贴。拖动窗口或在窗口上打字出现可见闪烁和残影。

## 改动

- GPU 服务给 console 单独的 background 缓冲（`console_bg`）。`GPU_CONSOLE_SURFACE` 返回它。console 画在这里，不写扫描输出的精灵。
- GPU 用稳定的来源重建扫描输出的精灵：先拷 `console_bg`，再叠窗口层的不透明像素。重建由 `gpu_compose_desktop()` 完成，两个来源各自独立保存。
- 新增 `GPU_CONSOLE_FLUSH` 消息，通知服务 console 重绘了背景。console 在 `flush()` 末尾发送。framebuffer 路径仍然调用 `sys_display_commit()`。
- 主循环只在来源变化时合成（`desktop_dirty`）。console flush 或窗口 present 置位。不再每 tick 重贴。
- 窗口层保留合成器的整桌面透明缓冲。透明像素露出 console 背景。终端和雨滴可见。窗口保持在上层。

## 验证

QEMU 的 framebuffer 路径仍报 `wl: PASS`（`blue=16200 green=21720 grayfrac=0.000`），console 背景改动没有让它退化。GPU 路径需要 gen9 机器；QEMU 没有这种显示设备。真机预期：console 重绘落在背景缓冲。GPU 重组扫描输出。窗口留在终端和雨滴之上，重绘盖不住窗口。
