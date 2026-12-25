#pragma once
#include "gba_ppu.h"

#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
#include "gba_native_draw_frame.h"
#include "hd_gpu_renderer.h"
#include <cstring>
#include <stdexcept>
#include <string>
#if defined(GBARECOMP_HAVE_SDL2)
#ifndef SDL_MAIN_HANDLED
#define SDL_MAIN_HANDLED
#endif
#include <SDL.h>
#endif

namespace test_gpu {
// Pixel tests use the same GPU consumer as the player, without audio, a
// launcher or any replacement rasterizer. One hidden context serves the test.
class Context {
    gbarecomp::HdGpuRenderer gpu_;
#if defined(GBARECOMP_HAVE_SDL2)
    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    SDL_Texture* activation_ = nullptr;
    bool video_ = false;
#endif
    void close() {
        gpu_.reset();
#if defined(GBARECOMP_HAVE_SDL2)
        if (activation_) SDL_DestroyTexture(activation_);
        if (renderer_) SDL_DestroyRenderer(renderer_);
        if (window_) SDL_DestroyWindow(window_);
        if (video_) SDL_QuitSubSystem(SDL_INIT_VIDEO);
        activation_=nullptr; renderer_=nullptr; window_=nullptr; video_=false;
#endif
    }
public:
    Context() {
#if defined(GBARECOMP_HAVE_SDL2)
        try {
            const auto require=[](bool ok,const char* what) {
                if (!ok) throw std::runtime_error(std::string(what)+": "+SDL_GetError());
            };
            SDL_SetMainReady();
            require(SDL_InitSubSystem(SDL_INIT_VIDEO)==0,"PPU test video initialization");
            video_=true;
            window_=SDL_CreateWindow("GBA hidden PPU fixture",0,0,240,160,SDL_WINDOW_HIDDEN);
            require(window_!=nullptr,"PPU test window");
            int driver=-1;
            for (int i=0;i<SDL_GetNumRenderDrivers();++i) {
                SDL_RendererInfo info{};
                if (SDL_GetRenderDriverInfo(i,&info)==0 && info.name &&
                    std::strcmp(info.name,"opengl")==0) driver=i;
            }
            require(driver>=0,"PPU test OpenGL renderer");
            renderer_=SDL_CreateRenderer(window_,driver,SDL_RENDERER_ACCELERATED|SDL_RENDERER_TARGETTEXTURE);
            require(renderer_!=nullptr,"PPU test renderer");
            activation_=SDL_CreateTexture(renderer_,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STREAMING,240,160);
            require(activation_!=nullptr,"PPU test activation texture");
            require(gpu_.initialize(renderer_,activation_),"PPU test native GPU initialization");
        } catch (...) { close(); throw; }
#else
        throw std::runtime_error("PPU pixel tests require an SDL GPU context");
#endif
    }
    ~Context() { close(); }
    auto stats() const { return gpu_.native_stats(); }
    bool read(const std::shared_ptr<const gba::GbaNativeDrawFrame>& frame,
              std::vector<uint8_t>& rgb,unsigned scale) {
        return frame && gpu_.render_native(*frame,nullptr,scale) && gpu_.readback_native(rgb);
    }
};
inline Context& context() { static Context instance; return instance; }
struct Ppu : gba::GbaPpu {
    Ppu() {
        auto& gpu=context();
        set_native_draw_enabled(true,[&gpu](const auto& frame,auto& rgb) {
            return gpu.read(frame,rgb,1);
        });
    }
};
inline std::vector<uint8_t> scaled_pixels(const gba::GbaPpu& ppu) {
    std::vector<uint8_t> rgb;
    if (!context().read(ppu.native_draw_frame(),rgb,0))
        throw std::runtime_error("PPU test scaled GPU readback failed");
    return rgb;
}
} // namespace test_gpu
#else
namespace test_gpu { using Ppu=gba::GbaPpu; }
#endif
