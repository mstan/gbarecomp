#!/bin/sh
# Container entry of tools/linux_container.py: build the engine's pinned SDL
# once per revision, then run the given command with it.
#
#   release-env.sh <SDL source checkout> <dependency directory> <command...>
set -eu
SOURCE="$1" DEPS="$2"; shift 2
test -f "$SOURCE/CMakeLists.txt" || {
    echo "The engine's SDL submodule is missing: $SOURCE (git submodule update --init --recursive)" >&2; exit 1; }
test -z "$(git -C "$SOURCE" status --porcelain)" || { echo "The SDL source has local changes: $SOURCE" >&2; exit 1; }
REVISION="$(git -C "$SOURCE" rev-parse HEAD)"
PREFIX="$DEPS/sdl2-$REVISION"
RECORD="$PREFIX/share/recomp-release/components/SDL2.json"
if [ ! -f "$RECORD" ]; then
    BUILD="$DEPS/sdl2-build"
    rm -rf "$BUILD" "$PREFIX"
    mkdir -p "$DEPS"
    echo "[release] building SDL $REVISION"
    cmake -S "$SOURCE" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
        -DCMAKE_INSTALL_LIBDIR=lib "-DCMAKE_C_FLAGS=-ffile-prefix-map=$SOURCE=SDL -ffile-prefix-map=$BUILD=SDL-build" \
        -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF -DSDL_TESTS=OFF \
        -DSDL_X11=ON -DSDL_WAYLAND=ON -DSDL_OFFSCREEN=ON -DSDL_PULSEAUDIO=ON -DSDL_ALSA=ON -DSDL_PIPEWIRE=ON \
        > "$DEPS/sdl2-configure.log" 2>&1 || { tail -40 "$DEPS/sdl2-configure.log" >&2; exit 1; }
    cmake --build "$BUILD" > "$DEPS/sdl2-build.log" 2>&1 || { tail -40 "$DEPS/sdl2-build.log" >&2; exit 1; }
    cmake --install "$BUILD" --strip > "$DEPS/sdl2-install.log"
    mkdir -p "$PREFIX/share/licenses/SDL2" "$(dirname "$RECORD")"
    cp "$SOURCE/LICENSE.txt" "$PREFIX/share/licenses/SDL2/LICENSE.txt"
    VERSION="$("$PREFIX/bin/sdl2-config" --version)"
    URL="$(git -C "$SOURCE" remote get-url origin)"
    cat > "$RECORD" <<JSON
{"name": "SDL2", "version": "$VERSION", "license": "Zlib", "source": "${URL%.git}/tree/$REVISION",
 "libraries": ["lib/libSDL2-2.0.so.0"], "notices": ["share/licenses/SDL2/LICENSE.txt"]}
JSON
    rm -rf "$BUILD"
fi
export CMAKE_PREFIX_PATH="$PREFIX:/opt/recomp-release"
export PKG_CONFIG_PATH="/opt/recomp-release/lib/pkgconfig"
exec "$@"
