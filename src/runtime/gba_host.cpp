// SPDX-License-Identifier: MIT
#include "gba_host.h"
#include "joyboot.h"
#include "runtime_arm.h"
#include "../gba/sha1.h"
#include <vector>
#include "multiplayer_session.h"
#include "hd_gpu_renderer.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <SDL.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
using namespace gbarecomp;
void check(bool success) {
    if (!success) throw std::runtime_error(SDL_GetError());
}
struct Screen {
    SDL_Window* window{};
    SDL_Renderer* renderer{};
    SDL_Texture* activation{};
    HdGpuRenderer gpu;
    std::uint64_t last_frame{};
    SDL_AudioStream* stream{};
    unsigned rate{};
    unsigned presents{};
    unsigned player{};
    std::filesystem::path capture;
    ~Screen() {
        if (stream) SDL_FreeAudioStream(stream);
        gpu.reset();
        if (activation) SDL_DestroyTexture(activation);
        if (renderer) SDL_DestroyRenderer(renderer);
        if (window) SDL_DestroyWindow(window);
    }
    void arrange(unsigned port, unsigned count, std::istream* saved=nullptr) {
        SDL_Rect area{};
        check(SDL_GetDisplayUsableBounds(0,&area)==0);
        int top=0,left=0,bottom=0,right=0;
        if (SDL_GetWindowBordersSize(window,&top,&left,&bottom,&right)<0)
            top=bottom=left=right=32;
        const int cell=area.w/int(count);
        int w=std::clamp(cell-left-right-8,120,480);
        int h=2*w/3;
        int x=area.x+port*cell+left+4, y=area.y+area.h-bottom-h-4;
        int sx,sy,sw,sh;
        if (saved && *saved>>sx>>sy>>sw>>sh && sw>=120 && sh>=80) {
            for (int i=0; i<SDL_GetNumVideoDisplays(); ++i) {
                SDL_Rect d{};
                const SDL_Point point{sx,sy};
                if (SDL_GetDisplayUsableBounds(i,&d)==0 && SDL_PointInRect(&point,&d)) {
                    area=d; x=sx; y=sy; w=sw; h=sh; break;
                }
            }
        }
        w=std::min(w,area.w-left-right);
        h=std::min(h,area.h-top-bottom);
        x=std::clamp(x,area.x+left,area.x+area.w-right-w);
        y=std::clamp(y,area.y+top,area.y+area.h-bottom-h);
        SDL_SetWindowSize(window,w,h);
        SDL_SetWindowPosition(window,x,y);
    }
    void open(unsigned port, unsigned count, std::istream* saved) {
        SDL_Rect bounds;
        check(SDL_GetDisplayUsableBounds(0, &bounds)==0);
        const int width = std::min(480, std::max(160, bounds.w/int(count)-24));
        const int height = width*2/3;
        player = port + 1;
        if (const char* dir = std::getenv("GBARECOMP_HANDHELD_CAPTURE_DIR"); dir && *dir)
            capture = std::filesystem::u8path(dir);
        const auto name = "Game Boy Advance - Player " + std::to_string(player);
        window = SDL_CreateWindow(name.c_str(), bounds.x + 12 + port*(width+24),
            bounds.y+bounds.h-height-24, width, height,
            SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
        check(window);
        arrange(port,count,saved);
        renderer = SDL_CreateRenderer(window,-1,SDL_RENDERER_ACCELERATED | SDL_RENDERER_TARGETTEXTURE);
        check(renderer);
        activation = SDL_CreateTexture(renderer,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_TARGET,1,1);
        check(activation && gpu.initialize(renderer,activation));
        check(SDL_RenderSetLogicalSize(renderer,240,160)==0);
    }
    void draw(gba::GbaPpu& ppu) {
        if (!window || last_frame == ppu.native_draw_frames()) return;
        const auto frame = ppu.native_draw_frame();
        if (!frame) return;
        check(SDL_GL_BindTexture(activation,nullptr,nullptr)==0);
        SDL_GL_UnbindTexture(activation);
        check(gpu.render_native(*frame,nullptr));
        auto* texture = gpu.native_display(nullptr);
        check(texture && SDL_RenderClear(renderer)==0 &&
              SDL_RenderCopy(renderer,texture,nullptr,nullptr)==0);
        // Optional, bounded evidence from the actual window backbuffer.
        ++presents;
        if (!capture.empty() && (presents == 240 || presents == 900)) {
            int w=0,h=0;
            if (SDL_GetRendererOutputSize(renderer,&w,&h)==0 && w>0 && w<=8192 && h>0 && h<=8192) {
                std::vector<uint8_t> rgb(size_t(w)*h*3);
                if (!SDL_RenderReadPixels(renderer,nullptr,SDL_PIXELFORMAT_RGB24,rgb.data(),w*3)) {
                    std::ofstream out(capture/("gba-"+std::to_string(player)+"-"+std::to_string(presents)+".ppm"),std::ios::binary);
                    out<<"P6\n"<<w<<" "<<h<<"\n255\n";
                    out.write(reinterpret_cast<const char*>(rgb.data()),rgb.size());
                }
            }
            std::fprintf(stderr,"[handheld] player=%u id=%u flags=%x size=%dx%d presents=%u\n",
                         player,SDL_GetWindowID(window),SDL_GetWindowFlags(window),w,h,presents);
        }
        SDL_RenderPresent(renderer);
        last_frame = ppu.native_draw_frames();
    }
    void mix(gba::GbaAudio& audio, std::array<int,4096>& mix, int& length) {
        std::int16_t samples[4096];
        unsigned hz = 0;
        while (auto frames=audio.drain_stereo_sample_block(samples,2048,hz)) {
            if (!hz) continue;
            if (rate != hz) {
                if (stream) SDL_FreeAudioStream(stream);
                stream=SDL_NewAudioStream(AUDIO_S16SYS,2,hz,AUDIO_S16SYS,2,48000);
                check(stream);
                rate=hz;
            }
            check(SDL_AudioStreamPut(stream,samples,int(frames*4))==0);
        }
        if (!stream) return;
        const int bytes=SDL_AudioStreamGet(stream,samples,sizeof samples);
        check(bytes>=0);
        length=std::max(length,bytes/2);
        for (int i=0;i<bytes/2;++i) mix[i]+=samples[i];
    }
};
struct Port {
    std::unique_ptr<GbaMultiplayerSession> session;
    JoyBoot boot;
    Screen screen;
    std::uint64_t start{}, transfers{};
    unsigned command{}, failures{};
    void advance(std::uint64_t now) {
        if (!boot.running()) return;
        if (now < start) throw std::logic_error("handheld clock reversed");
        session->run_until(now-start);
    }
};
}
struct GbaHost {
    unsigned count{};
    SDL_AudioDeviceID audio{};
    bool video{};
#ifdef _WIN32
    bool registered{};
#endif
    std::filesystem::path layout;
    std::array<std::unique_ptr<Port>,4> ports;
    ~GbaHost() {
        if (audio) SDL_CloseAudioDevice(audio);
        for (auto& p : ports) p.reset();
        if (video) SDL_QuitSubSystem(SDL_INIT_VIDEO|SDL_INIT_AUDIO);
#ifdef _WIN32
        if (registered) SDL_UnregisterApp();
#endif
    }
};
extern "C" GbaHost* gba_host_create(unsigned count, const char* identity, bool hidden, bool muted) try {
    if (!count || count>4 || !identity || !*identity) return nullptr;
    const char* path=std::getenv("GCNLLR_HANDHELD_PROGRAM");
    if (!path) throw std::runtime_error("Missing original multiboot input");
    std::ifstream source(std::filesystem::u8path(path),std::ios::binary|std::ios::ate);
    const std::streamoff length=source.tellg();
    if (length<=0 || length>0x40000) throw std::runtime_error("Invalid multiboot input size");
    std::vector<uint8_t> image(static_cast<size_t>(length));
    source.seekg(0);
    if (!source.read(reinterpret_cast<char*>(image.data()),length))
        throw std::runtime_error("Incomplete multiboot input");
    auto digest=gba::sha1(image.data(),image.size()).hex();
    if (digest!=GBARECOMP_PROGRAM_SHA1 ||
        !runtime_bind_multiboot_image(image.data(),uint32_t(image.size()),digest.c_str()))
        throw std::runtime_error("Multiboot program does not match compiled code");
    auto host=std::make_unique<GbaHost>();
    host->count=count;
    if (!hidden) {
        SDL_SetMainReady();
#ifdef _WIN32
        // The embedding process can already have an SDL3 window class.
        // Keep SDL2's window procedure and OpenGL device contexts separate.
        check(SDL_RegisterApp("GBArecomp_Handheld",CS_BYTEALIGNCLIENT|CS_OWNDC,nullptr)==0);
        host->registered=true;
#endif
        SDL_SetHint(SDL_HINT_RENDER_DRIVER,"opengl");
        check(SDL_InitSubSystem(SDL_INIT_VIDEO|SDL_INIT_AUDIO)==0);
        host->video=true;
    }
    if (!hidden && !muted) {
        SDL_AudioSpec spec{};
        spec.freq=48000; spec.format=AUDIO_S16SYS; spec.channels=2; spec.samples=1024;
        host->audio=SDL_OpenAudioDevice(nullptr,0,&spec,nullptr,0);
        check(host->audio!=0);
        SDL_PauseAudioDevice(host->audio,0);
    }
    std::ifstream layout;
    if (!hidden) {
        if (const char* file=std::getenv("GCNLLR_HANDHELD_LAYOUT")) {
            host->layout=std::filesystem::u8path(file);
            layout.open(host->layout);
        }
    }
    for (unsigned i=0;i<count;++i) {
        GbaSessionConfig config;
        config.machines.push_back({i,identity,{},GbaBootSource::Multiboot});
        config.input_machines.push_back(i);
        auto& p=host->ports[i];
        p=std::make_unique<Port>();
        p->session=std::make_unique<GbaMultiplayerSession>(std::move(config));
        // Match the multiplayer runner. The Joy Bus timestamp passed to
        // run_until remains a hard stop even within a native slice.
        p->session->set_native_slices(true);
        // Hidden sessions still produce native frames. Only the window
        // and audio output are optional.
        p->session->machine(i).ppu.set_native_draw_enabled(true);
        if (!hidden) p->screen.open(i,count,&layout);
    }
    return host.release();
} catch(const std::exception& e) {
    std::fprintf(stderr,"Handheld startup failed: %s\n",e.what());
    return nullptr;
}

extern "C" int gba_host_transfer(GbaHost* host, unsigned port, std::uint64_t now,
                                  std::uint8_t* buffer, unsigned tx, unsigned rx) try {
    if (!host || port>=host->count) return 0;
    auto& p=*host->ports[port];
    p.advance(now);
    const bool booting=!p.boot.running();
    ++p.transfers;
    p.command=buffer && tx ? buffer[0] : 0;
    const bool ok=p.boot.transfer(p.session->machine(port),buffer,tx,rx);
    if (!ok) ++p.failures;
    if (booting && p.boot.running()) p.start=now;
    return ok ? 1 : 0;
} catch(const std::exception& e) {
    std::fprintf(stderr,"Handheld %u transfer failed: %s\n",port+1,e.what());
    return -1;
}

extern "C" int gba_host_update(GbaHost* host, std::uint64_t now, const std::uint16_t* keys) try {
    if (!host || !keys) return -1;
    if (host->video) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type==SDL_KEYDOWN && event.key.keysym.sym==SDLK_HOME &&
                (event.key.keysym.mod&KMOD_CTRL) && !event.key.repeat) {
                for (unsigned i=0;i<host->count;++i)
                    host->ports[i]->screen.arrange(i,host->count);
            }
            if (event.type==SDL_QUIT || (event.type==SDL_WINDOWEVENT &&
                event.window.event==SDL_WINDOWEVENT_CLOSE)) return false;
        }
    }
    int length=0;
    std::array<int,4096> mix{};
    for (unsigned i=0;i<host->count;++i) {
        auto& p=*host->ports[i];
        p.advance(now);
        auto& m=p.session->machine(i);
        m.bus.io().set_keyinput(~keys[i] & 0x3ff);
        p.screen.draw(m.ppu);
        if (host->audio) p.screen.mix(m.bus.audio(),mix,length);
        else p.session->discard_audio_output();
    }
    if (length && SDL_GetQueuedAudioSize(host->audio)<48000*4/10) {
        std::int16_t samples[4096];
        for (int i=0;i<length;++i) samples[i]=std::int16_t(mix[i]/int(host->count));
        check(SDL_QueueAudio(host->audio,samples,length*2)==0);
    }
    return true;
} catch(const std::exception& e) {
    std::fprintf(stderr,"Handheld update failed: %s\n",e.what());
    return -1;
}
extern "C" bool gba_host_status(GbaHost* host, unsigned port, GbaHostStatus* out) {
    if (!host || !out || port>=host->count) return false;
    auto& p=*host->ports[port];
    auto& m=p.session->machine(port);
    *out={m.ppu.frame_count(),p.transfers,p.boot.phase(),p.boot.received(),m.execution.cpu.R[15],
          unsigned(~m.bus.io().composed_keyinput() & 0x3ff),p.command,p.failures};
    return true;
}
extern "C" void gba_host_destroy(GbaHost* host) {
    if (!host) return;
    if (!host->layout.empty()) {
        std::ofstream file(host->layout);
        for (const auto& p : host->ports) if (p && p->screen.window) {
            int x,y,w,h;
            SDL_GetWindowPosition(p->screen.window,&x,&y);
            SDL_GetWindowSize(p->screen.window,&w,&h);
            file << x << ' ' << y << ' ' << w << ' ' << h << '\n';
        }
    }
    delete host;
}
