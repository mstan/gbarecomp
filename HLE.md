# GBA HLE implementation policy

The shared [HLE policy](../../recomp-template/HLE.md) applies verbatim.
Use [OPTIMIZATION.md](../../recomp-template/OPTIMIZATION.md) to distinguish
exact host-cost removal, exact replacement and deliberate approximation.

Maintain the functioning real-BIOS/guest/device LLE configuration in current
source. Developers choose replacements at build time, per component. Qualified
HLE may be the preferred build. Define actual caller inputs, results, required
registers/memory, continuation, completion and ordering. Whole services and
different private state are allowed; individual original instructions, scratch
buffers and internal stalls need not be reproduced. Small practically
unnoticeable differences are allowed for substantial measured benefit.

No live HLE/LLE switching, continuous comparison, duplicate LLE state, automatic
per-call fallback, or cross-build savestate compatibility is required. Existing
legacy BIOS flags and audio shadows are not the architecture for new services.
Retain them truthfully until separately migrated; they are not newly qualified
by this documentation update.

`GBARECOMP_SCANLINE_IMPLEMENTATION=HLE|LLE` selects the shared compositor at
configure time. HLE uses tile-span decoding, per-line window preparation and
native-color candidate composition. This replacement preserves the same pixel
and timing contract; it needs exact comparisons despite its historical HLE name.
LLE retains the original per-pixel renderer. The build selection enters netplay
build identity; no cross-build compatibility is inferred from compilation.

Internal resolution is a separate optional presentation feature. It leaves the
native framebuffer, guest memory, emulated time and simulation state unchanged.
Host pixels, surface allocation and interpolation history are not serialized
into canonical snapshots. Reset/restore/resize invalidates incomplete enhanced
frames. Unsupported scenes retain their ordinary rendered content.
See [the implementation and validation guide](docs/INTERNAL_RESOLUTION.md).

`GBARECOMP_HD_SAMPLER_IMPLEMENTATION=HLE|LLE` selects the enhanced affine
sampler. The qualified cached HLE sampler is the default; the direct tiled LLE
sampler remains buildable. This backend preference applies to consuming titles
without enabling enhanced resolution automatically. The owner approved the
measured MKSC Windows gain; other titles and platforms do not inherit that
specific performance qualification merely by selecting the same backend.

For netplay, follow [NETPLAY.md](../../recomp-template/NETPLAY.md). Qualified
peers agree on simulation semantics and actual capabilities before frame 0;
host clocks, thread completion and GPU readiness must never decide guest
results. Local quality can differ only while entirely downstream of simulation.
Do not assume HLE/LLE cross-play or expose unqualified replacements online.

Use focused tests, meaningful boundary comparisons and bounded game samples.
Measure actual emulation/presentation work per useful frame. Record limitations
and failed experiments; a smaller instruction count alone is not a speedup.

`GBARECOMP_BIOS_IMPLEMENTATION=HLE|LLE` selects BIOS services at build time.
HLE is the default for every title, harness and mode, including link and
netplay sessions: the native SWI catalog (math, copies, decompression, affine
setup and the rest of the implemented catalog) and the firmware IRQ entry/return
and Halt/Stop/CustomHalt/IntrWait/VBlankIntrWait services. SWIs the catalog
does not cover run the recompiled real BIOS; the boot intro, when a title
keeps it, also runs the recompiled BIOS. LLE is the one named selection that
runs the recompiled real BIOS for every service; it announces itself at
startup and requires the recompiled BIOS to be linked. There is no runtime
switch: `[bios].hle`, `--bios-hle`/`--no-bios-hle` and `GBARECOMP_BIOS_HLE`
only keep their historical meaning for the intro default when `skip_intro` is
unset, and say so. The former `GBARECOMP_BIOS_MATH_IMPLEMENTATION` package is
part of the catalog and was removed; configuring it fails. The selection enters
netplay identity.

A machine with no firmware image (standalone without a BIOS, or a JoyBoot
client handed off by a console) uses the native IRQ entry/return and the
Halt/Stop/CustomHalt/IntrWait/VBlankIntrWait services in every build selection;
there is no image for the recompiled BIOS to run against.

`GBARECOMP_GEN3_UI_IMPLEMENTATION=HLE|LLE` selects the Gen III relocated-menu
snapshot compositor when configuring a consuming title. HLE prepares the two
required layer variants together, sharing native tile/OBJ/window samples and
writing only their affected source rectangles. LLE keeps the original private
PPU and full UI/world rasters. Both consume the same frame-start snapshot;
neither path advances guest time or modifies native saves. Unsupported layouts
and foreign presentation keep the original operation. This implementation
selection does not enable the optional view feature or add a player setting.
