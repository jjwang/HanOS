# 用合成器窗口合成控制台背景

## 问题

console 服务与合成器写同一块 framebuffer。console 重绘终端和状态时盖住合成器的窗口。窗口一出现就被盖。屏幕闪烁。之前用不透明背景铺满桌面。终端被灰色矩形盖住。

## 改动

- 内核给 console 一块背景缓冲（`fb_info_t.bg`）。`console_srv` 分配它。把 console 的 `CONSOLE_FB_VADDR` 映射到它。console 画在背景里。不再画到扫描输出。
- 新增 `SYS_DISPLAY_COMMIT` 合成扫描输出：先把 `fb->bg` 拷到真实 framebuffer。再按 alpha 叠加最近一次呈现的窗口。透明像素跳过。GPU 路径直接返回，由 GPU 服务合成。
- framebuffer 路径的 `k_display_present()` 保存被呈现缓冲的引用并调用提交。console 在 `flush()` 之后调用提交。两边都把窗口重画在上层。console 重绘盖不住窗口。每次重建背景，不留残影。
- 合成器桌面填透明像素，只画不透明窗口。GPU 叠加跳过透明像素（为 GPU 背景缓冲铺路）。
- `scripts/wl-test.sh` 用 `screendump` 取一帧并检查像素：窗口 A（蓝色）和 B（绿色）都在，且不透明桌面灰不占多数。也就是终端背景可见。

## 验证

QEMU 上 `scripts/wl-test.sh` 报 `wl: PASS`。截图像素解析为 `blue=16200 green=21720 grayfrac=0.000`：两个窗口都叠加，看不到桌面灰。无 console page fault。GPU（gen9）路径仍需背景双缓冲，为下一阶段。
