#!/bin/sh
# Focused host tests for the browser portal hash/upload helper.
#
# The JS runtime is intentionally NOT committed or installed globally. Use a
# pinned, verified Node.js binary via PORTAL_NODE (or a node already on PATH):
#
#   PORTAL_NODE=/tmp/opencode/portal-node/bin/node tests/host/js/run.sh
#
# The helper itself is browser ESM; this script only runs it under Node with
# deterministic File/Blob shims and a fetch stub. No network, no browser, no
# 4 GiB allocation and no device.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
NODE_BIN=${PORTAL_NODE:-}
if [ -z "$NODE_BIN" ]; then
    NODE_BIN=$(command -v node || true)
fi
if [ -z "$NODE_BIN" ] || [ ! -x "$NODE_BIN" ]; then
    echo "node runtime not found; set PORTAL_NODE to a verified node binary" >&2
    exit 2
fi
"$NODE_BIN" --check "$ROOT/web/portal/portal_hash.mjs"
"$NODE_BIN" --check "$ROOT/web/portal/portal_upload.mjs"
"$NODE_BIN" --check "$ROOT/web/portal/vendor/noble-hashes/sha2.js"
"$NODE_BIN" --test "$ROOT/tests/host/js/"
