# 2026-12-13：Gen9 全宽桌面、脏矩形合成、Yaru 图标

## 概述

- Gen9 桌面铺满全屏。
- 全宽 chrome sprite，硬件雨，居中 4/5 终端。
- scan-out 只合成脏矩形。
- Dock 图标改用 Ubuntu Yaru 图标集，附许可。
- 菜单栏与标题栏改不透明，文字更锐利。
- `/data` 读失败时报 I/O 错误。

## Gen9 全宽桌面

- 全宽 Gen9 sprite 曾花屏，1088 居中的正常。
- 根因：sprite scan-out 步长 64 字节对齐，未到 256 字节。
- `1366*4` 补齐为 5504；1088 得 4352，正好 256 对齐。
- 修复：sprite 扫描缓冲按 256 字节对齐步长分配。
- 可见宽度仍为 1366，只有行距变大。
- console 保留居中 4/5 网格。
- 雨在四周与栏后透出。
- 桌面不再画 console 状态栏。
- 顶边归合成器菜单栏。
- 首帧只填终端框，全宽浅色种子不再在启动闪屏。

## 脏矩形合成

- 每个扫描缓冲维护合并后的脏矩形表。
- 每次变化加入全部三个缓冲。
- 缓冲轮到自己时应用并清空自己的表。
- 三缓冲轮转下，变化总能到正确缓冲。
- 呈现消息最多打包五个矩形，每坐标 16 位。
- console flush 无矩形，标记整屏。
- 一次呈现只处理脏矩形。
- 不再整屏约 4 MB。
- 每次合成一次 `clflush`，取代分支各刷一遍。

## Dock 图标

- 图标取自 Ubuntu Yaru，256 px。
- 许可：CC BY-SA，© 2018 Sam Hewitt。
- `CREDITS` 与上游 `YARU-COPYRIGHT` 随图标发布。
- 加载时按面积平均压到 64 px。
- 缩小时字形边缘平滑。

## 菜单栏与窗口标题

- 菜单栏与窗口标题栏改不透明。
- 文字因此更锐利。
- 半透明栏让移动的雨冲淡字形边缘。
- 窗口标题文字上移 2 px。

## exec 报错

- `/data` 存储掉线时返回 `ENODEV`，不再是 `EINVAL`。
- block 服务报 "device gone or I/O error"。
- 镜像读不到时，ELF 加载器报 "cannot read image (I/O error)"。
- 不再误报 "File header error"。

## 改动文件

| 文件 | 改动 |
|------|------|
| `userspace/servers/gpu.c` | Gen9 全宽 sprite；扫描步长 256 字节对齐；按缓冲脏矩形合成 |
| `userspace/servers/console.c` | 居中 4/5 终端；去掉桌面状态栏 |
| `userspace/compositor/compositor.c` | 脏矩形打包；Yaru 图标面积平均；菜单栏不透明；标题上移 2 px |
| `userspace/compositor/icons/*` | Yaru PNG、`CREDITS`、`YARU-COPYRIGHT` |
| `3rdparty/ports/packages/compositor.sh`、`GNUmakefile` | 随镜像发布图标与许可 |
| `kernel/proc/syscall/usb.c` | 设备缺失返回 `ENODEV` |
| `kernel/proc/elf.c` | 读失败报 I/O 错误 |
| `userspace/servers/block.c` | 掉盘读错误提示 |

## 测试

- Skylake：全宽 chrome 加硬件雨，居中终端。
- Skylake：启动不再白闪。
- Skylake：`wltest` 动画无整帧停顿；先前一次跑完 `A/B exited status=0`。
- `/data` 读失败改为清晰的 I/O 错误行。
