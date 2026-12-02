# Shared game builds

Titles include `cmake/GbaGame.cmake` and declare `gbarecomp_add_game` with
their configuration, source hooks, artwork and optional netplay capability.
The engine owns native generation, launcher linkage, runtime dependencies,
mod catalog staging and compiler policy. Generated code stays in the build
tree. The original cartridge image is read and hash-checked, never modified.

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
The shared Android Gradle shell forwards `-PgbaRom=<original-image>`,
`-PgbaBios=<optional-bios>` and `-PgbaRecompiler=<host-gba_recompile>` to
the same CMake generator. The corresponding `GBARECOMP_ROM`,
`GBARECOMP_BIOS` and `GBARECOMP_RECOMPILER` environment variables also work.

The engine settings are:

| Setting | Default | Other named selection |
|---|---|---|
| `GBARECOMP_BUILD_PROFILE` | `quick`, for iteration and review | `release`, optimized distribution |
| `GBARECOMP_EXECUTION_PROFILE` | `hle`, host-native services | `lle`, reference; `qa-stop`, stop on a dispatch miss |

Quick builds use `-O1`; release builds use `-O3`. Titles set neither.
The engine's `GBARECOMP_DEBUG_RINGS` property enables development rings in
quick builds and compiles them out of player builds. Environment variables
cannot arm a ring or disable fallback in a player build. Normal builds always
link the counted interpreter fallback; a dispatch miss continues through it.
Startup and exit logs name the selected profiles; the exit path audit reports
the paths and fallback work that actually ran.

The existing scanline compositor remains identified in the path audit.
The three picture backends, including native draw jobs with HD and widescreen,
are separate renderer work; this build change does not claim to provide them.

During engine integration, `--engine` and `--ui` explicitly select preview
checkouts. Final title pins must name merged default-branch commits.

## Existing title declarations

Titles retaining their existing CMake declaration use the same engine's
`tools/consumer_build.py` with a data-only `release.json`. Each variant names
its original ROM hash, config and generated directory; `target` may override
the manifest's default target. The generated directory is relative to the build
tree; `--generated-dir` explicitly selects another output directory. The selected target variant is passed as
`GBA_GAME_VARIANT`, and `GBA_GAME_GENERATED_ROOT` selects build-tree output.
An optional `runtime_files` list stages declared title-relative files or
directories into the build and package with their paths preserved.

For a quick pre-commit check, stage the engine/UI gitlinks and use
`--staged-pins --engine <checkout> --ui <checkout>`. Both sources must be clean
and exactly match the stage-0 index commits. This mode refuses packaging and
the release profile, and rechecks the configured quick profile before building.
Normal builds and packaging use the committed HEAD pins.

An optional variant `generation_script` names a tracked title-owned Python
derivation script. The engine invokes it with `--compiler`, `--rom` (the
unmodified original) and `--out`. `generation_inputs` maps script flags to
explicit input keys; for example `{"ips":"definitive14_ips"}` requires
`--generation-input definitive14_ips=<path>` and supplies `--ips <path>`.
The script owns only the title-specific derivation; the build pipeline remains
in the engine. Missing or unknown inputs fail before compilation.

`--package` selects the release profile unless a profile was explicitly given;
an explicit quick profile is refused. `--version` overrides the manifest's
version and is required for packaging when the manifest has no version.
Packagers call `tools/require_release.py --build-dir <build>` before copying
artifacts. This validates release/HLE/rings-off/Release from CMake's cache.
The same tool's `--qa-stop` and `--lle` modes validate named qualification and
interpreter-reference builds; legacy strict environment switches do nothing.
