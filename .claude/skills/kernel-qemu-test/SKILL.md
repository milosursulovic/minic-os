---
name: kernel-qemu-test
description: Boot minic-os's kernel.elf in QEMU and drive its interactive shell non-interactively (headless, via QEMU monitor sendkey) to verify a milestone with a real, checkable assertion - not just "it didn't crash". Use before writing any ad hoc QEMU command for this kernel, and before declaring any kernel change verified.
---

# minic-os QEMU test recipe

This kernel's shell only accepts real PS/2 keyboard input - there is no
serial-input path (`grep`ping for a serial-read/getc function in
`kernel/drivers/keyboard/keyboard.c`/`shell/shell/shell.c` confirms this). That means the serial
port is output-only, and driving the shell non-interactively requires QEMU
to actually deliver key events, not just receiving piped text on a pty.

## 1. Build

```bash
bash build.sh          # or: make
```

Confirm the rebuild actually happened before trusting a test result - a
stale `kernel.elf` from an earlier, unrelated build silently reproduces old
behavior and looks exactly like a real regression. Check the build output
for the `ld -m elf_i386 ... -o kernel.elf` line and make sure it lists the
`.o` for whatever you just changed.

## 2. Boot headless with a monitor socket

```bash
rm -f serial.log qemu-mon.sock
qemu-system-x86_64 -kernel kernel.elf -display none -serial file:serial.log \
  -monitor unix:qemu-mon.sock,server,nowait \
  -drive file=disk.img,format=raw,if=ide,index=0 \
  -drive file=fat32.img,format=raw,if=ide,index=1 \
  -drive file=ext2.img,format=raw,if=ide,index=2 \
  -no-reboot -daemonize
```

`fat32.img` backs `/fat32` (primary slave) and `ext2.img` backs `/ext2`
(secondary master); both come from `make disk`. `/ext2` is only mounted
if the image is attached (serial prints `ext2: mounted /ext2 read-write`
or `ext2: no volume`). `ext2check` writes to `ext2.img`; check it from
the host afterwards with `e2fsck -fn ext2.img` (exit 0 = clean).

Add `-machine q35` to run the same three `if=ide` drives through the
chipset's built-in AHCI controller instead of legacy IDE (kernel/fs/ahci,
DMA) - `devices` then shows them as `SATA disk 0..2` under
`AHCI SATA controller`. The default (i440fx) machine exercises ATA PIO.

SMP: add `-enable-kvm -cpu host -smp 4` (fastest - the WSL user is in
the `kvm` group since 2026-12-06), or `-accel tcg,thread=multi -smp 4`
(multi-threaded TCG, still real parallel vCPUs). Serial prints
`smp: cpus online=0x4`; `smp` shows per-CPU state, `ring3smp` runs the
affinity/speedup/TLB-shootdown/cross-CPU-exit checks. CPU 0 is always
saturated by the demo kernel tasks (task1-3, proc_a/b are pinned there),
so parallel measurements use CPUs 1-3.

USB mass storage: replace one IDE line with
`-device qemu-xhci,id=xhci -drive if=none,id=stick,file=ext2.img,format=raw -device usb-storage,bus=xhci.0,drive=stick`
- blockdev gives a logical disk with no ATA drive behind it (ATA
IDENTIFY fails) to the next USB stick, so `/ext2` (or `/fat32`) then runs
over USB BOT/SCSI. Don't also add `usb-kbd`: QEMU routes `sendkey` to the
newest keyboard, and the shell reads PS/2. Use `mouse_move dx dy` on the
monitor and `usbinfo` to check a USB mouse.

**`-drive file=disk.img,format=raw,if=ide` is required for almost everything.**
MiniFS (`kernel/fs/minifs/minifs.c`) is backed by real ATA PIO sectors
(`kernel/fs/ata/ata.c`), not memory - and `/system` (where most demo/shell
file operations live: `ring3msg.txt`, `posix.txt`, `settings.cfg`, etc.) is
mounted on MiniFS. Boot without `-drive` and `ata_wait_ready()`/
`ata_wait_drq()` spin their full 1,000,000-iteration bound and return
false for every single sector access - so `fs_read_file`/`fs_write_file`
fail silently for BOTH sync and async paths alike, with no crash and no
obvious error, just `-1`/`false` results that look exactly like a real
code bug. Build `disk.img` first with `make disk` if it doesn't exist yet.
Only device-/procfs-/tmpfs-backed paths (`/devices`, `/processes`, `/tmp`)
and non-filesystem commands are unaffected by omitting `-drive` - anything
touching `/system` is not, and a "found a real bug in MiniFS/ATA/async-IO"
result from a run without `-drive` should be treated as suspect first,
not trusted at face value (see [[reference_missing_drive_false_bug]]).

Wait ~2s, then confirm it's actually up:
```bash
ps aux | grep qemu-system | grep -v grep
tail -5 serial.log   # should already show boot output ending at the shell "> " prompt
```

## 3. Send shell commands via QEMU monitor `sendkey`

Send each keystroke as its own short-lived monitor connection - this
sidesteps keystroke word-splitting entirely (a real gotcha: piping a
literal multi-word string into an interactive session can silently eat
spaces or reorder characters under load). Letters/digits are their own key
name; `ret` is Enter.

```bash
for k in t e x t ret; do echo "sendkey $k" | socat - unix-connect:qemu-mon.sock >/dev/null; sleep 0.1; done
sleep 1
tail -10 serial.log
```

For a command containing a space (rare - e.g. `echo <text>`), send `spc` as
its own key in the sequence rather than assuming a literal space character
survives being typed elsewhere.

## 4. Read the assertion, don't just check "it printed something"

Every shell test command in `shell/shell/shell.c` (`cmd_fb`, `cmd_win`,
`cmd_text`, `cmd_wincontent`, `cmd_textcontent`, etc.) prints named
hex-labeled values specifically so they can be compared against a
hand-computed expected value - e.g. a specific framebuffer pixel that must
equal a known foreground color, or must equal the untouched background.
Compute what each printed value *should* be before running the command, and
treat a mismatch as a real bug, not a rounding/formatting difference.

## 5. Known gotchas (each cost real debugging time to find)

- **`pkill` (or any command) that actually kills a running background
  process, when combined with further commands in the same shell
  invocation, has produced an opaque exit code (144) with zero output from
  the whole invocation** - the cause wasn't confirmed, but the workaround
  is reliable: run the kill as its own isolated command, never chained with
  build/launch/inspect steps in the same call.
- **A `mouse_button 1`/`mouse_button 0` monitor command can silently fail
  to register a transition at all** (confirmed via a temporary in-app
  debug print on every real click-down edge: some attempts produced zero
  output even though the cursor was verified on-target by `screendump`
  and the identical command had worked moments earlier) - piping through
  `socat` occasionally drops or no-ops the command with no error. When a
  click "does nothing," re-issue the same `mouse_button`/`mouse_button`
  pair once before concluding it's a coordinate or logic bug - several
  real apparent "this button doesn't respond" investigations turned out
  to be exactly this, costing real re-derivation time before the pattern
  was recognized.
- **QEMU/TCG's timer runs far faster than the nominal 100Hz PIT rate.**
  Comparing tick counts or wall-clock-style timing across *separate* shell
  commands (each with its own process-spawn latency) does not correspond to
  real elapsed guest time - don't use it to validate a `sleep_ticks()`-style
  duration.
- **A `screendump` taken only a couple seconds after boot can catch a
  newly-spawned ring3 window's `_start()` still mid-execution, or catch one
  redraw function's several *separate* `compositor_redraw()`-triggering
  syscalls half-applied** (each `window_fill_rect`/`window_draw_text` call
  independently blits, so a function that clears-then-redraws several text
  rows can be screendumped between two of those steps) - as the boot
  sequence has grown (more auto-spawned GUI apps, more round-robin tasks),
  this has produced apparent "this button's label never renders" or "this
  whole block is blank" bugs that were actually just "give it more real
  wall-clock time" (10-15s, not 2-5s) under QEMU/TCG's software emulation
  with no `-enable-kvm`. Before spending real effort disassembling code to
  chase a rendering bug, re-screendump after a longer wait first - and
  separately, try a full `make clean && make kernel.elf` rebuild, since a
  stale ring3-program build (its multi-step Makefile sub-pipeline appears
  less airtight against staleness than the main `C_OBJS` `.d`-tracked path)
  has also produced this exact symptom at least once.
- **QEMU monitor `mouse_button` (pressing a virtual PS/2 mouse button)
  permanently breaks `sendkey` keyboard delivery for the rest of that QEMU
  session** - confirmed by reproducing it twice: after `mouse_button 1`,
  every subsequent `sendkey` (even a single unrelated key) produces zero
  effect and zero echo in `serial.log`, while the timer/idle heartbeat
  keeps running (not a full VM hang - the CPU and other IRQs stay alive,
  just keyboard IRQ1 delivery specifically). `mouse_move` alone does NOT
  cause this. Root cause not found (candidate: mouse.c's IRQ handler not
  correctly EOI'ing the slave PIC, wedging IRQ1 behind it on the shared
  cascade) - real enough to be worth investigating as its own bug, but out
  of scope for whatever feature you're testing when you hit it. Workaround
  for testing a click: type the triggering command first, THEN fire
  `mouse_button` - do not plan to type anything else in that QEMU session
  afterward. **Instead of a follow-up shell command, use `screendump`
  (below) to verify the result** - it needs no guest keyboard input at all,
  so it sidesteps this bug entirely.
- **Command batching (many `sendkey`/monitor round trips issued too fast)
  can occasionally hang** - keep the `sleep 0.1` between keystrokes and a
  `sleep 1`+ pause after the final `ret` before reading `serial.log`.
- **`mouse_move dx dy` deltas are relative, not absolute pixels on an
  0-32767 tablet scale** - they map ~1:1 to real screen pixels in this
  kernel's driver (confirmed: `mouse_move 100 0` shifted the on-screen
  cursor by ~100px). The cursor starts at a fixed `(400,300)` every fresh
  boot (`kernel/drivers/mouse/mouse.c`'s init values). Empirically, a
  *positive* `dy` argument moves the cursor *down* the screen (increases
  `g_mouse_y`) - net effect confirmed by observation, not re-derived from
  `mouse.c`'s own `g_mouse_y = g_mouse_y - dy` line, so don't assume the
  opposite from reading the source alone. Before committing to a
  `mouse_button` click, do one `screendump` first to confirm the cursor
  actually landed on the target - a few-pixel miscalculation (e.g. landing
  1px above a popup's top edge) misses silently, with no error, costing a
  retry cycle.

## 6. Visual verification via `screendump` (no guest keyboard needed)

For GUI features (window/compositor/font/mouse work), a pixel-value
readback via a shell command is the primary assertion (see §4), but a real
screenshot is a strong secondary check - and the *only* way to verify
anything after a `mouse_button` press, since that kills further keyboard
input for the rest of the boot (§5). QEMU's monitor `screendump` captures
the display straight from its internal framebuffer state, entirely
independent of the guest's keyboard - it works even headless (`-display
none`) and even after the mouse_button bug has fired:

```bash
echo "screendump /absolute/path/out.ppm" | socat - unix-connect:qemu-mon.sock
```

`screendump` only writes PPM. Convert to something the Read tool displays
well:
```bash
python3 -c "from PIL import Image; Image.open('/absolute/path/out.ppm').save('/absolute/path/out.png')"
```
Then use the Read tool on the `.png` directly - it's a real screenshot, so
this catches things a handful of hand-picked pixel checks might miss (e.g.
confirms a whole window's layout looks right, not just 2-3 sampled points).
Delete the `.ppm`/`.png` when done - they're scratch verification output,
not deliverables.

## 7. Cleanup

```bash
pkill -f "qemu-system-x86_64.*kernel.elf"   # run this alone, not chained (see gotcha above)
```
```bash
rm -f serial.log qemu-mon.sock
```

Leftover QEMU processes or a stale monitor socket from a prior run will
make the next test's `ps aux`/`socat` connections ambiguous or fail
outright - always check for and clear stragglers before starting a new run.

## Delegating this

For a confirmation run (not active debugging), hand this off to the
`kernel-qemu-tester` agent rather than running it inline - give it the
exact shell command(s) to run and the expected hand-computed value(s) to
check against.
