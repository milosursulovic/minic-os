#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Application manifest (Faza I point 14) - the signed text block an SGN2
// executable carries (kernel/security/exec_sign/exec_sign.h), declaring
// everything the program is allowed to do beyond running and drawing its
// own windows. A program with a manifest gets exactly what it declares
// and nothing more (kernel/security/sandbox/sandbox.h builds the policy).
//
// Format - one entry per line, '#' comments and blank lines ignored:
//
//   name: calculator
//   permission: network          sockets, ping/DNS/TCP requests
//   permission: spawn            start other programs, fork, register services
//   permission: devices          device objects, raw port I/O, WiFi control
//   permission: services         control the service manager
//   permission: clipboard        read/write the system clipboard
//   permission: files /tmp       file access, only under this path (up to 4)
//
// Anything unrecognized makes the whole manifest invalid - and an invalid
// manifest means the program is refused, never run with a guessed policy.

#define MANIFEST_NAME_MAX 32
#define MANIFEST_MAX_PREFIXES 4
#define MANIFEST_PREFIX_MAX 64

#define MANIFEST_PERM_NETWORK 1
#define MANIFEST_PERM_SPAWN 2
#define MANIFEST_PERM_DEVICES 4
#define MANIFEST_PERM_SERVICES 8
#define MANIFEST_PERM_CLIPBOARD 16

typedef struct {
    char name[MANIFEST_NAME_MAX];
    uint32_t permissions;  // MANIFEST_PERM_* bits
    int prefix_count;
    char prefixes[MANIFEST_MAX_PREFIXES][MANIFEST_PREFIX_MAX];
} app_manifest;

// Parses text[0..len). False on any syntax error, unknown key or
// permission, missing/duplicate name, too many prefixes, or a prefix that
// isn't absolute, contains "..", or ends in '/' (other than "/" itself).
bool manifest_parse(const uint8_t* text, uint32_t len, app_manifest* out);

#pragma GCC visibility pop
