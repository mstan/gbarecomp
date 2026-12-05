# Release inspection provenance

The artifact checker reports physical original-image matches with their input
offsets, acceptance class and proof identity. An input's decoded-instruction
mask annotates findings; it never exempts an artifact occurrence. A dependency
name, section or symbol supplies no proof.

## Complete upstream distribution members

`tools/release_dependency_proofs.json` pins each accepted upstream binary to a
public distribution archive URL and SHA-256, its member path and SHA-256, byte
length, package version and licence evidence. The registered binaries were
reproduced from those archives, including the GCC runtime, winpthread and
configured libiconv/liblzma codec members. The TinyCC binary ZIP contains no licence text; its licence evidence
names `COPYING` in the separately pinned upstream 0.9.27 source archive, which
the package's existing licence recipe also includes.

A complete byte-identical member is classified **upstream distribution
binary**. It was distributed independently of the player's input. This proof
depends on the whole file's hash and length, never a filename or offsets
observed against a game. It requires no original image to reproduce:

```sh
sha256sum downloaded-package.pkg.tar.zst
bsdtar -xOf downloaded-package.pkg.tar.zst mingw64/bin/recorded-member.dll | sha256sum
# For a ZIP member:
unzip -p downloaded-package.zip recorded/member.exe | sha256sum
```

Compare both hashes with the checked-in entry. The MSYS package licence
declarations are identified by the archive's `.PKGINFO` member digest. This
records archive/member identity and licence provenance, without claiming a
fresh package signature verification or individual field semantics.

One changed byte voids this identity. A game executable, locally compiled
library such as `libarchive.dll`, or any other unregistered file remains under
the complete-table and pinned-literal rules below. Unexplained matches still
fail. Path inspection also remains active for upstream members. The configured
staged archive DLL is marked `--owned`, so unexplained machine paths fail it.

## Complete source tables and literals

`tools/release_dependency_constants.json` records complete table lengths,
prefixes and digests derived from the named upstream sources. Source hashes,
revisions, symbols and licences identify what was reviewed. The Ryu digit
table is also the independently generated sequence `00` through `99`. SDL
blend constants are the complete result tables for consecutive blend-factor
cases; numeric GL values come from the recorded SDL header. The joystick
table is its eight declared event types, resolved with `SDL_events.h`.
The gdtoa `tens[23]` proof derives the complete little-endian IEEE-754 double
table from its named upstream declarations of `1e0` through `1e22`, with the
source hash and Lucent permission notice recorded.

Each physical occurrence requires the complete table digest. Only the two
named table pairs prove intervening zero alignment, capped at 31 bytes. SDL's
three preceding zero bytes additionally require its exact reviewed binary
hash and the complete event table. These are independently derived complete
constants and bounded alignment, not per-game coincidence ranges.

Pinned, clean recomp-ui source supplies complete ImGui arrays, all eight named STB
JPEG arrays, the STB DEFLATE length table, four TinyFD Windows literals and
named complete UI UTF-8 literals. Git revision, source hashes, payloads and
licences are checked. Only the three reviewed chrominance JPEG pairs, the
named luminance/chrominance three-table DC groups, and the
fixed lobby/track-image literal pairs prove their stated bounded zero alignment.
The two named complete hexadecimal digit strings additionally prove up to
seven immediately adjacent zero bytes on each side. Every nonzero byte still
belongs to the entire pinned 17-byte digit string; partial strings, nonzero
adjacent bytes and bytes outside that bound receive no proof. This is reported
as bounded zero adjacency, without inferring individual padding-field use.
Partial phrase matches do not
qualify. Changed source needs review of new complete proofs.

One complete runtime diagnostic is read from the title-pinned clean engine,
with its file/payload and PolyForm licence hashes checked. Its classification
is pinned-source, not permissive-source. Application-name proofs are generic:
only `name`, `game.name` or `program.name` in tracked title metadata can supply
the entire label, and it must also equal a literal assignment to
`RunOptions.builtin_game_name` in the title's committed `src/main.cpp` hook.
Both metadata and declaration source hashes/commits are reported. No game
name, executable hash, original-image range or arbitrary title string is in
the engine's proof catalog.

## Reports and validation

Every accepted non-trivial original-image run appears in
`binaries[].inputs[].accepted_occurrences`, with binary/input offsets, length,
classification, proof ID and proof region. The corresponding
`independent_source_ranges` entry contains the table/literal source or exact
archive/member evidence. Consecutive windows merge only under the same
binary/input mapping and proof. `accepted_by_class` and top-level
`proven_accepted_bytes_by_class` sum those reported run lengths; separate input
mappings remain separate observations, not a count of unique input content.
The command also prints `proven-accepted-bytes` and the class totals.

`unused_proof_entries` lists catalog/source entries for which no complete
proof region matched any scanned binary in this invocation. It is informative,
not a failure, and keeps stale member hashes and unused source proofs visible.
The verdict and failure exit codes remain unchanged.

`tests/tools/test_consumer_release_proofs.py` verifies rejection of unrecorded
hashes, unexplained matches outside a complete constant, changed upstream
members, accepted-run reporting, unused entries and the complete/bounded
hexadecimal-zero rule. It also participates in
the existing `test_consumer_*.py` discovery contract. Reports scan raw input
byte order; they do not establish coverage of decompressed/converted assets or
non-executable patch files.
