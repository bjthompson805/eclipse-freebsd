#!/bin/sh
# Builds httpstest and runs it against a local `openssl s_server -www` on
# 127.0.0.1 with a localhost certificate signed by a test CA (base OpenSSL).
# Needs launchd started (sh ../launchd.sh start): trustd, securityd.
set -e
cd "$(dirname "$0")"
sh foundtest.sh httpstest
PORT=${1:-8767}
D=$(mktemp -d)
trap 'kill $SRV 2>/dev/null || true; rm -rf "${D:?}"' EXIT

cat > "$D/leaf.ext" <<'EOF'
basicConstraints=CA:FALSE
keyUsage=digitalSignature,keyEncipherment
extendedKeyUsage=serverAuth
subjectAltName=DNS:localhost,IP:127.0.0.1
EOF
openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj "/CN=httpstest CA" \
    -addext basicConstraints=critical,CA:TRUE \
    -addext keyUsage=critical,keyCertSign,cRLSign \
    -keyout "$D/ca.key" -out "$D/ca.pem" 2>/dev/null
openssl req -newkey rsa:2048 -nodes -subj "/CN=localhost" \
    -keyout "$D/srv.key" -out "$D/srv.csr" 2>/dev/null
openssl x509 -req -in "$D/srv.csr" -CA "$D/ca.pem" -CAkey "$D/ca.key" \
    -CAcreateserial -days 30 -extfile "$D/leaf.ext" -out "$D/srv.pem" \
    2>/dev/null
openssl x509 -in "$D/ca.pem" -outform DER -out "$D/ca.der"

openssl s_server -quiet -accept 127.0.0.1:$PORT -cert "$D/srv.pem" \
    -key "$D/srv.key" -www -alpn http/1.1 > "$D/server.log" 2>&1 &
SRV=$!
sleep 0.5
./httpstest $PORT "$D/ca.der"
