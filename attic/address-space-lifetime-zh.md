# 地址空间生命周期与延迟回收

*本文描述当前实现。实现变化时修订本文。*

## 1. 问题

用户进程持有一个 `addrspace_t`。该结构拥有 PML4 与页表。PML4 与页表位于低物理地址。用户栈按同一地址映射，虚拟地址等于物理地址。

最后一个引用归零时，`process_free_addrspace` 把页表物理页与 PML4 页还给物理分配器。`create_addrspace`、`alloc_table`、`clone_table` 随后从分配器取回这样的页，并用 `memset` 清零。

SMP 上，释放页的 CPU 可能仍让另一个 CPU 的 CR3 指向该 PML4 物理页。那个 CPU 释放前跑过该进程。它还没来得及切换。

分配器把该页交给新地址空间并清零。运行中的进程随即遍历一张空目录。它自己的代码页与栈页消失。下一条指令取指或栈访问触发缺页。通用用户缺页路径以 SIGSEGV 杀掉该进程。

Broadwell 观察：`input` 与 `tty` 在启动早期这样死掉。键盘服务与终端服务退出。login 收不到输入。启动日志看起来停住。缺页地址落在进程自身映射内。CR3 等于该进程自己的 PML4。叶子 PTE 为空。

## 2. 机制

代码：退役与回收在 `kernel/proc/process.c`。切换计数与 idle 回收调用在 `kernel/proc/sched.c`。

`addrspace_t.refs` 记录持有者。`create_addrspace` 置 1。线程克隆加 1。`process_free_addrspace` 减 1。减到 0 表示该地址空间空闲。

`process_free_addrspace` 归零时不再销毁。它把地址空间退役：

- 把每个在线 CPU 的 `cpu_switch_seq` 记入退役表项。
- 把表项挂进定长表（`ADDRSPACE_ZOMBIES`，128 项）。

`do_context_switch` 每次切换都给 `cpu_switch_seq[cpu]` 加一。每个 CPU 的 idle 循环调用 `addrspace_reap`。只有所有在线 CPU 的序号都不同于快照，回收器才销毁该表项。

一次切换装入一个引用非零的地址空间。所以某 CPU 切换一次后，它的 CR3 不再指向退役空间。所有 CPU 都越过快照后，该空间不可达，销毁安全。

接口：

- `void process_free_addrspace(addrspace_t *as)`：减引用，或退役。
- `void addrspace_reap(void)`：越过宽限期后销毁退役空间。由 idle 调用。
- `uint64_t sched_cpu_switch_seq(uint16_t cpu)`：读某 CPU 的切换计数。
- `bool vmm_fault_remap(addrspace_t *as, uint64_t vaddr)`：从仍拥有该页的 VMA 重映射缺页。

内核预映射每个用户页，所以用户缺页即 Bug。源头修好前，缺页路径先调 `vmm_fault_remap`：按覆盖该页的 VMA 重映射并重试。它覆盖代码、栈、堆，让服务存活。丢页源头尚未定位。

探针：`unmap_page` 在用户低地址页（ELF 基址 `0x4000000000` 及以上）被解除时打印 `UNMAP pml4 va`；`addrspace_destroy` 打印 `ASFREE pml4 refs`。缺页转储紧随其一行时，即指认丢映射的操作。

## 3. 覆盖范围

宽限期关闭一个窗口：另一个 CPU 的 CR3 仍指向某 PML4 页时，该页不被复用。

它不覆盖：

- 引用计数算错，释放了活线程仍持有的地址空间。
- 复用的 PML4 物理值不变时的陈旧 TLB。`do_context_switch` 对同值情形翻转 CR4.PGE，那是另一处补丁。
- 某 CPU 在计时器推进前停住。它的序号不变，回收停摆，页被占住。

VMA 缺页路径是网，不是修复。它让服务存活，等定位丢活映射的操作。

## 4. 后续完善

- 用所有权取代时间宽限。记录每个 CR3 持有者，持有集合清空后再释放。
- 给每个地址空间打上代际或 PCID 标记，让复用的页表物理页可区分。
- 按统计确定退役表大小。128 项溢出时立即释放。
- 排查地址空间生命周期的引用计数错误，不只盯着复用窗口。
- 借 UNMAP 与 ASFREE 探针定位丢活映射的操作。
- 考虑页表页隔离池，使其在限定时间内离开通用分配器。
