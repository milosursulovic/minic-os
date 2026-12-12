// Hand-written ext2 driver (Faza I point 6) - see ext2.h for scope.
//
// On-disk layout, all little-endian:
//   byte 1024: superblock (1024 bytes)
//   block first_data_block+1: group descriptor table (32 bytes/group)
//   per group: block bitmap, inode bitmap, inode table, data blocks
// Block numbers are absolute; inode numbers start at 1 (2 = root).

#include "ext2.h"
#include "../blockdev/blockdev.h"
#include "../vfs/vfs.h"
#include "../../drivers/rtc/rtc.h"

#define EXT2_SUPER_MAGIC 0xEF53
#define EXT2_ROOT_INO 2
#define EXT2_GOOD_OLD_FIRST_INO 11
#define EXT2_GOOD_OLD_INODE_SIZE 128
#define EXT2_NDIR_BLOCKS 12
#define EXT2_IND_BLOCK 12
#define EXT2_DIND_BLOCK 13
#define EXT2_TIND_BLOCK 14
#define EXT2_MAX_BLOCK_SIZE 4096
#define EXT2_NAME_MAX 255
#define EXT2_GROUP_DESC_SIZE 32
#define EXT2_GDT_MAX_BYTES 8192  // 256 groups

#define EXT2_S_IFMT 0xF000
#define EXT2_S_IFREG 0x8000
#define EXT2_S_IFDIR 0x4000

#define EXT2_FT_REG_FILE 1
#define EXT2_FT_DIR 2

#define EXT2_INDEX_FL 0x1000

#define EXT2_STATE_VALID 0x0001
#define EXT2_STATE_ERROR 0x0002

#define EXT2_INCOMPAT_FILETYPE 0x0002
#define EXT2_INCOMPAT_SUPPORTED EXT2_INCOMPAT_FILETYPE
// sparse_super, large_file, btree_dir: nothing a reader or a writer of
// small files has to do differently.
#define EXT2_RO_COMPAT_SUPPORTED 0x0007

// Superblock field offsets.
#define SB_INODES_COUNT 0
#define SB_BLOCKS_COUNT 4
#define SB_FREE_BLOCKS 12
#define SB_FREE_INODES 16
#define SB_FIRST_DATA_BLOCK 20
#define SB_LOG_BLOCK_SIZE 24
#define SB_BLOCKS_PER_GROUP 32
#define SB_INODES_PER_GROUP 40
#define SB_WTIME 48
#define SB_MAGIC 56
#define SB_STATE 58
#define SB_REV_LEVEL 76
#define SB_FIRST_INO 84
#define SB_INODE_SIZE 88
#define SB_FEATURE_INCOMPAT 96
#define SB_FEATURE_RO_COMPAT 100

// Group descriptor field offsets.
#define GD_BLOCK_BITMAP 0
#define GD_INODE_BITMAP 4
#define GD_INODE_TABLE 8
#define GD_FREE_BLOCKS 12
#define GD_FREE_INODES 14
#define GD_USED_DIRS 16

// The first 128 bytes of an on-disk inode (every revision has at least
// these; a larger inode_size just has extra bytes after, which writes
// leave untouched). Naturally aligned, so no packing needed.
typedef struct {
    uint16_t mode;
    uint16_t uid;
    uint32_t size;
    uint32_t atime;
    uint32_t ctime;
    uint32_t mtime;
    uint32_t dtime;
    uint16_t gid;
    uint16_t links_count;
    uint32_t blocks;  // in 512-byte units, including indirect blocks
    uint32_t flags;
    uint32_t osd1;
    uint32_t block[15];
    uint32_t generation;
    uint32_t file_acl;
    uint32_t size_high;
    uint32_t faddr;
    uint8_t osd2[12];
} ext2_inode;

_Static_assert(sizeof(ext2_inode) == 128, "ext2 inode layout");

typedef struct {
    bool mounted;
    bool writable;
    bool filetype;  // directory entries carry a file-type byte
    uint32_t block_size;
    uint32_t sectors_per_block;
    uint32_t ptrs_per_block;
    uint32_t blocks_count;
    uint32_t inodes_count;
    uint32_t first_data_block;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t group_count;
    uint32_t inode_size;
    uint32_t first_ino;
    uint32_t gdt_block;
    uint32_t gdt_blocks;
} ext2_state;

static ext2_state g_ext2;
static uint8_t g_super[1024];
static uint8_t g_gdt[EXT2_GDT_MAX_BYTES];

// One buffer per concurrent use, so no helper clobbers a caller's block:
// directory scans, data blocks, inode-table blocks, bitmaps, and one per
// indirect level (free_tree() recursion and bmap() walk down through
// levels 3 -> 1 at once).
static uint8_t g_dir_buf[EXT2_MAX_BLOCK_SIZE];
static uint8_t g_data_buf[EXT2_MAX_BLOCK_SIZE];
static uint8_t g_inode_buf[EXT2_MAX_BLOCK_SIZE];
static uint8_t g_bitmap_buf[EXT2_MAX_BLOCK_SIZE];
static uint8_t g_ind_buf[3][EXT2_MAX_BLOCK_SIZE];
// Block caches - without them a 300KB file took one bitmap read+write
// per allocated block and re-read every indirect block for every data
// block (5+ disk round trips per 1KB). Block numbers, 0 = nothing cached.
// Changes to both are written back when the cache slot moves to another
// block, else once by flush_metadata() at the end of every change - all
// of which already run with interrupts off, start to end.
static uint32_t g_ind_block[3];
static bool g_ind_dirty[3];
static uint32_t g_bitmap_block;
static bool g_bitmap_dirty;
static uint8_t g_zero_block[EXT2_MAX_BLOCK_SIZE];

// Every public call runs with interrupts off: the volume's metadata is
// updated in several steps, and a preempting task touching the same
// volume mid-update would see (and write back) a half-done state. PIO
// disk access polls, so it doesn't need interrupts.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    if ((saved_flags & 0x200) != 0) {
        __asm__ volatile("sti" : : : "memory");
    }
}

static uint16_t rd16(const uint8_t* p) {
    return (uint16_t) (p[0] | ((uint16_t) p[1] << 8));
}

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static void wr16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
}

static void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
    p[2] = (uint8_t) (v >> 16);
    p[3] = (uint8_t) (v >> 24);
}

static void copy_bytes(uint8_t* dst, const uint8_t* src, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        dst[i] = src[i];
        i = i + 1;
    }
}

static void zero_bytes(uint8_t* dst, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        dst[i] = 0;
        i = i + 1;
    }
}

// Seconds since 1970-01-01 from the CMOS clock (days-from-civil).
static uint32_t unix_now(void) {
    uint8_t hour, minute, second, day, month;
    uint16_t year;
    rtc_read_time(&hour, &minute, &second);
    rtc_read_date(&day, &month, &year);
    int32_t y = (int32_t) year - (month <= 2 ? 1 : 0);
    int32_t era = y / 400;
    int32_t yoe = y - era * 400;
    int32_t mp = (int32_t) month + (month > 2 ? -3 : 9);
    int32_t doy = (153 * mp + 2) / 5 + (int32_t) day - 1;
    int32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int32_t days = era * 146097 + doe - 719468;
    return (uint32_t) days * 86400u + (uint32_t) hour * 3600u + (uint32_t) minute * 60u + second;
}

// --- block I/O ---

// `count` consecutive blocks from `block` on.
static bool read_blocks(uint32_t block, uint32_t count, uint8_t* buf) {
    return blockdev_read_sectors(BLOCKDEV_EXT2, block * g_ext2.sectors_per_block, count * g_ext2.sectors_per_block,
                                 buf);
}

static bool read_block(uint32_t block, uint8_t* buf) {
    return read_blocks(block, 1, buf);
}

static bool write_block(uint32_t block, const uint8_t* buf) {
    // Anything else written over a cached indirect block makes the copy stale.
    for (uint32_t l = 0; l < 3; l++) {
        if (g_ind_block[l] == block && buf != g_ind_buf[l]) {
            g_ind_block[l] = 0;
            g_ind_dirty[l] = false;  // superseded by this write
        }
    }
    uint32_t s = 0;
    while (s < g_ext2.sectors_per_block) {
        if (!blockdev_write_sector(BLOCKDEV_EXT2, block * g_ext2.sectors_per_block + s, (uint8_t*) &buf[s * 512])) {
            return false;
        }
        s = s + 1;
    }
    return true;
}

static uint8_t* group_desc(uint32_t group) {
    return &g_gdt[group * EXT2_GROUP_DESC_SIZE];
}

// --- the cached bitmap block (block or inode bitmap, one at a time) ---

static bool bitmap_flush(void) {
    if (g_bitmap_dirty) {
        if (!write_block(g_bitmap_block, g_bitmap_buf)) {
            return false;
        }
        g_bitmap_dirty = false;
    }
    return true;
}

// Makes g_bitmap_buf hold `block`, writing back the one it replaces.
static bool bitmap_load(uint32_t block) {
    if (block == g_bitmap_block) {
        return true;
    }
    if (!bitmap_flush()) {
        return false;
    }
    if (!read_block(block, g_bitmap_buf)) {
        g_bitmap_block = 0;
        return false;
    }
    g_bitmap_block = block;
    return true;
}

static bool ind_flush(uint32_t level) {
    if (g_ind_dirty[level]) {
        if (!write_block(g_ind_block[level], g_ind_buf[level])) {
            return false;
        }
        g_ind_dirty[level] = false;
    }
    return true;
}

// Superblock (sectors 2-3, whatever the block size) + the whole group
// descriptor table (+ the cached bitmap and indirect blocks) - written
// after every metadata change.
static bool flush_metadata(void) {
    if (!ind_flush(0) || !ind_flush(1) || !ind_flush(2) || !bitmap_flush()) {
        return false;
    }
    wr32(&g_super[SB_WTIME], unix_now());
    if (!blockdev_write_sector(BLOCKDEV_EXT2, 2, &g_super[0])
        || !blockdev_write_sector(BLOCKDEV_EXT2, 3, &g_super[512])) {
        return false;
    }
    uint32_t b = 0;
    while (b < g_ext2.gdt_blocks) {
        if (!write_block(g_ext2.gdt_block + b, &g_gdt[b * g_ext2.block_size])) {
            return false;
        }
        b = b + 1;
    }
    return true;
}

// --- inodes ---

static bool inode_location(uint32_t ino, uint32_t* block_out, uint32_t* offset_out) {
    if (ino == 0 || ino > g_ext2.inodes_count) {
        return false;
    }
    uint32_t group = (ino - 1) / g_ext2.inodes_per_group;
    uint32_t index = (ino - 1) % g_ext2.inodes_per_group;
    uint32_t byte = index * g_ext2.inode_size;
    *block_out = rd32(&group_desc(group)[GD_INODE_TABLE]) + byte / g_ext2.block_size;
    *offset_out = byte % g_ext2.block_size;
    return true;
}

static bool read_inode(uint32_t ino, ext2_inode* out) {
    uint32_t block;
    uint32_t offset;
    if (!inode_location(ino, &block, &offset) || !read_block(block, g_inode_buf)) {
        return false;
    }
    copy_bytes((uint8_t*) out, &g_inode_buf[offset], sizeof(ext2_inode));
    return true;
}

static bool write_inode(uint32_t ino, const ext2_inode* in) {
    uint32_t block;
    uint32_t offset;
    if (!inode_location(ino, &block, &offset) || !read_block(block, g_inode_buf)) {
        return false;
    }
    copy_bytes(&g_inode_buf[offset], (const uint8_t*) in, sizeof(ext2_inode));
    return write_block(block, g_inode_buf);
}

static bool is_dir(const ext2_inode* in) {
    return (in->mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
}

static bool is_regular(const ext2_inode* in) {
    return (in->mode & EXT2_S_IFMT) == EXT2_S_IFREG;
}

// --- allocation (bitmaps + free counters) ---

static uint32_t group_block_count(uint32_t group) {
    uint32_t start = g_ext2.first_data_block + group * g_ext2.blocks_per_group;
    uint32_t left = g_ext2.blocks_count - start;
    return left < g_ext2.blocks_per_group ? left : g_ext2.blocks_per_group;
}

static uint32_t alloc_block(void) {
    uint32_t group = 0;
    while (group < g_ext2.group_count) {
        uint8_t* gd = group_desc(group);
        if (rd16(&gd[GD_FREE_BLOCKS]) != 0) {
            uint32_t bitmap = rd32(&gd[GD_BLOCK_BITMAP]);
            if (!bitmap_load(bitmap)) {
                return 0;
            }
            uint32_t count = group_block_count(group);
            uint32_t bit = 0;
            while (bit < count) {
                if ((g_bitmap_buf[bit / 8] & (1 << (bit % 8))) == 0) {
                    g_bitmap_buf[bit / 8] = (uint8_t) (g_bitmap_buf[bit / 8] | (1 << (bit % 8)));
                    g_bitmap_dirty = true;
                    wr16(&gd[GD_FREE_BLOCKS], (uint16_t) (rd16(&gd[GD_FREE_BLOCKS]) - 1));
                    wr32(&g_super[SB_FREE_BLOCKS], rd32(&g_super[SB_FREE_BLOCKS]) - 1);
                    return g_ext2.first_data_block + group * g_ext2.blocks_per_group + bit;
                }
                bit = bit + 1;
            }
        }
        group = group + 1;
    }
    return 0;
}

static void free_block(uint32_t block) {
    if (block < g_ext2.first_data_block || block >= g_ext2.blocks_count) {
        return;  // corrupt pointer - never clear a bit outside the volume
    }
    for (uint32_t l = 0; l < 3; l++) {
        if (g_ind_block[l] == block) {
            g_ind_block[l] = 0;  // may come back as anything else
            g_ind_dirty[l] = false;
        }
    }
    uint32_t rel = block - g_ext2.first_data_block;
    uint32_t group = rel / g_ext2.blocks_per_group;
    uint32_t bit = rel % g_ext2.blocks_per_group;
    uint8_t* gd = group_desc(group);
    uint32_t bitmap = rd32(&gd[GD_BLOCK_BITMAP]);
    if (!bitmap_load(bitmap) || (g_bitmap_buf[bit / 8] & (1 << (bit % 8))) == 0) {
        return;  // already free - don't double-count
    }
    g_bitmap_buf[bit / 8] = (uint8_t) (g_bitmap_buf[bit / 8] & ~(1 << (bit % 8)));
    g_bitmap_dirty = true;
    wr16(&gd[GD_FREE_BLOCKS], (uint16_t) (rd16(&gd[GD_FREE_BLOCKS]) + 1));
    wr32(&g_super[SB_FREE_BLOCKS], rd32(&g_super[SB_FREE_BLOCKS]) + 1);
}

static uint32_t alloc_inode(bool directory) {
    uint32_t group = 0;
    while (group < g_ext2.group_count) {
        uint8_t* gd = group_desc(group);
        if (rd16(&gd[GD_FREE_INODES]) != 0) {
            uint32_t bitmap = rd32(&gd[GD_INODE_BITMAP]);
            if (!bitmap_load(bitmap)) {
                return 0;
            }
            uint32_t bit = 0;
            while (bit < g_ext2.inodes_per_group) {
                uint32_t ino = group * g_ext2.inodes_per_group + bit + 1;
                if (ino >= g_ext2.first_ino && (g_bitmap_buf[bit / 8] & (1 << (bit % 8))) == 0) {
                    g_bitmap_buf[bit / 8] = (uint8_t) (g_bitmap_buf[bit / 8] | (1 << (bit % 8)));
                    g_bitmap_dirty = true;
                    wr16(&gd[GD_FREE_INODES], (uint16_t) (rd16(&gd[GD_FREE_INODES]) - 1));
                    if (directory) {
                        wr16(&gd[GD_USED_DIRS], (uint16_t) (rd16(&gd[GD_USED_DIRS]) + 1));
                    }
                    wr32(&g_super[SB_FREE_INODES], rd32(&g_super[SB_FREE_INODES]) - 1);
                    return ino;
                }
                bit = bit + 1;
            }
        }
        group = group + 1;
    }
    return 0;
}

static void free_inode(uint32_t ino, bool directory) {
    uint32_t group = (ino - 1) / g_ext2.inodes_per_group;
    uint32_t bit = (ino - 1) % g_ext2.inodes_per_group;
    uint8_t* gd = group_desc(group);
    uint32_t bitmap = rd32(&gd[GD_INODE_BITMAP]);
    if (!bitmap_load(bitmap) || (g_bitmap_buf[bit / 8] & (1 << (bit % 8))) == 0) {
        return;
    }
    g_bitmap_buf[bit / 8] = (uint8_t) (g_bitmap_buf[bit / 8] & ~(1 << (bit % 8)));
    g_bitmap_dirty = true;
    wr16(&gd[GD_FREE_INODES], (uint16_t) (rd16(&gd[GD_FREE_INODES]) + 1));
    if (directory) {
        wr16(&gd[GD_USED_DIRS], (uint16_t) (rd16(&gd[GD_USED_DIRS]) - 1));
    }
    wr32(&g_super[SB_FREE_INODES], rd32(&g_super[SB_FREE_INODES]) + 1);
}

// --- logical -> physical block mapping ---

// Physical block holding file block `fblock`, or 0 for a hole. With
// allocate, missing data and indirect blocks are allocated (indirect
// ones zeroed) and in->block[]/in->blocks updated - the caller writes
// the inode back. 0 with allocate = out of space or I/O error.
static uint32_t bmap(ext2_inode* in, uint32_t fblock, bool allocate) {
    uint32_t p = g_ext2.ptrs_per_block;
    if (fblock < EXT2_NDIR_BLOCKS) {
        if (in->block[fblock] == 0 && allocate) {
            uint32_t b = alloc_block();
            if (b == 0) {
                return 0;
            }
            in->block[fblock] = b;
            in->blocks = in->blocks + g_ext2.sectors_per_block;
        }
        return in->block[fblock];
    }
    uint32_t indices[3];
    uint32_t levels;
    uint32_t slot;
    fblock = fblock - EXT2_NDIR_BLOCKS;
    if (fblock < p) {
        slot = EXT2_IND_BLOCK;
        levels = 1;
        indices[0] = fblock;
    } else {
        fblock = fblock - p;
        if (fblock < p * p) {
            slot = EXT2_DIND_BLOCK;
            levels = 2;
            indices[0] = fblock / p;
            indices[1] = fblock % p;
        } else {
            fblock = fblock - p * p;
            if (fblock / (p * p) >= p) {
                return 0;  // beyond what triple-indirect addresses
            }
            slot = EXT2_TIND_BLOCK;
            levels = 3;
            indices[0] = fblock / (p * p);
            indices[1] = (fblock / p) % p;
            indices[2] = fblock % p;
        }
    }
    uint32_t current = in->block[slot];
    if (current == 0) {
        if (!allocate) {
            return 0;
        }
        current = alloc_block();
        if (current == 0 || !write_block(current, g_zero_block)) {
            return 0;
        }
        in->block[slot] = current;
        in->blocks = in->blocks + g_ext2.sectors_per_block;
    }
    uint32_t level = 0;
    while (level < levels) {
        uint8_t* buf = g_ind_buf[level];
        if (g_ind_block[level] != current) {
            if (!ind_flush(level) || !read_block(current, buf)) {
                g_ind_block[level] = 0;
                return 0;
            }
            g_ind_block[level] = current;
        }
        uint32_t next = rd32(&buf[indices[level] * 4]);
        if (next == 0) {
            if (!allocate) {
                return 0;
            }
            next = alloc_block();
            if (next == 0) {
                return 0;
            }
            bool last = level + 1 == levels;
            if (!last && !write_block(next, g_zero_block)) {
                return 0;
            }
            wr32(&buf[indices[level] * 4], next);
            g_ind_dirty[level] = true;
            in->blocks = in->blocks + g_ext2.sectors_per_block;
        }
        current = next;
        level = level + 1;
    }
    return current;
}

// Blocks (data + indirect) a file of n data blocks occupies.
static uint32_t blocks_needed(uint32_t n) {
    uint32_t p = g_ext2.ptrs_per_block;
    uint32_t total = n;
    if (n <= EXT2_NDIR_BLOCKS) {
        return total;
    }
    n = n - EXT2_NDIR_BLOCKS;
    total = total + 1;  // single-indirect block
    if (n <= p) {
        return total;
    }
    n = n - p;
    uint32_t dind = n < p * p ? n : p * p;
    total = total + 1 + (dind + p - 1) / p;
    if (n <= p * p) {
        return total;
    }
    n = n - p * p;
    total = total + 1 + (n + p * p - 1) / (p * p) + (n + p - 1) / p;
    return total;
}

static void free_tree(uint32_t block, uint32_t level) {
    if (block == 0) {
        return;
    }
    if (level > 0) {
        uint8_t* buf = g_ind_buf[level - 1];
        ind_flush(level - 1);  // reused here (recursion overwrites it)
        g_ind_block[level - 1] = 0;
        if (read_block(block, buf)) {
            uint32_t i = 0;
            while (i < g_ext2.ptrs_per_block) {
                free_tree(rd32(&buf[i * 4]), level - 1);
                i = i + 1;
            }
        }
    }
    free_block(block);
}

// Frees every block the inode owns and empties it (size 0).
static void truncate_inode(ext2_inode* in) {
    uint32_t i = 0;
    while (i < EXT2_NDIR_BLOCKS) {
        free_tree(in->block[i], 0);
        i = i + 1;
    }
    free_tree(in->block[EXT2_IND_BLOCK], 1);
    free_tree(in->block[EXT2_DIND_BLOCK], 2);
    free_tree(in->block[EXT2_TIND_BLOCK], 3);
    i = 0;
    while (i < 15) {
        in->block[i] = 0;
        i = i + 1;
    }
    in->blocks = 0;
    in->size = 0;
    in->size_high = 0;
}

// --- directories ---

static uint32_t rec_len_for(uint32_t name_len) {
    return (8 + name_len + 3) & ~3u;
}

// Validates the entry at `off` in a directory block: false = stop
// scanning this block (corrupt or end).
static bool entry_ok(const uint8_t* buf, uint32_t off) {
    if (off + 8 > g_ext2.block_size) {
        return false;
    }
    uint32_t rec_len = rd16(&buf[off + 4]);
    uint32_t name_len = buf[off + 6];
    return rec_len >= 8 && (rec_len & 3) == 0 && off + rec_len <= g_ext2.block_size && 8 + name_len <= rec_len;
}

static bool name_is(const uint8_t* entry, const char* name, uint32_t len) {
    if (entry[6] != len) {
        return false;
    }
    uint32_t i = 0;
    while (i < len) {
        if (entry[8 + i] != (uint8_t) name[i]) {
            return false;
        }
        i = i + 1;
    }
    return true;
}

static uint32_t dir_block_count(const ext2_inode* dir) {
    return dir->size / g_ext2.block_size;
}

static uint32_t find_in_dir(ext2_inode* dir, const char* name, uint32_t len) {
    uint32_t fb = 0;
    while (fb < dir_block_count(dir)) {
        uint32_t phys = bmap(dir, fb, false);
        if (phys != 0 && read_block(phys, g_dir_buf)) {
            uint32_t off = 0;
            while (entry_ok(g_dir_buf, off)) {
                uint32_t ino = rd32(&g_dir_buf[off]);
                if (ino != 0 && name_is(&g_dir_buf[off], name, len)) {
                    return ino;
                }
                off = off + rd16(&g_dir_buf[off + 4]);
            }
        }
        fb = fb + 1;
    }
    return 0;
}

// Walks "a/b/c" from the root; empty components ("a//b", trailing '/')
// are skipped, "" is the root itself. 0 = not found.
static uint32_t lookup(const char* path) {
    uint32_t ino = EXT2_ROOT_INO;
    int i = 0;
    for (;;) {
        while (path[i] == '/') {
            i = i + 1;
        }
        if (path[i] == '\0') {
            return ino;
        }
        int start = i;
        while (path[i] != '\0' && path[i] != '/') {
            i = i + 1;
        }
        uint32_t len = (uint32_t) (i - start);
        if (len > EXT2_NAME_MAX) {
            return 0;
        }
        ext2_inode dir;
        if (!read_inode(ino, &dir) || !is_dir(&dir)) {
            return 0;
        }
        ino = find_in_dir(&dir, &path[start], len);
        if (ino == 0) {
            return 0;
        }
    }
}

// Splits path into its parent directory's inode and the last component.
static bool resolve_parent(const char* path, uint32_t* parent_out, const char** name_out, uint32_t* len_out) {
    int end = 0;
    while (path[end] != '\0') {
        end = end + 1;
    }
    while (end > 0 && path[end - 1] == '/') {
        end = end - 1;
    }
    int start = end;
    while (start > 0 && path[start - 1] != '/') {
        start = start - 1;
    }
    uint32_t len = (uint32_t) (end - start);
    if (len == 0 || len > EXT2_NAME_MAX) {
        return false;
    }
    if ((len == 1 && path[start] == '.') || (len == 2 && path[start] == '.' && path[start + 1] == '.')) {
        return false;
    }
    char parent_path[256];
    if (start >= (int) sizeof(parent_path)) {
        return false;
    }
    int i = 0;
    while (i < start) {
        parent_path[i] = path[i];
        i = i + 1;
    }
    parent_path[i] = '\0';
    uint32_t parent = lookup(parent_path);
    if (parent == 0) {
        return false;
    }
    *parent_out = parent;
    *name_out = &path[start];
    *len_out = len;
    return true;
}

static void write_entry(uint8_t* at, uint32_t ino, uint32_t rec_len, const char* name, uint32_t len, uint8_t type) {
    wr32(&at[0], ino);
    wr16(&at[4], (uint16_t) rec_len);
    at[6] = (uint8_t) len;
    at[7] = g_ext2.filetype ? type : 0;
    uint32_t i = 0;
    while (i < len) {
        at[8 + i] = (uint8_t) name[i];
        i = i + 1;
    }
}

// Adds name -> ino to the directory, reusing slack in an existing block
// or appending a new block. Updates and writes back the directory inode.
static bool add_entry(uint32_t dir_ino, ext2_inode* dir, const char* name, uint32_t len, uint32_t ino, uint8_t type) {
    uint32_t needed = rec_len_for(len);
    uint32_t fb = 0;
    while (fb < dir_block_count(dir)) {
        uint32_t phys = bmap(dir, fb, false);
        if (phys != 0 && read_block(phys, g_dir_buf)) {
            uint32_t off = 0;
            while (entry_ok(g_dir_buf, off)) {
                uint32_t rec_len = rd16(&g_dir_buf[off + 4]);
                bool used = rd32(&g_dir_buf[off]) != 0;
                uint32_t used_len = used ? rec_len_for(g_dir_buf[off + 6]) : 0;
                if (rec_len - used_len >= needed) {
                    if (used) {
                        wr16(&g_dir_buf[off + 4], (uint16_t) used_len);
                        write_entry(&g_dir_buf[off + used_len], ino, rec_len - used_len, name, len, type);
                    } else {
                        write_entry(&g_dir_buf[off], ino, rec_len, name, len, type);
                    }
                    if (!write_block(phys, g_dir_buf)) {
                        return false;
                    }
                    goto done;
                }
                off = off + rec_len;
            }
        }
        fb = fb + 1;
    }
    {
        uint32_t phys = bmap(dir, dir_block_count(dir), true);
        if (phys == 0) {
            return false;
        }
        zero_bytes(g_dir_buf, g_ext2.block_size);
        write_entry(g_dir_buf, ino, g_ext2.block_size, name, len, type);
        if (!write_block(phys, g_dir_buf)) {
            return false;
        }
        dir->size = dir->size + g_ext2.block_size;
    }
done:
    dir->flags = dir->flags & ~(uint32_t) EXT2_INDEX_FL;  // the htree (if any) no longer matches
    dir->mtime = unix_now();
    dir->ctime = dir->mtime;
    return write_inode(dir_ino, dir);
}

// Removes the entry for name: merged into the previous entry's rec_len,
// or (first in its block) marked unused. Returns the inode it named.
static uint32_t remove_entry(uint32_t dir_ino, ext2_inode* dir, const char* name, uint32_t len) {
    uint32_t fb = 0;
    while (fb < dir_block_count(dir)) {
        uint32_t phys = bmap(dir, fb, false);
        if (phys != 0 && read_block(phys, g_dir_buf)) {
            uint32_t off = 0;
            int prev = -1;
            while (entry_ok(g_dir_buf, off)) {
                uint32_t ino = rd32(&g_dir_buf[off]);
                uint32_t rec_len = rd16(&g_dir_buf[off + 4]);
                if (ino != 0 && name_is(&g_dir_buf[off], name, len)) {
                    if (prev >= 0) {
                        wr16(&g_dir_buf[prev + 4], (uint16_t) (rd16(&g_dir_buf[prev + 4]) + rec_len));
                    } else {
                        wr32(&g_dir_buf[off], 0);
                    }
                    if (!write_block(phys, g_dir_buf)) {
                        return 0;
                    }
                    dir->flags = dir->flags & ~(uint32_t) EXT2_INDEX_FL;
                    dir->mtime = unix_now();
                    dir->ctime = dir->mtime;
                    write_inode(dir_ino, dir);
                    return ino;
                }
                prev = (int) off;
                off = off + rec_len;
            }
        }
        fb = fb + 1;
    }
    return 0;
}

static bool dir_is_empty(ext2_inode* dir) {
    uint32_t fb = 0;
    while (fb < dir_block_count(dir)) {
        uint32_t phys = bmap(dir, fb, false);
        if (phys != 0 && read_block(phys, g_dir_buf)) {
            uint32_t off = 0;
            while (entry_ok(g_dir_buf, off)) {
                if (rd32(&g_dir_buf[off]) != 0 && !name_is(&g_dir_buf[off], ".", 1)
                    && !name_is(&g_dir_buf[off], "..", 2)) {
                    return false;
                }
                off = off + rd16(&g_dir_buf[off + 4]);
            }
        }
        fb = fb + 1;
    }
    return true;
}

// --- public API ---

bool ext2_init(void) {
    g_ext2.mounted = false;
    g_ext2.writable = false;
    g_ind_block[0] = 0;
    g_ind_block[1] = 0;
    g_ind_block[2] = 0;
    g_ind_dirty[0] = false;
    g_ind_dirty[1] = false;
    g_ind_dirty[2] = false;
    g_bitmap_block = 0;
    g_bitmap_dirty = false;
    if (!blockdev_read_sector(BLOCKDEV_EXT2, 2, &g_super[0])
        || !blockdev_read_sector(BLOCKDEV_EXT2, 3, &g_super[512])) {
        return false;  // no third disk attached
    }
    if (rd16(&g_super[SB_MAGIC]) != EXT2_SUPER_MAGIC) {
        return false;
    }
    uint32_t log_block_size = rd32(&g_super[SB_LOG_BLOCK_SIZE]);
    if (log_block_size > 2) {
        return false;  // > 4K blocks
    }
    uint32_t rev = rd32(&g_super[SB_REV_LEVEL]);
    uint32_t incompat = rev >= 1 ? rd32(&g_super[SB_FEATURE_INCOMPAT]) : 0;
    uint32_t ro_compat = rev >= 1 ? rd32(&g_super[SB_FEATURE_RO_COMPAT]) : 0;
    if ((incompat & ~(uint32_t) EXT2_INCOMPAT_SUPPORTED) != 0) {
        return false;  // e.g. an ext3 needing journal recovery, or ext4 extents
    }

    g_ext2.block_size = 1024u << log_block_size;
    g_ext2.sectors_per_block = g_ext2.block_size / 512;
    g_ext2.ptrs_per_block = g_ext2.block_size / 4;
    g_ext2.blocks_count = rd32(&g_super[SB_BLOCKS_COUNT]);
    g_ext2.inodes_count = rd32(&g_super[SB_INODES_COUNT]);
    g_ext2.first_data_block = rd32(&g_super[SB_FIRST_DATA_BLOCK]);
    g_ext2.blocks_per_group = rd32(&g_super[SB_BLOCKS_PER_GROUP]);
    g_ext2.inodes_per_group = rd32(&g_super[SB_INODES_PER_GROUP]);
    g_ext2.inode_size = rev >= 1 ? rd16(&g_super[SB_INODE_SIZE]) : EXT2_GOOD_OLD_INODE_SIZE;
    g_ext2.first_ino = rev >= 1 ? rd32(&g_super[SB_FIRST_INO]) : EXT2_GOOD_OLD_FIRST_INO;
    g_ext2.filetype = (incompat & EXT2_INCOMPAT_FILETYPE) != 0;

    uint32_t bits_per_block = g_ext2.block_size * 8;
    if (g_ext2.blocks_per_group == 0 || g_ext2.blocks_per_group > bits_per_block
        || g_ext2.inodes_per_group == 0 || g_ext2.inodes_per_group > bits_per_block
        || g_ext2.inode_size < EXT2_GOOD_OLD_INODE_SIZE || g_ext2.inode_size > g_ext2.block_size
        || (g_ext2.inode_size & (g_ext2.inode_size - 1)) != 0
        || g_ext2.first_data_block >= g_ext2.blocks_count) {
        return false;
    }
    g_ext2.group_count = (g_ext2.blocks_count - g_ext2.first_data_block + g_ext2.blocks_per_group - 1)
        / g_ext2.blocks_per_group;
    uint32_t gdt_bytes = g_ext2.group_count * EXT2_GROUP_DESC_SIZE;
    g_ext2.gdt_blocks = (gdt_bytes + g_ext2.block_size - 1) / g_ext2.block_size;
    if (g_ext2.gdt_blocks * g_ext2.block_size > EXT2_GDT_MAX_BYTES) {
        return false;
    }
    g_ext2.gdt_block = g_ext2.first_data_block + 1;
    uint32_t b = 0;
    while (b < g_ext2.gdt_blocks) {
        if (!read_block(g_ext2.gdt_block + b, &g_gdt[b * g_ext2.block_size])) {
            return false;
        }
        b = b + 1;
    }
    zero_bytes(g_zero_block, sizeof(g_zero_block));

    uint16_t state = rd16(&g_super[SB_STATE]);
    g_ext2.writable = (ro_compat & ~(uint32_t) EXT2_RO_COMPAT_SUPPORTED) == 0
        && (state & EXT2_STATE_VALID) != 0 && (state & EXT2_STATE_ERROR) == 0;
    g_ext2.mounted = true;
    return true;
}

bool ext2_mounted(void) {
    return g_ext2.mounted;
}

bool ext2_writable(void) {
    return g_ext2.mounted && g_ext2.writable;
}

// Bytes [offset, offset + len) of a regular file (fewer at its end, 0
// past it); -1 if it isn't one or a block can't be read. Caller holds
// interrupts off (g_data_buf).
static int read_range_locked(const char* path, uint64_t offset, uint8_t* out_buffer, uint32_t len) {
    ext2_inode in;
    uint32_t ino = lookup(path);
    if (ino == 0 || !read_inode(ino, &in) || !is_regular(&in)) {
        return -1;
    }
    uint64_t size = in.size_high != 0 ? 0xFFFFFFFFu : in.size;
    if (offset >= size) {
        return 0;
    }
    uint64_t left = size - offset;
    uint32_t n = left < len ? (uint32_t) left : len;
    if (n > 0x7FFFFFFFu) {
        n = 0x7FFFFFFFu;  // the int return value
    }
    uint32_t done = 0;
    while (done < n) {
        uint64_t pos = offset + done;
        uint32_t fb = (uint32_t) (pos / g_ext2.block_size);
        uint32_t in_block = (uint32_t) (pos % g_ext2.block_size);
        uint32_t chunk = g_ext2.block_size - in_block;
        if (n - done < chunk) {
            chunk = n - done;
        }
        uint32_t phys = bmap(&in, fb, false);
        if (phys != 0 && in_block == 0 && n - done >= 2 * g_ext2.block_size) {
            // Whole blocks: read the run that lies consecutively on disk
            // straight into the output with one command.
            uint32_t max_run = (n - done) / g_ext2.block_size;
            uint32_t limit = BLOCKDEV_RUN_MAX / g_ext2.sectors_per_block;
            if (max_run > limit) {
                max_run = limit;
            }
            uint32_t run = 1;
            while (run < max_run && bmap(&in, fb + run, false) == phys + run) {
                run = run + 1;
            }
            if (!read_blocks(phys, run, &out_buffer[done])) {
                return -1;
            }
            done = done + run * g_ext2.block_size;
            continue;
        }
        if (phys == 0) {
            zero_bytes(&out_buffer[done], chunk);  // sparse hole
        } else if (read_block(phys, g_data_buf)) {
            copy_bytes(&out_buffer[done], &g_data_buf[in_block], chunk);
        } else {
            return -1;
        }
        done = done + chunk;
    }
    return (int) n;
}

int ext2_read_file(const char* path, uint8_t* out_buffer, uint32_t max_len) {
    if (!g_ext2.mounted) {
        return -1;
    }
    uint64_t flags = disable_interrupts();
    int result = read_range_locked(path, 0, out_buffer, max_len);
    restore_interrupts(flags);
    return result;
}

int ext2_read_at(const char* path, uint64_t offset, uint8_t* out_buffer, uint32_t len) {
    if (!g_ext2.mounted) {
        return -1;
    }
    uint64_t flags = disable_interrupts();
    int result = read_range_locked(path, offset, out_buffer, len);
    restore_interrupts(flags);
    return result;
}

static bool write_file_locked(const char* path, const uint8_t* data, uint32_t len) {
    uint32_t parent_ino;
    const char* name;
    uint32_t name_len;
    ext2_inode parent;
    if (!resolve_parent(path, &parent_ino, &name, &name_len) || !read_inode(parent_ino, &parent)
        || !is_dir(&parent)) {
        return false;
    }
    uint32_t now = unix_now();
    ext2_inode in;
    uint32_t ino = find_in_dir(&parent, name, name_len);
    bool created = false;
    if (ino != 0) {
        if (!read_inode(ino, &in) || !is_regular(&in)) {
            return false;
        }
        truncate_inode(&in);
    } else {
        ino = alloc_inode(false);
        if (ino == 0) {
            return false;
        }
        zero_bytes((uint8_t*) &in, sizeof(in));
        in.mode = EXT2_S_IFREG | 0644;
        in.links_count = 1;
        in.atime = now;
        in.ctime = now;
        in.mtime = now;
        created = true;
    }
    uint32_t data_blocks = (len + g_ext2.block_size - 1) / g_ext2.block_size;
    // Room check before touching anything: the new directory entry may
    // need one more block too.
    uint32_t needed = blocks_needed(data_blocks) + (created ? 1 : 0);
    if (needed > rd32(&g_super[SB_FREE_BLOCKS])) {
        if (created) {
            free_inode(ino, false);
        } else {
            write_inode(ino, &in);  // left empty - its old blocks are already gone
        }
        flush_metadata();
        return false;
    }
    uint32_t fb = 0;
    while (fb < data_blocks) {
        uint32_t phys = bmap(&in, fb, true);
        if (phys == 0) {
            break;
        }
        uint32_t offset = fb * g_ext2.block_size;
        uint32_t chunk = len - offset < g_ext2.block_size ? len - offset : g_ext2.block_size;
        copy_bytes(g_data_buf, &data[offset], chunk);
        zero_bytes(&g_data_buf[chunk], g_ext2.block_size - chunk);
        if (!write_block(phys, g_data_buf)) {
            break;
        }
        fb = fb + 1;
    }
    in.size = fb == data_blocks ? len : fb * g_ext2.block_size;
    in.mtime = now;
    in.ctime = now;
    bool ok = write_inode(ino, &in);
    if (ok && created) {
        ok = add_entry(parent_ino, &parent, name, name_len, ino, EXT2_FT_REG_FILE);
        if (!ok) {
            truncate_inode(&in);
            in.links_count = 0;
            in.dtime = now;
            write_inode(ino, &in);
            free_inode(ino, false);
        }
    }
    return flush_metadata() && ok && fb == data_blocks;
}

bool ext2_write_file(const char* path, const uint8_t* data, uint32_t len) {
    if (!ext2_writable()) {
        return false;
    }
    uint64_t flags = disable_interrupts();
    bool ok = write_file_locked(path, data, len);
    restore_interrupts(flags);
    return ok;
}

static bool delete_locked(const char* path) {
    uint32_t parent_ino;
    const char* name;
    uint32_t name_len;
    ext2_inode parent;
    if (!resolve_parent(path, &parent_ino, &name, &name_len) || !read_inode(parent_ino, &parent)) {
        return false;
    }
    uint32_t ino = find_in_dir(&parent, name, name_len);
    ext2_inode in;
    if (ino == 0 || !read_inode(ino, &in)) {
        return false;
    }
    bool directory = is_dir(&in);
    if (directory) {
        if (!dir_is_empty(&in)) {
            return false;
        }
    } else if (!is_regular(&in)) {
        return false;
    }
    if (remove_entry(parent_ino, &parent, name, name_len) != ino) {
        return false;
    }
    uint32_t now = unix_now();
    if (directory) {
        parent.links_count = (uint16_t) (parent.links_count - 1);  // its ".." pointed here
        write_inode(parent_ino, &parent);
        in.links_count = 0;
    } else {
        in.links_count = (uint16_t) (in.links_count - 1);
    }
    if (in.links_count == 0) {
        truncate_inode(&in);
        in.dtime = now;
        write_inode(ino, &in);
        free_inode(ino, directory);
    } else {
        in.ctime = now;
        write_inode(ino, &in);  // still reachable through another hard link
    }
    return flush_metadata();
}

bool ext2_delete_file(const char* path) {
    if (!ext2_writable()) {
        return false;
    }
    uint64_t flags = disable_interrupts();
    bool ok = delete_locked(path);
    restore_interrupts(flags);
    return ok;
}

static bool create_dir_locked(const char* path) {
    uint32_t parent_ino;
    const char* name;
    uint32_t name_len;
    ext2_inode parent;
    if (!resolve_parent(path, &parent_ino, &name, &name_len) || !read_inode(parent_ino, &parent)
        || !is_dir(&parent) || find_in_dir(&parent, name, name_len) != 0) {
        return false;
    }
    if (rd32(&g_super[SB_FREE_BLOCKS]) < 2) {
        return false;  // its own block + maybe one more for the parent's entry
    }
    uint32_t ino = alloc_inode(true);
    if (ino == 0) {
        return false;
    }
    uint32_t now = unix_now();
    ext2_inode in;
    zero_bytes((uint8_t*) &in, sizeof(in));
    in.mode = EXT2_S_IFDIR | 0755;
    in.links_count = 2;  // its entry in the parent + its own "."
    in.atime = now;
    in.ctime = now;
    in.mtime = now;
    uint32_t block = bmap(&in, 0, true);
    if (block == 0) {
        free_inode(ino, true);
        flush_metadata();
        return false;
    }
    zero_bytes(g_dir_buf, g_ext2.block_size);
    write_entry(&g_dir_buf[0], ino, 12, ".", 1, EXT2_FT_DIR);
    write_entry(&g_dir_buf[12], parent_ino, g_ext2.block_size - 12, "..", 2, EXT2_FT_DIR);
    in.size = g_ext2.block_size;
    bool ok = write_block(block, g_dir_buf) && write_inode(ino, &in);
    if (ok) {
        parent.links_count = (uint16_t) (parent.links_count + 1);  // the new ".."
        ok = add_entry(parent_ino, &parent, name, name_len, ino, EXT2_FT_DIR);
    }
    if (!ok) {
        truncate_inode(&in);
        in.links_count = 0;
        in.dtime = now;
        write_inode(ino, &in);
        free_inode(ino, true);
    }
    return flush_metadata() && ok;
}

bool ext2_create_dir(const char* path) {
    if (!ext2_writable()) {
        return false;
    }
    uint64_t flags = disable_interrupts();
    bool ok = create_dir_locked(path);
    restore_interrupts(flags);
    return ok;
}

static bool list_locked(const char* dir_path, int index, char* name_out, uint32_t* size_out, bool* is_dir_out) {
    ext2_inode dir;
    uint32_t dir_ino = lookup(dir_path);
    if (dir_ino == 0 || !read_inode(dir_ino, &dir) || !is_dir(&dir)) {
        return false;
    }
    int seen = 0;
    uint32_t fb = 0;
    while (fb < dir_block_count(&dir)) {
        uint32_t phys = bmap(&dir, fb, false);
        if (phys != 0 && read_block(phys, g_dir_buf)) {
            uint32_t off = 0;
            while (entry_ok(g_dir_buf, off)) {
                uint32_t ino = rd32(&g_dir_buf[off]);
                if (ino != 0 && !name_is(&g_dir_buf[off], ".", 1) && !name_is(&g_dir_buf[off], "..", 2)) {
                    if (seen == index) {
                        uint32_t len = g_dir_buf[off + 6];
                        if (len > VFS_LIST_NAME_MAX - 1) {
                            len = VFS_LIST_NAME_MAX - 1;
                        }
                        uint32_t i = 0;
                        while (i < len) {
                            name_out[i] = (char) g_dir_buf[off + 8 + i];
                            i = i + 1;
                        }
                        name_out[len] = '\0';
                        ext2_inode child;
                        if (!read_inode(ino, &child)) {
                            return false;
                        }
                        *is_dir_out = is_dir(&child);
                        *size_out = *is_dir_out ? 0 : child.size;
                        return true;
                    }
                    seen = seen + 1;
                }
                off = off + rd16(&g_dir_buf[off + 4]);
            }
        }
        fb = fb + 1;
    }
    return false;
}

bool ext2_list_entry(const char* dir_path, int index, char* name_out, uint32_t* size_out, bool* is_dir_out) {
    if (!g_ext2.mounted || index < 0) {
        return false;
    }
    uint64_t flags = disable_interrupts();
    bool ok = list_locked(dir_path, index, name_out, size_out, is_dir_out);
    restore_interrupts(flags);
    return ok;
}

bool ext2_stat_file(const char* path, uint32_t* size_out, bool* is_dir_out, uint16_t* uid_out, uint16_t* mode_out) {
    if (!g_ext2.mounted) {
        return false;
    }
    uint64_t flags = disable_interrupts();
    ext2_inode in;
    uint32_t ino = lookup(path);
    bool ok = ino != 0 && read_inode(ino, &in);
    if (ok) {
        *is_dir_out = is_dir(&in);
        *size_out = *is_dir_out ? 0 : in.size;
        *uid_out = in.uid;
        *mode_out = (uint16_t) (in.mode & 0x0FFF);
    }
    restore_interrupts(flags);
    return ok;
}

void ext2_free_counts(uint32_t* free_blocks_out, uint32_t* free_inodes_out) {
    *free_blocks_out = g_ext2.mounted ? rd32(&g_super[SB_FREE_BLOCKS]) : 0;
    *free_inodes_out = g_ext2.mounted ? rd32(&g_super[SB_FREE_INODES]) : 0;
}
