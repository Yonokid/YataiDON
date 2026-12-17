#!/usr/bin/env bash
# Upload the web build (run ./build_web.sh first) to yataidon.tjadataba.se/play.
# Needs the "hiroba" host in ~/.ssh/config.
set -euo pipefail
cd "$(dirname "$0")"
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
cp YataiDON.js YataiDON.wasm play.data play-data.js replay.data replay-data.js "$STAGE/"
cp YataiDON.html "$STAGE/index.html"
for f in "$STAGE"/YataiDON.{js,wasm} "$STAGE"/{play,replay}{.data,-data.js}; do
  zstd -q -T0 -12 -k "$f" -o "$f.zst"
  gzip -k -6 "$f"
done
rsync -az --delete --chmod=D755,F644 "$STAGE/" hiroba:/srv/static/yataidon-play/
echo "deployed $(git log --oneline -1)"
