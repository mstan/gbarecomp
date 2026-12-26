#!/bin/sh
# Build zlib, and FreeType and HarfBuzz (the launcher's color emoji), as static
# libraries.
#
#   install-static-libraries.sh <prefix>
#
# They are linked into the game, not shipped beside it: a system GTK or Pango
# loaded into the game (a file dialog or window decoration plugin) would
# otherwise bind to our older copies. For the same reason nothing here uses
# GLib. Each library leaves a component record with its licence, which
# tools/linux_package.py requires for every static library outside the build.
set -eu
PREFIX="$1"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
RECORDS="$PREFIX/share/recomp-release/components"
mkdir -p "$PREFIX/lib/pkgconfig" "$PREFIX/include" "$RECORDS"
export CFLAGS="-O2 -fPIC -ffile-prefix-map=$WORK=deps" CXXFLAGS="-O2 -fPIC -ffile-prefix-map=$WORK=deps"

# fetch <name> <version> <url> <sha256>: verified source in $WORK/<name>
fetch() {
    curl -fsSL -o "$WORK/$1.tar.xz" "$3"
    echo "$4  $WORK/$1.tar.xz" | sha256sum -c - >/dev/null
    mkdir "$WORK/$1"
    tar -xJf "$WORK/$1.tar.xz" -C "$WORK/$1" --strip-components=1
    NAME="$1" VERSION="$2" URL="$3" DIGEST="$4"
}
# record <license id> "<library...>" <licence file...>: notices and component record
record() {
    license="$1" libraries="$(printf '"%s", ' $2)"; shift 2
    mkdir -p "$PREFIX/share/licenses/$NAME"
    notices=""
    for file in "$@"; do
        cp "$WORK/$NAME/$file" "$PREFIX/share/licenses/$NAME/$(basename "$file")"
        notices="$notices${notices:+, }\"share/licenses/$NAME/$(basename "$file")\""
    done
    cat > "$RECORDS/$NAME.json" <<JSON
{"name": "$NAME", "version": "$VERSION", "license": "$license", "source": "$URL",
 "source_sha256": "$DIGEST", "libraries": [${libraries%, }], "notices": [$notices]}
JSON
}
build() { # <name> <cmake options...>: install into the private work prefix
    name="$1"; shift
    cmake -S "$WORK/$name" -B "$WORK/$name-build" -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$WORK/prefix" -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_PREFIX_PATH="$WORK/prefix" -DBUILD_SHARED_LIBS=OFF "$@"
    cmake --build "$WORK/$name-build" --parallel 4
    cmake --install "$WORK/$name-build"
}

fetch zlib 1.3.1 https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.xz \
    38ef96b8dfe510d42707d9c781877914792541133e1870841463bfa73f883e32
build zlib -DZLIB_BUILD_EXAMPLES=OFF
rm -f "$WORK"/prefix/lib/libz.so*
record Zlib "lib/libz.a lib/libfreetype.a" LICENSE

fetch libpng 1.6.53 https://downloads.sourceforge.net/project/libpng/libpng16/1.6.53/libpng-1.6.53.tar.xz \
    1d3fb8ccc2932d04aa3663e22ef5ef490244370f4e568d7850165068778d98d4
build libpng -DPNG_SHARED=OFF -DPNG_STATIC=ON -DPNG_TESTS=OFF -DPNG_TOOLS=OFF
record libpng-2.0 lib/libfreetype.a LICENSE

fetch freetype 2.14.1 https://downloads.sourceforge.net/project/freetype/freetype2/2.14.1/freetype-2.14.1.tar.xz \
    32427e8c471ac095853212a37aef816c60b42052d4d9e48230bab3bdf2936ccc
build freetype -DFT_REQUIRE_ZLIB=ON -DFT_REQUIRE_PNG=ON -DFT_DISABLE_BZIP2=ON \
    -DFT_DISABLE_BROTLI=ON -DFT_DISABLE_HARFBUZZ=ON
record FTL lib/libfreetype.a LICENSE.TXT docs/FTL.TXT

fetch harfbuzz 12.2.0 https://github.com/harfbuzz/harfbuzz/releases/download/12.2.0/harfbuzz-12.2.0.tar.xz \
    ecb603aa426a8b24665718667bda64a84c1504db7454ee4cadbd362eea64e545
build harfbuzz -DHB_HAVE_FREETYPE=ON -DHB_HAVE_GLIB=OFF -DHB_HAVE_ICU=OFF -DHB_HAVE_GRAPHITE2=OFF \
    -DHB_BUILD_SUBSET=OFF
record MIT lib/libharfbuzz.a COPYING

# CMake's FindFreetype names one library, so that one carries what it needs.
printf 'CREATE %s\nADDLIB %s\nADDLIB %s\nADDLIB %s\nSAVE\nEND\n' "$PREFIX/lib/libfreetype.a" \
    "$WORK/prefix/lib/libfreetype.a" "$WORK/prefix/lib/libpng16.a" "$WORK/prefix/lib/libz.a" | ar -M
ranlib "$PREFIX/lib/libfreetype.a"
cp "$WORK/prefix/lib/libharfbuzz.a" "$WORK/prefix/lib/libz.a" "$PREFIX/lib/"
cp "$WORK/prefix/include/zlib.h" "$WORK/prefix/include/zconf.h" "$PREFIX/include/"
cp -R "$WORK/prefix/include/freetype2" "$WORK/prefix/include/harfbuzz" "$PREFIX/include/"
# HarfBuzz calls FreeType, so FreeType must follow it on a static link line.
cat > "$PREFIX/lib/pkgconfig/harfbuzz.pc" <<PC
Name: harfbuzz
Description: HarfBuzz text shaping library
Version: 12.2.0
Libs: -L$PREFIX/lib -lharfbuzz -lfreetype
Cflags: -I$PREFIX/include/harfbuzz -I$PREFIX/include/freetype2
PC
