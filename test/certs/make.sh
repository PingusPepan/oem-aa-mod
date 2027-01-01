#!/bin/sh
# Regenerates the cert_time_test certificates (OpenSSL 3.4 or later). Keys are thrown away.
set -eu
cd "$(dirname "$0")"
k=$(mktemp -d); trap 'rm -rf "$k"' EXIT

ca() {  # NAME SUBJECT
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$k/$1.key" -out "$k/$1.pem" -subj "$2" \
        -not_before 20140606000000Z -not_after 20440605000000Z -addext basicConstraints=critical,CA:TRUE
}
peer() {  # NAME CA
    openssl req -newkey rsa:2048 -nodes -keyout "$k/$1.key" -out "$k/$1.csr" -subj "/O=CarService/CN=$1"
    printf 'subjectKeyIdentifier=none\nauthorityKeyIdentifier=none\n' > "$k/ext"
    openssl x509 -req -in "$k/$1.csr" -CA "$k/$2.pem" -CAkey "$k/$2.key" -set_serial 2 -extfile "$k/ext" \
        -not_before 20140704000000Z -not_after 20350101000000Z -out "$1.pem"
}

ca ca "/O=Test Automotive Link"
ca impostor "/O=Test Automotive Link"       # same name, other key
ca other "/O=Other CA"
cp "$k/ca.pem" ca.pem
peer peer ca
peer peer_bad_signature impostor
peer peer_other_ca other
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$k/s.key" -out peer_self_signed.pem \
    -subj "/O=CarService/CN=self" -not_before 20140704000000Z -not_after 20350101000000Z
