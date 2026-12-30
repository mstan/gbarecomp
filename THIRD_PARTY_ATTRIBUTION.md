# Third-Party Attribution

Portions of this project are ported from other open-source projects,
used with permission and under their licenses. Facts (struct offsets,
byte signatures, documented hardware/driver behavior) and, where noted,
ported logic are credited below. License texts of permissively-licensed
upstreams are reproduced in their repositories.

## JRickey/gba-recomp

- **Upstream:** https://github.com/JRickey/gba-recomp
- **Author:** Jrickey
- **License:** MIT OR Apache-2.0 (used with the author's permission)

| Our file | Upstream source | What was ported |
|---|---|---|
| `src/gba/gba_m4a.{h,cpp}` | `crates/gba-core/src/mp2k.rs` | MP2K ("m4a") SDK driver detection (SoundMain literal-pool signature + CRC fallback) and the SoundInfo / SoundChannel / WaveData guest-struct offset map. Re-implemented in C++; the live-state dump path is original to this project. |
| `src/runtime/color_lut.{h,cpp}` | `crates/screen/src/{color,profile,lut}.rs` | Screen-color simulation: CIE colorimetry core, measured per-revision panel models, and the BGR555â†’RGBA8 LUT build. Re-implemented in C++; the present-time RGB888-input apply path is ours. |
| `src/gba/gba_rtc.{h,cpp}` | `crates/gba-core/src/{rtc,hostclock}.rs` | Cartridge GPIO port + S-3511A RTC (serial state machine, BCD date/time, Seiko signature detection) and the civilâ†”linear host-clock helpers (Hinnant day algorithms, public domain). Re-implemented in C++ (Win32 `GetLocalTime` / POSIX `localtime_r`). |
| `src/gba/audio_shadow.{h,cpp}` | `crates/gba-core/src/shadow.rs` | Engine-agnostic HLE-shadow differential verifier: envelope-correlation self-check vs the canon FIFO stream, probation auto-gain, prove/strike/pause-and-reprobe. Re-implemented in C++. (Permitted under PRINCIPLES.md "Verified-enhancement HLE".) |
| `src/gba/mp2k_shadow.{h,cpp}` | `crates/gba-core/src/mp2k.rs` | MP2K HLE shadow mixer: float voice re-render (envelope mirror, PCM/DPCM sampling, intra-tick gain interpolation, reverb ring) driving the differential verifier. Re-implemented in C++. |

Each ported file carries an attribution header pointing here. Ported
code remains under the upstream's MIT OR Apache-2.0 terms; this notice
and those headers satisfy the attribution requirement.

## mGBA

- **Upstream:** https://github.com/mgba-emu/mgba (cloned locally for the
  oracle target; `third_party/mgba/` is gitignored and NOT tracked here)
- **Author:** Jeffrey Pfau and contributors
- **License:** MPL-2.0

| Our file | Upstream source | What was ported |
|---|---|---|
| `src/runtime/bios_hle.{h,cpp}` | `src/gba/bios.c` | GBA BIOS SWI High-Level Emulation: the Div/Sqrt/ArcTan/ArcTan2 fixed-point routines and stall formulas, the LZ77 / Huffman / run-length / diff-unfilter decompressors, BitUnPack, the (float) affine-matrix builders, and MidiKey2Freq. Re-implemented in C++ against this project's `g_cpu` + bus bridge. |
| `src/gba/gba_ereader.cpp` | `src/gba/cart/ereader.c` and `include/mgba/internal/gba/cart/ereader.h` in [mGBA 0.10.5](https://github.com/mgba-emu/mgba/tree/0.10.5) | Scanner registers, calibration and raw strip conversion. Copyright 2013-2020 Jeffrey Pfau. |
| `src/armv4t/runtime_wait_model.h` | `src/gba/memory.c` | `rwt_prefetch_stall`, the GamePak prefetch buffer model, follows `GBAMemoryStall`. Copyright Jeffrey Pfau. |

The four files listed above retain the Mozilla Public License 2.0 and
carry the Exhibit A notice. Their source is available at the paths in
the table. The license text is in
[`third_party/MPL-2.0.txt`](third_party/MPL-2.0.txt).

Correction, 2026-12-30: `rwt_prefetch_stall` has been in this repository since
commit `ac747080` (2026-09-30) without a notice. It was under the MPL-2.0 all
along, also in the earlier revisions that do not say so.

The pinned `external/arm-recomp-core` submodule has a second such passage:
`mul_wait_cycles` in its `arm_ir.cpp` follows the multiply wait macros of
mGBA's `isa-inlines.h` and is under the MPL-2.0. The pinned revision predates
this correction and does not say so; `PROVENANCE.md` on that repository's
`master`, from commit `b9c97f3` on, covers it.

libmgba itself is linked only into the opt-in oracle binary
(`-DGBARECOMP_BUILD_ORACLE=ON`), never into a shipping native build.

## hqx (optional)

`third_party/hqx` contains the unchanged hqx C sources by Maxim Stepin and
Cameron Zemek from commit `a1c7d415f4bb7b947c4c2e47faf220b0148f4bac` of
https://github.com/grom358/hqx, licensed LGPL-2.1-or-later. The optional
`GBARECOMP_ENABLE_HQ2X` build supplies a separate replaceable shared library.
Its complete source, license, authors and rebuilding instructions accompany
packages that include it. See [third_party/hqx/README.md](third_party/hqx/README.md)
and [COPYING](third_party/hqx/COPYING).

## xBR and ScaleFX (optional)

`third_party/xbr` is a C++ port of Hyllian's xBR-lv2 shader (Copyright (C)
2011-2016 Hyllian) and `third_party/scalefx` a C++ port of Sp00kyFox's ScaleFX
shader (Copyright (c) 2016 Sp00kyFox), both from
https://github.com/libretro/glsl-shaders and both MIT-licensed. The optional
`GBARECOMP_ENABLE_PIXEL_FILTERS` build compiles them into the runtime. Each
directory holds its LICENSE, the unchanged upstream files and their hashes.
