// Host-side .mapp packer (Faza II point 29) - a plain gcc/libc program
// like tools/sign_exec.c. Packs an already-signed executable and its other
// files into one package in the kernel/pkg/mapp.h format, and prints the
// package's repository index line, read from the signed manifest with the
// kernel's own parser:
//
//   <name> <version> <file.mapp> <title>
//
// Usage: mkmapp <out.mapp> <signed app.bin> [icon.png] [resource ...]
//   Each extra file goes in under its own base name.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/pkg/mapp.h"
#include "../kernel/security/exec_sign/exec_sign.h"
#include "../kernel/security/manifest/manifest.h"

static uint8_t* read_file(const char* path, long* size_out) {
    FILE* in = fopen(path, "rb");
    if (in == NULL) {
        fprintf(stderr, "mkmapp: cannot open %s\n", path);
        return NULL;
    }
    fseek(in, 0, SEEK_END);
    long size = ftell(in);
    fseek(in, 0, SEEK_SET);
    uint8_t* data = (uint8_t*) malloc((size_t) size + 1);
    if (data == NULL || fread(data, 1, (size_t) size, in) != (size_t) size) {
        fprintf(stderr, "mkmapp: cannot read %s\n", path);
        fclose(in);
        free(data);
        return NULL;
    }
    fclose(in);
    *size_out = size;
    return data;
}

static const char* base_name(const char* path) {
    const char* slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

int main(int argc, char** argv) {
    if (argc < 3 || argc - 2 > MAPP_MAX_FILES) {
        fprintf(stderr, "usage: mkmapp <out.mapp> <signed app.bin> [icon.png] [resource ...]\n");
        return 1;
    }
    int count = argc - 2;
    uint8_t* data[MAPP_MAX_FILES];
    long sizes[MAPP_MAX_FILES];
    mapp_entry entries[MAPP_MAX_FILES];
    memset(entries, 0, sizeof(entries));
    long offset = (long) (sizeof(mapp_header) + count * sizeof(mapp_entry));
    for (int i = 0; i < count; i++) {
        const char* path = argv[2 + i];
        data[i] = read_file(path, &sizes[i]);
        if (data[i] == NULL) {
            return 1;
        }
        const char* name = i == 0 ? "app" : base_name(path);
        if (strlen(name) >= MAPP_FILE_NAME_MAX) {
            fprintf(stderr, "mkmapp: file name too long: %s\n", name);
            return 1;
        }
        strcpy(entries[i].name, name);
        entries[i].offset = (uint32_t) offset;
        entries[i].size = (uint32_t) sizes[i];
        offset += sizes[i];
    }
    // The app must already be signed, with a manifest: that's where the
    // package's name, title and version come from.
    const uint8_t* payload;
    uint32_t payload_len;
    const uint8_t* manifest_text;
    uint32_t manifest_len;
    if (!exec_sign_verify(data[0], (uint32_t) sizes[0], &payload, &payload_len, &manifest_text, &manifest_len)
        || manifest_text == NULL) {
        fprintf(stderr, "mkmapp: %s is not a signed executable with a manifest\n", argv[2]);
        return 1;
    }
    app_manifest manifest;
    if (!manifest_parse(manifest_text, manifest_len, &manifest)) {
        fprintf(stderr, "mkmapp: the manifest in %s is invalid\n", argv[2]);
        return 1;
    }
    FILE* out = fopen(argv[1], "wb");
    if (out == NULL) {
        fprintf(stderr, "mkmapp: cannot write %s\n", argv[1]);
        return 1;
    }
    mapp_header header;
    header.magic = MAPP_MAGIC;
    header.version = MAPP_VERSION;
    header.file_count = (uint16_t) count;
    fwrite(&header, sizeof(header), 1, out);
    fwrite(entries, sizeof(mapp_entry), (size_t) count, out);
    for (int i = 0; i < count; i++) {
        fwrite(data[i], 1, (size_t) sizes[i], out);
        free(data[i]);
    }
    fclose(out);
    printf("%s %s %s %s\n", manifest.name, manifest.version, base_name(argv[1]), manifest.title);
    return 0;
}
