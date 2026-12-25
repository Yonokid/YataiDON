#!/usr/bin/env bash
set -e

EMSDK="${EMSDK:-$HOME/Documents/GitHub/emsdk}"
export PATH="$EMSDK:$EMSDK/upstream/emscripten:$PATH"

BUILD_DIR="build-em"

emcmake cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE="${BUILD_TYPE:-Release}"
cmake --build "$BUILD_DIR" --parallel

SKIN=Skins/PyTaikoGreen
pack() {
  local name=$1
  shift
  python3 "$EMSDK/upstream/emscripten/tools/file_packager.py" "$BUILD_DIR/bin/$name.data" \
    --js-output="$BUILD_DIR/bin/$name-data.js" "$@"
}
pack play --preload shader@/shader Songs@/Songs "$SKIN@/$SKIN" \
  --exclude '*/Videos/*' '*/.git/*' '*/checksums.sha256' \
  '*/14 Favorites/song_list.txt' '*/15 Recently Played/song_list.txt' # the player's own come from persist.js
pack replay --preload shader@/shader "$SKIN/text_config.json@/$SKIN/text_config.json" \
  "$SKIN/Fonts@/$SKIN/Fonts" "$SKIN/Scripts@/$SKIN/Scripts" \
  "$SKIN/Graphics/skin_config.json@/$SKIN/Graphics/skin_config.json" \
  "$SKIN/settings_template.json@/$SKIN/settings_template.json" \
  "$SKIN/Graphics/global@/$SKIN/Graphics/global" "$SKIN/Graphics/game@/$SKIN/Graphics/game" \
  "$SKIN/Graphics/background@/$SKIN/Graphics/background" \
  "$SKIN/Graphics/entry/afk@/$SKIN/Graphics/entry/afk" "$SKIN/Graphics/settings/box@/$SKIN/Graphics/settings/box" \
  "$SKIN/Sounds/global@/$SKIN/Sounds/global" "$SKIN/Sounds/game@/$SKIN/Sounds/game" \
  "$SKIN/Sounds/hit_sounds@/$SKIN/Sounds/hit_sounds" \
  "$SKIN/Sounds/don.wav@/$SKIN/Sounds/don.wav" "$SKIN/Sounds/ka.wav@/$SKIN/Sounds/ka.wav" \
  "$SKIN/Models/animations.glb@/$SKIN/Models/animations.glb" "$SKIN/Models/face@/$SKIN/Models/face" \
  --exclude '*/.git/*' '*/background/collab/*' '*/font_kr.ttf'

cp "$BUILD_DIR/bin/YataiDON.html" "$BUILD_DIR/bin/YataiDON.js" "$BUILD_DIR/bin/YataiDON.wasm" \
   "$BUILD_DIR"/bin/{play,replay}.data "$BUILD_DIR"/bin/{play,replay}-data.js .

echo "Build complete: YataiDON.html"
