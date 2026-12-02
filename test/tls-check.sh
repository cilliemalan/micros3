#!/bin/sh
# TLS checks (docs/todo.md, T7): makes a throwaway self-signed certificate with
# openssl, starts the binary with it, and checks from outside with curl that
# both ports answer over HTTPS only. Then checks that a mismatched key, a
# missing file, an unparsable certificate and only one of the two settings
# each stop startup with the right exit code. Nothing is committed or kept.
# With --verify, also runs the S3 verifier in verify/ over HTTPS against the
# same server, trusting the certificate through NODE_EXTRA_CA_CERTS (needs
# `pnpm install` in verify/ first).
# Usage: test/tls-check.sh [--verify] [path/to/micros3]
set -eu
run_verify=
if [ "${1:-}" = --verify ]; then run_verify=1; shift; fi
bin=${1:-ooo/micros3}
[ -x "$bin" ] || { echo "FAIL: $bin is not an executable" >&2; exit 1; }
case "$bin" in /*) ;; *) bin="$PWD/$bin" ;; esac
root=$(cd "$(dirname "$0")/.." && pwd)

certs=$(mktemp -d)
scheme=https
cacert="$certs/cert.pem"
. "$(dirname "$0")/lib-server.sh"
trap 'cleanup; rm -rf "$certs"' EXIT

failed=0
pass() { echo "PASS: $*"; }
bad() { echo "FAIL: $*" >&2; failed=1; }

# A self-signed certificate for localhost and 127.0.0.1, its key, and a second
# key that does not match it.
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 1 \
    -subj /CN=localhost -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1' \
    -keyout "$certs/key.pem" -out "$certs/cert.pem" 2>/dev/null \
    || fail "openssl could not make a certificate"
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$certs/other-key.pem" 2>/dev/null \
    || fail "openssl could not make a key"
echo 'not a certificate' >"$certs/garbage.pem"

start --tls-cert "$certs/cert.pem" --tls-key "$certs/key.pem"
ui=$((port + 1))

grep -q "Listening on https://localhost:$port (S3) and https://localhost:$ui (UI)" "$data.log" \
    && pass "startup line names both https:// URLs" || bad "startup line: $(cat "$data.log")"

# status <url> [curl options...]: the HTTP status, or 000 if there was none.
status() {
    url=$1
    shift
    curl -s -o /dev/null -w '%{http_code}' --max-time 5 "$@" "$url" || true
}

# The S3 port over HTTPS, signed, trusting the certificate.
if s3 / -o /dev/null; then pass "signed ListBuckets answers over https on the S3 port"
else bad "signed ListBuckets failed over https on the S3 port"; fi
s3 /tls-bucket -X PUT -o /dev/null && printf 'hello over tls' | s3 /tls-bucket/a.txt -X PUT --data-binary @- -o /dev/null \
    && [ "$(s3 /tls-bucket/a.txt)" = 'hello over tls' ] \
    && pass "PutObject and GetObject round trip over https" || bad "PutObject and GetObject over https"

# The UI port over HTTPS, by name and by address.
got=$(status "https://localhost:$ui/api/health" --cacert "$cacert")
[ "$got" = 200 ] && pass "UI /api/health answers 200 over https" || bad "UI /api/health over https answered $got"
got=$(status "https://127.0.0.1:$ui/" --cacert "$cacert")
[ "$got" = 200 ] && pass "UI / answers 200 over https on 127.0.0.1" || bad "UI / over https answered $got"

# The UI's Origin check uses the listener's scheme (TLS7).
got=$(status "https://localhost:$ui/api/buckets" --cacert "$cacert" -X POST \
    -H "Origin: https://localhost:$ui" -H 'Content-Type: application/json' --data '{"name":"ui-tls-bucket"}')
case "$got" in 2??) pass "UI POST with an https:// Origin answers $got" ;; *) bad "UI POST with an https:// Origin answered $got" ;; esac
got=$(status "https://localhost:$ui/api/buckets" --cacert "$cacert" -X POST \
    -H "Origin: http://localhost:$ui" -H 'Content-Type: application/json' --data '{"name":"ui-tls-bucket-2"}')
[ "$got" = 403 ] && pass "UI POST with an http:// Origin is refused on https" || bad "UI POST with an http:// Origin answered $got"

# The certificate is really checked: without trusting it, curl refuses.
got=$(status "https://localhost:$ui/api/health")
[ "$got" = 000 ] && pass "an untrusting client fails the handshake" || bad "an untrusting client got $got"

# Plain HTTP gets no HTTP answer on either port.
for p in "$port" "$ui"; do
    got=$(status "http://127.0.0.1:$p/")
    [ "$got" = 000 ] && pass "plain http on port $p gets no HTTP answer" || bad "plain http on port $p answered $got"
done

# Still serving after all that.
got=$(status "https://localhost:$ui/api/health" --cacert "$cacert")
[ "$got" = 200 ] && pass "server still answers over https" || bad "server stopped answering: $got"

if [ -n "$run_verify" ]; then
    if (cd "$root/verify" && NODE_EXTRA_CA_CERTS="$cacert" AWS_ACCESS_KEY_ID=test AWS_SECRET_ACCESS_KEY=test \
        AWS_DEFAULT_REGION=us-east-1 pnpm test --endpoint "https://localhost:$port"); then
        pass "verify passes over https"
    else
        bad "verify failed over https"
    fi
fi
stop

# expect_exit <code> <what> <env assignments...> -- <args...>: runs the binary,
# which must exit with <code> before listening, saying something on stderr.
expect_exit() {
    want=$1 what=$2
    shift 2
    vars=
    while [ "$1" != -- ]; do vars="$vars $1"; shift; done
    shift
    set +e
    # shellcheck disable=SC2086
    env $vars timeout 10 "$bin" --data-dir "$data" --port "$port" --ui-port "$((port + 1))" "$@" \
        >"$data.out" 2>"$data.err"
    got=$?
    set -e
    if [ "$got" != "$want" ]; then
        bad "$what exited $got, expected $want: $(cat "$data.err")"
    elif [ ! -s "$data.err" ]; then
        bad "$what exited $want with no message"
    elif grep -q Listening "$data.out"; then
        bad "$what started listening"
    else
        pass "$what exits $want: $(head -n1 "$data.err")"
    fi
    rm -f "$data.out" "$data.err"
}

expect_exit 1 "a key that does not match" -- --tls-cert "$certs/cert.pem" --tls-key "$certs/other-key.pem"
expect_exit 1 "a missing certificate file" -- --tls-cert "$certs/missing.pem" --tls-key "$certs/key.pem"
expect_exit 1 "a missing key file" -- --tls-cert "$certs/cert.pem" --tls-key "$certs/missing.pem"
expect_exit 1 "a certificate that does not parse" -- --tls-cert "$certs/garbage.pem" --tls-key "$certs/key.pem"
expect_exit 2 "only --tls-cert" -- --tls-cert "$certs/cert.pem"
expect_exit 2 "only --tls-key" -- --tls-key "$certs/key.pem"
expect_exit 2 "only MICROS3_TLS_CERT_FILE" "MICROS3_TLS_CERT_FILE=$certs/cert.pem" --
expect_exit 2 "only MICROS3_TLS_KEY_FILE" "MICROS3_TLS_KEY_FILE=$certs/key.pem" --
expect_exit 1 "a mismatched pair from the environment" \
    "MICROS3_TLS_CERT_FILE=$certs/cert.pem" "MICROS3_TLS_KEY_FILE=$certs/other-key.pem" --

exit $failed
