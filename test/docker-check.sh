#!/bin/sh
# Docker checks (docs/todo.md, "Emulator tests"): the image has no shell, runs
# as 65532:65532, serves requests on port 3923 with /data writable, and serves
# the web UI on port 3924. Then a second container serves both ports over
# HTTPS with a throwaway certificate mounted read-only and readable by 65532
# (TLS, T7). Needs openssl.
# Usage: test/docker-check.sh [image]   (build first: docker build -t micros3 .)
set -eu
image=${1:-micros3}
fail=0

if docker run --rm --entrypoint /bin/sh "$image" -c true >/dev/null 2>&1; then
    echo "FAIL: /bin/sh runs in the image" >&2; fail=1
else
    echo "PASS: no shell in the image"
fi

user=$(docker image inspect -f '{{.Config.User}}' "$image")
if [ "$user" = "65532:65532" ]; then
    echo "PASS: image user is $user"
else
    echo "FAIL: image user is '$user', expected 65532:65532" >&2; fail=1
fi

name=micros3-check-$$
docker run -d --rm --name "$name" -p 127.0.0.1::3923 -p 127.0.0.1::3924 "$image" >/dev/null
trap 'docker rm -f "$name" >/dev/null 2>&1 || true' EXIT
port=$(docker port "$name" 3923/tcp | head -n1 | sed 's/.*://')
ui_port=$(docker port "$name" 3924/tcp | head -n1 | sed 's/.*://')

# A signed ListBuckets with the default credentials must get an HTTP answer
# that is not an authentication failure.
status=000
i=0
while [ $i -lt 50 ]; do
    status=$(curl -s -o /dev/null -w '%{http_code}' \
        --aws-sigv4 'aws:amz:us-east-1:s3' --user test:test \
        "http://127.0.0.1:$port/" || true)
    [ "$status" != 000 ] && break
    i=$((i + 1)); sleep 0.1
done
case "$status" in
    000) echo "FAIL: no answer on port 3923" >&2; fail=1 ;;
    401|403) echo "FAIL: signed request rejected with $status" >&2; fail=1 ;;
    *) echo "PASS: signed ListBuckets answered $status" ;;
esac

# The UI port, on the host port Docker picked. Its Host guard (docs/UI.md,
# UI6 as amended by TLS7) accepts any port, so the remapped port works.
ui() { # ui <path>: prints the status, with the body in $ui_body
    curl -s -o "$ui_body" -w '%{http_code}' "http://localhost:$ui_port$1" || echo 000
}
ui_body=$(mktemp)
trap 'docker rm -f "$name" >/dev/null 2>&1 || true; rm -f "$ui_body"' EXIT
status=$(ui /api/health)
if [ "$status" = 200 ] && grep -q '"ok"' "$ui_body"; then
    echo "PASS: UI port answers /api/health"
else
    echo "FAIL: /api/health on the UI port answered $status" >&2; fail=1
fi
status=$(ui /)
if [ "$status" = 200 ] && grep -q '<div id="root">' "$ui_body"; then
    echo "PASS: UI port serves the page"
else
    echo "FAIL: / on the UI port answered $status" >&2; fail=1
fi

# The startup scan creates blobs/ and staging/ in /data, so the container
# would have exited if /data were not writable by 65532.
if [ "$(docker inspect -f '{{.State.Running}}' "$name" 2>/dev/null)" = true ]; then
    echo "PASS: container is running with /data writable"
else
    echo "FAIL: container is not running" >&2; fail=1
fi
docker rm -f "$name" >/dev/null 2>&1 || true

# HTTPS: a self-signed certificate for localhost, in a directory any user can
# read, mounted read-only and named by the two variables (TLS6).
certs=$(mktemp -d)
trap 'docker rm -f "$name" >/dev/null 2>&1 || true; rm -f "$ui_body"; rm -rf "$certs"' EXIT
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 1 \
    -subj /CN=localhost -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1' \
    -keyout "$certs/key.pem" -out "$certs/cert.pem" 2>/dev/null
chmod 755 "$certs"
chmod 644 "$certs/cert.pem" "$certs/key.pem"
docker run -d --rm --name "$name" -p 127.0.0.1::3923 -p 127.0.0.1::3924 \
    -v "$certs:/certs:ro" -e MICROS3_TLS_CERT_FILE=/certs/cert.pem -e MICROS3_TLS_KEY_FILE=/certs/key.pem \
    "$image" >/dev/null
port=$(docker port "$name" 3923/tcp | head -n1 | sed 's/.*://')
ui_port=$(docker port "$name" 3924/tcp | head -n1 | sed 's/.*://')

status=000
i=0
while [ $i -lt 50 ]; do
    status=$(curl -s -o /dev/null -w '%{http_code}' --cacert "$certs/cert.pem" \
        --aws-sigv4 'aws:amz:us-east-1:s3' --user test:test \
        "https://localhost:$port/" || true)
    [ "$status" != 000 ] && break
    [ "$(docker inspect -f '{{.State.Running}}' "$name" 2>/dev/null)" = true ] || break
    i=$((i + 1)); sleep 0.1
done
case "$status" in
    200) echo "PASS: signed ListBuckets answered 200 over https" ;;
    *) echo "FAIL: signed ListBuckets over https answered $status: $(docker logs "$name" 2>&1)" >&2; fail=1 ;;
esac
status=$(curl -s -o "$ui_body" -w '%{http_code}' --cacert "$certs/cert.pem" "https://localhost:$ui_port/api/health" || echo 000)
if [ "$status" = 200 ] && grep -q '"ok"' "$ui_body"; then
    echo "PASS: UI port answers /api/health over https"
else
    echo "FAIL: /api/health over https answered $status" >&2; fail=1
fi
status=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 "http://localhost:$port/" || true)
if [ "$status" = 000 ]; then
    echo "PASS: plain http gets no HTTP answer with a certificate"
else
    echo "FAIL: plain http answered $status with a certificate" >&2; fail=1
fi

exit $fail
