# 汉操作系统 (HanOS) - 基于微内核的通用操作系统

[English](https://github.com/jjwang/HanOS/blob/mainline/README.md) | [中文](https://github.com/jjwang/HanOS/blob/mainline/README.zh-cn.md)

![](https://img.shields.io/github/license/jjwang/HanOS)
![](https://raw.githubusercontent.com/jjwang/HanOS/image-data/badge.svg)
![](https://raw.githubusercontent.com/jjwang/HanOS/image-data/kernel-badge.svg)
[![Codacy Badge](https://app.codacy.com/project/badge/Grade/eb7d6f1d9d1741e1ad3c40889c3fb1b2)](https://app.codacy.com/gh/jjwang/HanOS/dashboard?utm_source=gh&utm_medium=referral&utm_content=&utm_campaign=Badge_grade)

汉操作系统 (HanOS) 面向 x86-64，用 C 编写。文件系统、管道、终端运行在用户态。块设备驱动运行在用户态。服务进程通过 IPC 层通信。

![HanOS 桌面](assets/hanos-desktop.png)

当前功能：

- 用 Limine 引导进入长模式。支持 SMP、APIC 定时器调度、HPET、RTC。
- 用户态 console 服务绘制帧缓冲终端。内核写日志。
- 虚拟内存用 buddy、slab、bitmap 分配器。支持可共享内存对象。
- 读取 PS/2 键盘和鼠标。USB HID 指针驱动硬件光标。
- 经 xHCI 与 EHCI 读 USB 存储，Lynx Point 的 USB2 端口路由到 xHCI。
- VFS 挂载 initrd ramfs、只读 FAT32 与数据分区上的 ext2，块服务读 AHCI 与 USB 存储。
- 用户态 shell 提供 `ls`、`cat`、`wc`、`pwd`、`rm`、`echo`、`edit`、`dmesg`、`usb`、`lspci`。
- shell 可运行终端游戏 `tetris`、`2048`、`snake`。
- 运行 Wayland 合成器。支持图形登录与 Dock 应用。
- Terminal 使用 libvterm 连接系统 tty。扫雷为 Wayland 客户端。
- 用户态链接 musl，内核保留一个精简的 freestanding C 库。

## 构建

本机构建需要 `x86_64-elf` 交叉工具链，以及：

- `nasm`、`xorriso`、`perl`、`curl`、`git`、`build-essential`
- `mtools`、`gdisk`（`sgdisk`）、`e2fsprogs`，用于 `release/hdd.img`
- `qemu-system-x86`，用于 `make run`

先克隆 Limine。然后构建、运行：

```
make limine
make            # 生成 cdrom.iso 与 release/hdd.img
make run        # 用 QEMU 启动 cdrom.iso（KVM）
make run-uefi   # 以 UEFI 方式启动（先下载 OVMF）
make run-hdd    # 启动 release/hdd.img
make hdd-ports  # 生成带 bash/coreutils/python 等的 release/hdd.img
```

`make run-hdd` 启动磁盘镜像。需要 `mtools` 与 `sgdisk`。

## 工具链

自举工具链（binutils、GCC、GMP/MPFR/MPC 与共享 libstdc++）在
`3rdparty/build/toolchain` 下构建。构建脚本位于 `3rdparty/toolchain/`：

```
make sysroot
make binutils
make gcc
make native-gcc
```

`make native-gcc` 同时构建 `libstdc++.so`，并把编译器、头文件与库装好。
随后 `make` 只打包一个精简 initrd，工具链、ports 与游戏放在 ext2 数据分区。

CI 不安装交叉工具链。它在 Ubuntu 24.04 上把 `x86_64-elf-gcc` 定义为 `gcc -fno-pie`，用宿主编译器构建。

## Ports 与 Python

可选 Linux 包依赖 `x86_64-elf` 交叉工具链与 musl sysroot。`make ports` 构建默认集合（`bash coreutils grep sed tar make m4 gawk gzip patch diffutils python`），并重生成两个镜像。`make hdd-ports` 只重生成 `release/hdd.img`。包暂存在 `3rdparty/build/ports/root`，再复制到 ext2 数据分区。普通 `make` 不包含这些包。

先构建 sysroot，再构建包：

```
make sysroot                     # musl 头文件、静态与共享 libc、crt
make ports                       # 默认集合，两个镜像
3rdparty/ports/build.sh python   # 或默认集合中的任意子集
```

`3rdparty/ports/build.sh <name...>` 逐个拉取并构建 `3rdparty/ports/packages/<name>.sh`。构建用 `3rdparty/ports/cc`，即 musl sysroot 包装器。源码、构建树与暂存目录位于 `3rdparty/build/ports`。`make clean-ports` 删除该目录。

Python 包构建 CPython 3.8.18。解释器动态链接 `libpython3.8.so` 与共享 musl libc。共享库放到 `/lib`。标准库与扩展放到 ext2 分区的 `/lib/python3.8`。客户机把 `sys.platform` 报告为 `hanos`。

`make run-ports` 启动带 ports 的 `cdrom.iso`。`make run-hdd-ports` 启动带 ports 的 `release/hdd.img`。

## 目录结构

```
kernel/     内核（arch/x64、mm、proc、fs、ipc、router、srv）与其 C 库（lib/）
userspace/  用户态程序（servers/、bin/、test/）与汉操作系统 (HanOS) 运行时
include/    内核与用户态共享的线协议头
3rdparty/   musl/libvterm 移植层与工具链构建脚本；build/ 放下载与输出
```

musl 的构建说明见 `3rdparty/musl/README.md`。

## 测试

`make stress` 构建带 ports 的 `release/hdd.img`，运行标准压测。它在客户机运行 `ls`、`free`、`cmp`、Python 与 C++ 构建，遇到客户机失败或内核、加载器错误时失败。`scripts/stress-test.sh <image>` 对已有镜像运行同一测试。

`scripts/wl-test.sh <image>` 测试 Wayland 合成器与客户端交互。`scripts/desktop-stress.sh <image>` 测试图形登录与 Terminal、扫雷的窗口操作和稳定帧。

## 程序

程序放在 initrd 与 ext2 数据分区。shell 先查 `/bin`，再查 `/data/bin`。程序名可在任意目录运行。live U 盘与 `make run-hdd` 用同一布局。

### 游戏

- `tetris`：堆叠落下的方块，消行。
- `2048`：合并相同数字，凑到 2048。
- `snake`：吃 `$` 食物，变长，避开墙与自身。

| 游戏 | 操作 |
|------|------|
| `tetris` | A/D 或方向键移动；W/上键旋转；S/下键软降；空格硬降；P 暂停；Q 退出 |
| `2048` | W/A/S/D 或方向键移动；R 重开；Q 退出 |
| `snake` | W/A/S/D 或方向键转向；P 暂停；Q 退出 |

### 工具

- `ls`、`cat`、`wc`、`pwd`、`rm`、`echo`、`edit`
- `dmesg [关键词...]`、`usb`、`lspci`
- `help`、`hansh`

### 基准测试

`osbench` 测量操作系统基础操作。它输出带评分的评估报告。测试项：

- 测量系统调用延迟。
- 测量 fork、exec 与 wait 耗时。
- 测量管道 IPC 延迟与吞吐。
- 测量内存分配、映射与拷贝带宽。
- 测量文件元数据、读写吞吐与目录遍历。

选项：

- `-q`：缩短迭代次数，用于快速检查。
- `-o FILE`：把报告写入 FILE 与 stdout。
- `-d PATH`：设置文件测试目录。

报告对比每项结果与固定参考基线。报告汇总分类评分与总体等级。

```
/bin/osbench
/bin/osbench -q -o /data/osbench.txt
```

## 硬件

已测物理机：

- Haswell-ULT（i5-4300U，Lynx Point-LP）：内核把 USB2 端口从 EHCI 路由到 xHCI。live U 盘枚举成功。ext2 分区挂载。面板按原生 eDP 模式显示。游戏可运行。
- Broadwell-U（i5-5200U，Wildcat Point-LP）：同一 USB2 路由与原生 eDP 路径可用。ext2 分区挂载。游戏可运行。
- Skylake（i5-6200U，Sunrise Point-LP）：xHCI 存储枚举成功。EDID 给出原生 eDP 模式。游戏可运行。

QEMU 覆盖 BIOS 与 UEFI 启动、AHCI 盘、EHCI/xHCI USB 存储。

已知限制：

- USB 不支持热插拔。
- 开机前插好 U 盘。
- USB2 路由覆盖 Lynx Point 与 Wildcat Point。其他 Intel PCH 代际要补 quirk。
- EHCI 上无 xHCI 路由的全速设备未验证。
- 面板无 EDID 时用固件 eDP 时序。固件按 800x600 扫描时拿不到原生模式。
- 其他 Intel GPU 与 PCH ID 要补表项。

显卡工作记录见 `attic/2026/2026-10-22-gen75-edp-and-edid-zh.md`。USB 工作记录见 `attic/2026/2026-10-18-haswell-usb2-ports-zh.md`。

## CI/CD

`.github/workflows/` 下有三个 GitHub Actions 工作流：

- `build.yml` 在每次 push 与 pull request 时运行，环境为 `ubuntu-24.04`。它安装构建工具与 QEMU，把 `x86_64-elf-gcc` 定义为 `gcc -fno-pie`，构建内核、用户态、`cdrom.iso` 与 `release/hdd.img`，再用 QEMU 8.2 的 TCG 启动 ISO。`scripts/ci-boot-test.sh` 等待 shell 与启动标记：`name "hansh"` 或 `name "bash"`、`MK: selftest PASS`、`MK: misc PASS`、`MK: signalfd PASS`。缺标记，或出现 `panic`、`exception`、`corrupt` 行，任务失败。成功时打印串口日志。
- `doxygen-pages.yml` 在推送到 `mainline` 时运行，生成 Doxygen HTML 并发布到 [GitHub Pages](https://jjwang.github.io/HanOS/)。
- `main.yml` 在 `image-data` 分支更新行数徽章。

托管 runner 没有 `/dev/kvm`，启动测试用 TCG。本机 `make run` 用 KVM。

## 开发

- 开发团队：HanOS Dev Team
- 主程序员：Beifang Dadonghua（北方大冬瓜）
- 启动时间：2021 年 10 月

## 路线图

- 2021：完成初始提交，建立物理与虚拟内存管理。
- 2022：加入调度、文件系统、ELF 加载与初始图形。
- 2023：加入用户态、Shell 与部分 coreutils。
- 2024：支持真实硬件、UEFI、多核、管道与内存管理。
- 2025：优化调度、管道、锁与性能。
- 2026：加入 USB、Wayland、共享内存与桌面合成。
- 2027：加入图形桌面、自托管与网络（计划中）。

## 文档

`doxygen Doxyfile` 生成 HTML 文档。
