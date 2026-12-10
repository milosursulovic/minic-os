#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../security/manifest/manifest.h"

#pragma GCC visibility push(hidden)

// The application & package manager (Faza II point 29). A package is a
// .mapp file (kernel/pkg/mapp.h); installing one unpacks it into
// /apps/<name>/ - the signed program as "app", its icon, resources - and
// only after its signature and manifest check out. Installed programs
// run sandboxed with exactly the permissions their signed manifest
// declares (proc/process.c's spawn_process_from_path()).
//
// Repositories: /system/mpkg.cfg lists them, one per line - a folder
// ("/ext2/repo") or an http:// or https:// URL (https: the certificate is
// checked against /ext2/certs/roots.der); without the file, /ext2/repo then
// http://10.0.2.2:8000 (the host, under QEMU's and VirtualBox's NAT). A
// repository holds the .mapp files plus index.txt, one line each:
//   <name> <version> <file.mapp> <title>
// (tools/mkmapp prints exactly that line for the package it builds).

#define PKG_MAX_INSTALLED 16  // one MiniFS folder of entries
#define PKG_MAX_AVAILABLE 32
#define PKG_FILE_MAX 64

typedef struct {
    char name[MANIFEST_NAME_MAX];
    char title[MANIFEST_TITLE_MAX];
    char version[MANIFEST_VERSION_MAX];
    uint32_t permissions;  // MANIFEST_PERM_*
    bool installed;
    bool update;           // available: newer than what's installed
    char installed_version[MANIFEST_VERSION_MAX];
    char file[PKG_FILE_MAX];    // available: the .mapp in its repository
    char source[PKG_FILE_MAX];  // available: the repository
} pkg_info;

// Installed packages (cached; rebuilt after any install/remove).
int pkg_installed_count(void);
bool pkg_installed_at(int index, pkg_info* out);
bool pkg_find_installed(const char* name, pkg_info* out);

// Installs a .mapp held in memory. On failure *why says what was wrong.
bool pkg_install_image(const uint8_t* data, uint32_t len, pkg_info* out, const char** why);
// Installs from a .mapp file path, or by name from the repositories.
bool pkg_install(const char* name_or_path, pkg_info* out, const char** why);
bool pkg_remove(const char* name, const char** why);

// Reads every repository's index (network for http:// ones). Returns the
// number of packages offered, or -1 if no repository could be read.
int pkg_refresh_available(void);
int pkg_available_count(void);
bool pkg_available_at(int index, pkg_info* out);

// Starts an installed package; the new process index, or -1.
int pkg_launch(const char* name);
// Its icon scaled to size x size ARGB (false: none, or not installed).
bool pkg_icon(const char* name, uint32_t size, uint32_t* out);

#pragma GCC visibility pop
