# gbarecomp Enhancements — Breaking Faithfulness On Purpose

Elective changes to game presentation are optional and disabled by default.
Shared mechanisms belong in the engine; scene policy belongs in each game.
See [the shared enhancement policy](../../recomp-template/ENHANCEMENTS.md).

HLE implementation selection follows [HLE.md](HLE.md). A qualified native
implementation may be the preferred build, with a separately maintained LLE
build. It need not run over a live LLE shadow or expose a runtime switch.
Correctness fixes work by default; HLE is not synonymous with an elective mod.

---

## 1. HLE BIOS backend — default

BIOS services are the build selection `GBARECOMP_BIOS_IMPLEMENTATION` (see
[HLE.md](HLE.md)). HLE is the default on every path, including link and netplay
sessions; LLE (the recompiled real BIOS for every service) is the named build
selection and announces itself at startup.

- **What HLE does:** services the SWI catalog in-runtime
  (Div/DivArm/Sqrt/ArcTan/ArcTan2/CpuSet/CpuFastSet/affine/decompressors/
  BitUnPack/etc.) and the firmware IRQ entry/return and
  Halt/IntrWait/VBlankIntrWait services. SWIs outside the catalog (SoftReset,
  RegisterRamReset, Stop, the sound-driver SWIs, MultiBoot) run the recompiled
  BIOS; the path audit counts native and BIOS-executed SWIs separately.
- **Boot intro:** independent of the service selection. `[bios].skip_intro`
  chooses it; when unset, the legacy `[bios].hle` / `--bios-hle` /
  `GBARECOMP_BIOS_HLE` inputs keep their old intro meaning only (hle=true skips
  it unless `hle_keep_intro`) and print that they no longer select services.
- **Code:** `src/runtime/bios_hle.{h,cpp}` and `bios_interrupt_hle.cpp` (SWIs
  ported from mGBA `src/gba/bios.c`, MPL-2.0, credited in
  `THIRD_PARTY_ATTRIBUTION.md`). Startup banners `bios_backend=` / `bios_boot=`;
  exit report `[GBA-PATH-AUDIT] bios=... swi_bios_lle=... swi_native_hle=...`.
- **Known limits:** cycle cost is approximate (only Div/Sqrt/ArcTan/LZ77 have
  closed-form stalls ported); the affine SWIs and MidiKey2Freq use host float,
  deterministic for one build profile.

### The BIOS dump is still required, even with HLE on

By design, HLE mode **still loads and hash-verifies the BIOS `.bin`** (and prompts
for it if missing). HLE skips the *intro*, not the *BIOS*. The dump stays
load-bearing three ways: (1) the LLE SWI fallback executes recompiled BIOS code;
(2) faithful BIOS-region reads — the open-bus prefetch model, direct BIOS reads
some games do, and the IRQ dispatcher at `0x18` — read real BIOS bytes; (3) the
hash gate. So today, HLE = "skip intro + shortcut SWIs" *on top of* a required
BIOS.

---

## 2. No-BIOS HLE tier — DEFERRED (documented, not planned)

The version of HLE that would let a user run **without supplying a BIOS dump at
all** (the usual real-world appeal of "HLE BIOS"). Deferred deliberately: it's a
lot of work for a niche benefit, and the shipped HLE + LLE already covers the
gameplay goal. Captured here so it isn't lost.

**What it would take** (all three, because the dump is load-bearing three ways —
see §1):

1. **Full SWI coverage** — HLE *every* SWI including the machine-state ones
   currently on the LLE fallback: `Halt`/`Stop` (drive the halt/IME wait),
   `IntrWait`/`VBlankIntrWait` (the IRQ-wait loop against `IE`/`IF`/`IME` +
   `0x03007FF8` BIOS flags), `SoftReset`/`RegisterRamReset` (state resets),
   MultiBoot. These interact with the halt/IRQ machinery, which is exactly why
   they were left on LLE — they're the hard, timing-sensitive ones.
2. **HLE the IRQ entry** — replace the recompiled BIOS IRQ dispatcher at `0x18`
   (register save/restore, read user handler at `0x03007FFC`, call it, `IF`
   ack) with an in-runtime equivalent, so no BIOS code executes on an interrupt.
3. **BIOS-region read policy without the dump** — decide what a read of
   `0x00000000–0x00003FFF` (and the open-bus prefetch latch) returns when there
   are no real BIOS bytes. Two options:
   - **Approximation** — return zero / a synthesized open-bus value. Zero
     dependency, small accuracy cost (games that read the BIOS for RNG /
     checksums / open-bus quirks diverge; see the MC-HP-002 open-bus finding).
   - **Redistributable replacement BIOS** — bundle a freely-licensed
     reimplementation (e.g. Normmatt's open-source GBA BIOS, or the Cult-of-GBA
     BIOS) and run/recompile *that* instead of the user's dump. Higher fidelity,
     no user dump needed, but adds a vendored asset + its recompilation.

**Tradeoff / decision.** Full accuracy → keep requiring the real dump (status quo,
best fidelity, LLE-backed). Zero-dependency distribution → the no-BIOS tier, at
some accuracy cost or the weight of a bundled replacement BIOS. **Decision
(2026-07-02): not worth building now.** Revisit only if shipping to users without
a BIOS dump becomes a real requirement.

If revisited, use an explicit build configuration with a documented caller and
readback contract. Keep the real-BIOS LLE build maintained; a live switch or
continuous original execution is not required.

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
