// Real, hand-written WPA2-PSK/CCMP 4-way handshake - see wpa2.h.
//
// Real EAPOL-Key wire layout (802.11i 8.5.2, big-endian multi-byte
// fields - unlike 802.11's own little-endian header, see wpa2.h's own
// comment) - fixed 99-byte portion before variable-length key data:
//   0      version (1)
//   1      type (1) - 3 = EAPOL-Key
//   2..3   length (2, BE) - real 802.1X body length after this field
//   4      descriptor_type (1) - 2 = RSN
//   5..6   key_info (2, BE)
//   7..8   key_length (2, BE)
//   9..16  replay_counter (8, BE)
//   17..48 key_nonce (32)
//   49..64 key_iv (16)
//   65..72 key_rsc (8)
//   73..80 reserved (8)
//   81..96 key_mic (16)
//   97..98 key_data_length (2, BE)
//   99..   key_data

#include "wpa2.h"
#include "../../security/hash/hmac_sha1.h"
#include "../../security/hash/pbkdf2_sha1.h"
#include "../../security/aes/aes.h"
#include "../../security/aes/aes_keywrap.h"
#include "../../lib/rand.h"

#define EAPOL_FIXED_LEN 99

// Real key_info bit positions (802.11i Table 8-8).
#define KEYINFO_DESC_VER_MASK 0x0007u
#define KEYINFO_DESC_VER_AES 2u
#define KEYINFO_PAIRWISE (1u << 3)
#define KEYINFO_INSTALL (1u << 6)
#define KEYINFO_ACK (1u << 7)
#define KEYINFO_MIC (1u << 8)
#define KEYINFO_SECURE (1u << 9)
#define KEYINFO_ENCRYPTED (1u << 12)

static void write_u16be(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t) (v >> 8);
    p[1] = (uint8_t) v;
}

static uint16_t read_u16be(const uint8_t* p) {
    return (uint16_t) (((uint16_t) p[0] << 8) | p[1]);
}

static void write_u64be(uint8_t* p, uint64_t v) {
    int i = 0;
    while (i < 8) {
        p[i] = (uint8_t) (v >> (56 - i * 8));
        i = i + 1;
    }
}

static uint64_t read_u64be(const uint8_t* p) {
    uint64_t v = 0;
    int i = 0;
    while (i < 8) {
        v = (v << 8) | p[i];
        i = i + 1;
    }
    return v;
}

static uint32_t local_strlen(const char* s) {
    uint32_t n = 0;
    while (s[n] != 0) {
        n = n + 1;
    }
    return n;
}

static void bytes_copy(uint8_t* dst, const uint8_t* src, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        dst[i] = src[i];
        i = i + 1;
    }
}

static void bytes_zero(uint8_t* dst, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        dst[i] = 0;
        i = i + 1;
    }
}

static void min_max_6(const uint8_t a[6], const uint8_t b[6], const uint8_t** lo, const uint8_t** hi) {
    int i = 0;
    int cmp = 0;
    while (i < 6) {
        if (a[i] != b[i]) {
            cmp = (a[i] < b[i]) ? -1 : 1;
            break;
        }
        i = i + 1;
    }
    if (cmp <= 0) {
        *lo = a;
        *hi = b;
    } else {
        *lo = b;
        *hi = a;
    }
}

static void min_max_32(const uint8_t a[32], const uint8_t b[32], const uint8_t** lo, const uint8_t** hi) {
    int i = 0;
    int cmp = 0;
    while (i < 32) {
        if (a[i] != b[i]) {
            cmp = (a[i] < b[i]) ? -1 : 1;
            break;
        }
        i = i + 1;
    }
    if (cmp <= 0) {
        *lo = a;
        *hi = b;
    } else {
        *lo = b;
        *hi = a;
    }
}

// Real PRF-384 (802.11i 8.5.1.1): R = HMAC-SHA1(K, A || 0x00 || B || i)
// for i=0,1,..., concatenated and truncated to the requested length.
void wpa2_derive_ptk(const char* passphrase, uint32_t passphrase_len, const char* ssid, uint32_t ssid_len,
                      const uint8_t aa[6], const uint8_t spa[6], const uint8_t anonce[32], const uint8_t snonce[32],
                      uint8_t ptk_out[WPA2_PTK_LEN]) {
    uint8_t pmk[32];
    pbkdf2_sha1((const uint8_t*) passphrase, passphrase_len, (const uint8_t*) ssid, ssid_len, 4096, pmk, 32);

    const uint8_t* mac_lo;
    const uint8_t* mac_hi;
    min_max_6(aa, spa, &mac_lo, &mac_hi);
    const uint8_t* nonce_lo;
    const uint8_t* nonce_hi;
    min_max_32(anonce, snonce, &nonce_lo, &nonce_hi);

    // NOT `static const char*` - a static pointer initialized from a
    // string literal needs an absolute 64-bit relocation to fix up at
    // load time, unrepresentable in this kernel's ELF32 container (see
    // CLAUDE.md's own "no full 64-bit address as static data" rule).
    // A plain local computes the address via a real RIP-relative lea
    // each call instead - no relocation record needed.
    const char* label = "Pairwise key expansion";
    uint32_t label_len = local_strlen(label);

    uint8_t a_data[32 + 76];  // real max: label(23) + 0x00(1) + B(76) = 100
    bytes_copy(a_data, (const uint8_t*) label, label_len);
    a_data[label_len] = 0;
    uint32_t pos = label_len + 1;
    bytes_copy(&a_data[pos], mac_lo, 6);
    bytes_copy(&a_data[pos + 6], mac_hi, 6);
    bytes_copy(&a_data[pos + 12], nonce_lo, 32);
    bytes_copy(&a_data[pos + 44], nonce_hi, 32);
    uint32_t a_len = pos + 76;

    uint32_t produced = 0;
    uint8_t counter = 0;
    while (produced < WPA2_PTK_LEN) {
        uint8_t input[100 + 1];
        bytes_copy(input, a_data, a_len);
        input[a_len] = counter;
        uint8_t digest[20];
        hmac_sha1(pmk, 32, input, a_len + 1, digest);
        uint32_t n = WPA2_PTK_LEN - produced;
        if (n > 20) {
            n = 20;
        }
        bytes_copy(&ptk_out[produced], digest, n);
        produced = produced + n;
        counter = counter + 1;
    }
}

static void compute_mic(const uint8_t kck[16], const uint8_t* frame, uint32_t frame_len, uint8_t mic_out[16]) {
    uint8_t zeroed[EAPOL_FIXED_LEN + 256];
    uint32_t n = frame_len;
    if (n > sizeof(zeroed)) {
        n = sizeof(zeroed);
    }
    bytes_copy(zeroed, frame, n);
    bytes_zero(&zeroed[81], 16);
    uint8_t digest[20];
    hmac_sha1(kck, 16, zeroed, n, digest);
    bytes_copy(mic_out, digest, 16);
}

static void build_message(uint8_t* out, uint16_t key_info, uint64_t replay_counter, const uint8_t nonce[32],
                           const uint8_t kck[16]) {
    bytes_zero(out, EAPOL_FIXED_LEN);
    out[0] = 2;  // 802.1X-2004
    out[1] = 3;  // EAPOL-Key
    write_u16be(&out[2], 95);  // body length after the length field, key_data_length=0
    out[4] = 2;  // RSN descriptor
    write_u16be(&out[5], key_info);
    write_u16be(&out[7], 0);  // key_length: 0 in messages 2/4
    write_u64be(&out[9], replay_counter);
    if (nonce != 0) {
        bytes_copy(&out[17], nonce, 32);
    }
    write_u16be(&out[97], 0);  // key_data_length = 0

    uint8_t mic[16];
    compute_mic(kck, out, EAPOL_FIXED_LEN, mic);
    bytes_copy(&out[81], mic, 16);
}

wpa2_status rtw89_wpa2_handshake(const wifi_network* net, const uint8_t bssid[6], const uint8_t our_mac[6],
                                  const char* passphrase, uint32_t passphrase_len, uint8_t tk_out[16]) {
    uint8_t buf[EAPOL_FIXED_LEN + 256];

    // Message 1: real ANonce + replay counter, no MIC yet (PTK unknown).
    uint32_t len = dot11_recv_eapol(bssid, buf, sizeof(buf), 50);  // ~500ms
    if (len < EAPOL_FIXED_LEN) {
        return WPA2_HANDSHAKE_TIMEOUT;
    }
    uint16_t key_info1 = read_u16be(&buf[5]);
    if ((key_info1 & KEYINFO_ACK) == 0 || (key_info1 & KEYINFO_MIC) != 0) {
        return WPA2_HANDSHAKE_TIMEOUT;  // not really message 1
    }
    uint8_t anonce[32];
    bytes_copy(anonce, &buf[17], 32);
    uint64_t replay1 = read_u64be(&buf[9]);

    uint8_t snonce[32];
    uint32_t i = 0;
    while (i < 32) {
        uint32_t r = rand_next();
        snonce[i] = (uint8_t) r;
        snonce[i + 1] = (uint8_t) (r >> 8);
        snonce[i + 2] = (uint8_t) (r >> 16);
        snonce[i + 3] = (uint8_t) (r >> 24);
        i = i + 4;
    }

    uint8_t ptk[WPA2_PTK_LEN];
    wpa2_derive_ptk(passphrase, passphrase_len, net->ssid, net->ssid_len, bssid, our_mac, anonce,
                     snonce, ptk);
    const uint8_t* kck = &ptk[WPA2_KCK_OFFSET];
    const uint8_t* kek = &ptk[WPA2_KEK_OFFSET];

    // Message 2: real SNonce, echoes message 1's replay counter, MIC via KCK.
    uint8_t msg2[EAPOL_FIXED_LEN];
    build_message(msg2, (uint16_t) (KEYINFO_DESC_VER_AES | KEYINFO_PAIRWISE | KEYINFO_MIC), replay1,
                  snonce, kck);
    dot11_send_eapol(bssid, our_mac, msg2, EAPOL_FIXED_LEN);

    // Message 3: real ANonce (same as message 1), Install+Ack+MIC+Secure
    // set, MIC over the whole frame must verify with our own KCK - the
    // real, decisive "was the passphrase correct" check.
    len = dot11_recv_eapol(bssid, buf, sizeof(buf), 50);
    if (len < EAPOL_FIXED_LEN) {
        return WPA2_HANDSHAKE_TIMEOUT;
    }
    uint16_t key_info3 = read_u16be(&buf[5]);
    if ((key_info3 & KEYINFO_ACK) == 0 || (key_info3 & KEYINFO_MIC) == 0) {
        return WPA2_HANDSHAKE_TIMEOUT;
    }
    uint8_t received_mic[16];
    bytes_copy(received_mic, &buf[81], 16);
    uint8_t calc_mic[16];
    compute_mic(kck, buf, len, calc_mic);
    i = 0;
    while (i < 16) {
        if (received_mic[i] != calc_mic[i]) {
            return WPA2_HANDSHAKE_MIC_FAIL;
        }
        i = i + 1;
    }
    uint64_t replay3 = read_u64be(&buf[9]);

    // Real GTK is present in message 3's key data, AES-KW-wrapped
    // (EncryptedKeyData bit) - unwrapped here for real protocol
    // completeness, but this driver has no broadcast/multicast RX
    // path (a real, stated scope limit - see the plan file), so the
    // recovered GTK bytes are intentionally not installed anywhere.
    uint16_t key_data_len3 = read_u16be(&buf[97]);
    if ((key_info3 & KEYINFO_ENCRYPTED) != 0 && key_data_len3 >= 16 && key_data_len3 % 8 == 0
        && (uint32_t) EAPOL_FIXED_LEN + key_data_len3 <= len) {
        uint8_t kek_round_keys[AES128_ROUND_KEY_BYTES];
        aes128_key_expand(kek, kek_round_keys);
        static uint8_t unwrapped_gtk[256];
        aes_key_unwrap(kek_round_keys, &buf[EAPOL_FIXED_LEN], key_data_len3, unwrapped_gtk);
    }

    // Message 4: real ack, MIC only, echoes message 3's replay counter.
    uint8_t msg4[EAPOL_FIXED_LEN];
    build_message(msg4, (uint16_t) (KEYINFO_DESC_VER_AES | KEYINFO_PAIRWISE | KEYINFO_MIC | KEYINFO_SECURE),
                  replay3, 0, kck);
    dot11_send_eapol(bssid, our_mac, msg4, EAPOL_FIXED_LEN);

    bytes_copy(tk_out, &ptk[WPA2_TK_OFFSET], 16);
    return WPA2_HANDSHAKE_OK;
}
