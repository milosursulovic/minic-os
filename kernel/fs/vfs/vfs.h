#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

extern const uint32_t BACKEND_MINIFS;
extern const uint32_t BACKEND_DEVICE;
extern const uint32_t BACKEND_PROCFS;
extern const uint32_t BACKEND_TMPFS;
// A pure listing view (Faza I point 6, item 12) - /volumes shows the
// registered mount table itself (there's only one real disk in this
// kernel, so a real, honest /volumes is "here's what's mounted", not a
// fabricated volume concept). Read/write/stat/delete all refuse (false/
// -1) - it's a listing, not a place files live.
extern const uint32_t BACKEND_MOUNTS;
// Faza I point 6, item 15: a real, separate hand-written FAT32 driver
// (kernel/fs/fat32) - proves the VFS backend dispatch is genuinely
// pluggable, not hardcoded to MiniFS. No owner/mode concept (real FAT32
// has none on disk), so vfs_stat/vfs_delete/vfs_write's permission
// checks never apply to it - not a gap, an honest reflection of the
// format.
extern const uint32_t BACKEND_FAT32;
// Faza I point 6: a hand-written ext2 driver (kernel/fs/ext2) - the third
// real on-disk format behind the same VFS. Real POSIX owner/mode bits
// exist on disk (ext2_stat_file reports them), but they aren't mapped
// onto MiniFS's owner-only flags, so vfs_stat reports 0/0 like FAT32.
extern const uint32_t BACKEND_EXT2;

// Size of the name_out buffer every vfs_list_entry() caller passes
// (NUL included). A backend with longer names truncates them.
#define VFS_LIST_NAME_MAX 20

bool vfs_mount(const char* prefix, uint32_t backend);
// Same as vfs_mount, but backend_root is a subdirectory *within* the
// backend's own namespace to prepend after stripping the VFS prefix -
// e.g. prefix "/apps", backend_root "apps" makes "/apps/foo.bin" resolve
// to MiniFS path "apps/foo.bin" instead of colliding with /system's own
// root. "" (what vfs_mount passes) means "the backend's own root",
// unchanged from before this existed.
bool vfs_mount_at(const char* prefix, uint32_t backend, const char* backend_root);
// Faza I point 5 item 7: caller_uid is checked against a MiniFS-backed
// path's real owner_uid/mode (kernel/fs/minifs/minifs.h) before the
// read/write is allowed - same MODE_OWNER_ONLY_READ/WRITE enforcement
// proc/ipc/file/file.c's file_object_open() already has, now real for
// this older raw path too. A path with no owner/mode set yet (or on a
// non-MiniFS mount) is unaffected - no restriction to check.
int vfs_read(const char* path, uint8_t* buf, uint32_t max_len, uint8_t caller_uid);
// A piece of a file: up to len bytes (at most VFS_READ_AT_MAX - a read
// runs with interrupts off) from offset; the count, 0 past the end, -1 on
// error or a backend without it (only ext2, which has files too big to
// read in one go, so far). Syscall 4 reads through it in pieces.
#define VFS_READ_AT_MAX (64u * 1024u)
// Whether path's backend has vfs_read_at.
bool vfs_has_read_at(const char* path);
int vfs_read_at(const char* path, uint64_t offset, uint8_t* buf, uint32_t len);
// The whole file in a new kalloc'd buffer sized to it (kfree it), with
// its length in *len_out. NULL if it can't be read, is a directory, or
// is bigger than max_len. Same caller_uid check as vfs_read.
uint8_t* vfs_read_whole(const char* path, uint32_t max_len, uint32_t* len_out, uint8_t caller_uid);
bool vfs_write(const char* path, uint8_t* data, uint32_t len, uint8_t caller_uid);
// dir_path == "" is the real VFS root itself - lists the registered mount
// points (their own prefixes, minus the leading '/') as directories, so
// a GUI file browser can navigate the whole namespace from "/" down,
// not just one already-known mount. Otherwise resolves dir_path to its
// owning mount and delegates to that backend's own listing.
bool vfs_list_entry(const char* dir_path, int index, char* name_out, uint32_t* size_out, bool* is_dir_out);

// Real POSIX stat()/unlink() backing (Faza I point 13, item 11) -
// MiniFS-backed mounts only, same scope limit vfs_write already has
// (device/procfs paths have no real on-disk entry to report on or
// remove, so both return false for them - explicit, not silent).
// vfs_stat needs no permission check (real POSIX stat() doesn't need
// data-access permission either, just path lookup).
bool vfs_stat(const char* path, uint32_t* size_out, bool* is_dir_out, uint8_t* owner_uid_out, uint8_t* mode_out);
// Gated the same way vfs_write is - refuses if MODE_OWNER_ONLY_WRITE is
// set and caller_uid is neither the owner nor root.
bool vfs_delete(const char* path, uint8_t caller_uid);
// MiniFS-backed mounts only (same scope as vfs_stat/vfs_delete).
bool vfs_mkdir(const char* path);
// True if path resolves to a mount whose backend actually accepts
// writes (MiniFS or tmpfs) - the generic replacement for the several
// shell commands (shell/shell/commands/fs.c's touch/mkdir/cp/mv) that
// used to hardcode "starts_with(path, \"/system\")" before /apps and
// /users (Faza I point 6, item 12) existed as real, separate MiniFS-
// backed mounts too.
bool vfs_is_writable(const char* path);
// True + fills out with the real bare MiniFS-relative path (backend_root
// combined in) if path resolves to a MiniFS-backed mount - for the one
// remaining raw-MiniFS caller that has no VFS wrapper of its own
// (shell/editor/editor.c, "completely VFS-unaware" by its own design;
// tmpfs isn't editable through it - an explicit, documented scope
// limit). out should be at least 128 bytes.
bool vfs_resolve_minifs_path(const char* path, char* out);

#pragma GCC visibility pop
