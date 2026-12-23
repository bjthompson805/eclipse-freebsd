#!/bin/sh
# Builds tlstest and runs it against local peers only: a CA and a localhost
# certificate made with base OpenSSL, `openssl s_server -www` on 127.0.0.1,
# and OpenSSL's AES-128-CBC of the test message for the CSSM check.
set -e
cd "$(dirname "$0")"
sh foundtest.sh tlstest
PORT=${1:-8766}
D=$(mktemp -d)
trap 'kill $SRV 2>/dev/null || true; rm -rf "${D:?}"' EXIT

cat > "$D/leaf.ext" <<'EOF'
basicConstraints=CA:FALSE
keyUsage=digitalSignature,keyEncipherment
extendedKeyUsage=serverAuth
subjectAltName=DNS:localhost,IP:127.0.0.1
EOF
openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj "/CN=tlstest CA" \
    -addext basicConstraints=critical,CA:TRUE \
    -addext keyUsage=critical,keyCertSign,cRLSign \
    -keyout "$D/ca.key" -out "$D/ca.pem" 2>/dev/null
openssl req -newkey rsa:2048 -nodes -subj "/CN=localhost" \
    -keyout "$D/srv.key" -out "$D/srv.csr" 2>/dev/null
openssl x509 -req -in "$D/srv.csr" -CA "$D/ca.pem" -CAkey "$D/ca.key" \
    -CAcreateserial -days 30 -extfile "$D/leaf.ext" -out "$D/srv.pem" \
    2>/dev/null
openssl x509 -in "$D/ca.pem" -outform DER -out "$D/ca.der"

KEY=000102030405060708090a0b0c0d0e0f
IV=f0e0d0c0b0a090807060504030201000
CT=$(printf 'hello from Darwin' | openssl enc -aes-128-cbc -K $KEY -iv $IV |
    od -An -tx1 | tr -d ' \n')

openssl s_server -quiet -accept 127.0.0.1:$PORT -cert "$D/srv.pem" \
    -key "$D/srv.key" -www -alpn http/1.1 > "$D/server.log" 2>&1 &
SRV=$!
sleep 0.5
./tlstest $PORT "$D/ca.der" $KEY $IV "$CT"
