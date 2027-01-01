#!/bin/sh
# A fresh CA per invocation. Leave no PEM files or test keys in the checkout.
set -eu
umask 077
ssl=$1
case "$ssl" in /*|openssl) ;; *) ssl="$PWD/$ssl" ;; esac
auth=$2
case "$auth" in
    EC) set -- -newkey ec -pkeyopt ec_paramgen_curve:P-256 ;;
    ML-DSA-65) set -- -newkey ML-DSA-65 ;;
    *) echo "WIRE_AUTH must be EC or ML-DSA-65" >&2; exit 2 ;;
esac
testbin="$PWD/tests/pq_wire"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/keel-wire.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
(
    cd "$tmp"
    "$ssl" req "$@" -nodes -x509 -days 1 -subj /CN=wire-ca -keyout ca.key -out ca.pem \
        -addext basicConstraints=critical,CA:TRUE -addext keyUsage=critical,keyCertSign
    for role in server client; do
        "$ssl" req "$@" -nodes -new -subj "/CN=wire-$role" -keyout "$role.key" -out "$role.csr"
        printf 'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=%sAuth\n' "$role" >ext
        case "$role" in
            server) echo 'subjectAltName=IP:127.0.0.1' >>ext ;;
            client) echo 'subjectAltName=DNS:wire-client' >>ext ;;
        esac
        "$ssl" x509 -req -in "$role.csr" -CA ca.pem -CAkey ca.key -CAcreateserial \
            -days 1 -extfile ext -out "$role.pem"
    done
    "$ssl" verify -CAfile ca.pem -purpose sslserver -verify_ip 127.0.0.1 server.pem
    "$ssl" verify -CAfile ca.pem -purpose sslclient client.pem
    "$testbin" "$auth"
)
