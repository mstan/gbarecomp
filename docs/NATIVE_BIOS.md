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

MultiBoot has a native disconnected-error path only. No serial endpoint returns
the documented failed status; a connected transfer still needs the retail BIOS.
Legacy BIOS sound-driver services and their jump table remain outside this
catalog. They must not be described as native implementations. The existing
native MusicPlayer2000 PCM mixer is a separate SDK operation with its own ABI.

An unsupported no-image call stops through ordinary guest unwind, flushes the
battery save and reports the service number. It never executes protected
open-bus data as firmware or reports a dummy service as successful.

`[GBA-BIOS-CALL]` records each observed cartridge SWI in the physical host
session. `catalog_native`, `firmware_entries`, `native_firmware`, `unavailable`
and `no_peer_errors` describe distinct execution outcomes. Firmware entry is
not itself proof of retail BIOS execution; native wait services also use the
SVC entry ABI. These counters are neither restored with snapshots nor a
percentage of frame time. Static call sites and unobserved features are not
runtime coverage evidence.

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
