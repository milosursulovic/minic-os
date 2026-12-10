#!/usr/bin/env bash
# Builds a test PKI for proc/lib/tls/ with openssl: two trusted roots (an
# EC P-384 one and an RSA-4096 one), intermediates and leaves for every
# certificate failure the verifier must name, plus server chains for
# `openssl s_server` interop tests. Output in build/tls_test/ (never
# committed, regenerated on demand):
#   roots.der          the trusted test roots, concatenated DER
#   cases.txt          "<expected error> <host> <chain.pem>" per line
#   *.pem / *.key      chains (leaf first) and keys
# Usage: tools/tls_test/mkcerts.sh
set -euo pipefail
OUT=build/tls_test
rm -rf "$OUT"
mkdir -p "$OUT"
cd "$OUT"

cat > ext.cnf <<'EOF'
[root]
basicConstraints = critical, CA:TRUE
keyUsage = critical, keyCertSign, cRLSign
subjectKeyIdentifier = hash
[inter]
basicConstraints = critical, CA:TRUE
keyUsage = critical, keyCertSign, cRLSign
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid
[inter_pathlen0]
basicConstraints = critical, CA:TRUE, pathlen:0
keyUsage = critical, keyCertSign, cRLSign
[inter_noca]
basicConstraints = critical, CA:FALSE
keyUsage = critical, keyCertSign, cRLSign
[inter_noku]
basicConstraints = critical, CA:TRUE
keyUsage = critical, digitalSignature
[inter_nc]
basicConstraints = critical, CA:TRUE
keyUsage = critical, keyCertSign
nameConstraints = critical, permitted;DNS:allowed.test
[leaf]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature, keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = DNS:good.test, DNS:*.wild.test, IP:10.0.2.2, IP:127.0.0.1
[leaf_other]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
extendedKeyUsage = serverAuth
subjectAltName = DNS:other.test
[leaf_client]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
extendedKeyUsage = clientAuth
subjectAltName = DNS:good.test
[leaf_allowed]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
extendedKeyUsage = serverAuth
subjectAltName = DNS:www.allowed.test
EOF

ec() { openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:"$2" -out "$1.key" 2>/dev/null; }
rsa() { openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:"$2" -out "$1.key" 2>/dev/null; }

# selfsign <name> <section> <subject> [extra x509 options]
selfsign() {
  local name=$1 section=$2 subj=$3; shift 3
  openssl req -new -key "$name.key" -subj "$subj" -out "$name.csr"
  openssl x509 -req -in "$name.csr" -signkey "$name.key" -days 3650 -extfile ext.cnf -extensions "$section" \
    -set_serial "0x$(openssl rand -hex 8)" "$@" -out "$name.crt" 2>/dev/null
}

# sign <name> <issuer> <section> <subject> [extra x509 options]
sign() {
  local name=$1 issuer=$2 section=$3 subj=$4; shift 4
  openssl req -new -key "$name.key" -subj "$subj" -out "$name.csr"
  openssl x509 -req -in "$name.csr" -CA "$issuer.crt" -CAkey "$issuer.key" -days 825 -extfile ext.cnf \
    -extensions "$section" -set_serial "0x$(openssl rand -hex 8)" "$@" -out "$name.crt" 2>/dev/null
}

chain() {  # chain <out.pem> <cert>... (leaf first)
  local out=$1; shift
  : > "$out"
  for c in "$@"; do cat "$c.crt" >> "$out"; done
}

# Trusted roots.
ec root_ec P-384;  selfsign root_ec root "/CN=MiniC-OS Test Root EC" -sha384
rsa root_rsa 4096; selfsign root_rsa root "/CN=MiniC-OS Test Root RSA" -sha384
openssl x509 -in root_ec.crt -outform DER > roots.der
openssl x509 -in root_rsa.crt -outform DER >> roots.der

# An untrusted root of the same shape.
ec root_other P-256; selfsign root_other root "/CN=MiniC-OS Other Root"

# Intermediates.
ec inter_ec P-256;     sign inter_ec root_ec inter "/CN=Test Intermediate EC" -sha384
rsa inter_rsa 3072;    sign inter_rsa root_rsa inter "/CN=Test Intermediate RSA" -sha384
ec inter_other P-256;  sign inter_other root_other inter "/CN=Other Intermediate"
ec inter_noca P-256;   sign inter_noca root_ec inter_noca "/CN=Not A CA" -sha384
ec inter_noku P-256;   sign inter_noku root_ec inter_noku "/CN=No CertSign" -sha384
ec inter_nc P-256;     sign inter_nc root_ec inter_nc "/CN=Constrained To allowed.test" -sha384
ec inter_pl0 P-256;    sign inter_pl0 root_ec inter_pathlen0 "/CN=Path Length Zero" -sha384
ec inter_below P-256;  sign inter_below inter_pl0 inter "/CN=Below Path Length Zero"

# Leaves.
ec leaf_ec P-256;   sign leaf_ec inter_ec leaf "/CN=good.test"
ec leaf_p384 P-384; sign leaf_p384 inter_ec leaf "/CN=good.test"
rsa leaf_rsa 2048;  sign leaf_rsa inter_rsa leaf "/CN=good.test" -sha256 -sigopt rsa_padding_mode:pss -sigopt rsa_pss_saltlen:digest
rsa leaf_rsa_pkcs1 2048; sign leaf_rsa_pkcs1 inter_rsa leaf "/CN=good.test" -sha512
ec leaf_expired P-256; sign leaf_expired inter_ec leaf "/CN=good.test" -not_before 20200101000000Z -not_after 20210101000000Z
ec leaf_notyet P-256;  sign leaf_notyet inter_ec leaf "/CN=good.test" -not_before 20990101000000Z -not_after 20991231000000Z
ec leaf_other P-256;   sign leaf_other inter_ec leaf_other "/CN=other.test"
ec leaf_client P-256;  sign leaf_client inter_ec leaf_client "/CN=good.test"
ec leaf_self P-256;    selfsign leaf_self leaf "/CN=good.test"
ec leaf_untrusted P-256; sign leaf_untrusted inter_other leaf "/CN=good.test"
ec leaf_noca P-256;    sign leaf_noca inter_noca leaf "/CN=good.test"
ec leaf_noku P-256;    sign leaf_noku inter_noku leaf "/CN=good.test"
ec leaf_nc P-256;      sign leaf_nc inter_nc leaf "/CN=good.test"
ec leaf_allowed P-256; sign leaf_allowed inter_nc leaf_allowed "/CN=www.allowed.test"
ec leaf_pathlen P-256; sign leaf_pathlen inter_below leaf "/CN=good.test"
rsa leaf_weak 1024;    sign leaf_weak inter_rsa leaf "/CN=good.test" -sha256
ec leaf_sha1 P-256;     sign leaf_sha1 inter_ec leaf "/CN=good.test" -sha1

# A leaf whose signature is damaged (last byte of the DER flipped).
openssl x509 -in leaf_ec.crt -outform DER > badsig.der
python3 - <<'PY'
d = bytearray(open("badsig.der", "rb").read())
d[-1] ^= 0x01
open("badsig.der", "wb").write(d)
PY
openssl x509 -inform DER -in badsig.der -out leaf_badsig.crt
cp leaf_ec.key leaf_badsig.key

chain good_ec.pem leaf_ec inter_ec
chain good_p384.pem leaf_p384 inter_ec
chain good_rsa.pem leaf_rsa inter_rsa
chain good_rsa_pkcs1.pem leaf_rsa_pkcs1 inter_rsa
chain expired.pem leaf_expired inter_ec
chain notyet.pem leaf_notyet inter_ec
chain wronghost.pem leaf_other inter_ec
chain clientauth.pem leaf_client inter_ec
chain selfsigned.pem leaf_self
chain untrusted.pem leaf_untrusted inter_other
chain incomplete.pem leaf_ec
chain badsig.pem leaf_badsig inter_ec
chain noca.pem leaf_noca inter_noca
chain noku.pem leaf_noku inter_noku
chain namecons.pem leaf_nc inter_nc
chain allowed.pem leaf_allowed inter_nc
chain pathlen.pem leaf_pathlen inter_below inter_pl0
chain weak.pem leaf_weak inter_rsa
chain sha1.pem leaf_sha1 inter_ec
chain shuffled.pem leaf_ec root_other inter_other inter_ec

cat > cases.txt <<'EOF'
ok good.test good_ec.pem
ok GOOD.TEST. good_ec.pem
ok x.wild.test good_ec.pem
hostname wild.test good_ec.pem
hostname a.b.wild.test good_ec.pem
ok 10.0.2.2 good_ec.pem
hostname 10.0.2.3 good_ec.pem
ok good.test good_p384.pem
ok good.test good_rsa.pem
ok good.test good_rsa_pkcs1.pem
ok good.test shuffled.pem
expired good.test expired.pem
not_yet_valid good.test notyet.pem
hostname good.test wronghost.pem
not_server_auth good.test clientauth.pem
self_signed good.test selfsigned.pem
untrusted good.test untrusted.pem
untrusted good.test incomplete.pem
bad_signature good.test badsig.pem
not_ca good.test noca.pem
key_usage good.test noku.pem
name_constraints good.test namecons.pem
ok www.allowed.test allowed.pem
path_length good.test pathlen.pem
weak_key good.test weak.pem
unsupported_signature good.test sha1.pem
EOF
rm -f *.csr
echo "build/tls_test: $(wc -l < cases.txt) cases, $(ls *.pem | wc -l) chains"
