#!/usr/bin/env bash
# P8 check: the shared graphics libraries (proc/lib/inflate, png, ttf) give
# the same results everywhere they're built. Runs gfx_check.c on the host
# (ASan/UBSan), then boots QEMU and runs the kernel's `gfxtest` and the
# ring3 `gfxtest ring3`; the three outputs must be identical, and the
# inflate vectors (Python zlib's streams) must all pass.
#
#   tools/gfx_test/compare.sh        (after `make` and `make ext2disk`)
set -u
cd "$(dirname "$0")/../.."
OUT=build/gfx_test
mkdir -p $OUT
build/tools/gfx_host_test > $OUT/host.txt || { echo "host run failed"; exit 1; }

SOCK=/tmp/minic-gfx-mon.$$.sock  # not in the repo: Windows-mounted drives refuse Unix sockets
LOG=$OUT/serial.log
: > $LOG
qemu-system-x86_64 -kernel kernel.elf -display none -serial file:$LOG -monitor unix:$SOCK,server,nowait \
    -drive file=disk.img,format=raw,if=ide,index=0 -drive file=fat32.img,format=raw,if=ide,index=1 \
    -drive file=ext2.img,format=raw,if=ide,index=2 ${QEMU_EXTRA:-} -no-reboot -daemonize
sleep 10
type_line() {
    python3 - "$SOCK" "$1" <<'PY'
import socket, sys, time
names = {' ': 'spc', '3': '3'}
for k in [names.get(c, c) for c in sys.argv[2]] + ['ret']:
    s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); time.sleep(0.03)
    s.sendall(('sendkey ' + k + '\n').encode()); time.sleep(0.03); s.close(); time.sleep(0.07)
PY
}
type_line "gfxtest"
sleep 30
type_line "gfxtest ring3"
sleep 25
echo quit | python3 -c "import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect('$SOCK'); s.sendall(b'quit\n')" 2>/dev/null
sleep 1

# The kernel's lines come first, the ring3 program's carry a [task=...] tag.
tr -d '\000\r' < $LOG | grep -a 'gfx: ' | grep -v '\[task=' | sed 's/^.*\(gfx: \)/\1/; s/\.//g' > $OUT/kernel.txt
tr -d '\000\r' < $LOG | grep -a 'gfx: .*\[task=' | sed 's/^.*\(gfx: \)/\1/; s/ \[task=[^]]*\]//; s/\.//g' > $OUT/ring3.txt

status=0
for side in kernel ring3; do
    if diff -q $OUT/host.txt $OUT/$side.txt > /dev/null; then
        echo "$side: identical to the host ($(wc -l < $OUT/$side.txt) lines)"
    else
        echo "$side: DIFFERS from the host"
        diff $OUT/host.txt $OUT/$side.txt | head -20
        status=1
    fi
done
grep -E 'inflate vectors (passed|total)|done' $OUT/host.txt
exit $status
