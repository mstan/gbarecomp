# Visual Remix

Visual Remix is an optional presentation adapter for
[recomp-remix-api](https://github.com/RetroPortingToolKit/recomp-remix-api).
A remix changes the finished picture only. It is off by default twice over: the
adapter is not compiled unless a build asks for it, and a build that has it does
nothing until a player enables a remix package in the Mods tab.

## Building

```cmake
set(GBARECOMP_ENABLE_MODS ON CACHE BOOL "Mod packages")
set(GBARECOMP_ENABLE_VISUAL_REMIX ON CACHE BOOL "Visual Remix adapter")
```

or `-DGBARECOMP_ENABLE_MODS=ON -DGBARECOMP_ENABLE_VISUAL_REMIX=ON`.

The option needs the `external/shared-cores/recomp-remix-api` submodule. It is
not needed for any other build. If it is missing, configuring stops with the
command to run:

```sh
git submodule update --init external/shared-cores/recomp-remix-api
```

A build without the option contains none of the adapter and needs no extra
checkout. With the option, one of three implementations is linked at build time:

| Setting | Linked | Effect |
| --- | --- | --- |
| (default) | `recomp-remix-api::stub` | No core. An enabled remix package prints one notice and the game runs normally. |
| `GBARECOMP_REMIX_USE_SAMPLE_CORE=ON` | `recomp-remix-api::sample_core` | Small public CPU sample, for tests. |
| `RECOMP_REMIX_CORE_DIR=<path>` | the core at that path | A separately distributed core. A wrong path stops configuring. |

Configuring prints which one was chosen, for example
`gbarecomp: Visual Remix linked: recomp-remix-api::stub`. There is no runtime
library loading, no search path, no environment variable and no `config.ini`
key.

## Packages

A remix is a data-only `.gbamod` package: a normal `manifest.toml` plus a
`remix.json` (and its data files) at the package root, as described in
recomp-remix-api's `docs/REMIX_PACKAGE_FORMAT.md`. The manifest names the
trusted plugin `gbarecomp.visual_remix`:

```toml
[[feature]]
id = "visual-remix"
name = "Visual Remix"
group = "Display"
default_enabled = false

[[plugin]]
feature = "visual-remix"
id = "gbarecomp.visual_remix"
```

The usual package rules apply unchanged: the target must match the game ID and
ROM SHA-1, the archive carries no code, and an executable built without the
adapter refuses the enabled package before boot ("The executable does not
provide this trusted plugin") instead of ignoring it. The remix core checks the
`game_id` inside `remix.json` again and fails closed on a malformed file, an
unsupported version or a path that leaves the package.

## What the adapter does

- With no remix package enabled: nothing is created, logged or observed. The
  present-time hook is one null check.
- With a package enabled: the finished RGB888 picture is handed to the core at
  present time and the core's picture is shown instead. Pixel smoothing is
  skipped for a remixed picture; color grading and fitting still apply.
- For the native 240x160 picture the adapter also lists what the picture is
  made of, read through the PPU's existing read-only `PresentationObserver`:
  - regular (non-affine) sprites, decoded with the same rules as the renderer's
    OBJ pass, each with its oriented pixels and the pixel-only `hash64` the
    package format keys on;
  - with the CPU picture backend (`GBARECOMP_PICTURE_BACKEND=software`), five
    planes: BG0 to BG3 and OBJ, each drawn alone by a private `GbaPpu` from the
    same line state. Depth comes from the hardware priority only; no layer is
    guessed to be a HUD. The planes are listed before color effects, so a
    picture that blends or fades its layers is not a plain stack of them.

  The default GPU picture backend has no CPU planes, so there the core gets the
  frame and the sprite list. Widescreen, internal-resolution and other
  non-native pictures are passed as a plain frame with no list.
  One case is shown unremixed: with the GPU picture backend, an
  internal-resolution frame that the GPU high-resolution path draws straight
  to the screen (the same frames that already skip pixel smoothing).
- The PPU is not changed. The observer is installed only while a remix is
  active and only if the PPU has no observer of its own.

## Limits and safety

- Presentation only. Nothing here writes guest memory, advances a device, or is
  saved in a state. Game logic, saves, frame hashes and diagnostics see the
  unmodified picture.
- Netplay never loads the mod catalog, so a remix is never active in a match.
- If the core loses its GPU device, the adapter logs
  `[gba_remix] Visual Remix disabled after GPU device loss. Running normally.`
  once, drops the remix and keeps presenting the normal picture.
- If a build has a core linked, the launcher's build version gains the core's
  tag (`1.2.3+remix-core-1.0.2`). With no core the version text is unchanged.

## Tests

`tests/visual_remix` builds with the option:

- `visual_remix_capture`: a recording core and a real `GbaPpu`. Sprite list
  against the renderer's own output, layer planes against the real picture
  (CPU backend), no list for other picture sizes, device loss, and that an
  existing observer is never displaced.
- `visual_remix_stub`: the default link. Notice path and untouched version text.
- `visual_remix_sample`: the public sample core, malformed and mismatched
  packages, and the whole route through the real mod runtime.
- `visual_remix_core`: the same adapter test against `RECOMP_REMIX_CORE_DIR`
  when one is given.
