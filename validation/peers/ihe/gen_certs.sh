#!/usr/bin/env bash
# Generate isolated TLS/mTLS and WS-Security test certificates for IHE XDS.b / ATNA peers.
set -euo pipefail

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 <output-cert-dir>" >&2
    exit 2
fi

OUT_DIR="$1"
mkdir -p "$OUT_DIR"
chmod 0700 "$OUT_DIR"

TMP_EXT="$(mktemp -d)"
trap 'rm -rf "$TMP_EXT"' EXIT

make_ca() {
    local prefix="$1" cn="$2"
    cat >"$TMP_EXT/${prefix}.cnf" <<EOF
[req]
distinguished_name = dn
prompt = no
[dn]
CN = ${cn}
[v3_ca]
basicConstraints = critical,CA:TRUE
keyUsage = critical,keyCertSign,cRLSign
subjectKeyIdentifier = hash
EOF
    openssl req -newkey rsa:2048 -nodes -keyout "$OUT_DIR/${prefix}.key" \
        -x509 -days 30 -out "$OUT_DIR/${prefix}.crt" \
        -config "$TMP_EXT/${prefix}.cnf" -extensions v3_ca >/dev/null 2>&1
    chmod 0600 "$OUT_DIR/${prefix}.key"
    chmod 0644 "$OUT_DIR/${prefix}.crt"
}

make_leaf() {
    local prefix="$1" cn="$2" eku="$3" san="$4" ca_prefix="$5"
    openssl req -new -newkey rsa:2048 -nodes \
        -keyout "$OUT_DIR/${prefix}.key" \
        -out "$TMP_EXT/${prefix}.csr" \
        -subj "/CN=${cn}" >/dev/null 2>&1
    cat >"$TMP_EXT/${prefix}.ext" <<EOF
basicConstraints = CA:FALSE
keyUsage = digitalSignature,keyEncipherment,nonRepudiation
extendedKeyUsage = ${eku}
EOF
    if [ -n "$san" ]; then
        echo "subjectAltName = ${san}" >>"$TMP_EXT/${prefix}.ext"
    fi
    openssl x509 -req -in "$TMP_EXT/${prefix}.csr" \
        -CA "$OUT_DIR/${ca_prefix}.crt" -CAkey "$OUT_DIR/${ca_prefix}.key" \
        -CAcreateserial -out "$OUT_DIR/${prefix}.crt" -days 30 \
        -extfile "$TMP_EXT/${prefix}.ext" >/dev/null 2>&1
    chmod 0600 "$OUT_DIR/${prefix}.key"
    chmod 0644 "$OUT_DIR/${prefix}.crt"
}

make_ca "ca" "pacs-ihe-test-ca"
make_leaf "xds-server" "localhost" "serverAuth" \
    "DNS:localhost,DNS:xds-peer,IP:127.0.0.1" "ca"
make_leaf "atna-server" "localhost" "serverAuth" \
    "DNS:localhost,DNS:atna-peer,IP:127.0.0.1" "ca"
make_leaf "client" "pacs-ihe-client" "clientAuth" "" "ca"
make_leaf "signer" "pacs-ihe-signer" "codeSigning,emailProtection" "" "ca"
make_leaf "peer-signer" "pacs-ihe-peer-signer" "codeSigning,emailProtection" "" "ca"

make_ca "other-ca" "pacs-ihe-untrusted-ca"
make_leaf "untrusted-client" "pacs-ihe-untrusted-client" "clientAuth" "" "other-ca"

rm -f "$OUT_DIR"/*.srl
