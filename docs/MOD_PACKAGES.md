# GBARecomp mod packages and trusted plugins

Mod support is an explicit per-game build feature:

```cmake
set(GBARECOMP_ENABLE_MODS ON CACHE BOOL "" FORCE)
add_subdirectory("${GBARECOMP_ROOT}" gbarecomp_build EXCLUDE_FROM_ALL)
```

The default is `OFF`. Opting in also enables recomp-ui's Mods surface, which
still remains hidden unless the game supplies a catalog through
`RunOptions::mod_game_id`.

### Optional standalone motion interpolation

For games with a verified scrolling scene, supply a declarative package
`gbarecomp.feature.motion` with feature `frame-rate` and choice option
`rate`. The feature switch enables interpolation. Set the default to
`display` for the current monitor refresh rate, with numeric choices
`60`, `120`, `144`, `165`, `240` and `360` in frames per second. Set the
`RunOptions::motion_backgrounds` mask to the moving text-mode background
layers. Leave fixed interface layers out. Provide `motion_scene` to read
the current scene from EWRAM. Return a distinct nonzero key for each
continuous map and zero during menus, transitions and unsupported scenes.

The standalone native GPU presenter uses the linked renderer to sample
motion at each target display time between adjacent pictures. A reset, different scene key,
missing picture or size change drops the pair. Late frames skip redundant
samples. Offline window captures include intermediate pictures. Gameplay
steps, input and audio remain on the original game clock.

## Trusted native mod state

Use `save_compatibility = "backup"` for mods that change native progress.
Before the first offline write with one of their features enabled, the
runtime copies an existing save to a sibling with `.bak` appended. It
never replaces that backup. Play continues on the regular save, including
after the mod is disabled. A title handles any necessary compatibility
adjustments using its own save format. The launcher requests confirmation
when enabling a feature in such a package. Titles can use
`RunOptions::native_save_warning` to inspect the selected save before
Play and request confirmation for compatibility changes. Without a
confirmed call, leave the existing data untouched.

Package selection remains `mods/state.toml`; it is not save data. Trusted
game-linked providers that need mutable native state register at startup with
`gbarecomp::debug::register_mod_state_provider` into the bounded process-wide
`ModStateRegistry`. Each provider has a stable ID (copied by the registry),
schema number, and a non-mutating preflight callback. Registration closes on
the first save/load operation, so the catalog cannot change mid-session. A save state with an
active registry includes a tagged `MODS` section containing its exact catalog
and provider payloads. Loading validates that complete section before any CPU,
memory, or device state is restored, so a missing provider or catalog/schema
mismatch leaves guest state untouched.

The snapshot container remains version 2. This is deliberate compatibility
policy: v2 snapshots made before `MODS` continue to load when the runtime has
an empty mod-state catalog. Once a game registers native providers, old v2
snapshots without `MODS` are rejected rather than guessing native state.

The original v1 seven-section container is also accepted for an empty catalog,
after complete container framing (exactly `CPU0`, `BUS0`, `IO_0`, `AUD0`,
`SAV0`, `PPU0`, and `META`, with no trailing bytes). A game with any registered
provider rejects v1 before guest restoration because v1 has no `MODS` identity
or migration record. New compatibility must be an explicit migration; loaders
must not infer provider payloads or hard-code historical section lengths.

For durable per-slot native state, use `write_mod_state_slot` and
`read_mod_state_slot` with a directory owned by the game. They never use guest
save padding or `state.toml`. Slot keys are canonical lower-case ASCII and
path-like keys are rejected. The on-disk envelope has an exact identity string
(normally ROM plus catalog identity), CRC32, same-directory `.tmp` replacement,
and `.bak` recovery after an interrupted/corrupt primary write.
Drive-relative directory spellings such as `F:slot` are rejected before any
directory is created; callers must use either a normal relative directory or a
fully rooted drive path such as `F:/game/mod-state`.

Provider `restore` receives only payloads that its matching `preflight`
accepted. It must be deterministic, consume the full payload, and cannot
report a recoverable error; a violation aborts rather than continuing after a
partially restored guest world.

## Product and trust model

- A **package** is an installation, update, provenance, and trust boundary.
- A **feature** is independently enabled and may expose boolean, choice, or
  bounded-integer options.
- A **trusted plugin** is game-owned native behavior statically linked into the
  executable and registered under a stable ID.

`.gbamod` files are ZIP archives with a root `manifest.toml`. Archives contain
data only: they cannot provide native code, DLLs, symbols, or library paths.
The loader accepts stored and DEFLATE entries, verifies CRCs, rejects encrypted
or unsafe paths, caps archives at 4096 files and 256 MiB expanded, stages
extraction, validates the manifest, and publishes a version atomically.

Installed packages live beside the executable:

```text
mods/
  state.toml
  packages/
    example.display/
      1.0.0/
        manifest.toml
```

Games may preload built-in packages by copying the same directory layout after
the build. Presentation enhancements should default to disabled.

## Manifest format 1

```toml
format_version = 1
id = "example.display"
version = "1.0.0"
name = "Example Display Enhancements"
author = "Example Author"
description = "Game-specific presentation features."
license = "MIT"
resolver = "declarative"
save_compatibility = "shared"

[[target]]
game_id = "example-game-us"
rom_sha1 = "0123456789abcdef0123456789abcdef01234567"

[[feature]]
id = "adaptive-view"
name = "Adaptive Widescreen"
description = "Reveal more world as the host aspect widens."
group = "Display"
default_enabled = false

[[plugin]]
feature = "adaptive-view"
id = "example.adaptive-view"
```

### Diagnostic replay capture

A trusted diagnostic feature can call `gba_mod_set_diagnostic_replay_enabled(1)`
when activated and set it to `0` in its reset callback. Each activation pass
clears the request to `-1` (no catalog request), preserving the title and
`config.ini` defaults for other games. A committed catalog request takes
precedence over those defaults; an explicit `GBARECOMP_DIAGNOSTICS` environment
override still wins. Capture eligibility checks, including the cheat exclusion,
remain in effect. This controls recording only, never diagnostic playback.

### User-owned required assets

An enabled package may require a separately dumped, user-owned file without
including it in the `.gbamod` archive. Add one `[[asset]]` record per exact
source image:

```toml
[[asset]]
feature = "adaptive-view"
id = "zelda1-rom"
name = "The Legend of Zelda ROM"
sha1 = "0123456789abcdef0123456789abcdef01234567"
size = 131088
extensions = ["nes"]
purpose = "Used by the trusted foreign-world feature; this file is not installed or redistributed."
```

`feature` names the owning manifest feature and is required. `id` is a
package-scoped stable lowercase identifier. `sha1` and `size` are strict exact
checks; SHA-1 is currently the supported content hash. Extensions are picker
hints only and are lowercase alphanumeric suffixes without a dot. `purpose` is
shown with missing-asset diagnostics. A package can declare the asset while
disabled: it becomes required only when its owning feature is enabled and its
game-ID/ROM-SHA-1 target matches. Unknown owners and duplicate asset IDs reject
the manifest.

The Mods provider resolves assets during its existing **Play/Commit** action.
It refuses absent, stale, wrong-sized, or wrong-hash files and opens the normal
file picker where available. Only the chosen local path is written to
`mods/state.toml`; neither the file bytes nor a copy of the asset enters the
package or repository. A stale remembered path is revalidated before every
commit.

Trusted native data adapters can call `mod_runtime_read_required_asset` after
commit to read the declared source again with the same size/SHA-1 checks. An
optional `ModAssetMember` names one exact ZIP member and its size/SHA-1. The
shared ZIP parser validates the archive, extracts only that member into a newly
created transient directory under the writable mod-state root, checks it and
removes the directory. The original archive and the package remain unchanged.
No extracted payload belongs in a release or build-generated source header.

`decode_mod_ips` and `apply_mod_ips` provide bounded literal/RLE IPS plans for
trusted data adapters. They retain IPS author order: later records in one patch
replace earlier records and are normalized into disjoint ranges. Overlaps
between separately selected patches, resizing and truncation are rejected.
They bind the original cartridge SHA-1 and optionally require the exact
prepared native-program SHA-1. An adapter
changes only the private buffer passed to `prepare_mod_rom_data`. The existing
`mod_rom_data_internal::prepare` remains the sole publication route: native
coverage, expected-byte claims, transactional `rmod_apply` and plan fingerprint
are unchanged. Guest RAM and live cartridge writes are not replaced or disabled
by this input preparation helper. Missing or changed inputs fail before boot.

The target combines a stable game ID with the same lowercase ROM SHA-1 used by
the runtime's stock-image gate. Resolution fails before boot if an enabled
feature targets another image, names a missing trusted plugin, or collides with
another feature claiming the same plugin ID.

Options follow recomp-ui's feature schema:

```toml
[[option]]
feature = "example-feature"
id = "mode"
label = "Mode"
type = "choice"
default = "stock"

[[option.choice]]
value = "stock"
label = "Stock"

[[option.choice]]
value = "enhanced"
label = "Enhanced"
```

Supported types are `boolean`, `choice`, and bounded `integer`.

### Pixel smoothing

Titles can offer one default-off "Pixel Smoothing" feature with a single
`choice` option named `filter`. Its values are `hq2x`, `hq3x`, `hq4x`, `xbr`
(xBR level 2, 4x) and `scalefx` (ScaleFX, 3x). Only one filter can be selected,
and nothing is selected unless the player turns the feature on.

The title ships the package manifest and adds to its CMake file:

```cmake
set(GBARECOMP_ENABLE_PIXEL_FILTERS ON CACHE BOOL "Pixel Smoothing display mod")
set(GBARECOMP_ENABLE_HQ2X ON CACHE BOOL "HQ2x, HQ3x and HQ4x choices")
gbarecomp_add_game(...)
gbarecomp_target_pixel_smoothing(MyGame
    PACKAGE my-game.enhancement.pixel-smoothing
    FEATURE pixel-smoothing
    PLUGIN my-game.pixel-smoothing)
```

The function compiles the shared plugin (`pixel_filter_plugin.cpp`), which reads
the committed option and selects the filter in `pixel_filter.h`. A feature saved
without a choice keeps HQ2x. The older `set_hqx_scale` and `set_hq2x_enabled`
entry points in `hq2x_filter.h` still work and share the same selection.

Filters change host presentation only. They run on the CPU after the picture is
drawn and before color grading and fitting, on every renderer that can hand over
a finished picture. A filter that is not in the build leaves normal pixels.

xBR and ScaleFX are MIT-licensed ports compiled into the runtime
(`third_party/xbr`, `third_party/scalefx`); the packager adds both notices. The
HQx library remains dynamically replaceable, and `gbarecomp_stage_hq2x` stages
its complete corresponding HQx sources, build file and LGPL notices.
`tests/pixel_filter` holds pictures made by the unchanged upstream shaders; the
`pixel_filter_reference` target remakes them.

### Visual Remix

`GBARECOMP_ENABLE_VISUAL_REMIX` (default off) builds an adapter for data-only
remix packages that name the trusted plugin `gbarecomp.visual_remix`. See
[VISUAL_REMIX.md](VISUAL_REMIX.md).

### Cheat codes

Cheats are delivered as ordinary package features; there is no separate
cheat menu. A `[[cheat]]` record attaches CodeBreaker Advance codes to the
feature that owns it, so the Mods page toggles them like any other feature:

```toml
[[feature]]
id = "max-money"
name = "Max money"
description = "Sets your money to 99,999,999."
group = "Cheats"
default_enabled = false

[[cheat]]
feature = "max-money"
format = "codebreaker"
codes = ["8300155C E0FF", "8300155E 05F5"]
```

`codes` lists one code line per string (`XXXXXXXX YYYY`). A feature may own
several records; they run in manifest order. The package stays data-only:
codes are parsed by the engine's strict interpreter
(`src/runtime/codebreaker.h`, semantics pinned to mGBA's CodeBreaker
implementation) when the manifest is read, and the whole manifest is
rejected before boot if any line is malformed, encrypted (type `9`), an
unsupported `D` code, an incomplete slide/fill list, a trailing conditional,
misaligned, or addresses unsupported device memory. EWRAM, IWRAM, palette,
VRAM, OAM and loaded cartridge windows accept ordinary memory operations,
including physical mirrors. IO and save-device commands have separate
semantics and are not treated as ordinary memory writes. A cheat-owning feature
must declare `default_enabled = false`.

After **Play/Commit**, the runner re-applies the committed cheats once per
guest frame at frame start. Programs using cartridge memory evaluate against
a shadow view, then commit RAM and image changes together through the shared
mod transaction. The transaction checks expected bytes, target and plan
identity, conflicting writes and rollback. Cartridge data remains writable;
changes to bytes used by generated native code require an exact compiled
native profile. Regenerate older titles to supply the native dependency map.
The original image file is never a write destination. Sparse cartridge changes
save and restore through the normal MODS state section; a different resolved
plan is rejected before any guest state changes. Failed frame transactions
stop execution and report the error.

With no cheat feature enabled, guest memory and frame behavior remain stock.
Diagnostic replay capture has its own visible Mods control; it
defaults on and retains the player's saved choice independently of cheats.
Committed cheats also run during replay playback; use the same build, original
ROM and Mods choices as the recording. Netplay never loads the package
catalog, so cheats cannot desync a session; they are unavailable there by
construction. TCP `{"cmd":"mod_cheats"}` reports the active set and the
always-on count of frames they were applied.

## Plugin registration

```cpp
#include "mod_runtime.h"

static void reset_view() {
    gba_mod_set_adaptive_view_enabled(0);
}

static void enable_view() {
    gba_mod_set_adaptive_view_enabled(1);
}

GBA_MOD_CONSTRUCTOR(register_display_mods) {
    gba_mod_register_reset_callback(reset_view);
    gba_mod_register_activation_plugin(
        "example.adaptive-view", enable_view);
}
```

A trusted plugin can retrieve a committed required asset path, but only after
the package has passed its target and asset validation:

```cpp
const char* zelda_rom = gba_mod_required_asset_path(
    "example.foreign-world", "zelda1-rom");
// null means disabled, uncommitted, wrong target, or invalid/missing asset.
```

The returned path is runtime-owned and stays valid until the next mod-runtime
initialize or commit cycle. Plugins must open it themselves; the mod runtime
does not expose or retain asset bytes.

### Trusted foreign presentation data

An enabled, committed plugin may publish immutable presentation data without
letting the PPU call game code. `gba_mod_publish_foreign_background()` accepts
a stable native 240x160 BGR555 buffer. `gba_mod_publish_foreign_obj_focus()`
accepts a `GbaForeignObjFocusTransform` from `foreign_obj_focus.h`: a bounded
source Link-feet anchor, destination virtual anchor, inclusive source radii,
and an optional bounded uniform Q8.8 scale. The PPU translates only visible
OBJs whose decoded origin or bounding box center is inside that rectangle;
when `SOURCE_TILE_RANGE` selects a source player allocation, it may also
nearest-neighbor scale its non-affine body/shadow OBJs around the common feet
anchor. Unfocused OBJs are preserved by default; a source-tile-bounded
descriptor may explicitly suppress source-playfield OBJs, including the
full-frame policy that retains only its declared HUD priority class. Terrain,
guest OAM, and collision are never modified. Affine OBJs retain their
guest-authored scale.

Both endpoints are authorized only for the currently committed plugin ID and
are cleared before each activation callback, on PPU reset, and on savestate
load. The descriptor is neither guest state nor snapshot state. A game adapter
derives the source feet anchor from its source-mapped player position minus
guest scroll, keeps the descriptor immutable while published, and may
double-buffer descriptors before publishing the new address. The PPU performs
no callback, allocation, guest write, or OAM mutation for either endpoint.

### Trusted function-entry hooks

For a reviewed `[[mod_function_hook]]` in the recompiler TOML, a plugin may
replace that guest call without permanently patching ROM bytes:

```cpp
#include "mod_function_hooks.h"

static int replace_draw(uint32_t addr, int thumb, ArmCpuState* cpu) {
    (void)addr; (void)thumb;
    cpu->R[0] = 1;                 // callback-authored guest result
    cpu->R[15] = cpu->R[14] & ~1u; // return to the guest caller
    return 1;                      // handled: skip original body
}

static void activate_replace_draw() {
    gba_mod_set_function_hook_enabled("example.replace-draw", 1);
}

GBA_MOD_CONSTRUCTOR(register_replace_draw) {
    gba_mod_register_function_entry_plugin("example.replace-draw",
        0x08003000u, 1, replace_draw);
    gba_mod_register_activation_plugin("example.replace-draw",
        activate_replace_draw);
}
```

Registration starts disabled, and `mod_runtime_activate_plugins()` disables
all entry hooks before it runs reset/activation callbacks. Returning `0` from a
callback declines that invocation, discards any callback CPU writes, and
permits another matching trusted callback or the original guest body. Static
ROM functions require an exact `[[mod_function_hook]]` TOML allowlist entry;
the generated-code audit fails if that entry drifts from an emitted root.
Interpreter fallback and self-healed dynamic overlays have no static TOML
corpus, so their narrow allowlist is the trusted, statically linked registry
itself (`id`, aligned address, mode, callback). The same guard is used in all
three paths; callbacks must therefore set the complete desired CPU state,
especially R15.

On Play, the runtime verifies the selected stock ROM, resolves and persists the
feature state, runs reset callbacks, and activates the committed plugins. A
game that moves widescreen from generic Display settings into Mods should keep
the generic launcher control hidden and set
`RunOptions::mod_owns_adaptive_view`; the package state then remains
authoritative over stale config, CLI, or environment values.

A title may set `RunOptions::prepare_mod_rom_data` for a trusted, statically
linked data-only enhancement. It runs once after original-cartridge validation
and committed plugin activation, before the bus or CPU receives the process-local
image. The default is null. The original cartridge identity and header are
validated first; the loaded header may then be changed by the mod. The callback
must preserve every instruction, folded literal and copied-code byte used by that title's
generated native program; verify the actual generated corpus before using it.
Executable changes require a separately regenerated native program instead.
Return `Prepared` to recompute the effective image SHA-1 used by snapshots,
diagnostic replay and the overlay cache, `Unchanged` when no preparation is
needed, or `Failed` with a stable error string to reject launch. The runtime
stages the callback's changes and publishes only after disposition, expected-byte
transaction and native-profile validation succeed. Failure, exceptions and a
callback that changes bytes while returning `Unchanged` leave the image intact.
Original cartridge files and native saves are not rewritten by this hook.
Online launch bypasses mod activation and this callback.

For an exact code-changing variant, return `PreparedNativeProgram` instead and
declare a `RunOptions::mod_native_programs` catalog entry containing its exact
effective SHA-1 and a separately generated `RuntimeNativeProgram`. The catalog
selects the cartridge dispatch table and copied-RAM templates/entries together
before any guest fetch or cache/snapshot use. No match, duplicate matches or an
invalid save namespace reject launch; selection resets to the stock program on
every run. The generator's `--output-prefix` creates a linkable program without
auto-registering a second set of RAM templates. `Prepared` retains its original
data-only contract.

Each compiled variant may declare a separate default native-save namespace.
Supplying its owning package/feature IDs also makes the launcher's Save row and
import/clear controls follow the staged choice. Explicit config/CLI save paths
take precedence. Current-build states identify the effective ROM and reject a
different program; this does not change native progress files.

Trusted view plugins can read validated enabled-feature options with
`gba_mod_option_value(package_id, feature_id, option_id)`. Values are immutable
until the next commit/initialization; unavailable or disabled options return
null. `gba_mod_set_view_width(width)` requests a fixed/initial logical width
(0 clears the request); the game capability still bounds it. Activation resets
both the adaptive and fixed-width requests. Disabling a mod-owned view restores
240 pixels even when an old CLI or environment setting requests expansion.

The expanded PPU supports up to 896 horizontal pixels (`GbaPpu::kMaxRenderWidth`),
including 32:9 at 569 and 50:9 at 889. This is engine capacity only: each game
still opts in through `RunOptions::max_view_width` / `max_resize_view_width`.
The default game limit remains 240. A game may publish read-only RGB555 OBJ
margin rows through `g_ws_obj_margin_provider`; the compositor never consumes
them inside native X 0..239. `g_ws_authored_margin_layers` exempts these authored
pixels from native window layer masks, as it does authored BG pixels, while
preserving BG depth and OBJ enable. All hooks are cleared between games.

Package operations remain limited to trusted activation plugins. Guarded plans
may write guest RAM and the loaded cartridge image; the original input file
stays read-only. Packages do not load arbitrary host-native code. Operations
retain target identity, expected-byte guards, conflict checks, plan fingerprints
and transactional rollback through the existing pre-boot publication path.
