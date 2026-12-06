# Builds the C kernel: assembles the hand-written .s files (boot/interrupt
# entry/context switch/ring3 entry - genuinely below what inline asm can
# express, see CLAUDE.md), compiles every .c through gcc, links into a
# multiboot1 kernel.elf.
#
# QEMU's `-kernel` multiboot1 loader hard-rejects a 64-bit ELF outright
# ("Cannot load x86-64 image, give a 32bit one.") even though the code
# inside runs in 64-bit long mode - so every object still lands in a
# 32-bit ELF *container* (`as --32` for the hand-written .s files, and for
# the C files: compile to assembly with real x86-64 codegen, prepend
# `.code64`, then assemble that with `as --32` too), exactly like the
# kernel's MiniC-era build already did. Two real wrinkles C introduces
# that MiniC's own simplistic codegen never hit:
#  1. Without `-fPIC`, gcc happily materializes a string/array's absolute
#     address as a 64-bit sign-extended immediate (`movq $label, mem`),
#     needing relocation type R_X86_64_32S - not representable in an
#     ELF32 relocation table, so `as` rejects it outright. `-fPIC` makes
#     gcc use RIP-relative `lea` instead (the same convention MiniC's own
#     codegen always used, for exactly this reason), which assembles fine.
#  2. `-fPIC` alone still routes references to any externally-linkable
#     global (not just local statics) through the GOT (`mov
#     sym@GOTPCREL(%rip), reg`) in case another shared object interposes
#     it - `@GOTPCREL` is an ELF64-only relocation syntax `as --32` can't
#     even parse. `-fvisibility=hidden` tells gcc no symbol here will ever
#     be interposed (true - this is one statically-linked kernel image,
#     never dynamically linked), so it uses a direct RIP-relative
#     reference instead of a GOT indirection.

CC := gcc
AS := as
LD := ld
OBJCOPY := objcopy

# Every generated file - .o/.gen.s/.d, the standalone _linked.elf, and
# each ring3 program's final .bin - lands here, mirroring the source tree
# (build/kernel/drivers/io.o for kernel/drivers/io.c, etc), so `ls` in a
# source directory only ever shows the .c/.h/_blob.s that actually live
# there. Only kernel.elf/minic-os.iso/disk.img (the real deliverables)
# stay at the repo root. Each *_blob.s's `.incbin` reads its .bin straight
# out of build/ via a relative path (see the rules below) - moving where
# a .bin lands means also editing that one line in the matching _blob.s.
BUILD_DIR := build

CFLAGS := -ffreestanding -m64 -mgeneral-regs-only -mno-red-zone \
          -fno-stack-protector -fno-builtin -fPIC -fvisibility=hidden \
          -fcf-protection=none -Wall -Wextra -I.

# -MMD -MP emit a per-file .d listing every header a .c actually included,
# so a header-only change (e.g. adding a struct field) correctly triggers
# a rebuild of every .o that includes it - without this, `%.o: %.c`'s
# bare .c-only prerequisite left stale .o files silently linked next to
# freshly-recompiled ones sharing the SAME struct at a DIFFERENT size, a
# real bug that cost real debugging time to track down (looked exactly
# like a nondeterministic memory-corruption race, since which files were
# stale depended on exactly which .c files a given `make` happened to
# touch first).
# -MT $@ makes the generated rule's target the actual .o Make cares
# about, not the intermediate .gen.s gcc was told to write - otherwise
# the dependency is attached to a file nothing else's prerequisite list
# ever references, and doesn't actually trigger anything.
DEPFLAGS = -MMD -MP -MT $@ -MF $(basename $@).d

ASM_SRCS := kernel/boot/boot.s kernel/isr/interrupts.s kernel/sched/switch.s kernel/syscall/usermode.s kernel/sched/fork_enter_ring3.s kernel/smp/ap_trampoline.s
ASM_OBJS := $(addprefix $(BUILD_DIR)/,$(ASM_SRCS:.s=.o))

C_SRCS := $(patsubst ./%,%,$(shell find . -name '*.c' -not -path './proc/demo/ring3prog/*' -not -path './proc/demo/init/init.c' -not -path './proc/demo/hello_service/hello_service.c' -not -path './proc/services/*' -not -path './proc/apps/desktop_shell/desktop_shell.c' -not -path './proc/apps/terminal/terminal.c' -not -path './proc/apps/file_manager/file_manager.c' -not -path './proc/apps/settings/settings.c' -not -path './proc/apps/device_manager/device_manager.c' -not -path './proc/apps/service_manager/service_manager.c' -not -path './proc/apps/wifi/wifi.c' -not -path './.claude/*' -not -path './tools/*'))
C_OBJS := $(addprefix $(BUILD_DIR)/,$(C_SRCS:.c=.o))

.PHONY: all run iso disk clean sign_exec

all: kernel.elf

# Hand-written assembly -> object, straight through. The static-pattern
# rule's target already carries the build/ prefix; Make recovers the
# matching %.s prerequisite from the bare stem.
$(ASM_OBJS): $(BUILD_DIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(AS) --32 $< -o $@

# C -> a *generated* .gen.s (distinct suffix so it never collides with a
# real hand-written .s file's own name, which would otherwise make a
# stale generated file win over recompiling from source on a later
# `make`) -> object, via the .code64-prepend trick (see header comment).
$(C_OBJS): $(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -S -o $(BUILD_DIR)/$(<:.c=.gen.s) $<
	{ echo ".code64"; cat $(BUILD_DIR)/$(<:.c=.gen.s); } | $(AS) --32 -o $@

-include $(C_OBJS:.o=.d)

# The loaded ring3 "program" is real compiled C, not hand-assembled -
# but spawn_process() (proc/process.c) still just copies one contiguous
# byte range and jumps to its first byte, so the compiled program needs
# its own SEPARATE standalone link (proc/ring3.ld keeps .text/.rodata/
# .data/.bss contiguous, with nothing else's sections in between)
# before it can be objcopy'd into one flat blob and wrapped with the
# g_test_prog_start/g_test_prog_end marker symbols everything downstream
# expects (proc/ring3blob.s). Linking the compiled object straight into
# kernel.elf the way every other .o is would NOT work: `ld` groups every
# input object's .text together, then every .rodata, etc, so this
# program's code and string literals would land far apart in the final
# image, breaking the "one contiguous copyable blob" assumption the
# whole loader depends on. Every intermediate here (.gen.s, _raw.o,
# _linked.elf, and the final .bin, read by .incbin below) goes into
# build/proc/ - nothing generated lands in proc/ itself anymore.
# ring3prog.c used to be 1380 lines, everything in one file - split (same
# reason/shape as gui_toolkit.h/syscall.c/shell.c's own earlier splits)
# into ring3prog.c (entry point + dispatch) plus ring3prog_{security,io,
# gui,ipc}.c (the trigger bodies, grouped by subsystem), sharing
# ring3prog_common.h. Unlike those three, THIS build is not a plain glob
# member of kernel.elf's own many-.c link - it's a separate, standalone
# per-program link (see the comment above) - so splitting the source
# means compiling each piece through the same freestanding pipeline
# individually, then linking all of them together via proc/ring3.ld
# (which already collects sections generically - *(.text.start) from
# whichever one file defines _start, then *(.text) from every input
# object - so link order across these doesn't matter).
RING3PROG_SRCS := proc/demo/ring3prog/ring3prog.c \
                   proc/demo/ring3prog/ring3prog_security.c \
                   proc/demo/ring3prog/ring3prog_io.c \
                   proc/demo/ring3prog/ring3prog_gui.c \
                   proc/demo/ring3prog/ring3prog_ipc.c
RING3PROG_OBJS := $(patsubst proc/demo/ring3prog/%.c,$(BUILD_DIR)/proc/demo/ring3prog/%_raw.o,$(RING3PROG_SRCS))

$(BUILD_DIR)/proc/demo/ring3prog/%_raw.o: proc/demo/ring3prog/%.c proc/demo/ring3prog/ring3prog_common.h
	@mkdir -p $(BUILD_DIR)/proc/demo/ring3prog
	$(CC) $(CFLAGS) -MMD -MP -MT $@ -MF $(BUILD_DIR)/proc/demo/ring3prog/$*.d -S -o $(BUILD_DIR)/proc/demo/ring3prog/$*.gen.s proc/demo/ring3prog/$*.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/demo/ring3prog/$*.gen.s; } | $(AS) --32 -o $@

$(BUILD_DIR)/proc/demo/ring3prog/ring3prog.bin: $(RING3PROG_OBJS) proc/ring3.ld
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/demo/ring3prog/ring3prog_linked.elf $(RING3PROG_OBJS)
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/demo/ring3prog/ring3prog_linked.elf $(BUILD_DIR)/proc/demo/ring3prog/ring3prog.bin

-include $(RING3PROG_OBJS:_raw.o=.d)

# Two more standalone-linked ring3 programs (init, and the trivial
# service it spawns) - same shape as ring3prog.bin above, just two more.
$(BUILD_DIR)/proc/demo/init/init.bin: proc/demo/init/init.c proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/demo/init
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/demo/init/init.bin -MF $(BUILD_DIR)/proc/demo/init/init.d -S -o $(BUILD_DIR)/proc/demo/init/init.gen.s proc/demo/init/init.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/demo/init/init.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/demo/init/init_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/demo/init/init_linked.elf $(BUILD_DIR)/proc/demo/init/init_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/demo/init/init_linked.elf $(BUILD_DIR)/proc/demo/init/init.bin

-include $(BUILD_DIR)/proc/demo/init/init.d

$(BUILD_DIR)/proc/demo/hello_service/hello_service.bin: proc/demo/hello_service/hello_service.c proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/demo/hello_service
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/demo/hello_service/hello_service.bin -MF $(BUILD_DIR)/proc/demo/hello_service/hello_service.d -S -o $(BUILD_DIR)/proc/demo/hello_service/hello_service.gen.s proc/demo/hello_service/hello_service.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/demo/hello_service/hello_service.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/demo/hello_service/hello_service_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/demo/hello_service/hello_service_linked.elf $(BUILD_DIR)/proc/demo/hello_service/hello_service_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/demo/hello_service/hello_service_linked.elf $(BUILD_DIR)/proc/demo/hello_service/hello_service.bin

-include $(BUILD_DIR)/proc/demo/hello_service/hello_service.d


# The desktop shell - same shape again, auto-spawned by kmain.c alongside
# init (not shell-triggered like ring3prog.c's demos).
$(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell.bin: proc/apps/desktop_shell/desktop_shell.c proc/gui_toolkit.h proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/apps/desktop_shell
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell.bin -MF $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell.d -S -o $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell.gen.s proc/apps/desktop_shell/desktop_shell.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell_linked.elf $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell_linked.elf $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell.bin

-include $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell.d

# The terminal emulator - same shape again, auto-spawned by kmain.c
# alongside desktop_shell/init.
$(BUILD_DIR)/proc/apps/terminal/terminal.bin: proc/apps/terminal/terminal.c proc/gui_toolkit.h proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/apps/terminal
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/apps/terminal/terminal.bin -MF $(BUILD_DIR)/proc/apps/terminal/terminal.d -S -o $(BUILD_DIR)/proc/apps/terminal/terminal.gen.s proc/apps/terminal/terminal.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/apps/terminal/terminal.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/apps/terminal/terminal_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/apps/terminal/terminal_linked.elf $(BUILD_DIR)/proc/apps/terminal/terminal_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/apps/terminal/terminal_linked.elf $(BUILD_DIR)/proc/apps/terminal/terminal.bin

-include $(BUILD_DIR)/proc/apps/terminal/terminal.d

# The file manager - same shape again, auto-spawned by kmain.c alongside
# desktop_shell/terminal/init.
$(BUILD_DIR)/proc/apps/file_manager/file_manager.bin: proc/apps/file_manager/file_manager.c proc/gui_toolkit.h proc/ring3.ld kernel/fs/minifs/minifs.h
	@mkdir -p $(BUILD_DIR)/proc/apps/file_manager
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/apps/file_manager/file_manager.bin -MF $(BUILD_DIR)/proc/apps/file_manager/file_manager.d -S -o $(BUILD_DIR)/proc/apps/file_manager/file_manager.gen.s proc/apps/file_manager/file_manager.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/apps/file_manager/file_manager.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/apps/file_manager/file_manager_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/apps/file_manager/file_manager_linked.elf $(BUILD_DIR)/proc/apps/file_manager/file_manager_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/apps/file_manager/file_manager_linked.elf $(BUILD_DIR)/proc/apps/file_manager/file_manager.bin

-include $(BUILD_DIR)/proc/apps/file_manager/file_manager.d

# System Settings - same shape again, auto-spawned by kmain.c alongside
# desktop_shell/terminal/file_manager/init.
$(BUILD_DIR)/proc/apps/settings/settings.bin: proc/apps/settings/settings.c proc/gui_toolkit.h proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/apps/settings
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/apps/settings/settings.bin -MF $(BUILD_DIR)/proc/apps/settings/settings.d -S -o $(BUILD_DIR)/proc/apps/settings/settings.gen.s proc/apps/settings/settings.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/apps/settings/settings.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/apps/settings/settings_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/apps/settings/settings_linked.elf $(BUILD_DIR)/proc/apps/settings/settings_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/apps/settings/settings_linked.elf $(BUILD_DIR)/proc/apps/settings/settings.bin

-include $(BUILD_DIR)/proc/apps/settings/settings.d

# Device Manager / Service Manager GUI apps - same shape again, launched
# on demand via syscall 41 (desktop_shell.c's MENU dropdown), not
# auto-spawned at boot.
$(BUILD_DIR)/proc/apps/device_manager/device_manager.bin: proc/apps/device_manager/device_manager.c proc/gui_toolkit.h proc/ring3.ld kernel/drivers/device_manager/device_manager.h
	@mkdir -p $(BUILD_DIR)/proc/apps/device_manager
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/apps/device_manager/device_manager.bin -MF $(BUILD_DIR)/proc/apps/device_manager/device_manager.d -S -o $(BUILD_DIR)/proc/apps/device_manager/device_manager.gen.s proc/apps/device_manager/device_manager.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/apps/device_manager/device_manager.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/apps/device_manager/device_manager_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/apps/device_manager/device_manager_linked.elf $(BUILD_DIR)/proc/apps/device_manager/device_manager_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/apps/device_manager/device_manager_linked.elf $(BUILD_DIR)/proc/apps/device_manager/device_manager.bin

-include $(BUILD_DIR)/proc/apps/device_manager/device_manager.d

$(BUILD_DIR)/proc/apps/service_manager/service_manager.bin: proc/apps/service_manager/service_manager.c proc/gui_toolkit.h proc/ring3.ld kernel/services/service_manager.h
	@mkdir -p $(BUILD_DIR)/proc/apps/service_manager
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/apps/service_manager/service_manager.bin -MF $(BUILD_DIR)/proc/apps/service_manager/service_manager.d -S -o $(BUILD_DIR)/proc/apps/service_manager/service_manager.gen.s proc/apps/service_manager/service_manager.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/apps/service_manager/service_manager.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/apps/service_manager/service_manager_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/apps/service_manager/service_manager_linked.elf $(BUILD_DIR)/proc/apps/service_manager/service_manager_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/apps/service_manager/service_manager_linked.elf $(BUILD_DIR)/proc/apps/service_manager/service_manager.bin

-include $(BUILD_DIR)/proc/apps/service_manager/service_manager.d

# WiFi connect GUI - same shape again, launched on demand via syscall
# 41 app_id 5 (desktop_shell.c's MENU dropdown), not auto-spawned at
# boot (real-hardware driver arc item 5/5, Phase 8).
$(BUILD_DIR)/proc/apps/wifi/wifi.bin: proc/apps/wifi/wifi.c proc/gui_toolkit.h proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/apps/wifi
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/apps/wifi/wifi.bin -MF $(BUILD_DIR)/proc/apps/wifi/wifi.d -S -o $(BUILD_DIR)/proc/apps/wifi/wifi.gen.s proc/apps/wifi/wifi.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/apps/wifi/wifi.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/apps/wifi/wifi_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/apps/wifi/wifi_linked.elf $(BUILD_DIR)/proc/apps/wifi/wifi_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents \
		$(BUILD_DIR)/proc/apps/wifi/wifi_linked.elf $(BUILD_DIR)/proc/apps/wifi/wifi.bin

-include $(BUILD_DIR)/proc/apps/wifi/wifi.d

# `.incbin` in each *_blob.s resolves relative to the assembler's own
# working directory, not the .s file's location - `cd` into that
# program's own leaf folder first, matching the MiniC-era build's own
# convention. `../../../$@` (one more `../` than when each program sat
# directly in proc/apps or proc/demo) still lands the output back in
# build/proc/... since $@ already carries that full prefix.
$(BUILD_DIR)/proc/demo/ring3prog/ring3blob.o: proc/demo/ring3prog/ring3blob.s $(BUILD_DIR)/proc/demo/ring3prog/ring3prog.bin
	@mkdir -p $(BUILD_DIR)/proc/demo/ring3prog
	cd proc/demo/ring3prog && $(AS) --32 ring3blob.s -o ../../../$@

$(BUILD_DIR)/proc/demo/init/init_blob.o: proc/demo/init/init_blob.s $(BUILD_DIR)/proc/demo/init/init.bin
	@mkdir -p $(BUILD_DIR)/proc/demo/init
	cd proc/demo/init && $(AS) --32 init_blob.s -o ../../../$@

$(BUILD_DIR)/proc/demo/hello_service/hello_service_blob.o: proc/demo/hello_service/hello_service_blob.s $(BUILD_DIR)/proc/demo/hello_service/hello_service.bin
	@mkdir -p $(BUILD_DIR)/proc/demo/hello_service
	cd proc/demo/hello_service && $(AS) --32 hello_service_blob.s -o ../../../$@

$(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell_blob.o: proc/apps/desktop_shell/desktop_shell_blob.s $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell.bin
	@mkdir -p $(BUILD_DIR)/proc/apps/desktop_shell
	cd proc/apps/desktop_shell && $(AS) --32 desktop_shell_blob.s -o ../../../$@

$(BUILD_DIR)/proc/apps/terminal/terminal_blob.o: proc/apps/terminal/terminal_blob.s $(BUILD_DIR)/proc/apps/terminal/terminal.bin
	@mkdir -p $(BUILD_DIR)/proc/apps/terminal
	cd proc/apps/terminal && $(AS) --32 terminal_blob.s -o ../../../$@

$(BUILD_DIR)/proc/apps/file_manager/file_manager_blob.o: proc/apps/file_manager/file_manager_blob.s $(BUILD_DIR)/proc/apps/file_manager/file_manager.bin
	@mkdir -p $(BUILD_DIR)/proc/apps/file_manager
	cd proc/apps/file_manager && $(AS) --32 file_manager_blob.s -o ../../../$@

$(BUILD_DIR)/proc/apps/settings/settings_blob.o: proc/apps/settings/settings_blob.s $(BUILD_DIR)/proc/apps/settings/settings.bin
	@mkdir -p $(BUILD_DIR)/proc/apps/settings
	cd proc/apps/settings && $(AS) --32 settings_blob.s -o ../../../$@

$(BUILD_DIR)/proc/apps/device_manager/device_manager_blob.o: proc/apps/device_manager/device_manager_blob.s $(BUILD_DIR)/proc/apps/device_manager/device_manager.bin
	@mkdir -p $(BUILD_DIR)/proc/apps/device_manager
	cd proc/apps/device_manager && $(AS) --32 device_manager_blob.s -o ../../../$@

$(BUILD_DIR)/proc/apps/service_manager/service_manager_blob.o: proc/apps/service_manager/service_manager_blob.s $(BUILD_DIR)/proc/apps/service_manager/service_manager.bin
	@mkdir -p $(BUILD_DIR)/proc/apps/service_manager
	cd proc/apps/service_manager && $(AS) --32 service_manager_blob.s -o ../../../$@

$(BUILD_DIR)/proc/apps/wifi/wifi_blob.o: proc/apps/wifi/wifi_blob.s $(BUILD_DIR)/proc/apps/wifi/wifi.bin
	@mkdir -p $(BUILD_DIR)/proc/apps/wifi
	cd proc/apps/wifi && $(AS) --32 wifi_blob.s -o ../../../$@

# These three `.incbin` a real, committed binary asset directly (assets/*.png)
# instead of a build/-generated .bin - the source is the PNG file itself, not
# something the ring3-program sub-pipeline produces, so the prerequisite is
# that asset path rather than another rule's output.
$(BUILD_DIR)/kernel/gfx/png/cursor_blob.o: kernel/gfx/png/cursor_blob.s assets/cursor.png
	@mkdir -p $(BUILD_DIR)/kernel/gfx/png
	cd kernel/gfx/png && $(AS) --32 cursor_blob.s -o ../../../$@

$(BUILD_DIR)/kernel/gfx/png/png_test_stored_blob.o: kernel/gfx/png/png_test_stored_blob.s assets/png_test_stored.png
	@mkdir -p $(BUILD_DIR)/kernel/gfx/png
	cd kernel/gfx/png && $(AS) --32 png_test_stored_blob.s -o ../../../$@

$(BUILD_DIR)/kernel/gfx/png/png_test_huffman_blob.o: kernel/gfx/png/png_test_huffman_blob.s assets/png_test_huffman.png
	@mkdir -p $(BUILD_DIR)/kernel/gfx/png
	cd kernel/gfx/png && $(AS) --32 png_test_huffman_blob.s -o ../../../$@

$(BUILD_DIR)/kernel/gfx/png/wallpaper_blob.o: kernel/gfx/png/wallpaper_blob.s assets/wallpaper.png
	@mkdir -p $(BUILD_DIR)/kernel/gfx/png
	cd kernel/gfx/png && $(AS) --32 wallpaper_blob.s -o ../../../$@

$(BUILD_DIR)/kernel/gfx/ttf/font_blob.o: kernel/gfx/ttf/font_blob.s assets/fonts/DejaVuSans.ttf
	@mkdir -p $(BUILD_DIR)/kernel/gfx/ttf
	cd kernel/gfx/ttf && $(AS) --32 font_blob.s -o ../../../$@

PNG_ASSET_BLOBS := $(BUILD_DIR)/kernel/gfx/ttf/font_blob.o $(BUILD_DIR)/kernel/gfx/png/cursor_blob.o $(BUILD_DIR)/kernel/gfx/png/png_test_stored_blob.o $(BUILD_DIR)/kernel/gfx/png/png_test_huffman_blob.o $(BUILD_DIR)/kernel/gfx/png/wallpaper_blob.o

# Real vendor firmware blob for the RTL8852BE WiFi chip - the one,
# narrow, documented exception to this project's hand-written-only rule
# (CLAUDE.md, 2026-09-14). Same .incbin-a-committed-asset shape as the
# PNG blobs above, not build/-generated.
$(BUILD_DIR)/kernel/net/rtw89/rtw89_fw_blob.o: kernel/net/rtw89/rtw89_fw_blob.s assets/rtw8852b_fw.bin
	@mkdir -p $(BUILD_DIR)/kernel/net/rtw89
	cd kernel/net/rtw89 && $(AS) --32 rtw89_fw_blob.s -o ../../../$@

# Faza I point 11: the system services (proc/services/<name>/
# <name>_service.c) - each one the same standalone link + flat blob +
# .incbin wrapper as every program above, generated from one template
# instead of another copy of the same nine lines per service.
SERVICE_NAMES := log time net

define SERVICE_RULES
$(BUILD_DIR)/proc/services/$(1)/$(1)_service.bin: proc/services/$(1)/$(1)_service.c proc/gui_toolkit.h proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/services/$(1)
	$(CC) $(CFLAGS) -MMD -MP -MT $$@ -MF $(BUILD_DIR)/proc/services/$(1)/$(1)_service.d -S -o $(BUILD_DIR)/proc/services/$(1)/$(1)_service.gen.s $$<
	{ echo ".code64"; cat $(BUILD_DIR)/proc/services/$(1)/$(1)_service.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/services/$(1)/$(1)_service_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/services/$(1)/$(1)_service_linked.elf $(BUILD_DIR)/proc/services/$(1)/$(1)_service_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents $(BUILD_DIR)/proc/services/$(1)/$(1)_service_linked.elf $$@

$(BUILD_DIR)/proc/services/$(1)/$(1)_service_blob.o: proc/services/$(1)/$(1)_service_blob.s $(BUILD_DIR)/proc/services/$(1)/$(1)_service.bin
	cd proc/services/$(1) && $(AS) --32 $(1)_service_blob.s -o ../../../$$@

-include $(BUILD_DIR)/proc/services/$(1)/$(1)_service.d
endef

$(foreach s,$(SERVICE_NAMES),$(eval $(call SERVICE_RULES,$(s))))
SERVICE_BLOBS := $(foreach s,$(SERVICE_NAMES),$(BUILD_DIR)/proc/services/$(s)/$(s)_service_blob.o)

kernel.elf: $(ASM_OBJS) $(C_OBJS) $(BUILD_DIR)/proc/demo/ring3prog/ring3blob.o $(BUILD_DIR)/proc/demo/init/init_blob.o $(BUILD_DIR)/proc/demo/hello_service/hello_service_blob.o $(SERVICE_BLOBS) $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell_blob.o $(BUILD_DIR)/proc/apps/terminal/terminal_blob.o $(BUILD_DIR)/proc/apps/file_manager/file_manager_blob.o $(BUILD_DIR)/proc/apps/settings/settings_blob.o $(BUILD_DIR)/proc/apps/device_manager/device_manager_blob.o $(BUILD_DIR)/proc/apps/service_manager/service_manager_blob.o $(BUILD_DIR)/proc/apps/wifi/wifi_blob.o $(PNG_ASSET_BLOBS) $(BUILD_DIR)/kernel/net/rtw89/rtw89_fw_blob.o
	$(LD) -m elf_i386 -T kernel/boot/linker.ld -o $@ $(ASM_OBJS) $(C_OBJS) $(BUILD_DIR)/proc/demo/ring3prog/ring3blob.o $(BUILD_DIR)/proc/demo/init/init_blob.o $(BUILD_DIR)/proc/demo/hello_service/hello_service_blob.o $(SERVICE_BLOBS) $(BUILD_DIR)/proc/apps/desktop_shell/desktop_shell_blob.o $(BUILD_DIR)/proc/apps/terminal/terminal_blob.o $(BUILD_DIR)/proc/apps/file_manager/file_manager_blob.o $(BUILD_DIR)/proc/apps/settings/settings_blob.o $(BUILD_DIR)/proc/apps/device_manager/device_manager_blob.o $(BUILD_DIR)/proc/apps/service_manager/service_manager_blob.o $(BUILD_DIR)/proc/apps/wifi/wifi_blob.o $(PNG_ASSET_BLOBS) $(BUILD_DIR)/kernel/net/rtw89/rtw89_fw_blob.o
	@echo "built kernel.elf"

disk.img:
	dd if=/dev/zero of=disk.img bs=512 count=2048 status=none
	printf 'ATA PIO driver test signature sector' | \
		dd of=disk.img bs=512 seek=1 conv=notrunc status=none
	# Pre-formatted MiniFS superblock at LBA 500 (kernel/fs/minifs/minifs.c's
	# layout: magic "MFS1", file_count 0, next_free_lba 502 = 0x1F6, all
	# little-endian); LBA 501 (root directory) is already zero = empty. Same
	# bytes the shell's `mkfs` writes - without them the kernel's allocator
	# refuses every write to an unformatted disk.
	printf 'MFS1\000\000\000\000\366\001\000\000' | \
		dd of=disk.img bs=512 seek=500 conv=notrunc status=none

# Faza I point 6, item 15: a real, separate FAT32 volume (kernel/fs/fat32,
# drive 1 = slave on the primary IDE channel) - created and seeded with
# the host's own mkfs.vfat/mtools (already a documented project
# dependency for the ISO build), so this kernel's own 100% hand-written
# driver proves genuine interop reading a filesystem it didn't create.
# 64MB - comfortably above the ~33MB floor below which mkfs.vfat silently
# downgrades to FAT16 instead of honoring -F 32.
FAT32_SEED_DIR := $(BUILD_DIR)/fat32_seed

fat32.img:
	dd if=/dev/zero of=fat32.img bs=1M count=64 status=none
	mkfs.vfat -F 32 -n MINICFAT fat32.img >/dev/null
	@mkdir -p $(FAT32_SEED_DIR)
	printf 'hello from a real FAT32 volume, created by mkfs.vfat/mtools' > $(FAT32_SEED_DIR)/hello.txt
	mmd -i fat32.img ::testdir
	mcopy -i fat32.img $(FAT32_SEED_DIR)/hello.txt ::hello.txt

# Faza I point 6: a real ext2 volume for kernel/fs/ext2 (ATA drive 2 =
# secondary master), made and seeded by the host's own mke2fs (e2fsprogs)
# - the kernel's hand-written driver reads a filesystem it didn't create,
# and `e2fsck -fn ext2.img` afterwards checks what it wrote.
#   16MB, 1K blocks = 2 block groups; big.txt (25000 x 12-byte
#   "line NNNNNN" lines = 300000 bytes) needs double-indirect blocks.
EXT2_SEED_DIR := $(BUILD_DIR)/ext2_seed

ext2.img:
	rm -rf $(EXT2_SEED_DIR)
	@mkdir -p $(EXT2_SEED_DIR)/docs
	printf 'hello from a real ext2 volume, created by mke2fs' > $(EXT2_SEED_DIR)/hello.txt
	printf 'nested file in docs/' > $(EXT2_SEED_DIR)/docs/readme.txt
	seq -f 'line %06g' 1 25000 > $(EXT2_SEED_DIR)/big.txt
	printf 'long name' > $(EXT2_SEED_DIR)/a-rather-long-file-name.txt
	rm -f ext2.img
	mke2fs -q -t ext2 -b 1024 -L MINICEXT2 -E root_owner=0:0 -d $(EXT2_SEED_DIR) ext2.img 16M

.PHONY: disk fat32disk ext2disk
disk:
	rm -f disk.img fat32.img ext2.img
	$(MAKE) disk.img fat32.img ext2.img
	@echo "built disk.img, fat32.img and ext2.img"

ext2disk:
	rm -f ext2.img
	$(MAKE) ext2.img
	@echo "built ext2.img"

fat32disk:
	rm -f fat32.img
	$(MAKE) fat32.img
	@echo "built fat32.img"

run: kernel.elf disk.img fat32.img ext2.img
	qemu-system-x86_64 -kernel kernel.elf -display curses \
		-drive file=disk.img,format=raw,if=ide,index=0 \
		-drive file=fat32.img,format=raw,if=ide,index=1 \
		-drive file=ext2.img,format=raw,if=ide,index=2

iso: kernel.elf
	cp kernel.elf iso/boot/kernel.elf
	grub-mkrescue -o minic-os.iso iso
	@echo "built minic-os.iso"

# Faza I point 14, item 17: host-side signing tool. Plain gcc/libc build
# (NOT the freestanding -m64/-mgeneral-regs-only/-fPIC pipeline every
# other rule in this file uses) - it links the exact same
# kernel/security/{hash,exec_sign} sources the kernel itself compiles
# freestanding, so the host tool and the kernel's own verifier are
# provably the same code, never a hand-duplicated copy.
sign_exec: build/tools/sign_exec

build/tools/sign_exec: tools/sign_exec.c \
                        kernel/security/exec_sign/exec_sign.c kernel/security/exec_sign/exec_sign.h \
                        kernel/security/exec_sign/signing_key.h \
                        kernel/security/hash/sha256.c kernel/security/hash/hmac_sha256.c \
                        kernel/security/manifest/manifest.c kernel/security/manifest/manifest.h
	@mkdir -p build/tools
	gcc -O2 -Wall -Wextra -I. -o build/tools/sign_exec \
		tools/sign_exec.c kernel/security/exec_sign/exec_sign.c \
		kernel/security/hash/sha256.c kernel/security/hash/hmac_sha256.c \
		kernel/security/manifest/manifest.c
	@echo "built build/tools/sign_exec"

clean:
	rm -rf $(BUILD_DIR)
	rm -f kernel.elf minic-os.iso disk.img fat32.img
