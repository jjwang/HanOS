# select() 的异常集合在无异常时保持清零

## 问题

bash readline 只在回车时显示输入的字符。空闲后敲单个键。字符要到下一次输入或换行才出现。连续输入正常。

`select_common()` 把异常集合里的每个 fd 都标成就绪：

```
if (efds != NULL && (in[2][bit] & mask)) {
    out[2][bit] |= mask;
    any = true;
}
```

readline 用 `_rl_input_available()` 和 `_rl_input_queued()` 探测待读输入。两者都调用 `select(tty + 1, &readfds, NULL, &exceptfds, &timeout)`。tty 同时放进读集合和异常集合。内核每次经异常集合把 tty 报成就绪。readline 认定输入总有。它在重绘前读取下一个键。`rl_redisplay()` 推迟到换行。该函数末尾的 `fflush(rl_outstream)` 才让回显可见。整行在回车时才刷出。本构建定义了 `READLINE_CALLBACKS`。回调驱动也合并重绘。

隔离步骤缩小了范围：

- 小程序只对读集合调 `select()`，再 `read(1)`。它逐键立即返回。读路径和唤醒路径都正常。
- 最小 `readline()` 程序复现了延迟。
- 无按键时 `_rl_input_available()` 和 `_rl_input_queued(0)` 都返回 1。就绪误报来自异常集合。

## 修复

`select_common()` 让异常集合保持清零。tty 和管道不产生异常条件（带外数据或错误）。被监视的异常 fd 保持零。删去无条件的 `out[2][bit] |= mask` 和 `any = true`。就绪误报消失。读集合和写集合的就绪不变。

## 验证

- 无按键时 `_rl_input_available()` 返回 0。
- bash 在按键时回显。`x` 的 fd2 写入早于回车换行 2.495 秒。
- 最小 `readline()` 程序逐键回显。
- `scripts/ci-boot-test.sh` 报 `boot test PASS`。selftest、misc、signalfd、mm 检查通过。串口日志无 panic、exception、corrupt 行。
