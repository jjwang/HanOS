# Address-Space Lifetime and Deferred Reclamation

*This article describes the current implementation. Revise it when the implementation changes.*

## 1. Problem

A user process holds an `addrspace_t` that owns its PML4 and its page tables. The PML4 and the tables sit at low physical addresses. The user stack maps identity: virtual address equals physical address.

When the last reference drops, `process_free_addrspace` returns the page-table physical pages and the PML4 page to the physical allocator. `create_addrspace`, `alloc_table` and `clone_table` then take such a page back from the allocator and zero it with `memset`.

On SMP the freeing CPU can return a page while another CPU still carries that PML4 physical address in CR3. That CPU ran the process before the free and has not context-switched yet.

The allocator hands the page to a new address space and zeroes it. The running process then walks an empty directory. Its own code page and stack page are gone. The next instruction fetch or stack access faults. The generic user-fault path kills the process with SIGSEGV.

Broadwell observation: `input` and `tty` die this way early in boot. The keyboard server and the terminal server exit. Login receives no input. The boot log appears to freeze. The faulting address lies inside the process's own mappings. CR3 equals the process's own PML4. The leaf PTE is empty.

## 2. Mechanism

Code: retire and reap in `kernel/proc/process.c`; the switch counter and the idle reap call in `kernel/proc/sched.c`.

`addrspace_t.refs` counts holders. `create_addrspace` starts at 1. A thread clone adds 1. `process_free_addrspace` subtracts 1. The decrement to 0 marks the address space free.

`process_free_addrspace` no longer destroys at 0. It retires the address space:

- Copy each online CPU's `cpu_switch_seq` value into a retire entry.
- Link the entry into a fixed table (`ADDRSPACE_ZOMBIES`, 128 slots).

`do_context_switch` increments `cpu_switch_seq[cpu]` on every switch. The per-CPU idle loop calls `addrspace_reap`. The reaper destroys an entry only after every online CPU reports a sequence value different from its snapshot.

A context switch loads an address space whose reference is non-zero. So one switch on a CPU guarantees that CPU's CR3 no longer points at the retired space. After every CPU passes the snapshot, the space is unreachable and destruction is safe.

Interfaces:

- `void process_free_addrspace(addrspace_t *as)`: subtract a reference, or retire the space.
- `void addrspace_reap(void)`: destroy retired spaces past the grace period; runs from the idle loop.
- `uint64_t sched_cpu_switch_seq(uint16_t cpu)`: read a CPU's switch counter.

## 3. Scope

The grace period closes one window: a PML4 page still referenced by another CPU's CR3 is not reused.

It does not cover:

- A wrong reference count that frees an address space a live thread still owns.
- Stale TLB entries when a reused PML4 keeps the same physical value. `do_context_switch` toggles CR4.PGE for the same-value case; that is a separate patch.
- A CPU that stops before its timer advances. Its sequence does not change, reclamation stalls, and the pages stay held.

## 4. Future Work

- Replace the time grace with ownership. Record every CR3 holder and free when the holder set empties.
- Tag each address space with a generation or a PCID, so a reused page-table physical page stays distinguishable.
- Size the retire table by accounting. The 128-slot table frees at once on overflow.
- Audit the address-space lifetime for a reference-count bug, not only the reuse window.
- Consider a quarantine pool for page-table pages, so they leave the general allocator for a bounded time.
