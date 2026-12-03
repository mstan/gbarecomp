# Shared adaptive overworld presentation

Emerald, FireRed, LeafGreen, Ruby and Sapphire use the same read-only field,
object and UI presentation mechanism in `src/presentation/gen3`. Each title
supplies its own reviewed `Profile`; the engine contains no cartridge
addresses, identity table or title-specific package names.

Enable the title's adaptive overworld mod and choose **Fit to screen**.
Landscape windows reveal map on either side; narrow windows reveal map above
and below. Fixed 16:9, 21:9 and 32:9 remain available. Existing saved mod and
aspect choices remain authoritative.

A title uses the shared CMake adapter after `gbarecomp_add_game`:

```cmake
include("${GBARECOMP_ROOT}/cmake/GbaGen3View.cmake")
gbarecomp_target_gen3_view(MyGame PROFILE src/gen3_profile.cpp)
```

Its `configure` callback calls `gen3::configure_view(options,
gen3::game_profile())`. The profile contains guest addresses and layout facts:
map header size, border dimensions, metatile attributes, save indirection,
subsprite stride, excluded dormant graphics, door formats, optional tiled
weather and package/plugin identities. Cartridge and catalog identity guards
remain title-owned. The data describes the original image; reference C code
is neither linked nor executed.

The mechanism verifies field tiles against the published native layers before
extending them. Connections require matching resident graphics. Live actors
are checked against hardware OAM; dormant actor presentation respects story
flags, invisibility, palette residency and observed poses. An optional tiled
weather descriptor extends only a verified complete grid of repeated live
sprites. Unsupported data returns to native visibility. Guest AI, collision,
spawning, saves and progression are unchanged.

UI anchoring moves the game's published windows or tile-frame rectangles.
The shared native UI compositor preserves cursor masks and opaque pixels.
`gen3::ui_view_source` maps a relocated UI point back for title-owned touch
input. `install_netplay_view`, `update_extended_view` and `reset_extended_view`
provide the same presentation mechanism to an already supported link session.
They add no multiplayer protocol or game behavior.

The UI mechanism follows the named `GBARECOMP_EXECUTION_PROFILE`: `lle`
selects LLE; the normal and `qa-stop` builds select HLE. Existing synthetic source checks are registered only when
`BUILD_TESTING` is enabled; they do not establish whole-game content coverage
or human acceptance.
