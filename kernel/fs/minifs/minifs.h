#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

bool mkfs(void);
// path may contain '/' - every component but the last must already exist
// and be a directory (fs_create_dir). Fails if the final name already
// exists, same as always.
bool fs_write_file(const char* path, uint8_t* data, uint32_t len);
int fs_read_file(const char* path, uint8_t* out_buffer, uint32_t max_len);
// Flat removal - no check for (and no recursive delete of) a directory's
// children, same "no defrag, no reclaim" simplicity as the rest of this
// filesystem's allocator.
bool fs_delete_file(const char* path);
// Allocates one fresh (zeroed) directory sector via the superblock's
// next_free_lba bump allocator and links it into the parent directory.
bool fs_create_dir(const char* path);
void copy_name(char* dst, const char* src);

bool fs_superblock_info(uint32_t* file_count_out);
// dir_path "" lists the root directory; any other value must resolve to
// an existing directory (walking every path component, including the
// last, as a directory - unlike fs_write_file/fs_read_file/
// fs_delete_file, where only the last component is the target).
// index is 0..15 (MINIFS_MAX_FILES) within that ONE directory's own
// sector - a per-directory-level cap, not a whole-filesystem one, since
// any entry can itself be a subdirectory with its own 16 slots. Returns
// false for an unused slot or an unresolvable dir_path.
bool fs_list_entry(const char* dir_path, int index, char* name_out, uint32_t* size_out, bool* is_dir_out);

// Real UID-based ownership/permission bits, in the dir_entry's own
// on-disk bytes (see minifs.c - fits exactly, no format migration).
// mode is a RESTRICTION mask, not a grant - mode==0 (every file that
// predates this feature) means no restriction, matching the real
// already-shipped "anyone can touch anything" behavior exactly.
#define MODE_OWNER_ONLY_READ 1
#define MODE_OWNER_ONLY_WRITE 2
bool fs_get_owner_mode(const char* path, uint8_t* owner_uid_out, uint8_t* mode_out);
// Real stat() backing - same lookup fs_get_owner_mode already does, just
// returns the dir_entry's other two fields too, in one call instead of
// several separate round trips.
bool fs_stat_file(const char* path, uint32_t* size_out, bool* is_dir_out, uint8_t* owner_uid_out, uint8_t* mode_out);
// Faza I point 5 item 7: fs_set_owner/fs_set_mode are now permission-
// gated themselves - refuses (false) unless caller_uid is the file's
// current owner or root (0), same condition proc/ipc/file/file.c's
// file_object_open() already established for read/write. A brand-new
// file defaults to owner_uid=0, so only root can perform its first real
// retarget - matches file_object_close()'s own privileged "creator
// becomes owner" step, which deliberately calls this as root.
bool fs_set_owner(const char* path, uint8_t uid, uint8_t caller_uid);
bool fs_set_mode(const char* path, uint8_t mode, uint8_t caller_uid);

#define MINIFS_MAX_FILES 16

// Free sectors and the disk's size in sectors; false (both 0) on a disk
// still using the old bump allocator.
bool fs_space_info(uint32_t* free_sectors_out, uint32_t* total_sectors_out);

#pragma GCC visibility pop
