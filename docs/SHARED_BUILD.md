# Shared game builds

Titles include `cmake/GbaGame.cmake` and declare `gbarecomp_add_game` with
their configuration, source hooks, artwork and optional netplay capability.
The engine owns native generation, launcher linkage, runtime dependencies,
mod catalog staging and compiler policy. Generated code stays in the build
tree. The original cartridge image is read and hash-checked, never modified.

Each title supplies `gbarecomp::game_entry()` from `game_entry.h`. Its
`configure(RunOptions&, bool mobile)` callback declares identity, capabilities
and title hook bodies. An optional `prepare_arguments` adapter handles only
title-specific arguments, returning -1 to continue or an exit code. Shared
`game_main.cpp` owns process/mobile setup, config selection, netplay arguments,
launcher preboot, runtime lifetime, `main` and `SDL_main`. Titles do not supply
their own launcher or process entry point. `--version` uses the shared version;
an explicit `GBARECOMP_GAME_VERSION` overrides the project's version.

`CONFIG` names the original-input generation configuration. Optional
`RUNTIME_CONFIG` selects a different staged runtime path, including existing
mobile layouts. `GBARECOMP_GENERATED_DIR` is a target property naming generated
sources; custom data recipes may declare `GENERATOR_SCRIPT`, `GENERATOR_ARGS`,
`GENERATOR_DEPENDS` and relative `EXTRA_GENERATED_DIRS`.

From a recursive title checkout, with Python 3.11 or newer and CMake/Ninja:

```sh
python gbarecomp/tools/build_game.py --project-root . --target GameRecomp \
  --rom /path/to/original.gba --build-dir /path/to/build
```

To clone and build in one invocation, use `--repo <title-repository-url>`
and `--checkout-dir <new-folder>` in place of `--project-root`.
`--bios <original-bios.bin>` is optional for native BIOS HLE, and required
for the LLE build. Online play still requires the player's BIOS at runtime.
The launcher selects runtime images; neither original image is packaged.
Windows builds use MinGW GCC/G++ and Ninja (`--mingw-root` chooses the
installed toolchain). Put builds and caches on a non-system drive.

`--cache-dir` shares the compiler cache between titles. Host-tool build trees
are keyed by engine checkout path because CMake binds each tree to its sources.
`--jobs` limits compilation parallelism. Incremental builds retain native
generation when the compiler, original image and declared inputs are unchanged.
Cross builds supply `GBARECOMP_RECOMPILER` naming a runnable host compiler.
Repeat `--cmake-arg=-DNAME=VALUE` to pass title-declared CMake settings.
The shared Android Gradle shell forwards `-PgbaRom=<original-image>`,
`-PgbaBios=<optional-bios>` and `-PgbaRecompiler=<host-gba_recompile>` to
the same CMake generator. The corresponding `GBARECOMP_ROM`,
`GBARECOMP_BIOS` and `GBARECOMP_RECOMPILER` environment variables also work.

The engine settings are:

| Setting | Default | Other named selection |
|---|---|---|
| `GBARECOMP_BUILD_PROFILE` | `quick`, for engineering | `review`, optimized diagnostics, or `release`, optimized distribution |
| `GBARECOMP_EXECUTION_PROFILE` | `hle`, host-native services | `lle`, reference; `qa-stop`, stop on a dispatch miss |

Quick builds use `-O1`. For a developer-run playtest, select
`tools/build_game.py --profile review` with the usual game arguments.
Both review and release use `-O3` and omit runtime compilation and its headers.
Review keeps the development diagnostics and supports explicit
`--tcp-observe` for pause, resume and state controls. Packaging requires release.
The engine's `GBARECOMP_DEBUG_RINGS` property enables development rings in
quick and review builds and compiles them out of player builds. Environment variables
cannot arm a ring or disable fallback in a player build. Normal builds always
link the counted interpreter fallback; a dispatch miss continues through it.
Startup and exit logs name the selected profiles; the exit path audit reports
the paths and fallback work that actually ran.

Desktop HLE builds use the native GPU consumer by default. Development builds
can select the software scanline renderer with
`-DGBARECOMP_PICTURE_BACKEND=software`, for example on macOS, where SDL's OpenGL
renderer gets a 2.1 context and the GPU consumer needs 3.0. Desktop release
packaging still requires the GPU consumer. Android defaults to its
preserved software scanline/tile-span renderer; this is a graphics selection,
while compiled CPU execution and the other HLE services remain selected.
Its SDL presentation uses the existing GLES 2 path. The legacy renderer is
available by default to every Android title, without title-specific flags.

The shared desktop GPU renderer also retains its experimental Android GLES 3
variant, using the same shader bodies with API-specific declarations. Select
`GBARECOMP_ANDROID_GRAPHICS=native-gpu-experimental` (Gradle
`-PgbaAndroidGraphics=native-gpu-experimental`) only for explicit development
of that path. The normal Android selection is `legacy`. Both paths are retained;
no player-facing graphics-backend switch is added.

The browser host publishes frame/audio buffers to JavaScript; the SDL GLES
shader variant does not supply that graphics bridge. Browser configurations
stop clearly until their separate GPU integration is implemented.

For an isolated Android owner candidate, use `-PgbaQa=true` with a dedicated
`-PgbaQaKeystore=<path>` (Android debug key format). The engine adds `.gpuqa`
to the application ID and `QA` to the app label, so the installed player app
and its saves remain separate. Existing `privateRom` / `privateBios` properties
prefill verified original inputs for private use; they never carry a save.
`-PgbaBuildRoot=<directory>` redirects outputs/native staging, and
`-PgbaPython=<executable>` selects the host generator interpreter.
Android uses an installed CMake 3.24 or newer, matching the shared providers.
By default it selects the version of `cmake` on `PATH`; alternatively pass
`-PgbaCmakeVersion=<version>` to select an installed SDK-managed CMake.
No dependency or tool installation is performed by this selection.

Native GPU graphics consume captured hardware primitives and presentation
policy, including supported HD and widescreen. An unavailable GPU, rejected
frame or failed readback reports a visible error and stops that named GPU
build. The Android legacy build uses its software framebuffer directly.
Before the first completed native GPU frame, the window may display an
explicit blank bootstrap image.
The scanline compositor remains available in the named `lle` execution profile
and in the default Android legacy graphics build.
Core-only headless execution remains available; pixel requests require the GPU
provider, such as the existing hidden window/observer path. Logs report GPU
presentations, readbacks and failures. Guest ARM interpreter fallback and its
counters are independent of graphics and remain available.

The producer derives native MP2K PCM-mixer bindings from original cartridge
code and declared relocations. The adapter replaces the supported mono and
stereo SoundMainRAM mixing operations. Sequencing, PSG control and other
sound-driver work are outside this replacement. Changed/unknown code, unsupported
channel formats and unsafe device windows remain explicitly counted guest
coverage, never reported as successful native synthesis. Per-machine exit
reports distinguish native calls and each guest reason.

The `[GBA-NATIVE-SHARE]` exit line reports compiled versus interpreted guest
instructions only when every executable generated domain declares instruction
accounting. Missing metadata or an empty denominator produces `n/a`. Native HLE
operations do not invent a guest-instruction equivalent. Host-only shadow runs
are excluded, and the counters are independent of debug rings and saved state.
Counts include all simulated machines and rollback re-runs, rather than unique
game instructions. Straight-line runs charge once; yields and guarded exits
refund their unexecuted suffix. Safe-point adapters also refund on exceptions.
MP2K PCM entry-call coverage is named separately and describes the current
machines' audit epochs. It is not a measure of all sound work; the latter is
reported as unmeasured until both paths have a comparable work denominator.

During engine integration, `--engine` and `--ui` explicitly select preview
checkouts. Final title pins must name merged default-branch commits.

## Title metadata

`tools/consumer_build.py` validates committed engine/UI pins and the original
image hashes using a data-only `release.json`, then configures and builds the
title through `gbarecomp_add_game`. Each variant names its original ROM hash
and runtime config; `target` may override the manifest's default target.
The selected variant is passed as `GBA_GAME_VARIANT`. CMake owns generation
under `<build>/generated/<target>` and the host compiler bootstrap. A supplied
`--producer` becomes `GBARECOMP_RECOMPILER`. The compatibility `--generated-dir`
option accepts only that canonical directory; remove older custom paths.
`--skip-regen` is a compatibility no-op: CMake's content cache reuses unchanged
generation without bypassing changed inputs.
An optional `runtime_files` list stages declared title-relative files or
directories into the build and package with their paths preserved.
For generated runtime data, `build_runtime_files` maps build-relative sources
to package-relative destinations, for example
`{"licenses/restoration":"licenses/restoration"}`. Both files and directories
are supported; paths cannot escape either root or contain symbolic links.

For a quick pre-commit check, stage the engine/UI gitlinks and use
`--staged-pins --engine <checkout> --ui <checkout>`. Both sources must be clean
and exactly match the stage-0 index commits. This mode refuses packaging and
the release profile, and rechecks the configured quick profile before building.
Normal builds and packaging use the committed HEAD pins.

An optional variant `generation_script` names a tracked title-owned Python
derivation script for source validation. The title declares that same script
with CMake's `GENERATOR_SCRIPT`, plus `GENERATOR_ARGS` and `GENERATOR_DEPENDS`.
CMake invokes it with `--compiler`, `--rom` (the unmodified original) and
`--out`. `generation_inputs` maps explicit input keys to CMake cache variables;
for example `{"definitive14_ips":"MINISH_DEFINITIVE14_IPS"}` requires
`--generation-input definitive14_ips=<path>` and supplies that absolute path
as `MINISH_DEFINITIVE14_IPS:FILEPATH`. This mapping also supports other
title-owned input recipes declared in CMake. Missing or unknown inputs fail
before configuration. The script owns only title-specific derivation.

`--package` selects the release profile unless a profile was explicitly given;
an explicit quick profile is refused. `--version` overrides the manifest's
version and is required for packaging when the manifest has no version.
Packagers call `tools/require_release.py --build-dir <build>` before copying
artifacts. This validates release/HLE/rings-off/Release from CMake's cache.
The same tool's `--qa-stop` and `--lle` modes validate named qualification and
interpreter-reference builds; legacy strict environment switches do nothing.

The shared packager stages an enabled HQx runtime module with its complete
corresponding source and notices. Player packages omit the engineering
overlay compiler and headers, even when reusing a local build tree. Packaging
caches remain in the build tree. Linux AppImages accept committed PNG or SVG
icons, or the supported filled-path Android vector XML used by an existing
title; the shared packager performs that existing XML-to-PNG conversion.
[LINUX_RELEASE.md](LINUX_RELEASE.md) has the Linux release steps.

Notices are fail-closed. `tools/collect_licenses.py` maps every shipped
binary, statically linked runtime and font to its notice before staging, and
stops packaging when one has no mapping or a mapped text is missing:
- the title executable is the project's own program (`--program`);
- toolchain DLLs must be unmodified files of the MinGW toolchain and take its
  MSYS2 `share/licenses` folder; archive DLLs need the archive recipe; the
  HQx module needs its staged source and notices; overlay binaries need TinyCC;
- a binary that carries the MinGW-w64 startup code (detected in the binary)
  adds the toolchain's `share/licenses/crt` notices; a GNU-linked binary without
  that runtime is refused;
- in a Linux package, every linked library from outside the build tree needs a
  component record, and packaged libraries must be the recorded files; toolchain
  code takes its Ubuntu package's notices, and the AppImage runtime's texts are
  in the catalog. All of them ship under `licenses/linux`;
- the bundled ANGLE libraries must be a reviewed build: their compiled-in
  third-party code is listed, with binary evidence per component, in
  `tools/notices/catalog.json`, and its upstream texts ship under
  `licenses/angleproject/third_party` with `THIRD_PARTY.md`;
- fonts and the flag sheet must match reviewed files, whose full licence texts
  ship under `licenses/fonts` and `licenses/images`.
Texts under `tools/notices` are byte-exact upstream files (or a named line
range of one), each with its source URL and SHA-256 in the catalog. A new
toolchain DLL, ANGLE build or font is added there after review.
