# ports 镜像一律启动 login

## 问题

ports 镜像上，init 等待 `/bin/bash` 或 `/data/bin/bash`。bash 迟到时（数据分区尚未挂载，或查询被延迟），init 回退到裸的 `/bin/hansh`。这跳过认证，也让 `/bin/login` 提示消失。测试串口桥等待 `/bin/login`，只有看到它才喂凭据和测试命令，所以本轮从未启动 Wayland 客户端。

## 改动

ports 镜像上，init 等完 bash 后直接启动 `/bin/login`，不再回退到裸 shell。login 自己会选 shell，且 bash 缺失时已回退到 `/bin/hansh`。认证保留，login 提示总会出现。纯镜像路径仍直接启动 `/bin/hansh`。

## 验证

加 `-device qemu-xhci -device usb-mouse` 跑 6 次，每次启动只执行一次 `/bin/login`，从不执行 `/bin/hansh`。6 次都打印 `wl: PASS`。改动前，若干次里有 1 次回退到 `/bin/hansh`，串口桥从未喂入测试命令。
