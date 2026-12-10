#!/usr/bin/env bash
# Interop matrix for proc/lib/tls/ against `openssl s_server`, using the
# test PKI from tools/tls_test/mkcerts.sh. Each line starts one server,
# runs build/tools/tls_client against it and checks the negotiated
# version/suite/group/signature or the exact error.
#
#   tools/tls_test/interop.sh            local matrix
#   tools/tls_test/interop.sh --real     also the real sites (needs internet)
set -u
cd "$(dirname "$0")/../.."
D=build/tls_test
CLIENT=build/tools/tls_client
PORT=44330
fails=0

# run <expect-regex> <client args> -- <server args>
run() {
    local expect=$1; shift
    local cargs=() sargs=()
    while [ "$1" != "--" ]; do cargs+=("$1"); shift; done
    shift
    sargs=("$@")
    PORT=$((PORT + 1))
    openssl s_server -quiet -www -naccept 1 -accept $PORT "${sargs[@]}" >/dev/null 2>&1 &
    local pid=$!
    sleep 0.5
    local out
    out=$("$CLIENT" -r $D/roots.der -n good.test "${cargs[@]}" 127.0.0.1 $PORT 2>&1 | tr '\n' ' ')
    kill $pid 2>/dev/null; wait $pid 2>/dev/null
    if [[ "$out" =~ $expect ]]; then
        echo "ok    ${sargs[*]} ${cargs[*]}"
    else
        echo "FAIL  ${sargs[*]} ${cargs[*]}"
        echo "      want: $expect"
        echo "      got:  $out"
        fails=$((fails + 1))
    fi
}

EC="-cert $D/leaf_ec.crt -key $D/leaf_ec.key -cert_chain $D/inter_ec.crt"
P384="-cert $D/leaf_p384.crt -key $D/leaf_p384.key -cert_chain $D/inter_ec.crt"
RSA="-cert $D/leaf_rsa.crt -key $D/leaf_rsa.key -cert_chain $D/inter_rsa.crt"
OK="response: HTTP/1.0 200 ok"

# TLS 1.3: every suite, every group (P-256/P-384 via HelloRetryRequest),
# every certificate key.
run "1.3 suite: TLS_AES_128_GCM_SHA256 group: x25519 signature: 0x0403 .*$OK" -- $EC
run "suite: TLS_AES_256_GCM_SHA384 .*$OK" -- $EC -ciphersuites TLS_AES_256_GCM_SHA384
run "suite: TLS_CHACHA20_POLY1305_SHA256 .*$OK" -- $EC -ciphersuites TLS_CHACHA20_POLY1305_SHA256
run "1.3 .*group: P-256 .*$OK" -- $EC -groups P-256
run "1.3 suite: TLS_AES_256_GCM_SHA384 group: P-384 .*$OK" -- $EC -groups P-384 -ciphersuites TLS_AES_256_GCM_SHA384
run "1.3 .*signature: 0x0503 .*$OK" -- $P384
run "1.3 .*signature: 0x080[456] .*$OK" -- $RSA
run "1.3 .*signature: 0x0806 .*$OK" -- $RSA -sigalgs rsa_pss_rsae_sha512
run "1.3 .*$OK" -- $EC -verify 1
run "alpn: http/1.1 .*$OK" -- $EC -alpn http/1.1
run "error: server sent a fatal alert: 120" -- $EC -alpn h2

# TLS 1.2: each ECDHE AEAD suite with its certificate type, each group,
# PKCS#1 and PSS ServerKeyExchange signatures, with and without EMS.
run "1.2 suite: ECDHE-ECDSA-AES128-GCM-SHA256 group: x25519 .*$OK" -- $EC -tls1_2
run "suite: ECDHE-ECDSA-AES256-GCM-SHA384 .*$OK" -- $EC -tls1_2 -cipher ECDHE-ECDSA-AES256-GCM-SHA384
run "suite: ECDHE-ECDSA-CHACHA20-POLY1305 .*$OK" -- $EC -tls1_2 -cipher ECDHE-ECDSA-CHACHA20-POLY1305
run "suite: ECDHE-RSA-AES128-GCM-SHA256 .*$OK" -- $RSA -tls1_2
run "suite: ECDHE-RSA-AES256-GCM-SHA384 .*$OK" -- $RSA -tls1_2 -cipher ECDHE-RSA-AES256-GCM-SHA384
run "suite: ECDHE-RSA-CHACHA20-POLY1305 .*$OK" -- $RSA -tls1_2 -cipher ECDHE-RSA-CHACHA20-POLY1305
run "1.2 .*group: P-256 .*$OK" -- $EC -tls1_2 -groups P-256
run "1.2 .*group: P-384 .*$OK" -- $RSA -tls1_2 -groups P-384
# TLS 1.2 takes the curve from the certificate and only the hash from the
# scheme: a P-384 key signing with SHA-256 (0x0403) is legal there.
run "1.2 .*signature: 0x0403 .*$OK" -- $P384 -tls1_2
run "1.2 .*signature: 0x0503 .*$OK" -- $P384 -tls1_2 -sigalgs ECDSA+SHA384
run "1.2 .*signature: 0x0401 .*$OK" -- $RSA -tls1_2 -sigalgs RSA+SHA256
run "1.2 .*signature: 0x0601 .*$OK" -- $RSA -tls1_2 -sigalgs RSA+SHA512
run "1.2 .*signature: 0x0805 .*$OK" -- $RSA -tls1_2 -sigalgs rsa_pss_rsae_sha384
run "1.2 .*$OK" -- $EC -tls1_2 -no_ems
run "1.2 .*$OK" -- $RSA -tls1_2 -verify 1
run "1.2 .*$OK" -2 -- $EC
run "error: server sent a fatal alert: 70" -2 -- $EC -tls1_3

# Certificates the client must refuse, with the exact reason.
run "error: certificate rejected: certificate expired" -- -cert $D/leaf_expired.crt -key $D/leaf_expired.key -cert_chain $D/inter_ec.crt
run "error: certificate rejected: certificate expired" -- -tls1_2 -cert $D/leaf_expired.crt -key $D/leaf_expired.key -cert_chain $D/inter_ec.crt
run "error: certificate rejected: certificate not yet valid" -- -cert $D/leaf_notyet.crt -key $D/leaf_notyet.key -cert_chain $D/inter_ec.crt
run "error: certificate rejected: certificate is for a different host" -n other.test -- $EC
run "error: certificate rejected: certificate is for a different host" -n other.test -- $RSA -tls1_2
run "error: certificate rejected: self-signed certificate" -- -cert $D/leaf_self.crt -key $D/leaf_self.key
run "error: certificate rejected: certificate not issued by a trusted root" -- -cert $D/leaf_untrusted.crt -key $D/leaf_untrusted.key -cert_chain $D/inter_other.crt
run "error: certificate rejected: certificate not issued by a trusted root" -- -cert $D/leaf_ec.crt -key $D/leaf_ec.key
run "error: certificate rejected: certificate not for TLS servers" -- -cert $D/leaf_client.crt -key $D/leaf_client.key -cert_chain $D/inter_ec.crt
run "error: certificate rejected: RSA key shorter than 2048 bits" -- -cert $D/leaf_weak.crt -key $D/leaf_weak.key -cert_chain $D/inter_rsa.crt -tls1_2 -cipher ECDHE-RSA-AES128-GCM-SHA256:@SECLEVEL=0

if [ "${1:-}" = "--real" ]; then
    for site in www.google.com en.wikipedia.org github.com www.cloudflare.com news.ycombinator.com \
                letsencrypt.org www.mozilla.org example.com www.microsoft.com www.bbc.co.uk; do
        out=$("$CLIENT" -r assets/certs/roots.der "$site" 443 2>&1 | tr '\n' ' ')
        if [[ "$out" =~ "response: HTTP/1.1 "[0-9]{3} ]]; then
            echo "ok    $site: $out"
        else
            echo "FAIL  $site: $out"
            fails=$((fails + 1))
        fi
    done
fi

echo "failures: $fails"
[ $fails -eq 0 ]
