# Linux releases

Every title makes its Linux AppImage with the tools that make its Windows
package: `tools/consumer_build.py` builds the release profile from the title's
`release.json` and committed pins, and `tools/consumer_package.py` stages,
checks and archives it. `tools/linux_container.py` runs the first command in a
fixed Ubuntu 22.04 container, so the result does not depend on the build host.

## Build

Docker on an x86-64 Linux host (WSL 2 included) and a clean, normal clone of
the title are needed. A git worktree does not work: it names a directory
outside the container.

```sh
git clone --recursive <title-repository> title
python3 title/gbarecomp/tools/linux_container.py --title title --work work \
  --rom original.gba --bios gba_bios.bin -- --jobs 8
```

The first run also builds the container image. `work/release` then holds
`<Target>-<variant>-linux-x64-v<version>.AppImage`, its `.sha256`, and the same
player folder as `.tar.gz`. Packaging never replaces an existing stage: after a
failed run, delete `work/release` first. `work` may not be on `C:` when the
script runs on Windows. Words after `--` go to `consumer_build.py`; `--ccache
<directory>` keeps a compiler cache; `--shell` runs another command instead.

To package an existing release tag whose pinned engine has older tools, run the
script from a second, normal engine clone. Title, engine and launcher sources
still come from `--title`; `build-info.json` records the second clone as
`packager`.

## What a title needs

- `release.json` as for Windows, with `icon`: a tracked PNG, SVG or
  supported Android vector XML. Without it only the `.tar.gz` is written.
- A `target` of letters, digits and `_`. It names the player's data folder.
- An engine pin that contains these tools, or a separate engine clone.
- No `GBARECOMP_ROM_ARCHIVES`. The release image has no libarchive yet, so
  packaging refuses such a build until one is added with its notice.

## Player data

Settings, ROM and BIOS choices, saves that the title keeps beside itself, and
mod choices live in `~/.local/share/<Target>`, or `$XDG_DATA_HOME/<Target>`, or
the folder named by `<TARGET>_HOME`. `AppRun` links the program and its assets
there at every start and copies the packaged mods. A file or folder of the
player's is never replaced; only the text copies of `README.md`, `LICENSE` and
`PERMISSIONS.md` that earlier releases left there are.

## What the package contains

- The title program, optimized, without rings or the debug TCP listener.
- SDL, built from the engine's pinned source, in `lib/`. The program finds it
  by the run path `$ORIGIN/lib`; `LD_LIBRARY_PATH` is not changed.
- FreeType, HarfBuzz, libpng and zlib inside the program. As shared libraries
  they would clash with the copies that desktop libraries load.
- C++ and GCC runtimes, OpenGL, audio and window system libraries come from
  the player's system.

## What packaging refuses

- A library that is neither packaged nor on the list of system libraries.
- A required glibc, libstdc++ or libgcc version newer than Ubuntu 22.04's.
- A run path that leaves the package.
- A linked library outside the build tree without a component record. The
  records are `<prefix>/share/recomp-release/components/*.json`, written with
  the library by `packaging/linux/`; each names its version, source and licence
  texts. Compiler and C library code takes the notices of its Ubuntu package.
- A build path of the build machine in a program, ROM or BIOS data, and every
  other case that `check_release_artifact.py` and `collect_licenses.py` refuse
  for Windows.
- An AppImage whose extracted files differ from the staged ones.

`appimagetool` and the AppImage runtime are pinned by version and SHA-256. The
runtime becomes part of the package, so its pin and its licence texts are in
`tools/notices/catalog.json`; change them together.

## Check a release

Start the AppImage in an empty home, with no window, through the launcher's
Play button. `rom.cfg` holds the ROM path that Browse would store:

```sh
data="$PWD/home/.local/share/<Target>" && mkdir -p "$data"
echo "$PWD/original.gba" > "$data/rom.cfg"
env HOME="$PWD/home" SDL_VIDEODRIVER=offscreen SDL_AUDIODRIVER=dummy \
  GBARECOMP_WINDOW_HIDDEN=1 LNG_TEST_HIDDEN=1 LNG_SCRIPT="wait-ready;wait:120;play" \
  ./<file>.AppImage --launcher --window --frames 1800
```

The exit report names the engine paths that ran and the frame rate. Repeat it
in a home that the previous Linux release wrote. A system that cannot mount
AppImages needs `--appimage-extract-and-run` or `APPIMAGE_EXTRACT_AND_RUN=1`.
