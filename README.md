# HanOS - Microkernel-based General Purpose Operating System

[English](https://github.com/jjwang/HanOS/blob/mainline/README.md) | [中文](https://github.com/jjwang/HanOS/blob/mainline/README.zh-cn.md)

![](https://img.shields.io/github/license/jjwang/HanOS)
![](https://raw.githubusercontent.com/jjwang/HanOS/image-data/badge.svg)
![](https://raw.githubusercontent.com/jjwang/HanOS/image-data/kernel-badge.svg)
[![Codacy Badge](https://app.codacy.com/project/badge/Grade/eb7d6f1d9d1741e1ad3c40889c3fb1b2)](https://app.codacy.com/gh/jjwang/HanOS/dashboard?utm_source=gh&utm_medium=referral&utm_content=&utm_campaign=Badge_grade)

HanOS targets x86-64 and is written in C. The filesystem, pipes, terminal, and block driver run as userspace servers. The servers communicate over a small IPC layer.

![HanOS desktop](assets/hanos-desktop.png)

Current features:

- Boot Limine into long mode; run SMP, an APIC-timer scheduler, HPET, and RTC.
- Draw a framebuffer terminal from a userspace console server; log to the kernel.
- Manage virtual memory with buddy, slab, and bitmap allocators; share memory objects.
- Read a PS/2 keyboard and mouse; drive the hardware cursor from a USB HID pointer.
- Drive USB mass storage over xHCI and EHCI, and route Lynx Point USB2 ports to xHCI.
- Mount a VFS over an initrd ramfs, a read-only FAT32 server and an ext2 server on the data partition, and read AHCI and USB storage through the block server.
- Run a userspace shell with `ls`, `cat`, `wc`, `pwd`, `rm`, `echo`, `edit`, `dmesg`, `usb`, and `lspci`.
- Run the terminal games `tetris`, `2048`, and `snake` from the shell.
- Run a Wayland compositor with graphical login, Dock apps, a libvterm Terminal, and Minesweeper.
- Link userspace against musl; keep the kernel on a small freestanding C library.

## Building

A local build needs an `x86_64-elf` cross toolchain plus:

- `nasm`, `xorriso`, `perl`, `curl`, `git`, `build-essential`
- `mtools`, `gdisk` (`sgdisk`), `e2fsprogs` for `release/hdd.img`
- `qemu-system-x86` for `make run`

Clone Limine, then build and run:

```
make limine
make            # builds cdrom.iso and release/hdd.img
make run        # boots cdrom.iso in QEMU (KVM)
make run-uefi   # boots under UEFI (downloads OVMF first)
make run-hdd    # boots release/hdd.img
make hdd-ports  # build release/hdd.img with bash/coreutils/python/...
```

`make run-hdd` boots the disk image. It needs `mtools` and `sgdisk`.

## Toolchain

The self-host toolchain (binutils, GCC, GMP/MPFR/MPC and a shared
libstdc++) builds from `3rdparty/build/toolchain`. The build scripts live in
`3rdparty/toolchain/`:

```
make sysroot
make binutils
make gcc
make native-gcc
```

`make native-gcc` also builds `libstdc++.so` and stages the compiler, headers
and libraries. `make` then packs only a minimal initrd and places the
toolchain, the ports and the games on the ext2 data partition.

The CI does not install a cross toolchain. It defines `x86_64-elf-gcc` as `gcc -fno-pie` on Ubuntu 24.04 and builds with the host compiler.

## Ports and Python

The optional Linux packages build against the `x86_64-elf` cross toolchain and
the musl sysroot. `make ports` builds the default set (`bash coreutils grep sed
tar make m4 gawk gzip patch diffutils python`) and regenerates both images.
`make hdd-ports` regenerates only `release/hdd.img`. The packages are staged
under `3rdparty/build/ports/root` and copied to the ext2 data partition. A plain
`make` never includes them.

Build the sysroot first, then the packages:

```
make sysroot                 # musl headers, static and shared libc, crt objects
make ports                   # all default packages, both images
3rdparty/ports/build.sh python   # or any subset of the default packages
```

`3rdparty/ports/build.sh <name...>` fetches and builds each
`3rdparty/ports/packages/<name>.sh` against `3rdparty/ports/cc`, the musl
sysroot wrapper. Sources, build trees and the stage live under
`3rdparty/build/ports`. `make clean-ports` removes that tree.

The Python package builds CPython 3.8.18. The interpreter links dynamically
against `libpython3.8.so` and the shared musl libc. The shared library goes to
`/lib`; the standard library and the extensions go to `/lib/python3.8` on the
ext2 partition. The guest reports `sys.platform` as `hanos`.

`make run-ports` boots `cdrom.iso` with the ports. `make run-hdd-ports` boots
`release/hdd.img` with them.

## Layout

```
kernel/     the kernel (arch/x64, mm, proc, fs, ipc, router, srv) and its C library (lib/)
userspace/  the programs (servers/, bin/, test/) and the HanOS runtime
include/    wire headers shared by the kernel and userspace
3rdparty/   musl/libvterm port files, toolchain build scripts; build/ holds downloads and output
```

See `3rdparty/musl/README.md` for the musl build.

## Testing

`make stress` builds `release/hdd.img` with the ports and runs the standard stress test. It boots the image, runs `ls`, `free`, `cmp`, Python and a C++ build in the guest, then fails on a guest failure or a kernel or loader error. `scripts/stress-test.sh <image>` runs the same test against an existing image.

`scripts/wl-test.sh <image>` tests Wayland compositor and client interaction. `scripts/desktop-stress.sh <image>` tests graphical login and Terminal/Minesweeper window operations with frame-stability checks.

## Programs

Programs live in the initrd and on the ext2 data partition. The shell looks in `/bin` and then `/data/bin`, so a name runs from any directory. The live USB image and `make run-hdd` use the same layout.

### Games

- `tetris`: stack the falling pieces and clear lines.
- `2048`: merge equal tiles and reach 2048.
- `snake`: eat the `$` food, grow, and avoid the walls and your tail.

| Game | Keys |
|------|------|
| `tetris` | A/D or arrows move; W/Up rotate; S/Down soft drop; Space hard drop; P pause; Q quit |
| `2048` | W/A/S/D or arrows move; R restart; Q quit |
| `snake` | W/A/S/D or arrows turn; P pause; Q quit |

### Tools

- `ls`, `cat`, `wc`, `pwd`, `rm`, `echo`, `edit`
- `dmesg [keyword...]`, `usb`, `lspci`
- `help`, `hansh`

### Benchmarks

`osbench` measures operating system primitives and prints a scored evaluation report. The suite covers:

- Measure syscall latency.
- Measure fork, exec, and wait time.
- Measure pipe IPC latency and throughput.
- Measure memory allocation, mapping, and copy bandwidth.
- Measure file metadata, read/write throughput, and directory traversal.

Options:

- `-q` runs shorter iterations for a quick check.
- `-o FILE` writes the report to FILE and stdout.
- `-d PATH` sets the directory used by the file tests.

The report compares each result with a fixed reference score and summarizes per-category and overall grades.

```
/bin/osbench
/bin/osbench -q -o /data/osbench.txt
```

## Hardware

Tested physical machines:

- Haswell-ULT (i5-4300U, Lynx Point-LP): the kernel routes the USB2 ports from EHCI to xHCI, the live U disk enumerates, the ext2 partition mounts, the panel runs at its native eDP mode, and the games run.
- Broadwell-U (i5-5200U, Wildcat Point-LP): the same USB2 route and native eDP path work; the ext2 partition mounts, and the games run.
- Skylake (i5-6200U, Sunrise Point-LP): xHCI storage enumerates, native eDP comes from EDID, and the games run.

QEMU covers BIOS and UEFI boot, AHCI disks, and EHCI/xHCI USB storage.

Known limits:

- USB hotplug is not supported.
- Plug the U disk in before boot.
- The USB2 route covers Lynx Point and Wildcat Point. Other Intel PCH generations need a quirk.
- A full-speed device on EHCI without xHCI routing is not validated.
- A panel without EDID uses the firmware eDP timing. Native mode stays unavailable when the firmware scans at 800x600.
- Other Intel GPU and PCH IDs need a table entry.

See `attic/2026/2026-10-22-gen75-edp-and-edid-en.md` for the graphics work. See `attic/2026/2026-10-18-haswell-usb2-ports-en.md` for the USB work.

## CI/CD

Three GitHub Actions workflows live in `.github/workflows/`:

- `build.yml` runs on every push and pull request on `ubuntu-24.04`. It installs the build tools and QEMU, defines `x86_64-elf-gcc` as `gcc -fno-pie`, builds the kernel, userspace, `cdrom.iso` and `release/hdd.img`, then boots the ISO under QEMU 8.2 with TCG. `scripts/ci-boot-test.sh` waits for the shell and the boot markers `name "hansh"` or `name "bash"`, `MK: selftest PASS`, `MK: misc PASS` and `MK: signalfd PASS`. A missing marker or a `panic`, `exception` or `corrupt` line fails the job. A passing run prints the serial log.
- `doxygen-pages.yml` runs on a push to `mainline`, generates the Doxygen HTML and deploys it to [GitHub Pages](https://jjwang.github.io/HanOS/).
- `main.yml` regenerates the line-count badge on the `image-data` branch.

Hosted runners have no `/dev/kvm`, so the boot test uses TCG. Local `make run` uses KVM.

## Development

- Team: HanOS Dev Team
- Lead developer: Beifang Dadonghua
- Started: October 2021

## Roadmap

- 2021: initial commit; physical and virtual memory management.
- 2022: add scheduling, file system, ELF loading, and initial graphics.
- 2023: add user space, shell, and some coreutils.
- 2024: support real hardware, UEFI, multicore, pipes, and memory management.
- 2025: improve scheduling, pipes, locks, and performance.
- 2026: add USB, Wayland, shared memory, and desktop compositing.
- 2027: add a graphical desktop, self-hosting, and networking (planned).

## Documentation

`doxygen Doxyfile` generates the HTML docs.
