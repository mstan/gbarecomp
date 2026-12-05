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

The pinned UI source supplies the existing ImGui arrays and two named STB JPEG
arrays. Its recorded Git revision, clean tree, source hashes and licences are
checked before complete-array matching. Only the two reviewed JPEG arrays can
prove their bounded zero alignment. Changed dependencies require source review
and new proofs, rather than a larger general exclusion.
