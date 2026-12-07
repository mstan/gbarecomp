# gbarecomp Enhancements — Breaking Faithfulness On Purpose

Elective changes to game presentation are optional and disabled by default.
Shared mechanisms belong in the engine; scene policy belongs in each game.
See [the shared enhancement policy](../../recomp-template/ENHANCEMENTS.md).

HLE implementation selection follows [HLE.md](HLE.md). A qualified native
implementation may be the preferred build, with a separately maintained LLE
build. It need not run over a live LLE shadow or expose a runtime switch.
Correctness fixes work by default; HLE is not synonymous with an elective mod.

---

## 1. Native BIOS services — default

BIOS services use the build selection `GBARECOMP_BIOS_IMPLEMENTATION`. HLE is
the default; LLE is the named image-backed build. Native CPU startup and common
BIOS services work without a BIOS file by default. A supplied retail image
remains optional offline and required for online play.

The catalog provides arithmetic, copies, affine transforms, decompression,
sound bias, MIDI frequency and reset services. IRQ entry/return, Halt,
interrupt waits, Stop and documented CustomHalt values use native firmware
entries with guest-resident continuation state. Stop freezes device clocks
while host input and window control remain responsive; HardReset restarts
volatile hardware without replacing cartridge battery storage.

The boot intro is independent of service selection. With an image,
`[bios].skip_intro` selects it; legacy intro settings retain their old meaning.
A no-image launch uses the native cartridge handoff.

## 2. BIOS-free coverage and failure behavior

MultiBoot currently has a native disconnected-error path only; a connected
transfer needs the image-backed service. Legacy BIOS sound-driver routines and
their jump table remain outside the native catalog. The existing native
MusicPlayer2000 PCM mixer is a separate SDK operation with a different entry
contract, and does not by itself implement those BIOS calls.

An unsupported no-image call uses controlled guest unwind, flushes the battery
save and reports the service number. It never executes protected open-bus data
as firmware or treats a dummy routine as success.

The exit report `[GBA-BIOS-CALL]` records actual cartridge SWIs and separately
counts native catalog calls, firmware entries, native firmware services,
unavailable calls and disconnected MultiBoot errors. Firmware entry alone
does not mean the retail BIOS ran. These are physical-session observations,
not static call-site coverage or shares of frame time.

See [native BIOS coverage](docs/NATIVE_BIOS.md) for the current boundary. The
ported catalog retains its MPL-2.0 attribution. Timing costs are approximate;
the affine routines and MIDI frequency service retain their existing host
float behavior.

---

## 3. Widescreen / expanded view

The shared PPU can expose a wider logical surface without changing the GBA's
160-line height. The faithful 240x160 renderer remains the default and uses its
original code path. A game opts in by setting `RunOptions::max_view_width` above
240, and the user selects a total logical width with `[video].view_width`,
`--view-width`, or `GBARECOMP_VIEW_WIDTH`. Unsupported games clamp to 240, so a
stale preference cannot change them. The older `widescreen=N` spelling remains
a compatibility alias for `240 + 2*N`. Engine capacity is `GbaPpu::kMaxRenderWidth`,
896 pixels (50:9 is 889); a game's `max_view_width` above that clamps to it.

The shared surface is only the mechanical capability. Each opted-in game still
owns scene policy and any camera, tile-streaming, spawn, or culling changes
needed to produce authentic content in the added margins. Unsupported scenes
must pillarbox rather than expose stale VRAM. `GBARECOMP_WS_WIP=1` is an explicit
development override for renderer experiments; the Pokemon-specific Step C
sidecar remains WIP-gated and is not a correctness layer. Its design and known
limitations remain in `docs/WIDESCREEN_STEPC_PLAN.md`.

Two null-by-default seams support narrow game-owned LLE work without changing
the faithful renderer: `g_rom_read32_override` can replace reviewed cartridge
literal reads after ROM identity verification, and `g_ws_obj_x_provider` can
interpret an opted-in game's extended OBJ coordinates in the wide PPU path.
Neither is consulted by native 240x160 OBJ rendering; games must prove their
coordinate invariant and leave both hooks unset unless expanded view is active.

## 4. Higher internal resolution

An optional 2x/3x/4x/8x/16x affine presentation surface samples approved backgrounds
more densely while preserving native sprite/HUD artwork and canonical state.
Mario Kart: Super Circuit authorizes race BG2 and provides a disabled-by-default
mod. It supports adaptive view and a separate netplay presentation mirror.
See [INTERNAL_RESOLUTION.md](docs/INTERNAL_RESOLUTION.md) for ownership,
subline approximation, diagnostics and validation.
