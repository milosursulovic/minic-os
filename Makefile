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

C_SRCS := $(patsubst ./%,%,$(shell find . -name '*.c' -not -path './proc/demo/ring3prog/*' -not -path './proc/demo/init/init.c' -not -path './proc/demo/hello_service/hello_service.c' -not -path './proc/demo/ustack_test/ustack_test.c' -not -path './proc/demo/fpu_test/*' -not -path './proc/demo/rng_test/*' -not -path './proc/demo/wp_test/*' -not -path './proc/demo/crypto_test/*' -not -path './proc/demo/tls_test/*' -not -path './proc/demo/net_test/*' -not -path './proc/demo/gfx_test/*' -not -path './proc/demo/app_test/*' -not -path './proc/demo/browser_test/*' -not -path './proc/lib/*' -not -path './proc/services/*' -not -path './proc/apps/*' -not -path './proc/packages/*' -not -path './proc/runtime/*' -not -path './.claude/*' -not -path './tools/*'))
# Shared with ring3 (P8: one source, never a copy): the crypto and TLS
# libraries (kernel/net/tls/ktls.c's https), inflate, PNG, TrueType and HTTP (kernel/net/http)
# (kernel/gfx/png, kernel/gfx/ttf), built a second time through the kernel pipeline - at -O2, since
# they are pure integer code and -O0 makes a certificate chain check slow
# - plus runtime.c's memcpy/memset, which gcc calls for their big struct
# copies.
KERNEL_SHARED_SRCS := $(wildcard proc/lib/crypto/*.c) $(wildcard proc/lib/tls/*.c) \
                      $(wildcard proc/lib/inflate/*.c) $(wildcard proc/lib/png/*.c) $(wildcard proc/lib/ttf/*.c) \
                      $(wildcard proc/lib/http/*.c)
# gfx_check.c is shared too: the kernel half of the P8 comparison (shell gfxtest).
C_SRCS += $(KERNEL_SHARED_SRCS) proc/runtime/runtime.c proc/demo/gfx_test/gfx_check.c
C_OBJS := $(addprefix $(BUILD_DIR)/,$(C_SRCS:.c=.o))
$(addprefix $(BUILD_DIR)/,$(KERNEL_SHARED_SRCS:.c=.o)): CFLAGS += -O2

.PHONY: all run iso disk clean sign_exec packages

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

# The shell's `ustacktest` program (growable user stacks), same shape.
$(BUILD_DIR)/proc/demo/ustack_test/ustack_test.bin: proc/demo/ustack_test/ustack_test.c proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/demo/ustack_test
	$(CC) $(CFLAGS) -MMD -MP -MT $(BUILD_DIR)/proc/demo/ustack_test/ustack_test.bin -MF $(BUILD_DIR)/proc/demo/ustack_test/ustack_test.d -S -o $(BUILD_DIR)/proc/demo/ustack_test/ustack_test.gen.s proc/demo/ustack_test/ustack_test.c
	{ echo ".code64"; cat $(BUILD_DIR)/proc/demo/ustack_test/ustack_test.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/demo/ustack_test/ustack_test_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/demo/ustack_test/ustack_test_linked.elf $(BUILD_DIR)/proc/demo/ustack_test/ustack_test_raw.o
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents 		$(BUILD_DIR)/proc/demo/ustack_test/ustack_test_linked.elf $(BUILD_DIR)/proc/demo/ustack_test/ustack_test.bin

-include $(BUILD_DIR)/proc/demo/ustack_test/ustack_test.d


# Optimised ring3 programs (GUI apps and packages). Every .c file in an
# app's own folder is compiled on its own through the same freestanding
# .code64 pipeline as the kernel, at -O2 (the kernel itself stays -O0),
# and the objects are linked together with proc/runtime/runtime.c's
# memcpy/memset/memmove/memcmp - gcc may emit calls to those for big
# struct copies or zero-initialisations even with -ffreestanding.
# -fno-strict-aliasing: apps reinterpret byte buffers (file formats,
# pixels, packets) through wider pointer types all over the place.
# -fno-asynchronous-unwind-tables: nothing in ring3 unwinds, so .eh_frame
# would only be dead weight inside the loaded image.
# No -mgeneral-regs-only: ring3 code has real x87/SSE (double, float),
# saved and restored per task by kernel/sched/fpu.c. The kernel itself
# keeps the flag - it must never touch those registers.
# -fno-tree-slp-vectorize: with SSE available, SLP merges neighbouring
# stores - including two function pointers into one struct - into a single
# 16-byte load from a constant holding their absolute addresses
# (.data.rel.ro). The image has no relocations (and as --32 can't even
# encode a 64-bit one), so such a constant can't exist here.
USER_CFLAGS := $(filter-out -mgeneral-regs-only,$(CFLAGS)) -O2 -fno-strict-aliasing -fno-asynchronous-unwind-tables -fno-tree-slp-vectorize

# --orphan-handling=error turns any section proc/ring3.ld doesn't place
# into a link failure instead of ld silently parking it after .bss -
# notably .data.rel*, which would mean an absolute pointer baked in for
# base 0 that the ASLR'd load address (kernel/lib/rand.h) makes wrong.
USER_LDFLAGS := -m elf_i386 -T proc/ring3.ld --orphan-handling=error

$(BUILD_DIR)/user/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(DEPFLAGS) -S -o $(basename $@).gen.s $<
	{ echo ".code64"; cat $(basename $@).gen.s; } | $(AS) --32 -o $@

USER_RUNTIME_OBJ := $(BUILD_DIR)/user/proc/runtime/runtime.o

# The runtime is the one file that must not have its own loops turned
# into calls to itself.
$(USER_RUNTIME_OBJ): USER_CFLAGS += -fno-tree-loop-distribute-patterns
# Layout arithmetic on absurd lengths may overflow (Blink saturates its
# LayoutUnits): wrapping is defined here and only gives wrong geometry -
# paint clips everything it touches.
$(BUILD_DIR)/user/proc/apps/browser/layout/%.o: USER_CFLAGS += -fwrapv

-include $(shell find $(BUILD_DIR)/user -name '*.d' 2>/dev/null)

# Shell test programs built like the apps (-O2, x87/SSE, runtime):
# proc/demo/<name>/<name>.c, wrapped by <name>_blob.s - `fputest`
# (userland FPU state), `rngtest` (the CSPRNG syscall), `wptest` (CR0.WP)
# `cryptotest` (proc/lib/crypto/), `tlstest` (proc/lib/tls/) and
# `nettest` (sockets, TCP throughput, parallel connections, DNS).
# <name>_EXTRA_OBJS adds objects beyond the program's own .c file and the
# runtime.
# Shared libraries a program links (proc/lib/, the same sources the kernel builds).
INFLATE_LIB_OBJS := $(BUILD_DIR)/user/proc/lib/inflate/inflate.o $(BUILD_DIR)/user/proc/lib/inflate/gzip.o
PNG_LIB_OBJS := $(BUILD_DIR)/user/proc/lib/png/png_core.o $(INFLATE_LIB_OBJS)
# PNG, JPEG and GIF behind proc/lib/image (sniffing, EXIF orientation).
IMAGE_LIB_OBJS := $(BUILD_DIR)/user/proc/lib/image/image.o $(BUILD_DIR)/user/proc/lib/jpeg/jpeg.o \
    $(BUILD_DIR)/user/proc/lib/gif/gif.o $(PNG_LIB_OBJS)
TTF_LIB_OBJS := $(BUILD_DIR)/user/proc/lib/ttf/ttf.o
USER_DEMO_NAMES := fpu_test rng_test wp_test crypto_test tls_test net_test gfx_test app_test browser_test

# The userland crypto library: proc/lib/crypto/ plus the two kernel
# sources it shares (portable, also built into the host tools).
CRYPTO_LIB_SRCS := $(wildcard proc/lib/crypto/*.c) kernel/security/hash/sha256.c kernel/security/chacha20/chacha20.c
CRYPTO_LIB_OBJS := $(addprefix $(BUILD_DIR)/user/,$(CRYPTO_LIB_SRCS:.c=.o))
crypto_test_EXTRA_OBJS := $(BUILD_DIR)/user/proc/demo/crypto_test/runner.o $(CRYPTO_LIB_OBJS)

# The TLS client: DER/X.509, path validation, TLS 1.3 + 1.2 (on top of
# the crypto library). Portable like it - also built into the host tools.
TLS_LIB_SRCS := $(wildcard proc/lib/tls/*.c)
TLS_LIB_OBJS := $(addprefix $(BUILD_DIR)/user/,$(TLS_LIB_SRCS:.c=.o))
tls_test_EXTRA_OBJS := $(TLS_LIB_OBJS) $(CRYPTO_LIB_OBJS)
net_test_EXTRA_OBJS := $(CRYPTO_LIB_OBJS) $(BUILD_DIR)/user/proc/lib/dns/dns.o
app_test_EXTRA_OBJS := $(PNG_LIB_OBJS)
gfx_test_EXTRA_OBJS := $(BUILD_DIR)/user/proc/demo/gfx_test/gfx_check.o $(PNG_LIB_OBJS) $(TTF_LIB_OBJS)

define USER_DEMO_RULES
$(BUILD_DIR)/proc/demo/$(1)/$(1).bin: $(BUILD_DIR)/user/proc/demo/$(1)/$(1).o $$($(1)_EXTRA_OBJS) $(USER_RUNTIME_OBJ) proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/demo/$(1)
	$(LD) $(USER_LDFLAGS) -o $(BUILD_DIR)/proc/demo/$(1)/$(1)_linked.elf $(BUILD_DIR)/user/proc/demo/$(1)/$(1).o $$($(1)_EXTRA_OBJS) $(USER_RUNTIME_OBJ)
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents $(BUILD_DIR)/proc/demo/$(1)/$(1)_linked.elf $$@

$(BUILD_DIR)/proc/demo/$(1)/$(1)_blob.o: proc/demo/$(1)/$(1)_blob.s $(BUILD_DIR)/proc/demo/$(1)/$(1).bin
	cd proc/demo/$(1) && $(AS) --32 $(1)_blob.s -o ../../../$$@
endef

$(foreach d,$(USER_DEMO_NAMES),$(eval $(call USER_DEMO_RULES,$(d))))
USER_DEMO_BLOBS := $(foreach d,$(USER_DEMO_NAMES),$(BUILD_DIR)/proc/demo/$(d)/$(d)_blob.o)

# GUI apps (proc/apps/<name>/<name>.c): the same standalone link + flat
# blob + .incbin wrapper as every program above, from one template.
# desktop_shell is auto-spawned by kmain.c; every other one is launched
# on demand via syscall 41 (kernel/syscall/handlers/system.c's
# gui_app_bounds(), desktop_shell.c's MENU dropdown).
image_viewer_EXTRA_OBJS := $(PNG_LIB_OBJS)
archive_EXTRA_OBJS := $(INFLATE_LIB_OBJS)
# The browser (proc/apps/browser/): HTTP/HTTPS through proc/lib/http and
# proc/lib/tls, gzip/deflate through proc/lib/inflate.
HTTP_LIB_OBJS := $(BUILD_DIR)/user/proc/lib/http/http.o $(BUILD_DIR)/user/proc/lib/http/url.o
# proc/apps/browser/html/ (the HTML parser), css/ (the CSS engine) and
# layout/ (layout and paint, text through proc/lib/ttf) are
# subdirectories, which the app's own wildcard doesn't reach.
BROWSER_HTML_OBJS := $(patsubst %.c,$(BUILD_DIR)/user/%.o,$(wildcard proc/apps/browser/html/*.c))
BROWSER_CSS_OBJS := $(patsubst %.c,$(BUILD_DIR)/user/%.o,$(wildcard proc/apps/browser/css/*.c))
BROWSER_LAYOUT_OBJS := $(patsubst %.c,$(BUILD_DIR)/user/%.o,$(wildcard proc/apps/browser/layout/*.c))
BROWSER_JS_OBJS := $(patsubst %.c,$(BUILD_DIR)/user/%.o,$(wildcard proc/apps/browser/js/*.c))
BROWSER_DOM_OBJS := $(patsubst %.c,$(BUILD_DIR)/user/%.o,$(wildcard proc/apps/browser/dom/*.c))
browser_EXTRA_OBJS := $(HTTP_LIB_OBJS) $(TLS_LIB_OBJS) $(CRYPTO_LIB_OBJS) $(BROWSER_HTML_OBJS) \
    $(BROWSER_CSS_OBJS) $(BROWSER_LAYOUT_OBJS) $(BROWSER_JS_OBJS) $(BROWSER_DOM_OBJS) $(TTF_LIB_OBJS) $(IMAGE_LIB_OBJS)
APP_NAMES := desktop_shell terminal file_manager settings device_manager service_manager wifi editor calculator taskmgr sysmon image_viewer network archive software media_player browser

define APP_RULES
$(1)_APP_OBJS := $(patsubst %.c,$(BUILD_DIR)/user/%.o,$(wildcard proc/apps/$(1)/*.c)) $$($(1)_EXTRA_OBJS)

$(BUILD_DIR)/proc/apps/$(1)/$(1).bin: $$($(1)_APP_OBJS) $(USER_RUNTIME_OBJ) proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/proc/apps/$(1)
	$(LD) $(USER_LDFLAGS) -o $(BUILD_DIR)/proc/apps/$(1)/$(1)_linked.elf $$($(1)_APP_OBJS) $(USER_RUNTIME_OBJ)
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents $(BUILD_DIR)/proc/apps/$(1)/$(1)_linked.elf $$@

$(BUILD_DIR)/proc/apps/$(1)/$(1)_blob.o: proc/apps/$(1)/$(1)_blob.s $(BUILD_DIR)/proc/apps/$(1)/$(1).bin
	cd proc/apps/$(1) && $(AS) --32 $(1)_blob.s -o ../../../$$@
endef

$(foreach a,$(APP_NAMES),$(eval $(call APP_RULES,$(a))))
APP_BLOBS := $(foreach a,$(APP_NAMES),$(BUILD_DIR)/proc/apps/$(a)/$(a)_blob.o)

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

$(BUILD_DIR)/proc/demo/ustack_test/ustack_test_blob.o: proc/demo/ustack_test/ustack_test_blob.s $(BUILD_DIR)/proc/demo/ustack_test/ustack_test.bin
	@mkdir -p $(BUILD_DIR)/proc/demo/ustack_test
	cd proc/demo/ustack_test && $(AS) --32 ustack_test_blob.s -o ../../../$@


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

$(BUILD_DIR)/kernel/gfx/ttf/font_blob.o: kernel/gfx/ttf/font_blob.s assets/fonts/DejaVuSans.ttf assets/fonts/DejaVuSansMono.ttf
	@mkdir -p $(BUILD_DIR)/kernel/gfx/ttf
	cd kernel/gfx/ttf && $(AS) --32 font_blob.s -o ../../../$@

$(BUILD_DIR)/kernel/gfx/icons/icons_blob.o: kernel/gfx/icons/icons_blob.s $(wildcard assets/icons/*.png)
	@mkdir -p $(BUILD_DIR)/kernel/gfx/icons
	cd kernel/gfx/icons && $(AS) --32 icons_blob.s -o ../../../$@

PNG_ASSET_BLOBS := $(BUILD_DIR)/kernel/gfx/icons/icons_blob.o $(BUILD_DIR)/kernel/gfx/ttf/font_blob.o $(BUILD_DIR)/kernel/gfx/png/cursor_blob.o $(BUILD_DIR)/kernel/gfx/png/png_test_stored_blob.o $(BUILD_DIR)/kernel/gfx/png/png_test_huffman_blob.o $(BUILD_DIR)/kernel/gfx/png/wallpaper_blob.o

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
# <name>_SERVICE_EXTRA_OBJS: library objects a service links in (built
# like the apps' - ring3 code either way).
net_SERVICE_EXTRA_OBJS := $(BUILD_DIR)/user/proc/lib/dns/dns.o

define SERVICE_RULES
$(BUILD_DIR)/proc/services/$(1)/$(1)_service.bin: proc/services/$(1)/$(1)_service.c proc/gui_toolkit.h proc/ring3.ld $$($(1)_SERVICE_EXTRA_OBJS)
	@mkdir -p $(BUILD_DIR)/proc/services/$(1)
	$(CC) $(CFLAGS) -MMD -MP -MT $$@ -MF $(BUILD_DIR)/proc/services/$(1)/$(1)_service.d -S -o $(BUILD_DIR)/proc/services/$(1)/$(1)_service.gen.s $$<
	{ echo ".code64"; cat $(BUILD_DIR)/proc/services/$(1)/$(1)_service.gen.s; } | $(AS) --32 -o $(BUILD_DIR)/proc/services/$(1)/$(1)_service_raw.o
	$(LD) -m elf_i386 -T proc/ring3.ld -o $(BUILD_DIR)/proc/services/$(1)/$(1)_service_linked.elf $(BUILD_DIR)/proc/services/$(1)/$(1)_service_raw.o $$($(1)_SERVICE_EXTRA_OBJS)
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents $(BUILD_DIR)/proc/services/$(1)/$(1)_service_linked.elf $$@

$(BUILD_DIR)/proc/services/$(1)/$(1)_service_blob.o: proc/services/$(1)/$(1)_service_blob.s $(BUILD_DIR)/proc/services/$(1)/$(1)_service.bin
	cd proc/services/$(1) && $(AS) --32 $(1)_service_blob.s -o ../../../$$@

-include $(BUILD_DIR)/proc/services/$(1)/$(1)_service.d
endef

$(foreach s,$(SERVICE_NAMES),$(eval $(call SERVICE_RULES,$(s))))
SERVICE_BLOBS := $(foreach s,$(SERVICE_NAMES),$(BUILD_DIR)/proc/services/$(s)/$(s)_service_blob.o)

kernel.elf: $(ASM_OBJS) $(C_OBJS) $(BUILD_DIR)/proc/demo/ring3prog/ring3blob.o $(BUILD_DIR)/proc/demo/init/init_blob.o $(BUILD_DIR)/proc/demo/hello_service/hello_service_blob.o $(BUILD_DIR)/proc/demo/ustack_test/ustack_test_blob.o $(USER_DEMO_BLOBS) $(SERVICE_BLOBS) $(APP_BLOBS) $(PNG_ASSET_BLOBS) $(BUILD_DIR)/kernel/net/rtw89/rtw89_fw_blob.o
	$(LD) -m elf_i386 -T kernel/boot/linker.ld -o $@ $(ASM_OBJS) $(C_OBJS) $(BUILD_DIR)/proc/demo/ring3prog/ring3blob.o $(BUILD_DIR)/proc/demo/init/init_blob.o $(BUILD_DIR)/proc/demo/hello_service/hello_service_blob.o $(BUILD_DIR)/proc/demo/ustack_test/ustack_test_blob.o $(USER_DEMO_BLOBS) $(SERVICE_BLOBS) $(APP_BLOBS) $(PNG_ASSET_BLOBS) $(BUILD_DIR)/kernel/net/rtw89/rtw89_fw_blob.o
	@echo "built kernel.elf"

disk.img:
	# 32MB: room for installed packages (MiniFS keeps a free-space bitmap
	# in the last sectors, created on the first write - see minifs.c).
	dd if=/dev/zero of=disk.img bs=512 count=65536 status=none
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
#   pictures/ holds the repo's own PNG assets for the Image Viewer, fonts/
#   the two built-in TrueType faces (ring3 programs render text with them),
#   test/ the archives `apptest` extracts (tools/app_test/make_samples.py).
#   certs/roots.der is the TLS root store (Mozilla's web roots, made by
#   tools/ca_roots/mkroots.py); certs/test-roots.der the test PKI's two
#   roots (tools/tls_test/mkcerts.sh), loaded only by `tlstest ... test`.
EXT2_SEED_DIR := $(BUILD_DIR)/ext2_seed

ext2.img: $(wildcard assets/*.png) $(wildcard assets/fonts/*.ttf) build/app_samples/zipped.zip $(BUILD_DIR)/repo/index.txt assets/certs/roots.der build/tls_test/roots.der
	rm -rf $(EXT2_SEED_DIR)
	@mkdir -p $(EXT2_SEED_DIR)/docs
	printf 'hello from a real ext2 volume, created by mke2fs' > $(EXT2_SEED_DIR)/hello.txt
	printf 'nested file in docs/' > $(EXT2_SEED_DIR)/docs/readme.txt
	seq -f 'line %06g' 1 25000 > $(EXT2_SEED_DIR)/big.txt
	printf 'long name' > $(EXT2_SEED_DIR)/a-rather-long-file-name.txt
	@mkdir -p $(EXT2_SEED_DIR)/pictures
	cp assets/wallpaper.png assets/icon.png assets/cursor.png assets/linkedin_banner.png assets/facebook_banner.png $(EXT2_SEED_DIR)/pictures/
	@mkdir -p $(EXT2_SEED_DIR)/fonts
	cp assets/fonts/*.ttf $(EXT2_SEED_DIR)/fonts/
	cp -r build/app_samples $(EXT2_SEED_DIR)/test
	@mkdir -p $(EXT2_SEED_DIR)/repo
	cp $(BUILD_DIR)/repo/* $(EXT2_SEED_DIR)/repo/
	@mkdir -p $(EXT2_SEED_DIR)/certs
	cp assets/certs/roots.der $(EXT2_SEED_DIR)/certs/roots.der
	cp build/tls_test/roots.der $(EXT2_SEED_DIR)/certs/test-roots.der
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

# Faza II point 29: the .mapp packer (kernel/pkg/mapp.h) - host-side like
# sign_exec, and reading the signed manifest with the kernel's own code.
build/tools/mkmapp: tools/mkmapp.c kernel/pkg/mapp.h \
                    kernel/security/exec_sign/exec_sign.c kernel/security/exec_sign/exec_sign.h \
                    kernel/security/exec_sign/signing_key.h \
                    kernel/security/hash/sha256.c kernel/security/hash/hmac_sha256.c \
                    kernel/security/manifest/manifest.c kernel/security/manifest/manifest.h
	@mkdir -p build/tools
	gcc -O2 -Wall -Wextra -I. -o build/tools/mkmapp \
		tools/mkmapp.c kernel/security/exec_sign/exec_sign.c \
		kernel/security/hash/sha256.c kernel/security/hash/hmac_sha256.c \
		kernel/security/manifest/manifest.c

# proc/lib/crypto/ checked on the host against the official vectors
# (tools/crypto_test/): vectors.py downloads and converts Wycheproof, NIST
# CAVP and RFC vectors into build/vectors/all.txt (never committed), and
# `make cryptotest-host` runs all of them through the same runner as the
# ring3 `cryptotest`, under ASan/UBSan. `python3 tools/crypto_test/vectors.py
# --subset` regenerates the sample embedded in cryptotest.
CRYPTO_HOST_SRCS := tools/crypto_test/host_test.c proc/demo/crypto_test/runner.c $(CRYPTO_LIB_SRCS)
build/tools/crypto_host_test: $(CRYPTO_HOST_SRCS) $(wildcard proc/lib/crypto/*.h) proc/demo/crypto_test/runner.h
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -I. -o $@ $(CRYPTO_HOST_SRCS)

build/vectors/all.txt: tools/crypto_test/vectors.py
	python3 tools/crypto_test/vectors.py

.PHONY: cryptotest-host
cryptotest-host: build/tools/crypto_host_test build/vectors/all.txt
	build/tools/crypto_host_test build/vectors/all.txt

# proc/lib/tls/ on the host (tools/tls_test/): mkcerts.sh builds a test
# PKI with openssl (good chains plus every way a chain can be wrong),
# cert_test checks each one comes out with exactly the expected verdict,
# and interop.sh runs the client against `openssl s_server` in every
# version/suite/group/signature combination and the bad-certificate cases
# (`make tlstest-host REAL=1` adds real sites). All under ASan/UBSan.
TLS_HOST_LIB := $(TLS_LIB_SRCS) $(CRYPTO_LIB_SRCS)
TLS_HOST_HDRS := $(wildcard proc/lib/tls/*.h) $(wildcard proc/lib/crypto/*.h)
build/tls_test/roots.der: tools/tls_test/mkcerts.sh
	bash tools/tls_test/mkcerts.sh

build/tools/cert_test: tools/tls_test/cert_test.c $(TLS_HOST_LIB) $(TLS_HOST_HDRS)
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -I. -o $@ tools/tls_test/cert_test.c $(TLS_HOST_LIB)

build/tools/tls_client: tools/tls_test/tls_client.c $(TLS_HOST_LIB) $(TLS_HOST_HDRS)
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -I. -o $@ tools/tls_test/tls_client.c $(TLS_HOST_LIB)

# proc/lib/dns/ against crafted replies (tools/dns_test/dns_test.c):
# forged IDs, other questions, server errors, broken records, plus a
# mutation fuzz - under ASan/UBSan. In QEMU, `nettest dnsfake` runs the
# same code against tools/dns_test/fake_dns.py on the host.
build/tools/dns_test: tools/dns_test/dns_test.c proc/lib/dns/dns.c proc/lib/dns/dns.h
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -I. -o $@ tools/dns_test/dns_test.c proc/lib/dns/dns.c

# The kernel's receive path on the host (tools/net_test/net_host_test.c):
# the real net_core/tcp/arp/ip sources with the NIC, clock and scheduler
# stubbed - ARP responder and cache, backlog matching, IPv4 reassembly,
# ICMP unreachable - under ASan/UBSan.
NET_HOST_SRCS := tools/net_test/net_host_test.c kernel/net/core/net_core.c kernel/net/tcp/tcp.c \
                 kernel/net/arp/arp.c kernel/net/ip/ip.c kernel/net/ipv6/ipv6.c
build/tools/net_host_test: $(NET_HOST_SRCS) $(wildcard kernel/net/*/*.h)
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -DNET_HOST_TEST -fsanitize=address,undefined -fno-sanitize-recover=all -I. -o $@ $(NET_HOST_SRCS)

.PHONY: nettest-host
nettest-host: build/tools/net_host_test
	build/tools/net_host_test

# P8: the shared graphics libraries (proc/lib/inflate, png, ttf) give the
# same results in the kernel, in ring3 and on the host. gfx_check.c is
# the one check; `make gfxtest-host` runs it here (ASan/UBSan) and
# tools/gfx_test/compare.sh diffs it against the kernel's `gfxtest` and
# the ring3 `gfxtest ring3` in QEMU. The inflate vectors come from Python's
# zlib (tools/gfx_test/vectors.py).
GFX_HOST_SRCS := tools/gfx_test/host.c proc/demo/gfx_test/gfx_check.c proc/lib/inflate/inflate.c \
                 proc/lib/png/png_core.c proc/lib/ttf/ttf.c
build/tools/gfx_host_test: $(GFX_HOST_SRCS) proc/demo/gfx_test/gfx_check.h proc/demo/gfx_test/inflate_vectors.h
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -I. -o $@ $(GFX_HOST_SRCS)

# Python-made archives for `apptest` (the Archive Manager and Image Viewer
# driven over their ports), carried on ext2 as /ext2/test.
build/app_samples/zipped.zip: tools/app_test/make_samples.py
	python3 tools/app_test/make_samples.py

.PHONY: gfxtest-host
gfxtest-host: build/tools/gfx_host_test
	build/tools/gfx_host_test

.PHONY: dnstest-host
dnstest-host: build/tools/dns_test
	build/tools/dns_test

# proc/lib/http (URLs, response heads, Content-Length / chunked framing)
# and proc/lib/inflate/gzip.c (gzip, zlib) on the host under ASan/UBSan:
# RFC 3986's resolution examples, framing fed whole, byte by byte and in
# place, and gzip/zlib files from Python (tools/http_test/make_vectors.py).
HTTP_HOST_SRCS := tools/http_test/http_host_test.c proc/lib/http/http.c proc/lib/http/url.c \
                  proc/lib/inflate/gzip.c proc/lib/inflate/inflate.c
build/tools/http_host_test: $(HTTP_HOST_SRCS) $(wildcard proc/lib/http/*.h) proc/lib/inflate/gzip.h
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -I. -o $@ $(HTTP_HOST_SRCS)

build/http_test/hello.gz: tools/http_test/make_vectors.py
	python3 tools/http_test/make_vectors.py build/http_test

.PHONY: httptest-host
httptest-host: build/tools/http_host_test build/http_test/hello.gz
	build/tools/http_host_test build/http_test

# The browser's HTML parser (proc/apps/browser/html/) on the host under
# ASan/UBSan, against html5lib-tests: the tokenizer suite from c5495c5 and
# the tree-construction suite from 9329e64 (the last commit before it moved
# to WPT). Fails below 90% in either.
HTML_HOST_SRCS := tools/html_test/html_host_test.c $(wildcard proc/apps/browser/html/*.c)
HTML5LIB_URL := https://github.com/html5lib/html5lib-tests.git
build/tools/html_host_test: $(HTML_HOST_SRCS) $(wildcard proc/apps/browser/html/*.h)
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -I. -o $@ $(HTML_HOST_SRCS)

build/html_test/html5lib-tests/tokenizer:
	@mkdir -p build/html_test
	git clone -q $(HTML5LIB_URL) build/html_test/html5lib-tests
	git -C build/html_test/html5lib-tests checkout -q c5495c5

build/html_test/tree-construction: | build/html_test/html5lib-tests/tokenizer
	git -C build/html_test/html5lib-tests archive 9329e64 tree-construction | tar -x -C build/html_test

.PHONY: htmltest-host
htmltest-host: build/tools/html_host_test | build/html_test/tree-construction
	python3 tools/html_test/run_tests.py build/tools/html_host_test \
	    build/html_test/html5lib-tests/tokenizer build/html_test/tree-construction

# The browser's CSS engine (proc/apps/browser/css/) on the host under
# ASan/UBSan: the property tables' self-check; css-parsing-tests at 203ce36
# (tokenizer, An+B, colors; tools/css_test/run_parsing_tests.py); the
# computed styles of tools/css_test/pages/ against Chrome's, recorded in
# tools/css_test/ref/ (compare.py; --chrome <chrome> re-records them),
# >= 95%; and the hostile inputs of stress.py.
CSS_HOST_SRCS := tools/css_test/css_host_test.c $(wildcard proc/apps/browser/css/*.c) \
    $(wildcard proc/apps/browser/html/*.c)
CSS_PARSING_TESTS_URL := https://github.com/SimonSapin/css-parsing-tests.git
build/tools/css_host_test: $(CSS_HOST_SRCS) $(wildcard proc/apps/browser/css/*.h) $(wildcard proc/apps/browser/html/*.h)
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -I. -o $@ $(CSS_HOST_SRCS)

IMAGE_LIB_SRCS := proc/lib/image/image.c proc/lib/jpeg/jpeg.c proc/lib/gif/gif.c proc/lib/png/png_core.c \
    proc/lib/inflate/inflate.c
LAYOUT_HOST_SRCS := tools/layout_test/layout_host_test.c $(wildcard proc/apps/browser/layout/*.c) \
    $(wildcard proc/apps/browser/css/*.c) $(wildcard proc/apps/browser/html/*.c) proc/lib/ttf/ttf.c \
    kernel/security/hash/sha256.c $(IMAGE_LIB_SRCS)
build/tools/layout_host_test: $(LAYOUT_HOST_SRCS) $(wildcard proc/apps/browser/layout/*.h) \
    $(wildcard proc/apps/browser/css/*.h) $(wildcard proc/apps/browser/html/*.h) proc/lib/ttf/ttf.h
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fwrapv -fsanitize=address,undefined -fno-sanitize-recover=all -I. -o $@ $(LAYOUT_HOST_SRCS)

# The browser's layout and paint (proc/apps/browser/layout/) on the host:
# every page in tools/layout_test/pages against Chrome's geometry in
# tools/layout_test/ref (compare.py; --chrome remakes the refs), then the
# hostile pages of stress.py (time, peak blocks, the stack - ASan's frames
# need more than the browser thread's 1MB). paint.py compares the painted
# pages of tools/layout_test/paint (boxes and images, no text) with
# Chrome's screenshots in tools/layout_test/paint_ref (PSNR >= 40).
.PHONY: layouttest-host
layouttest-host: build/tools/layout_host_test
	python3 tools/layout_test/compare.py build/tools/layout_host_test tools/layout_test/pages tools/layout_test/ref
	python3 tools/layout_test/paint.py build/tools/layout_host_test tools/layout_test/paint tools/layout_test/paint_ref
	LAYOUT_STACK_KB=8192 python3 tools/layout_test/stress.py build/tools/layout_host_test build/layout_test/stress

# The image decoders (proc/lib/jpeg, gif, png) on the host under
# ASan/UBSan: every image of three pinned corpora (jpeg-decoder's reftest
# and crashtest images incl. Mozilla's and imagetestsuite, image-gif's
# tests, image-png's PngSuite and bugfixes) plus tools/image_test's own
# samples (mkjpeg.py, mkgif.py) against Chrome's decode, recorded in
# tools/image_test/ref (compare.py; --chrome <chrome> re-records them).
# Every image must match exactly, be refused by both, or be a listed
# known difference. stress.py then decodes hostile files (bombs, absurd
# dimensions, endless scans and frames) under a time limit.
IMAGE_HOST_SRCS := tools/image_test/image_host_test.c $(IMAGE_LIB_SRCS) kernel/security/hash/sha256.c
IMAGE_CORPORA := build/image_test/jpeg-decoder/tests/reftest/images \
    build/image_test/jpeg-decoder/tests/reftest/images/mozilla \
    build/image_test/jpeg-decoder/tests/crashtest/images \
    build/image_test/jpeg-decoder/tests/crashtest/images/imagetestsuite \
    build/image_test/image-gif/tests/crashtest build/image_test/image-gif/tests/regression \
    build/image_test/image-gif/tests/samples build/image_test/image-gif/tests/stall \
    build/image_test/image-png/tests/pngsuite build/image_test/image-png/tests/bugfixes \
    tools/image_test/samples tools/image_test/gifs
build/tools/image_host_test: $(IMAGE_HOST_SRCS) proc/lib/image/image.h proc/lib/jpeg/jpeg.h proc/lib/gif/gif.h proc/lib/png/png_core.h
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -DPNG_MAX_DIMENSION=65535 -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -I. -o $@ $(IMAGE_HOST_SRCS) -lm

build/image_test/jpeg-decoder/.pinned:
	@mkdir -p build/image_test
	rm -rf build/image_test/jpeg-decoder
	git clone -q https://github.com/image-rs/jpeg-decoder.git build/image_test/jpeg-decoder
	git -C build/image_test/jpeg-decoder checkout -q eb2d7c0f6a2d0298aba7a7f8b9ca1440353e8f8c
	touch $@

build/image_test/image-gif/.pinned:
	@mkdir -p build/image_test
	rm -rf build/image_test/image-gif
	git clone -q https://github.com/image-rs/image-gif.git build/image_test/image-gif
	git -C build/image_test/image-gif checkout -q a5f89ddc2b29424334244c97456b4a26e208aa7d
	touch $@

build/image_test/image-png/.pinned:
	@mkdir -p build/image_test
	rm -rf build/image_test/image-png
	git clone -q https://github.com/image-rs/image-png.git build/image_test/image-png
	git -C build/image_test/image-png checkout -q 6f79aaacd121e63c31290917a93052df807c29ac
	touch $@

.PHONY: imagetest-host
imagetest-host: build/tools/image_host_test build/image_test/jpeg-decoder/.pinned \
    build/image_test/image-gif/.pinned build/image_test/image-png/.pinned
	python3 tools/image_test/compare.py build/tools/image_host_test tools/image_test/ref $(IMAGE_CORPORA)
	python3 tools/image_test/stress.py build/tools/image_host_test build/image_test/stress

build/css_test/css-parsing-tests/An+B.json:
	@mkdir -p build/css_test
	git clone -q $(CSS_PARSING_TESTS_URL) build/css_test/css-parsing-tests
	git -C build/css_test/css-parsing-tests checkout -q 203ce36

.PHONY: csstest-host
csstest-host: build/tools/css_host_test build/css_test/css-parsing-tests/An+B.json
	build/tools/css_host_test selfcheck
	python3 tools/css_test/run_parsing_tests.py build/tools/css_host_test build/css_test/css-parsing-tests
	python3 tools/css_test/compare.py build/tools/css_host_test tools/css_test/pages tools/css_test/ref
	python3 tools/css_test/stress.py build/tools/css_host_test build/css_test/stress

# Regenerates proc/apps/browser/css/ua_css.h and css_colors.h from the
# specs (the HTML Standard's Rendering section, CSS Color 4).
.PHONY: cssdata
cssdata:
	@mkdir -p build/css_test
	curl -sSfL -o build/css_test/rendering.html https://html.spec.whatwg.org/multipage/rendering.html
	curl -sSfL -o build/css_test/css-color-4.html https://www.w3.org/TR/css-color-4/
	python3 tools/css_test/mkcssdata.py build/css_test/rendering.html build/css_test/css-color-4.html \
	    proc/apps/browser/css

# The browser's JavaScript front end (proc/apps/browser/js/: lexer, parser
# with every early error, RegExp pattern checker) on the host under
# ASan/UBSan: js_host_test selfcheck (parse trees of chosen snippets), every
# test262 test at e4a5a93 through run_test262.py (must parse in each mode it
# runs in; `phase: parse` negatives must not; proposals not implemented -
# decorators, source phase imports, import defer - skipped), fails below
# 99.9%, and stress.py's hostile scripts - under ASan with an 8MB stack, then
# built like the browser (-O2) on the browser thread's 1MB. TEST262=<dir>
# uses another checkout.
JS_HOST_SRCS := tools/js_test/js_host_test.c $(wildcard proc/apps/browser/js/*.c) $(wildcard proc/apps/browser/html/*.c)
TEST262_URL := https://github.com/tc39/test262.git
TEST262_COMMIT := e4a5a93b463b02653ce963c58c9fabbfaec528d3
TEST262 ?= build/js_test/test262
build/tools/js_host_test: $(JS_HOST_SRCS) $(wildcard proc/apps/browser/js/*.h) $(wildcard proc/apps/browser/html/*.h)
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -I. -o $@ $(JS_HOST_SRCS)

build/tools/js_host_test_o2: $(JS_HOST_SRCS) $(wildcard proc/apps/browser/js/*.h) $(wildcard proc/apps/browser/html/*.h)
	@mkdir -p build/tools
	gcc -O2 -fno-tree-slp-vectorize -Wall -Wextra -I. -o $@ $(JS_HOST_SRCS)

build/js_test/test262/test:
	@mkdir -p build/js_test
	git init -q build/js_test/test262
	git -C build/js_test/test262 fetch -q --depth 1 $(TEST262_URL) $(TEST262_COMMIT)
	git -C build/js_test/test262 checkout -q FETCH_HEAD

.PHONY: jstest-host
build/js_test/ucd/NormalizationTest.txt:
	@mkdir -p build/js_test/ucd
	curl -sSfL -o $@ $(UCD_URL)/NormalizationTest.txt

jstest-host: build/tools/js_host_test build/tools/js_host_test_o2 build/js_test/ucd/NormalizationTest.txt | $(TEST262)/test
	build/tools/js_host_test selfcheck
	python3 tools/js_test/norm_test.py build/tools/js_host_test build/js_test/ucd/NormalizationTest.txt build/js_test/norm
	python3 tools/js_test/run_test262.py build/tools/js_host_test $(TEST262) --min 99.9
	python3 tools/js_test/run_test262_rt.py build/tools/js_host_test $(TEST262) --min 97 --fails build/js_test/rt_fails.txt
	JS_STACK_KB=8192 python3 tools/js_test/stress.py build/tools/js_host_test build/js_test/stress
	JS_STACK_KB=1024 python3 tools/js_test/stress.py build/tools/js_host_test_o2 build/js_test/stress

# The DOM bindings and script runner: dom_host_test runs a page's scripts
# as the browser does and prints the document as Chrome's --dump-dom does;
# compare.py checks every page in tools/dom_test/pages/ against Chrome's
# dump (tools/dom_test/ref/, `compare.py --chrome <chrome.exe>` remakes
# them), stress.py runs hostile pages under limits.
DOM_HOST_SRCS := tools/dom_test/dom_host_test.c $(wildcard proc/apps/browser/dom/*.c) \
    $(wildcard proc/apps/browser/js/*.c) $(wildcard proc/apps/browser/html/*.c) $(wildcard proc/apps/browser/css/*.c)
DOM_HOST_HDRS := $(wildcard proc/apps/browser/dom/*.h) $(wildcard proc/apps/browser/js/*.h) \
    $(wildcard proc/apps/browser/html/*.h) $(wildcard proc/apps/browser/css/*.h)
build/tools/dom_host_test: $(DOM_HOST_SRCS) $(DOM_HOST_HDRS)
	@mkdir -p build/tools
	gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -I. -o $@ $(DOM_HOST_SRCS)

build/tools/dom_host_test_o2: $(DOM_HOST_SRCS) $(DOM_HOST_HDRS)
	@mkdir -p build/tools
	gcc -O2 -fno-tree-slp-vectorize -Wall -Wextra -I. -o $@ $(DOM_HOST_SRCS)

.PHONY: domtest-host
domtest-host: build/tools/dom_host_test build/tools/dom_host_test_o2
	python3 tools/dom_test/compare.py build/tools/dom_host_test
	python3 tools/dom_test/stress.py build/tools/dom_host_test_o2 build/dom_test/stress

# Regenerates proc/apps/browser/js/js_unicode.h from the Unicode Character
# Database (the version is pinned in mkunicode.py).
UCD_URL := https://www.unicode.org/Public/17.0.0/ucd
EMOJI_URL := https://www.unicode.org/Public/17.0.0/emoji
UCD_FILES := DerivedCoreProperties.txt PropertyValueAliases.txt UnicodeData.txt CaseFolding.txt \
	SpecialCasing.txt Scripts.txt ScriptExtensions.txt PropList.txt DerivedNormalizationProps.txt \
	extracted/DerivedGeneralCategory.txt extracted/DerivedBinaryProperties.txt emoji/emoji-data.txt
.PHONY: jsdata
jsdata:
	@mkdir -p build/js_test/ucd
	for f in $(UCD_FILES); do curl -sSfL -o build/js_test/ucd/$$(basename $$f) $(UCD_URL)/$$f || exit 1; done
	for f in emoji-sequences.txt emoji-zwj-sequences.txt; do curl -sSfL -o build/js_test/ucd/$$f $(EMOJI_URL)/$$f || exit 1; done
	python3 tools/js_test/mkunicode.py build/js_test/ucd proc/apps/browser/js/js_unicode.h

.PHONY: tlstest-host
tlstest-host: build/tools/cert_test build/tools/tls_client build/tls_test/roots.der
	build/tools/cert_test
	ASAN_OPTIONS=detect_leaks=0 bash tools/tls_test/interop.sh $(if $(REAL),--real)

# Packages (proc/packages/<name>/): apps that are NOT compiled into the
# kernel - built like the GUI apps above, signed with their manifest.txt
# (SGN2), packed with their icon.png into build/repo/<name>.mapp. The
# repository's index.txt collects mkmapp's line for each; `make packages`
# builds the lot, and ext2.img carries it as /ext2/repo.
PKG_NAMES := piano clock

define PKG_RULES
$(1)_PKG_OBJS := $(patsubst %.c,$(BUILD_DIR)/user/%.o,$(wildcard proc/packages/$(1)/*.c))

$(BUILD_DIR)/packages/$(1)/$(1).bin: $$($(1)_PKG_OBJS) $(USER_RUNTIME_OBJ) proc/ring3.ld
	@mkdir -p $(BUILD_DIR)/packages/$(1)
	$(LD) $(USER_LDFLAGS) -o $(BUILD_DIR)/packages/$(1)/$(1)_linked.elf $$($(1)_PKG_OBJS) $(USER_RUNTIME_OBJ)
	$(OBJCOPY) -O binary --set-section-flags .bss=alloc,load,contents $(BUILD_DIR)/packages/$(1)/$(1)_linked.elf $$@

$(BUILD_DIR)/repo/$(1).mapp: $(BUILD_DIR)/packages/$(1)/$(1).bin proc/packages/$(1)/manifest.txt proc/packages/$(1)/icon.png build/tools/sign_exec build/tools/mkmapp
	@mkdir -p $(BUILD_DIR)/repo
	build/tools/sign_exec $(BUILD_DIR)/packages/$(1)/$(1).bin $(BUILD_DIR)/packages/$(1)/$(1).signed proc/packages/$(1)/manifest.txt
	build/tools/mkmapp $$@ $(BUILD_DIR)/packages/$(1)/$(1).signed proc/packages/$(1)/icon.png > $(BUILD_DIR)/packages/$(1)/index.line
endef

$(foreach p,$(PKG_NAMES),$(eval $(call PKG_RULES,$(p))))

$(BUILD_DIR)/repo/index.txt: $(foreach p,$(PKG_NAMES),$(BUILD_DIR)/repo/$(p).mapp)
	cat $(foreach p,$(PKG_NAMES),$(BUILD_DIR)/packages/$(p)/index.line) > $@

packages: $(BUILD_DIR)/repo/index.txt

clean:
	rm -rf $(BUILD_DIR)
	rm -f kernel.elf minic-os.iso disk.img fat32.img
