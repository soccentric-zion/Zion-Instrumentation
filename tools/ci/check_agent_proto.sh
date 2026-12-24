#!/bin/sh
# proto/zionhq/agent.proto is owned by Zion-HQ; this repo keeps a byte-identical
# copy. Fails when the copy differs from the recorded hash, or from a Zion-HQ
# checkout beside this one (ZION_HQ_DIR overrides where to look).
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
copy="$root/proto/zionhq/agent.proto"
want=$(cat "$root/test/contract/agent.proto.sha256")
have=$(sha256sum "$copy" | cut -d' ' -f1)
if [ "$have" != "$want" ]; then
    echo "agent.proto changed: $have, recorded $want" >&2
    echo "Copy it from Zion-HQ and record the new hash in test/contract/agent.proto.sha256" >&2
    exit 1
fi
owner="${ZION_HQ_DIR:-$root/../Zion-HQ}/proto/zionhq/agent.proto"
if [ -f "$owner" ]; then
    if ! cmp "$copy" "$owner"; then
        echo "agent.proto differs from $owner" >&2
        exit 1
    fi
    echo "agent.proto matches $owner"
else
    echo "agent.proto matches the recorded hash (no Zion-HQ checkout at $owner)"
fi
