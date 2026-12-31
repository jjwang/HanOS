# Do not apply built-in suffix rules to third-party sources.
MAKEFLAGS += -r
.DEFAULT_GOAL := all

CC       := x86_64-elf-gcc
LD       := $(CC)
AS       := $(CC)
NASM     := nasm

AS_FLAGS := -I . -flto
ASM_FLAGS:= -f elf64 -I.

INDENT   := indent -kr -i4 -nut

# musl provides the C library. The HanOS syscall and keycode runtime lives in
# userspace/runtime and links next to musl. The source and build output stay in
# 3rdparty/build; the HanOS port files stay in 3rdparty/musl.
MUSL       := ../3rdparty/build/musl
MUSL_HANOS := ../3rdparty/musl
MUSL_LIB   := $(MUSL)/lib
MUSL_CRT1  := $(MUSL)/obj/crt/crt1.o
MUSL_CRTI  := $(MUSL)/obj/crt/x86_64/crti.o
MUSL_CRTN  := $(MUSL)/obj/crt/x86_64/crtn.o

# libvterm: the VT emulator behind the console server. The source and objects
# live in 3rdparty/build.
VTERM_BUILD := ../3rdparty/build/libvterm
VTERM_STAMP := $(VTERM_BUILD)/.fetched
VTERM_NAMES := encoding keyboard mouse parser pen screen state unicode vterm
VTERM_C     := $(addprefix $(VTERM_BUILD)/src/,$(addsuffix .c,$(VTERM_NAMES)))
VTERM_OBJS  := $(VTERM_C:.c=.o)

# The .tbl files arrive with the downloaded tarball. Keep make from deleting
# them as intermediate files after generating the .inc tables.
VTERM_TABLES := $(VTERM_BUILD)/src/encoding/uk.tbl \
                $(VTERM_BUILD)/src/encoding/DECdrawing.tbl
.SECONDARY: $(VTERM_TABLES)

LC_FLAGS :=                 \
	-std=gnu11              \
	-nostdinc               \
	-I$(MUSL)/arch/x86_64   \
	-I$(MUSL)/arch/generic  \
	-I$(MUSL)/obj/include   \
	-I$(MUSL)/include       \
	-I. -Iinclude -I.. -I../include                \
	-I$(VTERM_BUILD)/include -I$(VTERM_BUILD)      \
	-ffreestanding          \
	-fno-pic                \
	-fno-omit-frame-pointer \
	-mgeneral-regs-only     \
	-mno-red-zone           \
	-Wno-cast-function-type \
	-O2 -mcmodel=large

LD_FLAGS :=                 \
	-no-pie                 \
	-nostdlib               \
	-Wl,--build-id=none     \
	-Wl,-z,max-page-size=0x2000 \
	-T$(MUSL_HANOS)/linker.ld \
	-O2 -mcmodel=large

STRIP := x86_64-elf-strip

LIB_FILES :=

C_FILES   := $(shell find ./ -type f,l -name '*.c' ! -name '_help.c' ! -path './runtime/*' ! -path './compositor/*')
H_FILES   := $(shell find ./ -type f,l -name '*.h')
C_OBJS    := $(C_FILES:.c=.o)
C_DEPS    := $(C_FILES:.c=.d)

RUNTIME_FILES := runtime/sysfunc.c runtime/keycode.c runtime/block.c runtime/sha256.c runtime/passwd.c runtime/ustar.c
RUNTIME_OBJS  := $(patsubst %.c, %.u.o, ${RUNTIME_FILES})
RUNTIME_DEPS  := $(patsubst %.c, %.u.d, ${RUNTIME_FILES})

ASM_FILES := $(shell find ./ -type f,l -name '*.asm')
ASM_OBJS  := $(ASM_FILES:.asm=.o)

HONOS_RT  := $(RUNTIME_OBJS)

SERVERS   := servers/block servers/ext2 servers/epoll servers/event servers/fat32 servers/input servers/memfd servers/misc servers/mm servers/net servers/pipe servers/process servers/signalfd servers/tty servers/vfs
BINS      := bin/cat bin/echo bin/hansh bin/help bin/init bin/ls bin/pwd bin/rm bin/wc bin/edit bin/free bin/mem bin/df bin/osbench bin/gcc bin/g++ bin/c++ bin/login bin/passwd
CELF      := $(SERVERS) $(BINS)

# The console server links libvterm, so it builds through its own rule.
BASEFONTS := ../3rdparty/build/ports/base-fonts
BASEFONTS_LIB := $(BASEFONTS)/lib/libfreetype.a
LC_FLAGS += -DCONSOLE_FT -I$(BASEFONTS)/include -I$(BASEFONTS)/include/freetype2
CONSOLE_FT_LIBS := $(BASEFONTS)/lib/libfreetype.a $(BASEFONTS)/lib/libpng.a $(BASEFONTS)/lib/libz.a

$(BASEFONTS_LIB): ../3rdparty/ports/build-fonts-large.sh | $(MUSL_LIB)/libc.a
	../3rdparty/ports/build-fonts-large.sh

CONSOLE   := servers/console

# The GPU server links the Intel display driver.
GPU       := servers/gpu

# Applications that live on the ext2 data partition, not in the initrd image.
DISK_APPS := games/tetris games/2048 games/snake

.PHONY: clean all musl

all: $(MUSL_LIB)/libc.a $(C_OBJS) $(ASM_OBJS) $(RUNTIME_OBJS) $(CELF) $(CONSOLE) $(GPU) $(DISK_APPS)
	mkdir -p ../initrd/bin ../initrd/sbin
	cp $(BINS) ../initrd/bin
	cp $(SERVERS) $(CONSOLE) $(GPU) ../initrd/sbin

musl: $(MUSL_LIB)/libc.a

# Rebuild musl only when a port input changes, not for README edits.
MUSL_INPUTS := $(MUSL_HANOS)/build.sh $(MUSL_HANOS)/syscall_arch.h $(MUSL_HANOS)/__set_thread_area.s

$(MUSL_LIB)/libc.a: $(MUSL_INPUTS)
	$(MUSL_HANOS)/build.sh

$(MUSL_CRT1) $(MUSL_CRTI) $(MUSL_CRTN): $(MUSL_LIB)/libc.a

indent: $(C_FILES) $(H_FILES)
	@for file in $(C_FILES); do \
		$(INDENT) $$file;       \
		rm -f $${file}~;        \
	done
	@for file in $(H_FILES); do \
		$(INDENT) $$file;       \
		rm -f $${file}~;        \
	done

_help.c: $(C_FILES) genhelp
	@./genhelp

_help.o: _help.c
	$(CC) $(LC_FLAGS) -c $< -o $@

-include $(C_DEPS)
$(C_OBJS) $(RUNTIME_OBJS) $(VTERM_OBJS) _help.o: | $(MUSL_LIB)/libc.a
servers/console.o: | $(VTERM_STAMP) $(BASEFONTS_LIB)
$(C_OBJS): %.o: %.c
	@echo Compiling $^ ...
	$(CC) -MM $(LC_FLAGS) -MT $@ -MF $(patsubst %.o, %.d, $@) $<
	$(CC) $(LC_FLAGS) -c $< -o $@

-include $(RUNTIME_DEPS)
$(RUNTIME_OBJS): %.u.o: %.c
	@echo Compiling $^ ...
	$(CC) -MM $(LC_FLAGS) -MT $@ -MF $(patsubst %.u.o, %.u.d, $@) $<
	$(CC) $(LC_FLAGS) -c $< -o $@

$(ASM_OBJS): %.o: %.asm
	@echo Compiling $^ ...
	@$(NASM) $(ASM_FLAGS) $< -o $@

$(VTERM_STAMP):
	@set -e; \
	tmp=$$(mktemp); \
	trap 'rm -f $$tmp' EXIT; \
	ok=0; \
	for attempt in 1 2 3 4 5; do \
		if curl -fL --retry 5 --retry-delay 2 --retry-connrefused \
			-o $$tmp https://github.com/neovim/libvterm/archive/refs/tags/v0.3.3.tar.gz; then \
			ok=1; break; \
		fi; \
		sleep $$((attempt * 2)); \
	done; \
	[ $$ok -eq 1 ]; \
	tar -tzf $$tmp >/dev/null; \
	rm -rf $(VTERM_BUILD); \
	mkdir -p $(VTERM_BUILD); \
	tar -xzf $$tmp -C $(VTERM_BUILD) --strip-components=1; \
	test -f $(VTERM_BUILD)/src/encoding/uk.tbl; \
	test -f $(VTERM_BUILD)/src/encoding/DECdrawing.tbl; \
	test -f $(VTERM_BUILD)/tbl2inc_c.pl; \
	touch $@

$(VTERM_BUILD)/include/%.h: $(VTERM_STAMP)
	@test -f $@

$(VTERM_BUILD)/src/%.c: $(VTERM_STAMP)
	@test -f $@

$(VTERM_OBJS): $(VTERM_BUILD)/src/%.o: $(VTERM_BUILD)/src/%.c
	@mkdir -p $(dir $@)
	@echo Compiling $< ...
	$(CC) $(LC_FLAGS) -c $< -o $@

# The encoding tables are generated from the .tbl files at build time.
$(VTERM_BUILD)/src/encoding/%.tbl: $(VTERM_STAMP)
	@test -f $@

$(VTERM_BUILD)/src/encoding/%.inc: $(VTERM_BUILD)/src/encoding/%.tbl
	@mkdir -p $(dir $@)
	@perl -CSD $(VTERM_BUILD)/tbl2inc_c.pl $< > $@

$(VTERM_BUILD)/src/encoding.o: $(VTERM_BUILD)/src/encoding/uk.inc \
	$(VTERM_BUILD)/src/encoding/DECdrawing.inc

$(CELF): %: %.o $(HONOS_RT) _help.o $(MUSL_CRT1)
	$(LD) $(LD_FLAGS) \
		$(MUSL_CRT1) $(MUSL_CRTI) $< $(HONOS_RT) _help.o \
		-L$(MUSL_LIB) -lc -lgcc $(MUSL_CRTN) -o $@
	$(STRIP) --strip-unneeded $@

servers/gpu: servers/gpu.o servers/gpu_cursor.o $(HONOS_RT) _help.o $(MUSL_CRT1)
	$(LD) $(LD_FLAGS) \
		$(MUSL_CRT1) $(MUSL_CRTI) servers/gpu.o servers/gpu_cursor.o \
		$(HONOS_RT) _help.o \
		-L$(MUSL_LIB) -lc -lgcc $(MUSL_CRTN) -o $@
	$(STRIP) --strip-unneeded $@

# The console server renders through libvterm, so it links those objects too.
servers/console: servers/console.o $(VTERM_OBJS) $(HONOS_RT) _help.o $(MUSL_CRT1) | $(BASEFONTS_LIB)
	$(LD) $(LD_FLAGS) \
		$(MUSL_CRT1) $(MUSL_CRTI) $< $(VTERM_OBJS) $(HONOS_RT) _help.o \
		$(CONSOLE_FT_LIBS) \
		-L$(MUSL_LIB) -lc -lgcc $(MUSL_CRTN) -o $@
	$(STRIP) --strip-unneeded $@

$(DISK_APPS): %: %.o games/common.o $(HONOS_RT) _help.o $(MUSL_CRT1)
	$(LD) $(LD_FLAGS) \
		$(MUSL_CRT1) $(MUSL_CRTI) $< games/common.o $(HONOS_RT) _help.o \
		-L$(MUSL_LIB) -lc -lgcc $(MUSL_CRTN) -o $@
	$(STRIP) --strip-unneeded $@

clean:
	rm -f $(C_OBJS) $(C_DEPS) $(RUNTIME_OBJS) $(RUNTIME_DEPS) $(ASM_OBJS) $(CELF) $(CONSOLE) $(GPU) $(DISK_APPS) $(VTERM_OBJS) sh.sym
	rm -f $(VTERM_BUILD)/src/encoding/uk.inc $(VTERM_BUILD)/src/encoding/DECdrawing.inc
	rm -rf ../initrd/bin/* ../initrd/sbin/* _help.c _help.o
