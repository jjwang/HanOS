# 库可解析后再加载 compositor

## 问题

单核主机上用 `-smp 8`（一个核上八个 vCPU）加压 Wayland 指针测试，6 次里 5 次 compositor 启动失败：

```
Error relocating /bin/compositor: wl_shm_buffer_get_data: symbol not found
...
```

加载器解析到了 compositor 二进制，却解析不到 initrd 里的 `libwayland-server`、`libffi`、`libc`，libwayland 符号重定位失败。init 随后启动了 login，但客户端连不上 compositor，测试检查都落空。同一运行偶尔还丢掉 QEMU monitor 连接。

## 改动

- ports 镜像上，init 等 VFS 暴露 `/bin/compositor`、`/lib/libwayland-server.so.0`、`/lib/libffi.so.8`、`/lib/libc.so` 后再 fork compositor。纯镜像没有 ports 标记也没有 compositor，跳过等待，不拖慢启动。
- 串口测试把 QEMU monitor 连接重试延长到最多 60 秒，发送失败不再中断指针驱动。

另在 `design/microkernel-todo-*` 记录“真机多核验证 Wayland 客户端 `dispatch FAIL`”的待验证项。

## 验证

- `-smp 4`：3 次通过，无符号错误。
- `-smp 8`（单核八个 vCPU）：4 次通过，无符号错误、无 `dispatch FAIL`。改动前相同设置 6 次里 5 次因 compositor 符号错误失败。
