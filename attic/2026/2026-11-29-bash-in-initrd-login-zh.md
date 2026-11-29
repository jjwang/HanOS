# 把 bash 放进 initrd 并让 login 优先启动它

## 问题

login 启动 `/bin/hansh`。bash 从 U 盘的 `/data/bin/bash` 加载。该文件读取慢或失败时 bash 未加载。终端停在空白。USB 大容量存储路径首次访问会超时。

## 改动

- 把 ports 里的 bash 打进 initrd，路径 `/bin/bash`。initrd 是启动时载入内存的 tar 模块。bash 不再依赖 U 盘。
- `pick_shell()` 顺序：`/bin/bash`，然后是 passwd 条目里的登录 shell，然后是 `/data/bin/bash`，最后是 `/bin/hansh`。

`PORTS_HDD_INITRD` 目标从 ports 暂存目录拷入 initrd。内核传入 initrd 模块。login 从内存 exec `/bin/bash`。

## 验证

- login 从 initrd 启动 `/bin/bash`。提示符画出，命令可运行。
- `scripts/ci-boot-test.sh` 报 `boot test PASS`。selftest、misc、signalfd、mm 检查通过。
- 逐键回显修复（`2026-11-29-select-except-fd-ready`）在该 bash 上验证通过。
