#pragma once
#include <cstdint>

// GBA color special effect selection, shared by every C++ compositor (native
// scanline, wide view, ordered jobs, HD affine lines and the native raster
// fallback). The GLSL compositors in native_gpu_shader.h and
// hd_gpu_renderer.cpp carry the same rule and must stay identical.
//
// GBATEK "LCD I/O Color Special Effects":
//  - target1: the pixel's layer is a BLDCNT 1st target and its window enables
//    color effects. This holds for OBJ exactly as for BG and backdrop.
//  - semi: the pixel belongs to a semi-transparent OBJ (OAM mode 1). It
//    alpha-blends with a 2nd target directly beneath it, regardless of the
//    BLDCNT effect bits and the window effect flag. Without such a target the
//    ordinary BLDCNT effect applies, if the OBJ is a 1st target.
//  - Only effect 1 alpha-blends an ordinary 1st target; brightness (2/3)
//    never reads a 2nd target and never forces an alpha blend.
//  - The OBJ layer offers one pixel per dot: the frontmost OBJ. An OBJ behind
//    it is hidden, so it can never be the 2nd target; the BG or backdrop
//    beneath the OBJ layer is.
namespace gba::blend {

enum class Op : uint8_t { None, Alpha, Brighten, Darken };

constexpr unsigned kObjLayer = 4;

// True when the top pixel's result may depend on the candidate beneath it.
constexpr bool needs_second(unsigned effect, bool target1, bool semi) {
    return semi || (target1 && effect == 1);
}

constexpr Op select(unsigned effect, bool target1, bool semi, bool second_target2) {
    if (semi && second_target2) return Op::Alpha;
    if (!target1) return Op::None;
    switch (effect) {
    case 1: return second_target2 ? Op::Alpha : Op::None;
    case 2: return Op::Brighten;
    case 3: return Op::Darken;
    default: return Op::None;
    }
}

// Keep the two frontmost candidates (lower key = front), merging OBJ pixels
// into the single OBJ layer the hardware composes. P needs key and layer.
template <class P>
constexpr void insert(P& top, P& second, const P& candidate) {
    if (candidate.layer == kObjLayer && top.layer == kObjLayer) {
        if (candidate.key < top.key) top = candidate;
        return;
    }
    if (candidate.key < top.key) {
        second = top;
        top = candidate;
    } else if (candidate.key < second.key) {
        second = candidate;
    }
}

}  // namespace gba::blend
