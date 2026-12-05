Release inspection constants
============================

The artifact checker still inspects every physical original-image match. A
dependency name, PE section or symbol never exempts a binary or another copy.

`release_dependency_constants.json` records complete table lengths, prefixes
and SHA-256 digests derived from the named upstream sources. The source file
hashes, revisions, symbols and licences identify what was reviewed. The Ryu
digit table is also the independently generated sequence `00` through `99`.
The SDL blend constants are the complete result table for the consecutive
`SDL_BlendFactor` cases in the two recorded `GetBlendFunc` implementations;
the numeric GL values come from the recorded SDL OpenGL header. The SDL
joystick table is its eight declared event types, resolved with `SDL_events.h`.

Inspection first finds the prefix, then requires the complete table digest at
each physical occurrence. Only the catalog's two named pairs can prove an
intervening all-zero alignment gap, capped at 31 bytes. SDL's three preceding
zero bytes additionally require the exact reviewed SDL2 2.32.10-1 binary hash;
that rule covers only the complete event table and those three bytes.

The pinned UI source supplies the existing ImGui arrays, two named STB JPEG
arrays, the complete STB DEFLATE extra-length table and four complete TinyFD
Windows dialog literals. Its recorded Git revision, clean tree, source hashes
and licences are checked before complete-payload matching. Only the two
reviewed JPEG arrays can prove their bounded zero alignment. Changed
dependencies require source review and new proofs, rather than a larger
general exclusion.

The catalog also records specific physical occurrences in independently
packaged runtime dependencies. Each requires the exact complete DLL SHA-256
recorded by its installed package's `.MTREE`, as well as that occurrence's
offset, size and digest. The package identity, archive URL and installed
validation flags are retained. These are local installation receipts; no fresh
signature verification or knowledge of the individual field's use is claimed.
They never exempt the entire DLL, another occurrence, a changed binary or an
engine-built game executable. Remaining matches still require their own proof.

TinyCC occurrences use the fixed public distribution archive named by the
engine's existing fetch recipe. The cached archive digest and complete member
comparison are recorded without claiming a fresh download or signature check.
Additional owned-code proofs cover complete reviewed UTF-8 UI literals, one
fixed literal pair, and the standard library's complete deque length-error
message. Partial phrase matches alone never qualify.
