// Host-side signing tool for minic-os executables (Faza I point 14, item
// 17) - a plain gcc/libc program, NOT built through the freestanding
// kernel pipeline. Signs a raw flat .bin (objcopy -O binary output) with
// the same hand-written HMAC-SHA256 (kernel/security/hash/) and the same
// embedded key (kernel/security/exec_sign/signing_key.h) the kernel
// itself verifies against at spawn time - this file #includes those
// exact kernel sources directly, so signer and verifier are always the
// same code, never a hand-duplicated copy that could drift.
//
// Usage: sign_exec <input.bin> <output.bin> [manifest.txt]
//   Without a manifest: version-1 (SGN1) image, default sandbox policy.
//   With one: version-2 (SGN2) image carrying the signed app manifest
//   (kernel/security/manifest/manifest.h) - checked with the kernel's own
//   parser here first, so an invalid manifest is never signed.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/security/exec_sign/exec_sign.h"
#include "../kernel/security/manifest/manifest.h"

static uint8_t* read_file(const char* path, long* size_out) {
    FILE* in = fopen(path, "rb");
    if (in == NULL) {
        fprintf(stderr, "sign_exec: cannot open %s\n", path);
        return NULL;
    }
    fseek(in, 0, SEEK_END);
    long size = ftell(in);
    fseek(in, 0, SEEK_SET);
    uint8_t* data = size >= 0 ? (uint8_t*) malloc((size_t) size + 1) : NULL;
    if (data == NULL || fread(data, 1, (size_t) size, in) != (size_t) size) {
        fprintf(stderr, "sign_exec: cannot read %s\n", path);
        fclose(in);
        free(data);
        return NULL;
    }
    fclose(in);
    *size_out = size;
    return data;
}

int main(int argc, char** argv) {
    if (argc != 3 && argc != 4) {
        fprintf(stderr, "usage: %s <input.bin> <output.bin> [manifest.txt]\n", argv[0]);
        return 1;
    }
    long size;
    uint8_t* payload = read_file(argv[1], &size);
    if (payload == NULL) {
        return 1;
    }
    FILE* out = fopen(argv[2], "wb");
    if (out == NULL) {
        fprintf(stderr, "sign_exec: cannot open %s for writing\n", argv[2]);
        free(payload);
        return 1;
    }

    if (argc == 3) {
        exec_sign_header header;
        exec_sign_produce(payload, (uint32_t) size, &header);
        fwrite(&header, sizeof(header), 1, out);
        fwrite(payload, 1, (size_t) size, out);
        printf("sign_exec: wrote %s (SGN1, %ld byte payload)\n", argv[2], size);
    } else {
        long mlen;
        uint8_t* manifest = read_file(argv[3], &mlen);
        app_manifest parsed;
        if (manifest == NULL || mlen > EXEC_SIGN_MANIFEST_MAX || !manifest_parse(manifest, (uint32_t) mlen, &parsed)) {
            fprintf(stderr, "sign_exec: invalid manifest %s - not signing\n", argv[3]);
            fclose(out);
            remove(argv[2]);
            free(payload);
            free(manifest);
            return 1;
        }
        size_t total = sizeof(exec_sign_header_v2) + (size_t) mlen + (size_t) size;
        uint8_t* image = (uint8_t*) malloc(total);
        memcpy(image + sizeof(exec_sign_header_v2), manifest, (size_t) mlen);
        memcpy(image + sizeof(exec_sign_header_v2) + mlen, payload, (size_t) size);
        exec_sign_finalize_v2(image, (uint32_t) mlen, (uint32_t) size);
        fwrite(image, 1, total, out);
        printf("sign_exec: wrote %s (SGN2, app \"%s\", %ld byte manifest, %ld byte payload)\n",
               argv[2], parsed.name, mlen, size);
        free(image);
        free(manifest);
    }
    fclose(out);
    free(payload);
    return 0;
}
