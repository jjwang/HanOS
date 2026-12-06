# 2026-12-06：启动核派发、PS/2 键盘轮询与 USB 时序

## 概述

- console 进程可能被派发到启动核（BSP），随后不运行。Broadwell 测试机上 GPU 桌面起来了，terminal 却全黑。
- PIT 的 IRQ0 处理函数用无界循环排空 PS/2 键盘。8042 一直报字节时，该函数不返回，也不发 EOI，PIT 停止 tick，所有 `pit_wait()` 卡死。同一故障让机器在部分启动中复位。
- USB 端口扫描曾用 `pit_wait()`。tick 停走后枚举随之中断。摄像头与 FTDI 串口都不出现，桌面也没有存储。

## 设计

### 1. 用户进程不落在启动核

- `sched_pick_cpu()` `idle_process[0]` 就绪时跳过 cpu 0。
- BSP 只负责启动、空闲与内核中断。
- 用户工作全部交给 AP。

### 2. PS/2 端口 0x60 单一归属

- PIT ISR 不再读端口 0x60。它推进 tick，并唤醒 USB HID 排空线程。
- `pit_init()` 在 input server 启动前从内核打开键盘扫描（`0xAE`、`0xF4`）。由单一归属排空 `0xFA` 应答。
- input server 的 `ps2_drain()` 轮询端口 0x60。aux 字节交给鼠标解码，键盘字节交给扫描码解码。触摸板原本就走这条路径。

### 3. `pit_wait()` 以 HPET 兜底

- `pit_wait()` 监视 PIT tick，同时以 HPET 主计数器为截止时间。丢失的 PIT 中断不会让它卡死。
- 显示初始化仍调用 `pit_wait()`。

### 4. USB bring-up 使用 HPET

- 端口扫描调用 `usb_delay_ms()`（HPET 忙等），不再用 `pit_wait()`。
- `port_reset()` 对已处于 U0 的 SuperSpeed 端口不强制 RxDetect。强制会拆掉已训练的链路，重训练出现竞态。

## 遗留

- Broadwell 测试机上 SuperSpeed（USB3）大容量存储的枚举仍不稳定。摄像头与 FTDI 串口每次启动都枚举，二者是 USB2 设备。USB3 的 Kingston U 盘只在部分启动出现。留作后续专项。

## 变更文件

| 文件 | 变更 |
|------|------|
| `kernel/proc/sched.c` | `sched_pick_cpu()` 跳过启动核 |
| `kernel/arch/x64/pit.c` | `kbd_enable()` 把键盘 bring-up 移到内核；PIT ISR 去掉键盘排空；`pit_wait()` 增加 HPET 截止时间 |
| `userspace/servers/input.c` | `ps2_drain()` 轮询键盘与 aux；删除键盘命令辅助函数 |
| `kernel/device/usb/xhci.c` | `usb_delay_ms()` 取代 `pit_wait()`；`port_reset()` 对 U0 的 SuperSpeed 链路跳过 RxDetect |

## 测试

- 启动 Broadwell 测试机。一次进入登录，不复位。
- 终端显示启动摘要与登录提示符。
- 登录处键盘有回显。
- 键盘与终端经由串口控制台核对。串口镜像目标机上的 FTDI。
- USB3 U 盘仍间歇枚举；USB2 设备每次启动都枚举。
