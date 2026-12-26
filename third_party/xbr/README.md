# xBR level 2

`xbr.cpp` is a portable C++ port of Hyllian's xBR-lv2 shader at 4x. It is
xBR, not xBRZ: xBRZ is a separate GPL program and none of its code is used here.

- Original source: https://github.com/libretro/glsl-shaders
- Commit: `69d34290a8bb300764b7fcf4171c820874c6e09a`
- File: `xbr/shaders/xbr-lv2.glsl`, kept unchanged in `upstream/`
- SHA-256: `9cf5b08c7378305b558204354e898f6837c481fd5b4371dfbe6b5092cffe5062`
- License: MIT, Copyright (C) 2011-2016 Hyllian. See LICENSE.

The port uses the shader's default parameters and repeats the border pixel past
the picture edge. `tests/pixel_filter` compares it with pictures made by the
unchanged shader.
