# Native BIOS services

The default HLE build starts without a BIOS image. A supplied retail image is
optional for offline play and required for online play. The named LLE build
requires that image. A documented title exception may require an image through
`RunOptions::bios_free_supported`; the shared default is true.

The native catalog handles arithmetic, copies, affine transforms,
decompression, sound bias, MIDI frequency, SoftReset, RegisterRamReset and
HardReset. IRQ entry/return, Halt, interrupt waits, Stop and the documented
CustomHalt values use native firmware entries with guest-resident continuation
state. Stop holds device clocks and wakes from enabled serial, keypad or
cartridge interrupts. HardReset resets volatile CPU, memory and device state
while preserving cartridge battery storage and host presentation sequencing.

The legacy sound-driver catalog has native Init/Mode/Main/Clear, ring/DMA
VSync controls, player lifecycle and music sequence operations. The 36-slot
SoundGetJumpList uses its real callable identities, including repeated end-track
entries. Voice allocation, links, envelopes, musical commands and callbacks
operate on the guest's live sound structures; native continuation state stays
in explicit guest-sized stack words. Real cartridge CGB callbacks run through
the ordinary dispatcher. Reads, MMIO and writes retain the existing override
and observer interfaces. The BIOS-frequency PCM phase differs from the SDK
mixer; the existing SDK fixed23 phase remains its default.

Uncovered PCM input with an image continues the maintained original mixer after
its callbacks, and counts that original entry separately. Without an image it
stops visibly. Unknown firmware callbacks and music sources are also explicit
coverage limits. An implemented service and a compiled build do not establish
that a particular title reached it or that its sound has been reviewed.

MultiBoot has native sender and receiver state machines for normal and
multiplayer serial modes: recognition/header, encrypted payload, checksum and
CPU handoff use the actual shared cable endpoints and RAM writes. No endpoint
returns the real failed status. Receiving machines have no cartridge or battery
save hardware. Downloaded native code uses the existing guarded RAM templates
and original-image code-copy declarations. Missing downloaded code uses the
existing counted instruction path; this is a native coverage gap. A title may
expose Download Play only after its downloaded program has been mapped and
qualified. Wire transfer alone does not establish complete game support.
The session identity records the boot arrangement, and receiver/CPU/link state
is restored transactionally; no player compiler or runtime source generation
is involved.

An unsupported no-image call stops through ordinary guest unwind, flushes the
battery save and reports the service number. It never executes protected
open-bus data as firmware or reports a dummy service as successful.

`[GBA-BIOS-CALL]` records each observed cartridge SWI in the physical host
session. `catalog_native`, `firmware_entries`, `native_firmware`, `unavailable`
and `no_peer_errors` describe distinct execution outcomes.
`original_firmware_entries` counts maintained original sound continuations. Firmware entry is
not itself proof of retail BIOS execution; native wait services also use the
SVC entry ABI. These counters are neither restored with snapshots nor a
percentage of frame time. Static call sites and unobserved features are not
runtime coverage evidence.

`GBA-BIOS-MUSIC-FUNCTION` counts ordinary callable music entries separately
from SWIs, including the actual original entry when a firmware callback is
used. `GBA-BIOS-FIRMWARE` counts original BIOS dispatches after handoff and
keeps original boot presentation separate. Dispatch counts are not instruction
counts or frame-time shares; overlapping reports must not be summed. These
fixed-domain aggregates take no clock samples and print only at the normal
coverage report.

Hardware interface reference: [GBATEK](https://mgba-emu.github.io/gbatek/),
BIOS Halt, Reset and MultiBoot functions. Existing ported catalog routines retain
their MPL-2.0 attribution in `THIRD_PARTY_ATTRIBUTION.md`.

Player builds use the optimized `release` profile and contain compiled game
code. Runtime source compilation and bundled toolchains are excluded; any
uncompiled cartridge path remains in the counted interpreter. The shared
consumer build writes `compiled-player.json` with source and binary identities.
The packager validates that receipt, pins, notices and runtime dependencies.
`--purpose private-review` packages clean preview sources with the same optimized
player settings and marks the result as ineligible for release. A later merge
can reuse an unchanged binary when the title content, engine and UI trees match;
title pin-only changes are checked against those separately bound dependencies.

## Private connected-boot qualification

`-DGBARECOMP_PRIVATE_REVIEW=ON` retains optimized Release/HLE code with diagnostic rings and runtime compilation off. It admits only an explicit `--netplay-qualify-download --netplay-device download` request with the existing direct-IP session arguments. Add `--launcher` to keep the normal Play button in that route. The launcher continues to hide Download Play while the title capability is false; joining a launcher room cannot be combined with this engineering request.

The private build selection enters the source compatibility identity, and the session uses the explicit `private-qualification:download:` identity prefix. Normal builds reject the qualification flag, and formal player packaging rejects private-review builds. Only `--purpose private-review` can package them, marked release-ineligible. This provides a development route for the actual sender/receiver/bootstrap work without advertising unqualified player support. Later downloaded-game native coverage remains a separate requirement.
