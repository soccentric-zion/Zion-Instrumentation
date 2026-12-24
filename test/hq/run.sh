#!/bin/bash
# The device daemons against the real Zion-HQ gateway: TLS, Postgres and object
# storage, with istate and the gateway killed on the way. Needs Docker, a
# finished `make build` and a checkout of Zion-HQ.
#
#   ZION_HQ=/path/to/Zion-HQ test/hq/run.sh [name-prefix]     KEEP=1 leaves everything running
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
HQ=$(cd "${ZION_HQ:?set ZION_HQ to a checkout of Zion-HQ}" && pwd)
NAME=${1:-instr-hq-test-$$}
BUILD=${BUILD_DIR:-build-host-debug}
IMAGE=zion-instrumentation-build:$(sha256sum "$ROOT/docker/Dockerfile" | cut -c1-12)
BACKEND=instr-hq-test-backend
MINIO=$(grep -m1 -o 'bitnamilegacy/minio@sha256:[0-9a-f]*' "$HQ/docker/docker-compose.yml")
POSTGRES=$(grep -m1 -o 'postgres:[^ ]*@sha256:[0-9a-f]*' "$HQ/docker/docker-compose.yml")
W=$(mktemp -d)

cleanup()
{
    docker rm -f "$NAME-db" "$NAME-s3" "$NAME-device" "$NAME-hq" >/dev/null 2>&1 || true
    docker network rm "$NAME" >/dev/null 2>&1 || true
    rm -rf "$W"
}
[ -n "${KEEP:-}" ] || trap cleanup EXIT

docker build -q -f "$HQ/docker/Dockerfile" -t "$BACKEND" "$HQ" >/dev/null

# Keys and certificates for this run only.
mkdir -p "$W/tls" "$W/s3" "$W/hq"
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 2 -subj "/CN=test CA" -keyout "$W/ca.key" -out "$W/tls/ca.crt" 2>/dev/null
openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj "/CN=hq" -keyout "$W/tls/tls.key" -out "$W/tls.csr" 2>/dev/null
openssl x509 -req -in "$W/tls.csr" -CA "$W/tls/ca.crt" -CAkey "$W/ca.key" -CAcreateserial -days 2 -extfile <(echo "subjectAltName=DNS:hq,DNS:s3") -out "$W/tls/tls.crt" 2>/dev/null
openssl genpkey -algorithm ed25519 -out "$W/hq/signing.key"
openssl pkey -in "$W/hq/signing.key" -pubout -out "$W/hq/signing.pub"
cp "$W/tls/tls.crt" "$W/s3/public.crt"
cp "$W/tls/tls.key" "$W/s3/private.key"
chmod -R go+rX "$W"
PASSWORD=$(openssl rand -hex 16)

# The device's root.
D=$W/device
mkdir -p "$D/usr/share/instrumentation" "$D/etc" "$D/run/instrumentation" "$D/run/zion-ota" "$D/pst/backup" "$D/pst/state/"{alarms,faults,monitord,ota,telemetry}
cp -r "$ROOT/system/defaults" "$ROOT/schemas" "$ROOT/catalog" "$D/usr/share/instrumentation/"
printf 'ID=zion\nVERSION_ID=1.0.0\n' > "$D/etc/os-release"

run() { docker run -d --network "$NAME" "$@" >/dev/null; }
docker network create "$NAME" >/dev/null
run --name "$NAME-db" --network-alias db -e POSTGRES_USER=zionhq -e POSTGRES_PASSWORD="$PASSWORD" "$POSTGRES"
run --name "$NAME-s3" --network-alias s3 --user "$(id -u):$(id -g)" -e HOME=/tmp -e MINIO_ROOT_USER=zionhq -e MINIO_ROOT_PASSWORD="$PASSWORD" -e MINIO_BROWSER=off \
    --tmpfs /data:mode=1777 -v "$W/s3:/certs:ro" --entrypoint minio "$MINIO" server /data --address :9000 --certs-dir /certs
run --name "$NAME-device" --user "$(id -u):$(id -g)" -e HOME=/tmp -v "$ROOT:$ROOT:ro" -v "$D:/device" -w / "$IMAGE" \
    "$ROOT/test/hq/device.sh" "$ROOT/$BUILD" /device
docker run --rm -v "$ROOT:$ROOT:ro" "$IMAGE" sh -c "cd $ROOT/proto && protoc -I. --include_imports --descriptor_set_out=/dev/stdout istate.proto" > "$W/hq/istate.desc"

docker run --rm --name "$NAME-hq" --network "$NAME" --network-alias hq --pid "container:$NAME-device" --user "$(id -u):$(id -g)" -e HOME=/tmp \
    -v "$W/tls:/tls:ro" -v "$W/hq:/hq:ro" -v "$D:/device" -v "$ROOT/test/hq:/test:ro" -w /app \
    -e PYTHONDONTWRITEBYTECODE=1 -e PYTHONPATH=/app/agent-gateway:/app/api \
    -e ZIONHQ_ENV=test -e ZIONHQ_DB_HOST=db -e ZIONHQ_DB_PASSWORD="$PASSWORD" \
    -e ZIONHQ_S3_ENDPOINT_URL=https://s3:9000 -e ZIONHQ_S3_ACCESS_KEY=zionhq -e ZIONHQ_S3_SECRET_KEY="$PASSWORD" -e AWS_CA_BUNDLE=/tls/ca.crt \
    -e ZIONHQ_GATEWAY_TLS_CERT_FILE=/tls/tls.crt -e ZIONHQ_GATEWAY_TLS_KEY_FILE=/tls/tls.key \
    -e ZIONHQ_GATEWAY_CONFIG_SIGNING_PUBLIC_KEY_FILE=/hq/signing.pub -e ZIONHQ_GATEWAY_COMMAND_RESEND_S=3 -e ZIONHQ_GATEWAY_CONFIG_RESEND_S=5 \
    "$BACKEND" python /test/scenario.py && r=0 || r=$?
[ $r = 0 ] || { echo "--- last lines of the device"; docker logs --tail 40 "$NAME-device" 2>&1; }
exit $r
