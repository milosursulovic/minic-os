#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written ext2 driver (Faza I point 6) on its own logical block
// device (kernel/fs/blockdev's BLOCKDEV_EXT2 - legacy ATA drive 2 =
// secondary master, or NVMe namespace 3). Same API shape as fat32.h, so
// the VFS dispatches to it the same way.
//
// Reads any ext2 volume with 1K/2K/4K blocks (revision 0 or 1, direct +
// single/double/triple indirect blocks, sparse files). Mount is refused
// for incompatible features this driver doesn't implement (extents,
// journal recovery, 64bit, meta_bg, ...): only "filetype" is accepted.
// Unknown read-only-compatible features, or a volume not marked clean,
// mount read-only instead.
//
// Writes are synchronous and write-through: every call leaves the volume
// consistent on disk (bitmaps, group descriptors, superblock counts and
// inodes all updated before it returns), so there is no unmount step.
// Only the primary superblock/group descriptor copies are updated - the
// backups are only consulted by fsck when the primary is damaged.
// Modifying an htree-indexed directory clears its index flag (the linear
// entries stay authoritative; e2fsck -D can rebuild the index).

bool ext2_init(void);
bool ext2_mounted(void);
bool ext2_writable(void);

int ext2_read_file(const char* path, uint8_t* out_buffer, uint32_t max_len);
// Up to len bytes from offset: the count (0 past the end), -1 on error.
int ext2_read_at(const char* path, uint64_t offset, uint8_t* out_buffer, uint32_t len);
// Creates or replaces a regular file's contents.
bool ext2_write_file(const char* path, const uint8_t* data, uint32_t len);
// Regular files, or empty directories.
bool ext2_delete_file(const char* path);
bool ext2_create_dir(const char* path);
// name_out receives at most VFS_LIST_NAME_MAX bytes (longer ext2 names
// are truncated in the listing).
bool ext2_list_entry(const char* dir_path, int index, char* name_out, uint32_t* size_out, bool* is_dir_out);
// is_dir/size plus the inode's real owner uid and permission bits.
bool ext2_stat_file(const char* path, uint32_t* size_out, bool* is_dir_out, uint16_t* uid_out, uint16_t* mode_out);
// Superblock free counters - for leak checks.
void ext2_free_counts(uint32_t* free_blocks_out, uint32_t* free_inodes_out);

#pragma GCC visibility pop
