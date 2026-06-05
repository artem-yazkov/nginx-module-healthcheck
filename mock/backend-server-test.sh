#!/bin/bash

echo "=== HTTP GET (8080), HTTP POST (8081) ==="
curl -s -w "\n" -H "X-Content-Type: text/plain" "http://127.0.0.1:8080/insecure?xmethod=get"
curl -s -w "\n" -H "X-Content-Type: text/plain" -X POST --data "http post data" "http://127.0.0.1:8081/insecure?xmethod=post"

echo "=== HTTPS GET (5443), HTTPS POST (6443) ==="
curl -sk -w "\n" -H "X-Content-Type: text/plain" "https://127.0.0.1:5443/secure?xmethod=get"
curl -sk -w "\n" -H "X-Content-Type: text/plain" -X POST --data "https post data" "https://127.0.0.1:6443/secure?xmethod=post"

echo "=== TCP (9090) ==="
printf 'hello from tcp' | nc -v 127.0.0.1 9090 && echo

echo "=== TLS (1443) ==="
printf 'hello from tls' | openssl s_client -connect 127.0.0.1:1443 -quiet 2>/dev/null && echo

echo "=== UDP (9998) ==="
printf 'hello from udp' | nc -u -w1 127.0.0.1 9998 && echo

to_hex() {
    od -An -tx1 | tr -d ' \n'
}

parse_grpc_health_status() {
  # decode base64 -> binary, then find protobuf status field (0x08 <varint>)
  local resp_b64="$1"
  local status_byte=$(printf '%s' "$resp_b64" | base64 -d 2>/dev/null \
    | od -An -tx1 | tr -d ' \n' \
    | grep -o '08[0-9a-f][0-9a-f]' | head -1 | cut -c3-4)

  case "$status_byte" in
    01) echo "SERVING" ;;
    02) echo "NOT_SERVING" ;;
    03) echo "SERVICE_UNKNOWN" ;;
    *)  echo "UNKNOWN (raw hex: $(printf '%s' "$raw_b64" | base64 -d 2>/dev/null | od -An -tx1 | tr -d ' \n'))" ;;
  esac
}

echo "=== GRPC (50051) ==="
resp_b64=$(curl -s --http2-prior-knowledge \
  -H "content-type: application/grpc" \
  -H "te: trailers" \
  --data-binary $'\x00\x00\x00\x00\x00' \
  http://127.0.0.1:50051/grpc.health.v1.Health/Check | base64 -w0)

parse_grpc_health_status "$resp_b64"


echo "=== GRPCS (50053) ==="
resp_b64=$(curl -sk --http2 \
  -H "content-type: application/grpc" \
  -H "te: trailers" \
  --data-binary $'\x00\x00\x00\x00\x00' \
  https://127.0.0.1:50053/grpc.health.v1.Health/Check | base64 -w0)

parse_grpc_health_status "$resp_b64"
