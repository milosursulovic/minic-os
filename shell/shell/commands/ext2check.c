// `ext2check` - end-to-end check of the ext2 driver (Faza I point 6)
// through the VFS, against the volume the Makefile seeds with mke2fs.
// Every line prints a value with a hand-computable expected result; the
// files it leaves behind (/ext2/new.txt, /ext2/kdir/inner.bin) are then
// checked from the host with e2fsck -fn and debugfs.

#include "ext2check.h"
#include "../../../kernel/drivers/io/io.h"
#include "../../../kernel/lib/strings.h"
#include "../../../kernel/fs/vfs/vfs.h"
#include "../../../kernel/fs/ext2/ext2.h"
#include "../../../kernel/mm/heap/heap.h"

#define BIG_LINES 25000
#define BIG_LINE_LEN 12  // "line NNNNNN\n"
#define INNER_LEN 70000
#define TEMP_LEN 200000
#define BUF_LEN (BIG_LINES * BIG_LINE_LEN + 512)

static void report(const char* label, uint64_t value) {
    serial_print(label);
    vga_print(label);
    serial_print("0x");
    vga_print("0x");
    print_hex(value);
    serial_print("\n");
    vga_print("\n");
}

static void report_text(const char* label, const uint8_t* text, int len) {
    char line[64];
    int i = 0;
    while (i < len && i < 63) {
        line[i] = (char) text[i];
        i = i + 1;
    }
    line[i] = '\0';
    serial_print(label);
    vga_print(label);
    serial_print(line);
    vga_print(line);
    serial_print("\n");
    vga_print("\n");
}

static uint8_t inner_byte(uint32_t i) {
    return (uint8_t) (i * 31 + i / 1024);
}

// Lines of big.txt that don't read back as "line %06u\n".
static uint32_t count_bad_big_lines(const uint8_t* buf, int n) {
    if (n != BIG_LINES * BIG_LINE_LEN) {
        return BIG_LINES;
    }
    uint32_t bad = 0;
    uint32_t k = 0;
    while (k < BIG_LINES) {
        const uint8_t* l = &buf[k * BIG_LINE_LEN];
        uint32_t number = k + 1;
        bool ok = l[0] == 'l' && l[1] == 'i' && l[2] == 'n' && l[3] == 'e' && l[4] == ' ' && l[11] == '\n';
        int d = 10;
        while (d >= 5) {
            ok = ok && l[d] == (uint8_t) ('0' + number % 10);
            number = number / 10;
            d = d - 1;
        }
        if (!ok) {
            bad = bad + 1;
        }
        k = k + 1;
    }
    return bad;
}

void cmd_ext2check(void) {
    report("ext2: mounted=", ext2_mounted());
    report("ext2: writable=", ext2_writable());
    if (!ext2_writable()) {
        return;
    }

    uint8_t small[128];
    int n = vfs_read("/ext2/hello.txt", small, sizeof(small), 0);
    report("ext2: hello.txt len=", (uint64_t) (int64_t) n);
    report_text("ext2: hello.txt=", small, n);
    n = vfs_read("/ext2/docs/readme.txt", small, sizeof(small), 0);
    report_text("ext2: docs/readme.txt=", small, n);

    uint8_t* big = (uint8_t*) kalloc(BUF_LEN);
    if (big == NULL) {
        report("ext2: kalloc failed=", 1);
        return;
    }
    n = vfs_read("/ext2/big.txt", big, BUF_LEN, 0);
    report("ext2: big.txt len (300000=0x493e0)=", (uint64_t) (int64_t) n);
    report("ext2: big.txt bad lines=", count_bad_big_lines(big, n));

    int listed = 0;
    int i = 0;
    char name[VFS_LIST_NAME_MAX];
    uint32_t size;
    bool is_dir;
    while (vfs_list_entry("/ext2", i, name, &size, &is_dir)) {
        serial_print("ext2: ls ");
        serial_print(name);
        serial_print(is_dir ? "/ size=" : " size=");
        report("", size);
        listed = listed + 1;
        i = i + 1;
    }
    report("ext2: root entries=", (uint64_t) listed);

    const char* text = "written by minic-os ext2";
    bool wrote = vfs_write("/ext2/new.txt", (uint8_t*) text, (uint32_t) strlen_(text), 0);
    n = vfs_read("/ext2/new.txt", small, sizeof(small), 0);
    report("ext2: write new.txt ok=", wrote);
    report_text("ext2: new.txt=", small, n);

    bool made = vfs_mkdir("/ext2/kdir");
    uint32_t stat_size;
    bool stat_dir = false;
    uint8_t uid8;
    uint8_t mode8;
    bool kdir_ok = vfs_stat("/ext2/kdir", &stat_size, &stat_dir, &uid8, &mode8) && stat_dir;
    report("ext2: mkdir kdir (1 = new, 0 = from an earlier run)=", made);
    report("ext2: kdir is dir=", kdir_ok);
    uint32_t k = 0;
    while (k < INNER_LEN) {
        big[k] = inner_byte(k);
        k = k + 1;
    }
    report("ext2: write kdir/inner.bin (70000 bytes) ok=",
           vfs_write("/ext2/kdir/inner.bin", big, INNER_LEN, 0));
    k = 0;
    while (k < INNER_LEN) {
        big[k] = 0;
        k = k + 1;
    }
    n = vfs_read("/ext2/kdir/inner.bin", big, BUF_LEN, 0);
    uint32_t mismatches = 0;
    k = 0;
    while (k < INNER_LEN) {
        if (big[k] != inner_byte(k)) {
            mismatches = mismatches + 1;
        }
        k = k + 1;
    }
    report("ext2: inner.bin len (70000=0x11170)=", (uint64_t) (int64_t) n);
    report("ext2: inner.bin mismatches=", mismatches);

    // Leak check: a 200000-byte file = 196 data blocks + 1 single-
    // indirect block = 197 (0xc5) blocks and 1 inode; deleting it must
    // give back exactly that.
    uint32_t free_blocks0;
    uint32_t free_inodes0;
    uint32_t free_blocks1;
    uint32_t free_inodes1;
    uint32_t free_blocks2;
    uint32_t free_inodes2;
    ext2_free_counts(&free_blocks0, &free_inodes0);
    bool temp_ok = vfs_write("/ext2/temp.bin", big, TEMP_LEN, 0);
    ext2_free_counts(&free_blocks1, &free_inodes1);
    bool deleted = vfs_delete("/ext2/temp.bin", 0);
    ext2_free_counts(&free_blocks2, &free_inodes2);
    report("ext2: temp.bin write ok=", temp_ok);
    report("ext2: temp.bin blocks used (0xc5)=", free_blocks0 - free_blocks1);
    report("ext2: temp.bin inodes used=", free_inodes0 - free_inodes1);
    report("ext2: delete temp.bin ok=", deleted);
    report("ext2: blocks leaked=", free_blocks0 - free_blocks2);
    report("ext2: inodes leaked=", free_inodes0 - free_inodes2);
    report("ext2: stat after delete=", vfs_stat("/ext2/temp.bin", &stat_size, &stat_dir, &uid8, &mode8));

    report("ext2: delete non-empty docs/ refused=", !vfs_delete("/ext2/docs", 0));
    bool gone_made = vfs_mkdir("/ext2/gone");
    bool gone_deleted = vfs_delete("/ext2/gone", 0);
    ext2_free_counts(&free_blocks1, &free_inodes1);
    report("ext2: mkdir+rmdir gone ok=", gone_made && gone_deleted);
    report("ext2: mkdir+rmdir blocks leaked=", free_blocks2 - free_blocks1);
    report("ext2: mkdir+rmdir inodes leaked=", free_inodes2 - free_inodes1);

    uint16_t uid;
    uint16_t mode;
    bool is_dir2;
    ext2_stat_file("big.txt", &size, &is_dir2, &uid, &mode);
    report("ext2: big.txt uid (host's)=", uid);
    report("ext2: big.txt mode=", mode);
    ext2_stat_file("new.txt", &size, &is_dir2, &uid, &mode);
    report("ext2: new.txt uid=", uid);
    report("ext2: new.txt mode (0644=0x1a4)=", mode);

    kfree(big);
}
