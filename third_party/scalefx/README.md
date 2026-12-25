# ScaleFX

`scalefx.cpp` is a portable C++ port of Sp00kyFox's ScaleFX shader at its
native 3x.

- Original source: https://github.com/libretro/glsl-shaders
- Commit: `69d34290a8bb300764b7fcf4171c820874c6e09a`
- Files: `scalefx/scalefx.glslp` and `scalefx/shaders/`, kept unchanged in `upstream/`
- License: MIT, Copyright (c) 2016 Sp00kyFox. See LICENSE.

| File | SHA-256 |
|---|---|
| `scalefx-pass0.glsl` | `37e534d5e600b5bac5d66f05e78f8688cc4631432d7887502e58e106a15ca40c` |
| `scalefx-pass1.glsl` | `5e5f27731d7dc918f1cee610218aead459e62284dc33e22e22ab65f82f03e18c` |
| `scalefx-pass2.glsl` | `7899f17fb6c156075d02a2cbf84462c184191229a9e795c6abbc023d64b3600a` |
| `scalefx-pass3.glsl` | `0f7290476c4e8e4330ef81ba10a72a6547fc0f1ffa2d18c94cadcc8f1998b9ec` |
| `scalefx-pass4.glsl` | `b6ad74bc8211399149166e77264d03eea582772d7f08b2dea9fbc9440d3f84c5` |
| `scalefx.glslp` | `9f8494ce092c3d7a1d6ac3d018e7db42d79455c17c2eeaca7c26539c965db06d` |

The port uses the shaders' default parameters and repeats the border pixel past
the picture edge. `tests/pixel_filter` compares it with pictures made by the
unchanged shaders.
