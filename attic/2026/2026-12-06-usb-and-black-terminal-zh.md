# 2026-12-06：USB 枚举与终端黑屏

## 概述

- Broadwell 测试机出现两个间歇故障：终端黑屏；U 盘与 FTDI 串口只在部分启动枚举到。
- 两个根因都不在 console/USB 代码里，分别在进程派发与端口扫描等待的定时器。

## 终端黑屏

- `sched_pick_cpu()` 把新用户进程派到任一有空闲任务的核，含启动核（BSP）。
- BSP 把启动线程交给空闲循环后，只靠自身定时器中断重新调度。
- 派到 BSP 的进程从不运行；此处为 console 服务。
- GPU 桌面随后接管 scan-out，console 没有画自己的缓冲，终端保持黑。
- 修复：`sched_pick_cpu()` 跳过 cpu 0。
- 用户工作全部派到 AP；AP 正常调度。
- BSP 保留启动、空闲与内核中断。

## USB 枚举

- xHCI 端口扫描用 `pit_wait()` 等待。
- 该等待跟随 PIT tick；本机枚举时 tick 不走。
- 扫描在第一个端口后停住，后续设备（U 盘、FTDI 串口）不出现。
- 修复：扫描改用 HPET 忙等（`usb_delay_ms()`）。
- HPET 由 MMIO 计数，与中断无关。
- SuperSpeed U 盘在 port 1。
- `port_reset()` 对未处于 U0 的端口一律强拉 RxDetect。
- U1/U2 端口已使能，只是低功耗子态。
- 强拉 RxDetect 拆链路，重训练出现竞态，U 盘只部分启动出现。
- 修复：U1/U2 写回 U0。
- 仍需训练的端口才拉 RxDetect。

## 键盘

- 终端可见后，键盘在部分启动丢输入。
- 内核早期使能扫描，但 `mouse_init` 的控制器重配可能把它复位。
- 修复：拥有端口 0x60 的 input server 在轮询前重发 `0xF4` 并排空 ACK。
- 键盘扫描码由轮询端口 0x60 读取，与触摸板同一路径。

## 变更文件

| 文件 | 变更 |
|------|------|
| `kernel/proc/sched.c` | `sched_pick_cpu()` 跳过 cpu 0 |
| `kernel/device/usb/xhci.c` | `usb_delay_ms()` 取代 `pit_wait()`；`port_reset()` 把 U1/U2 链路唤回 U0，不强拉 RxDetect |
| `kernel/arch/x64/pit.c` | 内核 `kbd_enable()`；PIT ISR 去掉键盘排空；`pit_wait()` 增加 HPET 截止时间 |
| `userspace/servers/input.c` | `ps2_drain()` 轮询键盘与 aux；`keyboard_enable()` 重使能扫描 |

## 测试

- Broadwell 测试机连续多次启动进入登录，终端正常，键盘可输入。
- U 盘连续多次启动上报 `block: GET_INFO ... count 30277632`；FTDI 串口镜像内核日志。
- 内核启用四个处理器（APIC id 0–3）。MADT 列出八条 LAPIC 记录，多余记录不参与。
