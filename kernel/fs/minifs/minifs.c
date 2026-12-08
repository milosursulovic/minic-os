// MiniFS: a real hierarchical filesystem, not a flat one - each directory
// (root or any subdirectory) is still exactly one fixed 512-byte sector
// of 16 dir_entry slots, byte-for-byte the same shape this file has
// always used; an entry just now can point to ANOTHER directory sector
// instead of only file data (is_dir), so the 16-per-sector cap is a
// per-directory-level limit, not a whole-filesystem one - the tree as a
// whole is bounded only by real disk space.
//   LBA 500 superblock, LBA 501 root directory, LBA 502+ data (both file
//   data AND subdirectory sectors come from the same pool).
//
// Free space (Faza II point 29 - packages need room that comes back): a
// bitmap of used sectors, one bit each, in the disk's last sectors,
// cached in memory. Files are contiguous, allocated first fit; deleting a
// file or an (empty) directory frees its sectors. A disk formatted before
// the bitmap existed (bitmap_lba == 0: the old never-reclaiming bump
// allocator) is upgraded the first time it's written - everything below
// its next_free_lba is marked used. Without a known disk size (a backend
// that doesn't report one) the old bump allocator stays.

#include "minifs.h"
#include "../blockdev/blockdev.h"
#include "../../lib/strings.h"

static const uint32_t SUPERBLOCK_LBA = 500;
static const uint32_t ROOT_LBA = 501;
static const uint32_t DATA_START_LBA = 502;
static const uint32_t MAX_FILES = 16;
static const uint32_t MAX_PATH_DEPTH = 8;
static const uint32_t MINIFS_MAGIC = 0x3153464D;  // "MFS1"

typedef struct {
    uint32_t magic;
    uint32_t file_count;
    uint32_t next_free_lba;   // the bump allocator's (and the upgrade's) high-water mark
    uint32_t total_sectors;   // the free-space bitmap's fields; all 0 on an old disk
    uint32_t bitmap_lba;
    uint32_t bitmap_sectors;
} superblock;

#define BITMAP_MAX_BYTES 32768  // disks up to 128 MB
static uint8_t g_bitmap[BITMAP_MAX_BYTES];
static bool g_bitmap_loaded;
static uint32_t g_total_sectors;
static uint32_t g_bitmap_lba;
static uint32_t g_bitmap_sectors;

// Exactly 32 bytes so 16 entries exactly fill one 512-byte sector:
// name(20)+start_lba(4)+size_bytes(4)+used(1)+is_dir(1)+owner_uid(1)+
// mode(1) = 32, no padding either way. owner_uid/mode were added for
// real UID-based permissions (kernel-qemu-test milestone "File ownership
// + permission enforcement") - every file that predates this feature has
// both fields at 0 (mkfs zeroes the whole directory sector, and nothing
// ever wrote these two specific bytes before), and mode==0 means "no
// restriction" (see MODE_* below) specifically so every already-real
// file on disk stays exactly as freely accessible as it always was - a
// real backward-compatibility constraint, not just a default.
typedef struct {
    char name[20];
    uint32_t start_lba;    // file: first data sector. directory: its own directory sector.
    uint32_t size_bytes;    // file: byte length. directory: unused (0).
    bool used;
    bool is_dir;
    uint8_t owner_uid;
    uint8_t mode;
} dir_entry;

static uint32_t sectors_for(uint32_t bytes) {
    return (bytes + 511) / 512;
}

void copy_name(char* dst, const char* src) {
    int i = 0;
    while (i < 19 && src[i] != '\0') {
        dst[i] = src[i];
        i = i + 1;
    }
    while (i < 20) {
        dst[i] = '\0';
        i = i + 1;
    }
}

// Writes superblock + zeroed root directory; old data/subdirectory
// sectors are left in place but unreachable.
bool mkfs(void) {
    uint8_t sb_buf[512];
    int i = 0;
    while (i < 512) {
        sb_buf[i] = 0;
        i = i + 1;
    }
    superblock* sb = (superblock*) &sb_buf[0];
    sb->magic = MINIFS_MAGIC;
    sb->file_count = 0;
    sb->next_free_lba = DATA_START_LBA;  // bitmap fields 0: rebuilt on the first write
    g_bitmap_loaded = false;
    if (!blockdev_write_sector(BLOCKDEV_SYSTEM, SUPERBLOCK_LBA, sb_buf)) {
        return false;
    }

    uint8_t dir_buf[512];
    i = 0;
    while (i < 512) {
        dir_buf[i] = 0;
        i = i + 1;
    }
    return blockdev_write_sector(BLOCKDEV_SYSTEM, ROOT_LBA, dir_buf);
}

static int find_entry(dir_entry* entries, const char* name) {
    int i = 0;
    while (i < (int) MAX_FILES) {
        if (entries[i].used && streq(entries[i].name, name)) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

// Splits "photos/vacation/beach.jpg" into up to MAX_PATH_DEPTH components
// (no '/' left in any component). No shared string-split helper exists
// in lib/strings.c to reuse - plain char-by-char scan, same style as the
// rest of this file.
static int split_path(const char* path, char components[][20]) {
    int count = 0;
    while (count < (int) MAX_PATH_DEPTH && *path != '\0') {
        int i = 0;
        while (*path != '\0' && *path != '/' && i < 19) {
            components[count][i] = *path;
            i = i + 1;
            path = path + 1;
        }
        components[count][i] = '\0';
        while (*path == '/') {
            path = path + 1;
        }
        count = count + 1;
    }
    return count;
}

// Walks every component except the last (each must already exist and be
// a directory), returns the LBA of the directory that should hold the
// final component. A bare name with no '/' (every existing flat caller -
// "file0.mfs", "testprog.bin", etc.) resolves straight to the root
// directory - fully backward compatible.
static bool resolve_parent_dir(const char* path, uint32_t* parent_lba_out, char* last_component_out) {
    char components[MAX_PATH_DEPTH][20];
    int count = split_path(path, components);
    if (count == 0) {
        return false;
    }
    uint32_t current_lba = ROOT_LBA;
    int i = 0;
    while (i < count - 1) {
        uint8_t dir_buf[512];
        if (!blockdev_read_sector(BLOCKDEV_SYSTEM, current_lba, dir_buf)) {
            return false;
        }
        dir_entry* entries = (dir_entry*) &dir_buf[0];
        int slot = find_entry(entries, components[i]);
        if (slot < 0 || !entries[slot].is_dir) {
            return false;
        }
        current_lba = entries[slot].start_lba;
        i = i + 1;
    }
    *parent_lba_out = current_lba;
    copy_name(last_component_out, components[count - 1]);
    return true;
}

// Walks EVERY component (including the last) as a directory - used for
// listing, since fs_list_entry lists an arbitrary directory's own
// contents, not just root's. Empty path resolves to root.
static bool resolve_dir(const char* path, uint32_t* dir_lba_out) {
    char components[MAX_PATH_DEPTH][20];
    int count = split_path(path, components);
    uint32_t current_lba = ROOT_LBA;
    int i = 0;
    while (i < count) {
        uint8_t dir_buf[512];
        if (!blockdev_read_sector(BLOCKDEV_SYSTEM, current_lba, dir_buf)) {
            return false;
        }
        dir_entry* entries = (dir_entry*) &dir_buf[0];
        int slot = find_entry(entries, components[i]);
        if (slot < 0 || !entries[slot].is_dir) {
            return false;
        }
        current_lba = entries[slot].start_lba;
        i = i + 1;
    }
    *dir_lba_out = current_lba;
    return true;
}

static bool read_superblock(uint8_t* sb_buf) {
    return blockdev_read_sector(BLOCKDEV_SYSTEM, SUPERBLOCK_LBA, sb_buf);
}

static bool sector_used(uint32_t lba) {
    return (g_bitmap[lba / 8] & (1u << (lba % 8))) != 0;
}

static void mark(uint32_t lba, uint32_t count, bool used) {
    for (uint32_t i = 0; i < count; i++) {
        uint32_t s = lba + i;
        if (used) {
            g_bitmap[s / 8] = (uint8_t) (g_bitmap[s / 8] | (1u << (s % 8)));
        } else {
            g_bitmap[s / 8] = (uint8_t) (g_bitmap[s / 8] & ~(1u << (s % 8)));
        }
    }
}

// Writes the bitmap sectors that hold bits lba..lba+count-1.
static bool write_bitmap_range(uint32_t lba, uint32_t count) {
    uint32_t first = lba / 4096;
    uint32_t last = (lba + (count > 0 ? count - 1 : 0)) / 4096;
    for (uint32_t sector = first; sector <= last; sector++) {
        if (!blockdev_write_sector(BLOCKDEV_SYSTEM, g_bitmap_lba + sector, &g_bitmap[sector * 512])) {
            return false;
        }
    }
    return true;
}

// The free-space bitmap for this disk: loaded, or created (on a fresh or
// an old bump-allocated disk). False = no bitmap possible (unknown disk
// size, too big, or the old data already reaches where it would go).
static bool load_bitmap(void) {
    if (g_bitmap_loaded) {
        return true;
    }
    uint8_t sb_buf[512];
    if (!read_superblock(sb_buf)) {
        return false;
    }
    superblock* sb = (superblock*) &sb_buf[0];
    if (sb->magic != MINIFS_MAGIC) {
        return false;
    }
    if (sb->bitmap_lba == 0) {
        uint32_t total = blockdev_sector_count(BLOCKDEV_SYSTEM);
        uint32_t sectors = (total + 4095) / 4096;
        if (total == 0 || total / 8 > BITMAP_MAX_BYTES || sb->next_free_lba + sectors > total) {
            return false;
        }
        for (uint32_t i = 0; i < BITMAP_MAX_BYTES; i++) {
            g_bitmap[i] = 0;
        }
        g_total_sectors = total;
        g_bitmap_lba = total - sectors;
        g_bitmap_sectors = sectors;
        mark(0, sb->next_free_lba, true);        // everything the bump allocator handed out
        mark(g_bitmap_lba, sectors, true);       // the bitmap itself
        mark(total, sectors * 4096 - total, true);  // bits past the disk's end
        if (!write_bitmap_range(0, sectors * 4096)) {
            return false;
        }
        sb->total_sectors = total;
        sb->bitmap_lba = g_bitmap_lba;
        sb->bitmap_sectors = sectors;
        if (!blockdev_write_sector(BLOCKDEV_SYSTEM, SUPERBLOCK_LBA, sb_buf)) {
            return false;
        }
    } else {
        if (sb->bitmap_sectors * 512 > BITMAP_MAX_BYTES) {
            return false;
        }
        g_total_sectors = sb->total_sectors;
        g_bitmap_lba = sb->bitmap_lba;
        g_bitmap_sectors = sb->bitmap_sectors;
        for (uint32_t i = 0; i < g_bitmap_sectors; i++) {
            if (!blockdev_read_sector(BLOCKDEV_SYSTEM, g_bitmap_lba + i, &g_bitmap[i * 512])) {
                return false;
            }
        }
    }
    g_bitmap_loaded = true;
    return true;
}

static bool alloc_lba(uint32_t sector_count, uint32_t* lba_out) {
    if (sector_count == 0) {
        *lba_out = DATA_START_LBA;  // an empty file owns no sectors
        return true;
    }
    if (load_bitmap()) {
        // First fit: the first run of sector_count free sectors.
        uint32_t run = 0;
        for (uint32_t lba = DATA_START_LBA; lba < g_bitmap_lba; lba++) {
            run = sector_used(lba) ? 0 : run + 1;
            if (run == sector_count) {
                uint32_t start = lba + 1 - sector_count;
                mark(start, sector_count, true);
                if (!write_bitmap_range(start, sector_count)) {
                    mark(start, sector_count, false);
                    return false;
                }
                *lba_out = start;
                return true;
            }
        }
        return false;  // disk full (or too fragmented for this size)
    }
    uint8_t sb_buf[512];
    if (!read_superblock(sb_buf)) {
        return false;
    }
    superblock* sb = (superblock*) &sb_buf[0];
    // Real bug found 2026-12-05: an unformatted disk (all zeros, which is
    // exactly what `make disk` used to produce) has next_free_lba == 0, so
    // the bump allocator handed out LBA 0 upward - straight across the
    // superblock (500) and root directory (501) once a file grew past ~250
    // sectors, silently corrupting both the file and the directory. Refuse
    // to allocate from anything that isn't a real MiniFS superblock.
    if (sb->magic != MINIFS_MAGIC || sb->next_free_lba < DATA_START_LBA) {
        return false;
    }
    *lba_out = sb->next_free_lba;
    sb->next_free_lba = sb->next_free_lba + sector_count;
    return blockdev_write_sector(BLOCKDEV_SYSTEM, SUPERBLOCK_LBA, sb_buf);
}

// Gives sectors back (no-op on a bump-allocated disk).
static void free_lba(uint32_t lba, uint32_t sector_count) {
    if (sector_count == 0 || !load_bitmap() || lba < DATA_START_LBA || lba + sector_count > g_bitmap_lba) {
        return;
    }
    mark(lba, sector_count, false);
    write_bitmap_range(lba, sector_count);
}

// Free sectors and the disk's size (0, 0 on a bump-allocated disk).
bool fs_space_info(uint32_t* free_sectors_out, uint32_t* total_sectors_out) {
    *free_sectors_out = 0;
    *total_sectors_out = 0;
    if (!load_bitmap()) {
        return false;
    }
    uint32_t free_count = 0;
    for (uint32_t lba = DATA_START_LBA; lba < g_bitmap_lba; lba++) {
        free_count += sector_used(lba) ? 0 : 1;
    }
    *free_sectors_out = free_count;
    *total_sectors_out = g_total_sectors;
    return true;
}

static bool bump_file_count(int delta) {
    uint8_t sb_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, SUPERBLOCK_LBA, sb_buf)) {
        return false;
    }
    superblock* sb = (superblock*) &sb_buf[0];
    sb->file_count = (uint32_t) ((int) sb->file_count + delta);
    return blockdev_write_sector(BLOCKDEV_SYSTEM, SUPERBLOCK_LBA, sb_buf);
}

// No create/open/write/close split; fails if the name already exists.
bool fs_write_file(const char* path, uint8_t* data, uint32_t len) {
    uint32_t parent_lba;
    char name[20];
    if (!resolve_parent_dir(path, &parent_lba, name)) {
        return false;
    }
    uint8_t dir_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    dir_entry* entries = (dir_entry*) &dir_buf[0];

    if (find_entry(entries, name) >= 0) {
        return false;
    }
    int free_slot = -1;
    int i = 0;
    while (i < (int) MAX_FILES) {
        if (!entries[i].used && free_slot < 0) {
            free_slot = i;
        }
        i = i + 1;
    }
    if (free_slot < 0) {
        return false;
    }

    uint32_t sector_count = sectors_for(len);
    uint32_t start_lba;
    if (!alloc_lba(sector_count, &start_lba)) {
        return false;
    }

    uint8_t sector_buf[512];
    uint32_t written = 0;
    uint32_t s = 0;
    while (s < sector_count) {
        int b = 0;
        while (b < 512) {
            uint32_t offset = written + (uint32_t) b;
            if (offset < len) {
                sector_buf[b] = data[offset];
            } else {
                sector_buf[b] = 0;
            }
            b = b + 1;
        }
        if (!blockdev_write_sector(BLOCKDEV_SYSTEM, start_lba + s, sector_buf)) {
            return false;
        }
        written = written + 512;
        s = s + 1;
    }

    copy_name(entries[free_slot].name, name);
    entries[free_slot].start_lba = start_lba;
    entries[free_slot].size_bytes = len;
    entries[free_slot].used = true;
    entries[free_slot].is_dir = false;
    entries[free_slot].owner_uid = 0;
    entries[free_slot].mode = 0;
    if (!blockdev_write_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    return bump_file_count(1);
}

bool fs_create_dir(const char* path) {
    uint32_t parent_lba;
    char name[20];
    if (!resolve_parent_dir(path, &parent_lba, name)) {
        return false;
    }
    uint8_t dir_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    dir_entry* entries = (dir_entry*) &dir_buf[0];

    if (find_entry(entries, name) >= 0) {
        return false;
    }
    int free_slot = -1;
    int i = 0;
    while (i < (int) MAX_FILES) {
        if (!entries[i].used && free_slot < 0) {
            free_slot = i;
        }
        i = i + 1;
    }
    if (free_slot < 0) {
        return false;
    }

    uint32_t new_dir_lba;
    if (!alloc_lba(1, &new_dir_lba)) {
        return false;
    }
    uint8_t zero_buf[512];
    i = 0;
    while (i < 512) {
        zero_buf[i] = 0;
        i = i + 1;
    }
    if (!blockdev_write_sector(BLOCKDEV_SYSTEM, new_dir_lba, zero_buf)) {
        return false;
    }

    copy_name(entries[free_slot].name, name);
    entries[free_slot].start_lba = new_dir_lba;
    entries[free_slot].size_bytes = 0;
    entries[free_slot].used = true;
    entries[free_slot].is_dir = true;
    entries[free_slot].owner_uid = 0;
    entries[free_slot].mode = 0;
    if (!blockdev_write_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    return bump_file_count(1);
}

bool fs_delete_file(const char* path) {
    uint32_t parent_lba;
    char name[20];
    if (!resolve_parent_dir(path, &parent_lba, name)) {
        return false;
    }
    uint8_t dir_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    dir_entry* entries = (dir_entry*) &dir_buf[0];
    int slot = find_entry(entries, name);
    if (slot < 0) {
        return false;
    }
    dir_entry gone = entries[slot];
    if (gone.is_dir) {
        // A directory that still has entries would orphan them (and their
        // sectors): delete what's inside first.
        uint8_t child_buf[512];
        if (!blockdev_read_sector(BLOCKDEV_SYSTEM, gone.start_lba, child_buf)) {
            return false;
        }
        dir_entry* children = (dir_entry*) &child_buf[0];
        for (int i = 0; i < (int) MAX_FILES; i++) {
            if (children[i].used) {
                return false;
            }
        }
    }
    entries[slot].used = false;
    if (!blockdev_write_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    free_lba(gone.start_lba, gone.is_dir ? 1 : sectors_for(gone.size_bytes));
    return bump_file_count(-1);
}

bool fs_superblock_info(uint32_t* file_count_out) {
    uint8_t sb_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, SUPERBLOCK_LBA, sb_buf)) {
        return false;
    }
    superblock* sb = (superblock*) &sb_buf[0];
    *file_count_out = sb->file_count;
    return true;
}

bool fs_list_entry(const char* dir_path, int index, char* name_out, uint32_t* size_out, bool* is_dir_out) {
    uint32_t dir_lba;
    if (!resolve_dir(dir_path, &dir_lba)) {
        return false;
    }
    uint8_t dir_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, dir_lba, dir_buf)) {
        return false;
    }
    dir_entry* entries = (dir_entry*) &dir_buf[0];
    if (index < 0 || index >= (int) MAX_FILES || !entries[index].used) {
        return false;
    }
    copy_name(name_out, entries[index].name);
    *size_out = entries[index].size_bytes;
    *is_dir_out = entries[index].is_dir;
    return true;
}

// Returns byte count read, -1 if not found (or path resolves to a
// directory - reading a directory as a file fails the same way), -2 if
// too big for max_len.
int fs_read_file(const char* path, uint8_t* out_buffer, uint32_t max_len) {
    uint32_t parent_lba;
    char name[20];
    if (!resolve_parent_dir(path, &parent_lba, name)) {
        return -1;
    }
    uint8_t dir_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return -1;
    }
    dir_entry* entries = (dir_entry*) &dir_buf[0];
    int slot = find_entry(entries, name);
    if (slot < 0 || entries[slot].is_dir) {
        return -1;
    }
    uint32_t size = entries[slot].size_bytes;
    if (size > max_len) {
        return -2;
    }

    uint32_t sector_count = sectors_for(size);
    uint8_t sector_buf[512];
    uint32_t read = 0;
    uint32_t s = 0;
    while (s < sector_count) {
        if (!blockdev_read_sector(BLOCKDEV_SYSTEM, entries[slot].start_lba + s, sector_buf)) {
            return -1;
        }
        int b = 0;
        while (b < 512) {
            uint32_t offset = read + (uint32_t) b;
            if (offset < size) {
                out_buffer[offset] = sector_buf[b];
            }
            b = b + 1;
        }
        read = read + 512;
        s = s + 1;
    }
    return (int) size;
}

bool fs_get_owner_mode(const char* path, uint8_t* owner_uid_out, uint8_t* mode_out) {
    uint32_t parent_lba;
    char name[20];
    if (!resolve_parent_dir(path, &parent_lba, name)) {
        return false;
    }
    uint8_t dir_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    dir_entry* entries = (dir_entry*) &dir_buf[0];
    int slot = find_entry(entries, name);
    if (slot < 0) {
        return false;
    }
    *owner_uid_out = entries[slot].owner_uid;
    *mode_out = entries[slot].mode;
    return true;
}

bool fs_stat_file(const char* path, uint32_t* size_out, bool* is_dir_out, uint8_t* owner_uid_out, uint8_t* mode_out) {
    uint32_t parent_lba;
    char name[20];
    if (!resolve_parent_dir(path, &parent_lba, name)) {
        return false;
    }
    uint8_t dir_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    dir_entry* entries = (dir_entry*) &dir_buf[0];
    int slot = find_entry(entries, name);
    if (slot < 0) {
        return false;
    }
    *size_out = entries[slot].size_bytes;
    *is_dir_out = entries[slot].is_dir;
    *owner_uid_out = entries[slot].owner_uid;
    *mode_out = entries[slot].mode;
    return true;
}

bool fs_set_owner(const char* path, uint8_t uid, uint8_t caller_uid) {
    uint32_t parent_lba;
    char name[20];
    if (!resolve_parent_dir(path, &parent_lba, name)) {
        return false;
    }
    uint8_t dir_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    dir_entry* entries = (dir_entry*) &dir_buf[0];
    int slot = find_entry(entries, name);
    if (slot < 0) {
        return false;
    }
    if (caller_uid != entries[slot].owner_uid && caller_uid != 0) {
        return false;
    }
    entries[slot].owner_uid = uid;
    return blockdev_write_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf);
}

bool fs_set_mode(const char* path, uint8_t mode, uint8_t caller_uid) {
    uint32_t parent_lba;
    char name[20];
    if (!resolve_parent_dir(path, &parent_lba, name)) {
        return false;
    }
    uint8_t dir_buf[512];
    if (!blockdev_read_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf)) {
        return false;
    }
    dir_entry* entries = (dir_entry*) &dir_buf[0];
    int slot = find_entry(entries, name);
    if (slot < 0) {
        return false;
    }
    if (caller_uid != entries[slot].owner_uid && caller_uid != 0) {
        return false;
    }
    entries[slot].mode = mode;
    return blockdev_write_sector(BLOCKDEV_SYSTEM, parent_lba, dir_buf);
}
