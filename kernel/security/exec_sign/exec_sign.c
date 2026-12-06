// See exec_sign.h's own comment for the header format and this module's
// scope.

#include "exec_sign.h"
#include "signing_key.h"
#include "../hash/hmac_sha256.h"

static bool hmac_equal(const uint8_t* a, const uint8_t* b) {
    uint8_t diff = 0;
    uint32_t i = 0;
    while (i < EXEC_SIGN_HMAC_LEN) {
        diff = diff | (uint8_t) (a[i] ^ b[i]);  // no early exit on the first mismatch
        i = i + 1;
    }
    return diff == 0;
}

// The byte range a v2 HMAC covers: from the header's payload_len field to
// the end of the image (lengths + manifest + payload, contiguous).
#define V2_SIGNED_OFFSET 36  // offsetof(exec_sign_header_v2, payload_len)

static bool verify_v2(const uint8_t* signed_image, uint32_t signed_len,
                      const uint8_t** payload_out, uint32_t* payload_len_out,
                      const uint8_t** manifest_out, uint32_t* manifest_len_out) {
    if (signed_len < sizeof(exec_sign_header_v2)) {
        return false;
    }
    const exec_sign_header_v2* header = (const exec_sign_header_v2*) signed_image;
    if (header->manifest_len > EXEC_SIGN_MANIFEST_MAX
        || (uint64_t) sizeof(exec_sign_header_v2) + header->manifest_len + header->payload_len != (uint64_t) signed_len) {
        return false;
    }
    uint8_t computed_hmac[EXEC_SIGN_HMAC_LEN];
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

void exec_sign_finalize_v2(uint8_t* image, uint32_t manifest_len, uint32_t payload_len) {
    exec_sign_header_v2* header = (exec_sign_header_v2*) image;
    header->magic = EXEC_SIGN_MAGIC_V2;
    header->payload_len = payload_len;
    header->manifest_len = manifest_len;
    uint32_t signed_len = (uint32_t) sizeof(exec_sign_header_v2) + manifest_len + payload_len;
    hmac_sha256(EXEC_SIGNING_KEY, EXEC_SIGNING_KEY_LEN, image + V2_SIGNED_OFFSET,
                signed_len - V2_SIGNED_OFFSET, header->hmac);
}

bool exec_sign_verify(const uint8_t* signed_image, uint32_t signed_len,
                       const uint8_t** payload_out, uint32_t* payload_len_out,
                       const uint8_t** manifest_out, uint32_t* manifest_len_out) {
    if (signed_len < sizeof(uint32_t)) {
        return false;
    }
    if (*(const uint32_t*) signed_image == EXEC_SIGN_MAGIC_V2) {
        return verify_v2(signed_image, signed_len, payload_out, payload_len_out, manifest_out, manifest_len_out);
    }
    if (signed_len < sizeof(exec_sign_header)) {
        return false;
    }
    const exec_sign_header* header = (const exec_sign_header*) signed_image;
    if (header->magic != EXEC_SIGN_MAGIC) {
        return false;
    }
    if ((uint64_t) sizeof(exec_sign_header) + (uint64_t) header->payload_len != (uint64_t) signed_len) {
        return false;
    }
    const uint8_t* payload = signed_image + sizeof(exec_sign_header);
    uint8_t computed_hmac[EXEC_SIGN_HMAC_LEN];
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

void exec_sign_produce(const uint8_t* payload, uint32_t payload_len, exec_sign_header* header_out) {
    header_out->magic = EXEC_SIGN_MAGIC;
    header_out->payload_len = payload_len;
    hmac_sha256(EXEC_SIGNING_KEY, EXEC_SIGNING_KEY_LEN, payload, payload_len, header_out->hmac);
}
