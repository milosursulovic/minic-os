#pragma once

#include <stdint.h>

// The .mapp application package (Faza II point 29) - shared by the kernel's
// installer (kernel/pkg/pkg.c) and the host-side packer (tools/mkmapp.c):
//
//   mapp_header                    "MAPP", format version, file count
//   mapp_entry x file_count        name, offset, size of each file
//   file data                      at the offsets the entries give
//
// Files a package carries:
//   app        the program: an SGN2-signed executable whose signed
//              manifest (kernel/security/manifest/manifest.h) names the
//              package, its title, version and permissions - the one
//              source of truth; nothing outside the signature is trusted
//   icon.png   48x48 PNG for menus (optional)
//   anything   else: resources, installed next to them in /apps/<name>/
//
// Little-endian, no padding (x86 everywhere this code runs).

#define MAPP_MAGIC 0x5050414Du  // "MAPP"
#define MAPP_VERSION 1
#define MAPP_MAX_FILES 12
#define MAPP_FILE_NAME_MAX 20  // the VFS listing limit, NUL included

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t file_count;
} mapp_header;

typedef struct __attribute__((packed)) {
    char name[MAPP_FILE_NAME_MAX];
    uint32_t offset;  // from the start of the package
    uint32_t size;
} mapp_entry;
