// SPDX-License-Identifier: MIT
#include "gba_host.h"
#include "joyboot.h"
#include "native_program.h"
#include "multiboot_client.h"
#ifdef GBARECOMP_ALTERNATE_SHA1
extern "C" const RuntimeNativeProgram alt_kNativeProgram;
#endif
#ifndef GBARECOMP_LINK_CODE
#define GBARECOMP_LINK_CODE 0x65366347u  // original single-download cartridge profile
#endif
#include "runtime_arm.h"
#include "../gba/sha1.h"
#include "../armv4t/runtime_stats.h"
#include <vector>
#include "multiplayer_session.h"
#include "hd_gpu_renderer.h"
#include "view_config.h"
#include <string_view>
#include <charconv>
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
#include <iterator>
#include <fstream>
#include <stdexcept>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "reader_panel.h"
namespace {
using namespace gbarecomp;
#if defined(GBARECOMP_EREADER)
constexpr bool reader = true;
#else
constexpr bool reader = false;
#endif

void check(bool success) {
    if (!success) throw std::runtime_error(SDL_GetError());
}
struct Picture {
    std::shared_ptr<const gba::GbaNativeDrawFrame> frame;
    std::uint64_t number{};
    MarginScene scene{};
};
using Pictures = std::array<Picture,4>;
struct Screen {
    ReaderPanel* panel{};
    bool hidden{};
#if GBARECOMP_HOST_REVIEW
    std::atomic_int* request{};
    uint8_t* snapshot{};
#endif
    SDL_Window* window{};
    SDL_Renderer* renderer{};
    SDL_Texture* activation{};
    HdGpuRenderer gpu;
    std::uint64_t last_frame{};
    unsigned presents{};
    unsigned player{};
    // 0 follows the drawable. A negative value uses original geometry.
    int ratio = -1;
    std::filesystem::path capture;
    unsigned capture_frame{};
    unsigned scale=1, generated=0;
    Picture previous;
    bool interpolate=false;
    ~Screen() {
        if (panel && !hidden) panel->close();
        if (activation && SDL_GL_BindTexture(activation,nullptr,nullptr)==0)
            SDL_GL_UnbindTexture(activation);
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
    void open(unsigned port, unsigned slot, unsigned count, std::istream* saved) {
        SDL_Rect bounds;
        check(SDL_GetDisplayUsableBounds(0, &bounds)==0);
        const int width = std::min(480, std::max(160, bounds.w/int(count)-24));
        const int height = width*2/3;
        player = port + 1;
        if (const char* v=std::getenv("GBARECOMP_HANDHELD_SCALE")) {
            if (v[0]<'1' || v[0]>'4' || v[1]) throw std::invalid_argument("Invalid GBA scale");
            scale=unsigned(v[0]-'0');
        }
        if (const char* v=std::getenv("GBARECOMP_HANDHELD_INTERPOLATION")) {
            interpolate=std::string_view(v)=="120";
            if (!interpolate && std::string_view(v)!="0") throw std::invalid_argument("Invalid GBA frame rate");
        }
        if (const char* value=std::getenv("GBARECOMP_HANDHELD_ASPECT")) {
            const std::string_view aspect(value);
            if (aspect=="fit") ratio=0;
            else if (aspect=="16:9") ratio=16;
            else if (aspect=="21:9") ratio=21;
            else if (aspect=="32:9") ratio=32;
            else if (aspect!="off") throw std::invalid_argument("Invalid handheld aspect");
        }
        if (const char* dir = std::getenv("GBARECOMP_HANDHELD_CAPTURE_DIR"); dir && *dir)
            capture = std::filesystem::u8path(dir);
        if (!capture.empty()) {
            if (const char* value=std::getenv("GBARECOMP_HANDHELD_CAPTURE_FRAME")) {
                const auto* end=value+std::string_view(value).size();
                const auto parsed=std::from_chars(value,end,capture_frame);
                if (parsed.ec!=std::errc{} || parsed.ptr!=end)
                    throw std::invalid_argument("Invalid handheld capture frame");
            }
        }
        const auto name = panel ? std::string("e-Reader") : "Game Boy Advance - Player " + std::to_string(player);
        window = SDL_CreateWindow(name.c_str(), bounds.x + 12 + slot*(width+24),
            bounds.y+bounds.h-height-24, width, height,
            SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (hidden?SDL_WINDOW_HIDDEN:0));
        check(window);
        if (panel && !hidden) panel->open(window);
        if (!hidden) arrange(slot,count,saved);
        else SDL_SetWindowSize(window,240,160);
        renderer = SDL_CreateRenderer(window,-1,SDL_RENDERER_ACCELERATED | SDL_RENDERER_TARGETTEXTURE);
        check(renderer);
        activation = SDL_CreateTexture(renderer,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_TARGET,1,1);
        check(activation && gpu.initialize(renderer,activation));
        check(SDL_SetRenderDrawColor(renderer,0,0,0,255)==0);
    }
    bool between(const Picture& picture) const {
        return interpolate && previous.frame && picture.frame && picture.number==previous.number+1;
    }
    void draw(const Picture& picture,bool midpoint) {
        if (midpoint && !between(picture)) return;
        if (panel && !hidden) panel->refresh(window);
        if (!window || last_frame == picture.number) return;
        const auto& frame = picture.frame;
        if (!frame) return;
        check(SDL_GL_BindTexture(activation,nullptr,nullptr)==0);
        SDL_GL_UnbindTexture(activation);
        int dw=0,dh=0;
        check(SDL_GetRendererOutputSize(renderer,&dw,&dh)==0);
        const int aw=ratio>0 ? ratio : ratio<0 ? 3 : dw;
        const int ah=ratio>0 ? 9 : ratio<0 ? 2 : dh;
        constexpr unsigned limit=gba::GbaPpu::kMaxRenderWidth;
        const unsigned logical=resize_driven_view_width(aw,ah,limit,limit);
#if defined(GBARECOMP_HUD_BACKGROUND) && defined(GBARECOMP_HUD_ROWS)
        constexpr unsigned layer=GBARECOMP_HUD_BACKGROUND, rows=GBARECOMP_HUD_ROWS;
        static_assert(layer<4 && rows>0 && rows<=160);
#else
        constexpr unsigned layer=4, rows=0;
#endif
#ifdef GBARECOMP_CAMERA_MASK
        constexpr unsigned world=GBARECOMP_CAMERA_MASK;
#else
        constexpr unsigned world=0;
#endif
        auto* texture=gpu.render_native(*frame,nullptr,scale,logical,layer,rows,world,
                                         midpoint ? previous.frame.get() : nullptr, &picture.scene);
        check(texture && SDL_RenderClear(renderer)==0);
        if (dw>0 && dh>0) {
            const double aspect=std::clamp(double(aw)/ah,1.5,double(limit)/160);
            const int whole=panel ? std::min(dw/240,dh/160) : 0;
            const int w=whole ? whole*240 : std::min(dw,int(dh*aspect+0.5));
            const int h=whole ? whole*160 : std::min(dh,int(dw/aspect+0.5));
            const SDL_Rect destination{(dw-w)/2,(dh-h)/2,w,h};
            if (scale>1)
                check(SDL_SetTextureScaleMode(texture,SDL_ScaleModeLinear)==0);
            check(SDL_RenderCopy(renderer,texture,nullptr,&destination)==0);
        }
        // Optional, bounded evidence from the actual window backbuffer.
        ++presents;
        if (midpoint) ++generated;
        // For a requested interpolation sample keep the adjacent native
        // frames as well. This distinguishes motion from duplicate presents.
        const bool adjacent=interpolate && capture_frame &&
            (presents==capture_frame-1 || presents-1==capture_frame);
        if (!capture.empty() && (presents == 240 || presents == 900 || presents == capture_frame || adjacent)) {
            int w=0,h=0;
            if (SDL_GetRendererOutputSize(renderer,&w,&h)==0 && w>0 && w<=8192 && h>0 && h<=8192) {
                std::vector<uint8_t> rgb(size_t(w)*h*3);
                if (!SDL_RenderReadPixels(renderer,nullptr,SDL_PIXELFORMAT_RGB24,rgb.data(),w*3)) {
                    std::ofstream out(capture/("gba-"+std::to_string(player)+"-"+std::to_string(presents)+".ppm"),std::ios::binary);
                    out<<"P6\n"<<w<<" "<<h<<"\n255\n";
                    out.write(reinterpret_cast<const char*>(rgb.data()),rgb.size());
                }
            }
            std::fprintf(stderr,"[handheld] player=%u id=%u flags=%x size=%dx%d view=%ux160 presents=%u scale=%u generated=%u\n",
                         player,SDL_GetWindowID(window),SDL_GetWindowFlags(window),w,h,logical,presents,scale,generated);
        }
#if GBARECOMP_HOST_REVIEW
        if (request && *request==1 && dw==240 && dh==160 &&
            !SDL_RenderReadPixels(renderer,nullptr,SDL_PIXELFORMAT_RGB24,snapshot,240*3))
            *request=2;
#endif
        if (panel && !hidden) panel->draw(renderer);
        SDL_RenderPresent(renderer);
        if (!midpoint) {
            last_frame = picture.number;
            if (interpolate) previous=picture;
        }
    }
};
struct Mixer {
    SDL_AudioStream* stream{};
    unsigned rate{};
    ~Mixer() { if (stream) SDL_FreeAudioStream(stream); }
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
    std::vector<uint8_t> cartridge;
    MultibootClient client, secondary;
    uint32_t stream_offset{};
    std::filesystem::path backup;
    void save_flash() {
        if (backup.empty() || !session) return;
        auto& save=session->input_machine(0).bus.save();
        if (!save.dirty()) return;
        auto bytes=save.flash_bytes();
        auto tmp=backup;
        tmp+=".tmp";
        std::ofstream out(tmp,std::ios::binary|std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
        out.close();
        if (!out) throw std::runtime_error("Could not save GBA flash");
        std::filesystem::rename(tmp,backup);
        save.clear_dirty();
    }
    ~Port() {
        try { save_flash(); }
        catch (const std::exception& error) { std::fprintf(stderr,"[handheld] %s\n",error.what()); }
    }
    std::unique_ptr<GbaMultiplayerSession> session;
    JoyBoot boot;
    MarginScene pending_scene{}, scene{};
    Mixer mixer;
    std::uint64_t start{}, transfers{};
    unsigned command{}, failures{}, overruns{};
    std::array<std::uint64_t,GBA_HOST_TRANSFER_REASONS> failure_reasons{};
    void boot_receiver(GbaMachineDescriptor machine) {
        const auto id=machine.id;
        session=std::make_unique<GbaMultiplayerSession>(GbaSessionConfig{{std::move(machine)},{},{id}});
        session->set_native_slices(true);
        session->machine(id).ppu.set_native_draw_enabled(true);
        boot=JoyBoot{};
        if (!cartridge.empty()) {
            auto& m=session->machine(id);
            m.bus.set_rom(cartridge.data(),cartridge.size());
            auto& save=m.bus.save();
            save.configure_flash(128*1024);
            if (std::filesystem::exists(backup)) {
                std::ifstream in(backup,std::ios::binary);
                std::vector<uint8_t> bytes(save.flash_size());
                if (!in.read(reinterpret_cast<char*>(bytes.data()),bytes.size()) ||
                    in.peek()!=EOF || !save.load_flash_bytes(bytes.data(),bytes.size()))
                    throw std::runtime_error("Unreadable GBA backup");
            }
            if (client) {
                const auto& bytes = runtime_multiboot_image(client);
                JoyBoot::Client other{};
                if (secondary) {
                    const auto& second=runtime_multiboot_image(secondary);
                    other={second.data(),uint32_t(second.size())};
                }
                boot.wait_cartridge({bytes.data(),uint32_t(bytes.size())},
                                    GBARECOMP_LINK_CODE,other,stream_offset);
            } else {
                m.bus.attach_ereader();
                boot.start_cartridge(m);
            }
        }
        pending_scene.count=scene.count=0;
        if (mixer.stream) SDL_AudioStreamClear(mixer.stream);
    }
    void advance(std::uint64_t now) {
        if (!boot.running()) return;
        if (now < start) throw std::logic_error("handheld clock reversed");
        try {
            if (client) runtime_select_multiboot_client(boot.secondary_selected() ? secondary : client);
            session->run_until(now-start);
        } catch (const JoyBoot::HardReset&) {
            std::fprintf(stderr,"[handheld] multiboot hard reset after %llu transfers\n",
                         static_cast<unsigned long long>(transfers));
            save_flash();
            boot_receiver(session->input_machine(0).descriptor);
            if (!cartridge.empty()) start=now;
        }
    }
};
}
struct GbaHost {
    ReaderPanel panel;
    bool hidden{};
#if GBARECOMP_HOST_REVIEW
    std::atomic_int request{};
    std::array<uint8_t,240*160*3> snapshot{};
#endif
    unsigned count{}; // port range, including holes
    unsigned active_count{};
    // This filters presentation only. Every port still receives its own
    // keys and executes to every shared JoyBus deadline.
    int visible_port = -1;
    bool visible(unsigned port) const {
        return port < count && ports[port] && (visible_port < 0 || unsigned(visible_port)==port);
    }
    unsigned window_count() const { return visible_port < 0 ? active_count : 1; }
    GbaHostStageFn observer{};
    void* observer_user{};
    void stage(unsigned value) const { if (observer) observer(observer_user,value); }
    SDL_AudioDeviceID audio{};
    std::array<std::unique_ptr<Port>,4> ports;
    // Only the video owner touches SDL windows, GL or renderers. The host
    // exchanges immutable snapshots and completed counters under the lock.
    struct Stats { unsigned presents{}; HdGpuRenderer::NativeStats gl{}; };
    std::array<Stats,4> stats{};
    std::uint64_t presenter_ns{};
    std::mutex lock;
    std::array<std::unique_ptr<Screen>,4> screens;
    std::filesystem::path layout;
    bool video{},initialized{},ready{},closed{};
#ifdef _WIN32
    bool registered{},queued{},stopping{};
    Pictures pending;
    std::condition_variable changed;
    std::thread worker;
    std::exception_ptr failure;
#endif

    void open_windows() {
        SDL_SetMainReady();
#ifdef _WIN32
        // The embedding process can already have an SDL3 window class.
        check(SDL_RegisterApp("GBArecomp_Handheld",CS_BYTEALIGNCLIENT|CS_OWNDC,nullptr)==0);
        registered=true;
#endif
        SDL_SetHint(SDL_HINT_RENDER_DRIVER,"opengl");
        check(SDL_InitSubSystem(SDL_INIT_VIDEO)==0);
        initialized=true;
        std::ifstream saved;
        if (!hidden && !layout.empty()) saved.open(layout);
        unsigned slot=0;
        for (unsigned i=0;i<count;++i) {
            if (!visible(i)) continue;
            screens[i]=std::make_unique<Screen>();
            screens[i]->hidden=hidden;
            if (reader) screens[i]->panel=&panel;
#if GBARECOMP_HOST_REVIEW
            if (reader && hidden) {
                screens[i]->request=&request;
                screens[i]->snapshot=snapshot.data();
            }
#endif
            screens[i]->open(i,slot++,window_count(),&saved);
        }
    }
    void close_windows() {
        if (ready && !layout.empty()) {
            std::ofstream file(layout);
            for (const auto& screen : screens) if (screen && screen->window) {
                int x,y,w,h;
                SDL_GetWindowPosition(screen->window,&x,&y);
                SDL_GetWindowSize(screen->window,&w,&h);
                file << x << ' ' << y << ' ' << w << ' ' << h << '\n';
            }
        }
        for (auto& screen : screens) screen.reset();
        if (initialized) SDL_QuitSubSystem(SDL_INIT_VIDEO);
#ifdef _WIN32
        if (registered) SDL_UnregisterApp();
#endif
    }
    bool events() {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (reader && !hidden) panel.events(e);
            if (e.type==SDL_KEYDOWN && e.key.keysym.sym==SDLK_HOME &&
                (e.key.keysym.mod&KMOD_CTRL) && !e.key.repeat) {
                unsigned slot=0;
                for (auto& screen : screens) if (screen)
                    screen->arrange(slot++,window_count());
            }
            if (e.type==SDL_QUIT || (e.type==SDL_WINDOWEVENT &&
                e.window.event==SDL_WINDOWEVENT_CLOSE)) return false;
        }
        return true;
    }
    void present(const Pictures& pictures) {
        const auto begin=std::chrono::steady_clock::now();
        // Advance all visible windows together. The previous snapshot is
        // immutable, and an extra presentation never advances JoyBus or audio.
        bool inserted=false;
        for (unsigned i=0;i<count;++i) {
            if (!screens[i] || !screens[i]->between(pictures[i])) continue;
            screens[i]->draw(pictures[i],true);
            inserted=true;
        }
        if (inserted) {
            const auto deadline=begin+std::chrono::microseconds(8333);
#ifdef _WIN32
            std::unique_lock guard(lock);
            changed.wait_until(guard,deadline,[&]{return queued || stopping;});
#else
            std::this_thread::sleep_until(deadline);
#endif
        }
        std::array<Stats,4> completed{};
        for (unsigned i=0;i<count;++i) {
            if (!screens[i]) continue;
            screens[i]->draw(pictures[i],false);
            completed[i]={screens[i]->presents,screens[i]->gpu.native_stats()};
        }
        std::lock_guard guard(lock);
        stats=completed;
        presenter_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-begin).count();
    }
#ifdef _WIN32
    void run_video() noexcept {
        try {
            open_windows();
            {
                std::lock_guard guard(lock);
                ready=true;
                changed.notify_all();
            }
            while (events()) {
                Pictures current;
                {
                    std::unique_lock guard(lock);
                    // Keep pumping the Win32 queue during a paused simulation.
                    changed.wait_for(guard,std::chrono::milliseconds(12),[&]{return queued || stopping;});
                    if (!queued) {
                        if (stopping) break;
                        continue;
                    }
                    current=std::move(pending);
                    queued=false;
                    changed.notify_all();
                }
                present(current);
            }
        } catch (...) {
            std::lock_guard guard(lock);
            failure=std::current_exception();
        }
        {
            std::lock_guard guard(lock);
            closed=true;
            changed.notify_all();
        }
        close_windows();
    }
#endif
    bool pending_output{}, sound{};
    void start_output() {
        pending_output=false;
        if (sound) {
            SDL_SetMainReady();
            check(SDL_InitSubSystem(SDL_INIT_AUDIO)==0);
            audio_initialized=true;
            SDL_AudioSpec spec{};
            spec.freq=48000; spec.format=AUDIO_S16SYS; spec.channels=2; spec.samples=1024;
            audio=SDL_OpenAudioDevice(nullptr,0,&spec,nullptr,0);
            check(audio!=0);
            SDL_PauseAudioDevice(audio,0);
        }
        start_video();
    }
    void start_video() {
        video=true;
        SDL_SetMainReady();
        if (const char* file=std::getenv("GCNLLR_HANDHELD_LAYOUT"); file && !hidden)
            layout=std::filesystem::u8path(file);
#ifdef _WIN32
        worker=std::thread(&GbaHost::run_video,this);
        std::unique_lock guard(lock);
        changed.wait(guard,[&]{return ready || closed;});
        if (failure) std::rethrow_exception(failure);
        if (closed) throw std::runtime_error("Handheld windows closed during startup");
#else
        // Platforms requiring window ownership on the main thread.
        open_windows();
        ready=true;
#endif
    }
    bool submit(Pictures pictures) {
#ifdef _WIN32
        // One in flight and one queued. Apply backpressure, never replace
        // an unpresented snapshot or stall the renderer on emulated state.
        std::unique_lock guard(lock);
        changed.wait(guard,[&]{return !queued || closed;});
        if (failure) std::rethrow_exception(failure);
        if (closed) return false;
        pending=std::move(pictures);
        queued=true;
        changed.notify_all();
#else
        if (!events()) return false;
        present(pictures);
#endif
        return true;
    }
    bool audio_initialized{};
    ~GbaHost() {
#ifdef _WIN32
        if (worker.joinable()) {
            {
                std::lock_guard guard(lock);
                stopping=true;
                changed.notify_all();
            }
            worker.join();
        }
#else
        if (video) close_windows();
#endif
        if (audio) SDL_CloseAudioDevice(audio);
        for (auto& p : ports) p.reset();
        if (audio_initialized) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
};
namespace {
// Reports GBA_HOST_STAGE_RETURN on every exit, including exceptions.
struct StageScope {
    const GbaHost* host;
    ~StageScope() { if (host) host->stage(GBA_HOST_STAGE_RETURN); }
};
std::uint16_t io16(const gba::GbaIo& io, unsigned offset) {
    return std::uint16_t(io.raw()[offset] | (io.raw()[offset+1] << 8));
}
std::uint8_t transfer_reason(const JoyBoot& boot) {
    using R = JoyBoot::Reject;
    switch (boot.last_reject()) {
    case R::None: return GBA_HOST_TRANSFER_OK;
    case R::Command: return GBA_HOST_TRANSFER_BOOT_PHASE;
    case R::LengthKey: return GBA_HOST_TRANSFER_BOOT_LENGTH;
    case R::Capacity: return GBA_HOST_TRANSFER_BOOT_CAPACITY;
    case R::Download: return GBA_HOST_TRANSFER_BOOT_DOWNLOAD;
    case R::Checksum: return GBA_HOST_TRANSFER_BOOT_CRC;
    case R::Joybus: break;
    }
    switch (boot.last_joybus_reject()) {
    case gba::JoybusReject::NoBuffer: return GBA_HOST_TRANSFER_NO_BUFFER;
    case gba::JoybusReject::NotJoyMode: return GBA_HOST_TRANSFER_NOT_JOY_MODE;
    case gba::JoybusReject::SerialDevice: return GBA_HOST_TRANSFER_SERIAL_DEVICE;
    case gba::JoybusReject::Size: return GBA_HOST_TRANSFER_SIZE;
    case gba::JoybusReject::UnknownCommand: return GBA_HOST_TRANSFER_UNKNOWN_COMMAND;
    case gba::JoybusReject::None: break;
    }
    return GBA_HOST_TRANSFER_OTHER;
}
}
extern "C" uint32_t gba_host_abi_version(void) { return GBA_HOST_ABI_VERSION; }
extern "C" void gba_host_begin_objects(GbaHost* host,unsigned port) {
    if (host && port<host->count && host->ports[port]) host->ports[port]->pending_scene.count=0;
}
extern "C" void gba_host_add_object(GbaHost* host,unsigned port,int x,int y,unsigned bank,
                                    unsigned frame,unsigned parts,unsigned priority) {
    constexpr unsigned size=256*1024;
    if (!host || port>=host->count || !host->visible(port) || !host->video ||
        x<0 || x>=512 || y<0 || y>=512 || bank>size-6 || frame>32766 || priority>3) return;
    auto& p=*host->ports[port];
    auto& scene=p.pending_scene;
    if (!p.boot.running() || !parts || parts>std::size(scene.parts)-scene.count) return;
    const auto* bytes=p.session->machine(port).bus.ewram_ptr()+bank;
    auto half=[&](unsigned n) { return unsigned(bytes[n]) | (unsigned(bytes[n+1])<<8); };
    const unsigned index=2*(frame+1);
    if (index+4>size-bank || index+4>half(2)) return;
    const unsigned off=half(index);
    if (off<half(2) || off+6*parts>size-bank || half(index+2)!=off+6*parts) return;
    for (unsigned j=0;j<parts;j++) {
        const unsigned at=off+6*j, a=half(at), b=half(at+2), c=half(at+4);
        // Only regular, non-affine OBJ parts. Relative offsets are signed bytes.
        if ((a&0xf00) || (a>>14)==3) return;
        const int dx=int((b+128)&255)-128,dy=int((a+128)&255)-128;
        scene.parts[scene.count+j]={x+dx,y+dy,uint16_t(a&0xff00),uint16_t(b&0xfe00),
                                     uint16_t((c&~0xc00u)|(priority<<10))};
    }
    scene.count+=parts;
}
extern "C" void gba_host_end_objects(GbaHost* host,unsigned port) {
    if (host && port<host->count && host->ports[port]) {
        auto& p=*host->ports[port];
        p.scene=p.pending_scene;
    }
}
extern "C" void gba_host_set_stage_observer(GbaHost* host, GbaHostStageFn observer, void* user) {
    if (!host) return;
    host->observer = observer;
    host->observer_user = user;
}
extern "C" GbaHost* gba_host_create(unsigned count, const char* identity, bool hidden, bool muted) {
    return count && count<=4 ? gba_host_create_ports((1u<<count)-1,identity,hidden,muted) : nullptr;
}
static GbaHost* create_host(unsigned mask, const char* identity, bool hidden, bool muted, bool on_boot) try {
    if (!mask || mask>15 || !identity || !*identity) return nullptr;
    unsigned count=0;
    for (unsigned remaining=mask; remaining; remaining>>=1) ++count;
    const char* path=std::getenv("GCNLLR_HANDHELD_PROGRAM");
    if (!path) throw std::runtime_error("Missing original multiboot input");
    std::ifstream source(std::filesystem::u8path(path),std::ios::binary|std::ios::ate);
    const std::streamoff length=source.tellg();
    if (length<=0 || (reader ? length<0x800000 || length>0x840000 : length>0x40000)) throw std::runtime_error("Invalid multiboot input size");
    std::vector<uint8_t> image(static_cast<size_t>(length));
    source.seekg(0);
    if (!source.read(reinterpret_cast<char*>(image.data()),length))
        throw std::runtime_error("Incomplete multiboot input");
    auto digest=gba::sha1(image.data(),image.size()).hex();
    if (digest!=GBARECOMP_PROGRAM_SHA1)
        throw std::runtime_error("Multiboot program does not match compiled code");
    runtime_select_native_program(nullptr);
#ifdef GBARECOMP_ALTERNATE_SHA1
    MultibootClient primary, alternate;
#else
    if (!(reader ? runtime_bind_native_ram_image : runtime_bind_multiboot_image)(
            image.data(),uint32_t(image.size()),digest.c_str()))
        throw std::runtime_error("Invalid handheld program");
#endif
    auto host=std::make_unique<GbaHost>();
    host->count=count;
    if (const char* value=std::getenv("GBARECOMP_VISIBLE_PORT")) {
        if (value[0]<'0' || value[0]>'3' || value[1] || !(mask&(1u<<unsigned(value[0]-'0'))))
            throw std::invalid_argument("Invalid visible handheld port");
        host->visible_port=value[0]-'0';
    }
    for (unsigned i=0;i<count;++i) {
        if (!(mask&(1u<<i))) continue;
        ++host->active_count;
        auto& p=host->ports[i];
        p=std::make_unique<Port>();
#ifdef GBARECOMP_ALTERNATE_SHA1
        const auto key="GCNLLR_GAME_"+std::to_string(i+1);
        const auto* rom=std::getenv(key.c_str());
        const auto* save=std::getenv((key+"_SAVE").c_str());
#ifdef GBARECOMP_LINK_STREAM_OFFSET
        const auto* alt=std::getenv("GCNLLR_HANDHELD_SECONDARY");
        if (!alt) throw std::runtime_error("Missing second disc download");
#else
        const auto* alt=std::getenv((key+"_CLIENT").c_str());
#endif
        if (!rom || !save) throw std::invalid_argument("Missing GBA cartridge or save");
        auto read=[](const char* name,size_t limit) {
            std::ifstream file(std::filesystem::u8path(name),std::ios::binary|std::ios::ate);
            const auto length=file.tellg();
            if (length<=0 || size_t(length)>limit) throw std::runtime_error("Invalid GBA input");
            std::vector<uint8_t> contents(static_cast<size_t>(length));
            file.seekg(0);
            if (!file.read(reinterpret_cast<char*>(contents.data()),length))
                throw std::runtime_error("Incomplete GBA input");
            return contents;
        };
        p->cartridge=read(rom,1<<24);
        if (p->cartridge.size()!=1<<24) throw std::runtime_error("Invalid cartridge size");
        p->backup=std::filesystem::u8path(save);
        if (!std::filesystem::is_regular_file(p->backup)) throw std::runtime_error("Missing GBA backup");
        // Each cartridge retains its own bus and flash. Verify each supplied
        // client, then prepare the shared program and guard bytes once.
        if (alt) {
            auto bytes=read(alt,0x40000);
            const auto hash=gba::sha1(bytes.data(),bytes.size()).hex();
            if (hash!=GBARECOMP_ALTERNATE_SHA1 ||
                (alternate && bytes!=runtime_multiboot_image(alternate)))
                throw std::runtime_error("Incompatible cartridge link program");
            if (!alternate)
                alternate=runtime_prepare_multiboot_client(&alt_kNativeProgram,std::move(bytes),hash.c_str());
            if (!alternate) throw std::runtime_error("Invalid second link program");
#ifdef GBARECOMP_LINK_STREAM_OFFSET
            p->secondary=alternate;
            p->stream_offset=GBARECOMP_LINK_STREAM_OFFSET;
#else
            p->client=alternate;
#endif
        }
        if (!p->client) {
            if (!primary)
                primary=runtime_prepare_multiboot_client(nullptr,std::move(image),digest.c_str());
            p->client=primary;
        }
        if (!p->client) throw std::runtime_error("Invalid GBA link client");
        const auto hash=gba::sha1(p->cartridge.data(),p->cartridge.size()).hex();
        p->boot_receiver({i,identity,hash,GbaBootSource::Cartridge});
        on_boot=true;
#else
        if (reader) {
            if (mask!=(1u<<i)) throw std::invalid_argument("Expected a single reader");
            // Compilation may include the disc program as a separate RAM
            // template. Only the retail cartridge belongs on the bus.
            image.resize(0x800000);
            digest=gba::sha1(image.data(),image.size()).hex();
            p->cartridge=std::move(image);
            p->backup=std::filesystem::u8path(path).parent_path()/("reader-"+digest+".sav");
            p->boot_receiver({i,identity,digest,GbaBootSource::Cartridge});
        } else p->boot_receiver({i,identity,{},GbaBootSource::Multiboot});
#endif
    }
    host->sound=!muted;
    host->hidden=hidden;
#if GBARECOMP_HOST_REVIEW
    if (hidden && reader) host->start_video();
#endif
    if (reader) on_boot=false;
    host->pending_output=!hidden && on_boot;
    if (!hidden && !on_boot) host->start_output();
    return host.release();
} catch(const std::exception& e) {
    std::fprintf(stderr,"Handheld startup failed: %s\n",e.what());
    return nullptr;
}

extern "C" GbaHost* gba_host_create_ports(unsigned mask, const char* identity, bool hidden, bool muted) {
    return create_host(mask,identity,hidden,muted,false);
}
extern "C" GbaHost* gba_host_create_accessory(unsigned port, const char* identity, bool hidden, bool muted) {
    return port<4 ? create_host(1u<<port,identity,hidden,muted,true) : nullptr;
}

extern "C" int gba_host_transfer_begin(GbaHost* host, unsigned port, std::uint64_t now,
                                        std::uint8_t* buffer, unsigned tx, unsigned rx,
                                        std::uint32_t* finish, GbaHostTransfer* record) try {
    if (finish) *finish=0;
    if (!host || port>=host->count || !host->ports[port]) return 0;
    if (record && record->size!=sizeof(GbaHostTransfer)) {
        std::fprintf(stderr,"Handheld transfer record size %u does not match ABI %u (%zu)\n",
                     record->size,GBA_HOST_ABI_VERSION,sizeof(GbaHostTransfer));
        return -1;
    }
    StageScope scope{host};
    auto& p=*host->ports[port];
    host->stage(GBA_HOST_STAGE_ADVANCE);
    p.advance(now);
    host->stage(GBA_HOST_STAGE_PROTOCOL);
    auto& machine=p.session->machine(port);
    const auto& io=machine.bus.io();
    if (record) {
        const auto size=record->size;
        *record={};
        record->size=size;
        record->command=buffer && tx ? buffer[0] : 0;
        record->tx=std::uint8_t(std::min(tx,255u));
        record->rx=std::uint8_t(std::min(rx,255u));
        record->phase_before=std::uint8_t(p.boot.phase());
        record->rcnt_before=io16(io,0x134);
        record->joycnt_before=io16(io,0x140);
        record->joystat_before=io16(io,0x158);
        record->halted=io.halted() ? 1 : 0;
        record->ie=io.ie();
        record->if_reg=io.if_reg();
        record->pc=machine.execution.cpu.R[15];
        record->cpsr=machine.execution.cpu.cpsr;
        record->gba_cycle=p.session->cycle();
        if (buffer) std::copy_n(buffer,std::min(tx,5u),record->out);
    }
    const bool booting=!p.boot.running();
    ++p.transfers;
    p.command=buffer && tx ? buffer[0] : 0;
    std::uint8_t code=0;
    // A valid transaction can still overrun an unread receive latch.
    // Report only the first instance per port, without logging guest data.
    if (!booting && p.command==0x15 && (io16(io,0x158)&2u) && ++p.overruns==1) {
        std::fprintf(stderr,"[handheld] first receive overrun port=%u transfer=%llu pc=%08x joycnt=%04x ie=%04x if=%04x\n",
                     port,static_cast<unsigned long long>(p.transfers),machine.execution.cpu.R[15],
                     io16(io,0x140),io.ie(),io.if_reg());
    }
    const bool ok=p.boot.request(machine,buffer,tx,rx,&code);
    if (finish) *finish=code;
    const auto reason=ok ? std::uint8_t(GBA_HOST_TRANSFER_OK) : transfer_reason(p.boot);
    if (!ok) {
        ++p.failures;
        ++p.failure_reasons[reason];
    }
    if (booting && p.boot.running()) p.start=now;
    if (record) {
        record->result=ok ? 1 : 0;
        record->reason=reason;
        record->phase_after=std::uint8_t(p.boot.phase());
        record->rcnt_after=io16(io,0x134);
        record->joycnt_after=io16(io,0x140);
        record->joystat_after=io16(io,0x158);
        if (ok && buffer) std::copy_n(buffer,std::min(rx,5u),record->in);
    }
    return ok ? 1 : 0;
} catch(const std::exception& e) {
    std::fprintf(stderr,"Handheld %u transfer failed: %s\n",port+1,e.what());
    return -1;
}
extern "C" int gba_host_transfer_end(GbaHost* host, unsigned port, std::uint64_t now,
                                      std::uint32_t finish) try {
    if (!host || port>=host->count || !host->ports[port]) return 0;
    auto& p=*host->ports[port];
    p.advance(now);
    p.boot.finish(p.session->machine(port),static_cast<std::uint8_t>(finish));
    return 0;
} catch(const std::exception& e) {
    std::fprintf(stderr,"Handheld %u transfer failed: %s\n",port+1,e.what());
    return -1;
}

extern "C" int gba_host_transfer(GbaHost* host, unsigned port, std::uint64_t now,
                                  std::uint8_t* buffer, unsigned tx, unsigned rx) {
    std::uint32_t finish=0;
    const int result=gba_host_transfer_begin(host,port,now,buffer,tx,rx,&finish,nullptr);
    if (result>0 && gba_host_transfer_end(host,port,now,finish)<0) return -1;
    return result;
}

extern "C" bool gba_host_power_off(GbaHost* host, unsigned port) try {
    if (!host || port>=host->count || !host->ports[port]) return false;
    auto& p=*host->ports[port];
    if (!p.client) return false;
    p.save_flash();
    p.boot_receiver(p.session->input_machine(0).descriptor);
    return true;
} catch (const std::exception& error) {
    std::fprintf(stderr,"[handheld] power off failed: %s\n",error.what());
    return false;
}

extern "C" int gba_host_update(GbaHost* host, std::uint64_t now, const std::uint16_t* keys) try {
    if (!host || !keys) return -1;
    StageScope scope{host};
    Pictures pictures;
    int length=0;
    std::array<int,4096> mix{};
    for (unsigned i=0;i<host->count;++i) {
        if (!host->ports[i]) continue;
        auto& p=*host->ports[i];
        host->stage(GBA_HOST_STAGE_ADVANCE);
        p.advance(now);
        auto& m=p.session->machine(i);
        const unsigned pad=reader ? ((host->hidden || host->panel.accepts_pad()) ? keys[i] : 0) | host->panel.update(*m.bus.ereader()) : keys[i];
        m.bus.io().set_keyinput(~pad & 0x3ff);
        host->stage(GBA_HOST_STAGE_DRAW);
        if (!p.boot.running()) p.scene.count=0;
        else if (host->pending_output) host->start_output();
        if (host->video && host->visible(i))
            pictures[i]={m.ppu.native_draw_frame(),m.ppu.native_draw_frames(),p.scene};
        host->stage(GBA_HOST_STAGE_AUDIO);
        if (host->audio) p.mixer.mix(m.bus.audio(),mix,length);
        else p.session->discard_audio_output();
    }
    if (host->video) {
        host->stage(GBA_HOST_STAGE_DRAW);
        if (!host->submit(std::move(pictures))) return false;
        host->stage(GBA_HOST_STAGE_AUDIO);
    }
    if (length && SDL_GetQueuedAudioSize(host->audio)<48000*4/10) {
        std::int16_t samples[4096];
        for (int i=0;i<length;++i) samples[i]=std::int16_t(mix[i]/int(host->active_count));
        check(SDL_QueueAudio(host->audio,samples,length*2)==0);
    }
    return true;
} catch(const std::exception& e) {
    std::fprintf(stderr,"Handheld update failed: %s\n",e.what());
    return -1;
}
extern "C" bool gba_host_status(GbaHost* host, unsigned port, GbaHostStatus* out) {
    if (!host || !out || port>=host->count || !host->ports[port]) return false;
    if (out->size!=sizeof(GbaHostStatus)) {
        std::fprintf(stderr,"Handheld status size %u does not match ABI %u (%zu)\n",
                     out->size,GBA_HOST_ABI_VERSION,sizeof(GbaHostStatus));
        return false;
    }
    auto& p=*host->ports[port];
    auto& m=p.session->machine(port);
    const auto& c=p.session->counters();
    static_assert(GbaSessionCounters::kYieldKinds==GBA_HOST_YIELD_KINDS);
    GbaHostStatus s{};
    s.size=sizeof s;
    s.frames=m.ppu.frame_count();s.transfers=p.transfers;
    s.phase=p.boot.phase();s.received=p.boot.received();s.pc=m.execution.cpu.R[15];
    s.buttons=unsigned(~m.bus.io().composed_keyinput() & 0x3ff);s.command=p.command;s.failures=p.failures;
    s.run_until=c.run_until_calls;s.passes=c.passes;s.slices=c.dispatches;s.cycles=c.cycles;
    s.halted_skips=c.halted_skips;s.halt_wakes=c.halt_wakes;
    std::copy(std::begin(c.yields),std::end(c.yields),s.yields);
    s.native_frames=m.ppu.native_draw_frames();
    GbaHost::Stats completed;
    if (host->video) {
        std::lock_guard guard(host->lock);
        completed=host->stats[port];
    }
    s.presents=completed.presents;
    const auto& gl=completed.gl;
    s.gl_frames=gl.frames;s.gl_vram_bytes=gl.vram_bytes;s.gl_plane_bytes=gl.plane_bytes;s.gl_draws=gl.draw_calls;
    std::copy(p.failure_reasons.begin(),p.failure_reasons.end(),s.failure_reasons);
    *out=s;
    return true;
}
extern "C" bool gba_host_totals(GbaHost* host, GbaHostTotals* out) {
    if (!host || !out) return false;
    if (out->size!=sizeof(GbaHostTotals)) {
        std::fprintf(stderr,"Handheld totals size %u does not match ABI %u (%zu)\n",
                     out->size,GBA_HOST_ABI_VERSION,sizeof(GbaHostTotals));
        return false;
    }
    const GbaStageCounters& g=g_gba_stage;
    GbaHostTotals s{};
    s.size=sizeof s;
    if (host->video) {
        std::lock_guard guard(host->lock);
        s.presenter_ns=host->presenter_ns;
    }
    s.instruction_ticks=g.ticks;s.block_boundaries=g.block_boundaries;
    s.bus_calls=g.bus_reads+g.bus_writes;s.device_runs=g.device_runs;s.scanlines=g.scanlines;
    *out=s;
    return true;
}
extern "C" void gba_host_reader_files(GbaHost* h,GbaHostCardLoader load,const int* keys,bool pad) {
    if (!reader || !h || !load || !keys) return;
    h->panel.initialize(load,keys,pad);
}
extern "C" bool gba_host_reader_ready(GbaHost* h) { return reader && h && h->panel.ready(); }
extern "C" unsigned gba_host_reader_strip(GbaHost* h) { return reader && h ? h->panel.index()+1 : 0; }
extern "C" bool gba_host_reader_scan(GbaHost* h) { return reader && h && h->panel.request(); }
#if GBARECOMP_HOST_REVIEW
extern "C" bool gba_host_reader_card(GbaHost* host,const char* path) {
    return reader && host && host->hidden && host->panel.load && path && *path && host->panel.select(path);
}
extern "C" bool gba_host_reader_capture(GbaHost* h,uint8_t* rgb) {
    if (!reader || !h || !h->hidden) return false;
    if (!rgb) { h->request=1; return true; }
    if (h->request!=2) return false;
    std::copy(h->snapshot.begin(),h->snapshot.end(),rgb);
    h->request=0;
    return true;
}
#endif
extern "C" void gba_host_destroy(GbaHost* host) {
    if (!host) return;
    delete host;
}
