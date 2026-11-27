# 按 usb-storage 的方式恢复 USB 大容量存储管道

## 问题

USB3 盘空闲几秒后丢失一次批量数据传输。撞上这次传输的操作会失败一次，尽管管道随后恢复。登录无法保存密码，第一次 `python` 查找也失败。

## 原因

- 停摆在 DATA 阶段：CBW（OUT）发出，CSW 保持陈旧，DATA IN 传输不完成。
- 端点恢复只复位了端点，没有重新指向传输环；超时又直接升级到端口断电重枚举。触发请求此时已经失败。
- 多个块请求共享一条 BOT 管道，没有串行化。
- Bulk-Only 复位用接口 0 而不是大容量存储接口号，CSW tag 未校验。

## 修复

- 用睡眠互斥把 MSC 命令串行化，块路径共享该锁。
- 先做轻量恢复：按真实接口发 Bulk-Only 复位，对两个批量端点 ClearFeature(HALT)，Reset Endpoint，并用 Configure Endpoint 重置传输环，然后重试同一命令。
- 只有轻量恢复连续失败才升级到按端口断电重枚举。
- 校验 CSW tag 与 CBW tag，不一致视为失步。
- 对 `pw_shadow_get`、`pw_shadow_set` 加退避重试，读不到旧 shadow 时拒绝覆盖。

## 验证

- Skylake USB 启动：`login: password set`，第一次 `g++` 可编译，`./a.out` 可运行，第一次 `python` 在短暂的 `msc endpoint recovered` 后启动。
- QEMU：`boot test PASS`，无 panic。

## 涉及文件

- `kernel/device/usb/xhci.c`
- `userspace/runtime/passwd.c`
