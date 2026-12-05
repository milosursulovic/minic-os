// See exec_sign.h's own comment for the header format and this module's
// scope.

#include "exec_sign.h"
#include "signing_key.h"
#include "../hash/hmac_sha256.h"

static bool hmac_equal(const u8* a, const u8* b) {
    u8 diff = 0;
    u32 i = 0;
    while (i < EXEC_SIGN_HMAC_LEN) {
        diff = diff | (u8) (a[i] ^ b[i]);  // no early exit on the first mismatch
        i = i + 1;
    }
    return diff == 0;
}

// The byte range a v2 HMAC covers: from the header's payload_len field to
// the end of the image (lengths + manifest + payload, contiguous).
#define V2_SIGNED_OFFSET 36  // offsetof(exec_sign_header_v2, payload_len)

static bool verify_v2(const u8* signed_image, u32 signed_len,
                      const u8** payload_out, u32* payload_len_out,
                      const u8** manifest_out, u32* manifest_len_out) {
    if (signed_len < sizeof(exec_sign_header_v2)) {
        return false;
    }
    const exec_sign_header_v2* header = (const exec_sign_header_v2*) signed_image;
    if (header->manifest_len > EXEC_SIGN_MANIFEST_MAX
        || (u64) sizeof(exec_sign_header_v2) + header->manifest_len + header->payload_len != (u64) signed_len) {
        return false;
    }
    u8 computed_hmac[EXEC_SIGN_HMAC_LEN];
    hmac_sha256(EXEC_SIGNING_KEY, EXEC_SIGNING_KEY_LEN, signed_image + V2_SIGNED_OFFSET,
                signed_len - V2_SIGNED_OFFSET, computed_hmac);
    if (!hmac_equal(computed_hmac, header->hmac)) {
        return false;
    }
    *manifest_out = signed_image + sizeof(exec_sign_header_v2);
    *manifest_len_out = header->manifest_len;
    *payload_out = *manifest_out + header->manifest_len;
    *payload_len_out = header->payload_len;
    return true;
}

void exec_sign_finalize_v2(u8* image, u32 manifest_len, u32 payload_len) {
    exec_sign_header_v2* header = (exec_sign_header_v2*) image;
    header->magic = EXEC_SIGN_MAGIC_V2;
    header->payload_len = payload_len;
    header->manifest_len = manifest_len;
    u32 signed_len = (u32) sizeof(exec_sign_header_v2) + manifest_len + payload_len;
    hmac_sha256(EXEC_SIGNING_KEY, EXEC_SIGNING_KEY_LEN, image + V2_SIGNED_OFFSET,
                signed_len - V2_SIGNED_OFFSET, header->hmac);
}

bool exec_sign_verify(const u8* signed_image, u32 signed_len,
                       const u8** payload_out, u32* payload_len_out,
                       const u8** manifest_out, u32* manifest_len_out) {
    if (signed_len < sizeof(u32)) {
        return false;
    }
    if (*(const u32*) signed_image == EXEC_SIGN_MAGIC_V2) {
        return verify_v2(signed_image, signed_len, payload_out, payload_len_out, manifest_out, manifest_len_out);
    }
    if (signed_len < sizeof(exec_sign_header)) {
        return false;
    }
    const exec_sign_header* header = (const exec_sign_header*) signed_image;
    if (header->magic != EXEC_SIGN_MAGIC) {
        return false;
    }
    if ((u64) sizeof(exec_sign_header) + (u64) header->payload_len != (u64) signed_len) {
        return false;
    }
    const u8* payload = signed_image + sizeof(exec_sign_header);
    u8 computed_hmac[EXEC_SIGN_HMAC_LEN];
    hmac_sha256(EXEC_SIGNING_KEY, EXEC_SIGNING_KEY_LEN, payload, header->payload_len, computed_hmac);
    if (!hmac_equal(computed_hmac, header->hmac)) {
        return false;
    }
    *payload_out = payload;
    *payload_len_out = header->payload_len;
    *manifest_out = NULL;
    *manifest_len_out = 0;
    return true;
}

void exec_sign_produce(const u8* payload, u32 payload_len, exec_sign_header* header_out) {
    header_out->magic = EXEC_SIGN_MAGIC;
    header_out->payload_len = payload_len;
    hmac_sha256(EXEC_SIGNING_KEY, EXEC_SIGNING_KEY_LEN, payload, payload_len, header_out->hmac);
}
