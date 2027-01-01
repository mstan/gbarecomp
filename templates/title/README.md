# Native title entry

Pin `gbarecomp` and `recomp-ui` at the title root. Supply `release.json`
with a target, version, default_variant and variants, including a config
path and rom_sha1 per variant. Supply the generator configuration and
title hooks in `src/hooks.c`. Add the title's other source paths and
options to `gbarecomp_add_game` as needed.

Run once from the title root. Existing CMake files are never replaced.

```sh
python gbarecomp/external/shared-cores/recomp-platform-core/recomp_project.py . --template gbarecomp/templates/title/CMakeLists.txt.in
```

Use `gbarecomp/tools/consumer_build.py --help` for the build and package
entry point. Existing titles keep their own variant declarations.
