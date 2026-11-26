#!/usr/bin/env bash
# Fetches the parts of NVIDIA's public DLSS SDK that stremio_fg needs (headers,
# NGX static library, license) into deps/dlss-sdk. Nothing here is committed:
# the SDK is under NVIDIA's license, not this repository's GPL.
#
# The SDK also contains nvngx_dlssg.dll (lib/Windows_x86_64/rel). It is NOT
# copied into the build; users supply it themselves (see docs/FRAME_GENERATION.md).
set -euo pipefail
TAG="${DLSS_SDK_TAG:-v310.9.16}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DEST="$ROOT/deps/dlss-sdk"

if [ -d "$DEST/.git" ]; then
    git -C "$DEST" fetch -q --depth 1 --filter=blob:none origin tag "$TAG"
    git -C "$DEST" checkout -q "$TAG"
else
    mkdir -p "$DEST"
    git -C "$DEST" init -q
    git -C "$DEST" remote add origin https://github.com/NVIDIA/DLSS.git
    git -C "$DEST" config core.sparseCheckout true
    cat > "$DEST/.git/info/sparse-checkout" <<'LIST'
include/
lib/Windows_x86_64/x64/nvsdk_ngx_s.lib
lib/Windows_x86_64/x64/nvsdk_ngx_s_dbg.lib
LICENSE.txt
LIST
    git -C "$DEST" fetch -q --depth 1 --filter=blob:none origin tag "$TAG"
    git -C "$DEST" checkout -q "$TAG"
fi
echo "DLSS SDK $TAG ready in $DEST"
