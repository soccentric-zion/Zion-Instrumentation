#!/bin/sh
# proto/zion/ota/v1/ota.proto is owned by Zion-OTA-Agent; this repo keeps a
# byte-identical copy. Fails when the copy differs from the recorded hash, or
# from a checkout beside this one (ZION_OTA_AGENT_DIR overrides where to look).
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
copy="$root/proto/zion/ota/v1/ota.proto"
want=$(cat "$root/test/contract/ota_agent.proto.sha256")
have=$(sha256sum "$copy" | cut -d' ' -f1)
if [ "$have" != "$want" ]; then
    echo "ota.proto changed: $have, recorded $want" >&2
    echo "Copy it from Zion-OTA-Agent and record the new hash in test/contract/ota_agent.proto.sha256" >&2
    exit 1
fi
owner="${ZION_OTA_AGENT_DIR:-$root/../Zion-OTA-Agent}/proto/zion/ota/v1/ota.proto"
if [ -f "$owner" ]; then
    if ! cmp "$copy" "$owner"; then
        echo "ota.proto differs from $owner" >&2
        exit 1
    fi
    echo "ota.proto matches $owner"
else
    echo "ota.proto matches the recorded hash (no Zion-OTA-Agent checkout at $owner)"
fi
