// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <filesystem>
#include <SDL.h>
#include <cstring>
#ifdef GBARECOMP_EREADER
#include <recomp_runtime_ui.h>
#endif

namespace gbarecomp {
// UI events are produced by the window owner. Only the simulation thread
// touches the cartridge, advances the strip index or delivers a scan.
class ReaderPanel {
    std::atomic_uint held{}, tap{};
    std::atomic_bool scan{}, choose{}, rewind{}, available{};
    std::string name, problem;
    std::vector<uint8_t> strips;
    unsigned length{}, next{};
    bool loading{};
    std::mutex guard;
    std::string title, displayed;
    std::string status;
#ifdef GBARECOMP_EREADER
    RecompRuntimeUi* menu{};
    SDL_Window* window{};
    SDL_Texture* overlay{};
    static constexpr int width=480, height=320;
    static constexpr RecompRuntimeUiItem items[]={
        {"choose","Card","Choose card","F6",RECOMP_RUNTIME_UI_ACTION},
        {"scan","Card","Scan","F5",RECOMP_RUNTIME_UI_ACTION},
        {"reset","Card","Start card over","F7",RECOMP_RUNTIME_UI_ACTION},
        {"resume","Card","Resume","Esc",RECOMP_RUNTIME_UI_ACTION},
        {"a","Controls","A","Z",RECOMP_RUNTIME_UI_ACTION},
        {"b","Controls","B","X",RECOMP_RUNTIME_UI_ACTION},
        {"select","Controls","Select","Backspace",RECOMP_RUNTIME_UI_ACTION},
        {"start","Controls","Start","Enter",RECOMP_RUNTIME_UI_ACTION},
        {"right","Controls","Right","Right arrow",RECOMP_RUNTIME_UI_ACTION},
        {"left","Controls","Left","Left arrow",RECOMP_RUNTIME_UI_ACTION},
        {"up","Controls","Up","Up arrow",RECOMP_RUNTIME_UI_ACTION},
        {"down","Controls","Down","Down arrow",RECOMP_RUNTIME_UI_ACTION}
    };
#endif
    static unsigned key(SDL_Keycode code) {
        switch (code) {
        case SDLK_z: return 1;
        case SDLK_x: return 2;
        case SDLK_BACKSPACE: return 4;
        case SDLK_RETURN: return 8;
        case SDLK_RIGHT: return 16;
        case SDLK_LEFT: return 32;
        case SDLK_UP: return 64;
        case SDLK_DOWN: return 128;
        default: return 0;
        }
    }
public:
    GbaHostCardLoader load{};
    void open(SDL_Window* owner) {
#ifdef GBARECOMP_EREADER
        window=owner;
        RecompRuntimeUiConfig cfg{};
        cfg.title="e-Reader";
        cfg.theme="gba";
        cfg.accept_label="Enter";
        cfg.back_label="Esc";
        cfg.items=items;
        cfg.item_count=std::size(items);
        cfg.callbacks.context=this;
        cfg.callbacks.is_enabled=[](void* ctx,const RecompRuntimeUiItem* item) -> int {
            return item!=items+1 || static_cast<ReaderPanel*>(ctx)->ready();
        };
        cfg.callbacks.run_action=[](void* ctx,const RecompRuntimeUiItem* item) -> int {
            auto& panel=*static_cast<ReaderPanel*>(ctx);
            const auto index=item-items;
            if (index==0) panel.choose=true;
            if (index==1 && !panel.request()) return 0;
            if (index==2) panel.rewind=true;
            if (index>=4) panel.tap=1u<<(index-4);
            recomp_runtime_ui_close(panel.menu);
            return 1;
        };
        menu=recomp_runtime_ui_create(&cfg);
        if (!menu) throw std::runtime_error("Cannot create the e-Reader menu");
#endif
    }
    void close() {
#ifdef GBARECOMP_EREADER
        if (overlay) SDL_DestroyTexture(overlay);
        if (menu) recomp_runtime_ui_destroy(menu);
        overlay=nullptr;
        menu=nullptr;
        window=nullptr;
#endif
    }
    void events(const SDL_Event& e) {
        if (e.type==SDL_WINDOWEVENT && e.window.event==SDL_WINDOWEVENT_FOCUS_LOST) held=0;
        if (e.type==SDL_KEYUP) held&=~key(e.key.keysym.sym);
#ifdef GBARECOMP_EREADER
        if (menu && e.type==SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym==SDLK_ESCAPE) {
            held=0;
            recomp_runtime_ui_handle_input(menu,RECOMP_RUNTIME_UI_INPUT_TOGGLE,1,0);
            return;
        }
        if (menu && recomp_runtime_ui_is_open(menu)) {
            if ((e.type==SDL_MOUSEBUTTONDOWN || e.type==SDL_MOUSEBUTTONUP) &&
                e.button.button==SDL_BUTTON_LEFT) {
                int w=0,h=0;
                SDL_GetWindowSize(window,&w,&h);
                if (w>0 && h>0)
                    recomp_runtime_ui_handle_pointer(menu,width,height,
                        e.button.x*width/w,e.button.y*height/h,e.type==SDL_MOUSEBUTTONDOWN);
            }
            if (e.type==SDL_KEYDOWN) {
                RecompRuntimeUiInput input;
                switch (e.key.keysym.sym) {
                case SDLK_UP: input=RECOMP_RUNTIME_UI_INPUT_UP; break;
                case SDLK_DOWN: input=RECOMP_RUNTIME_UI_INPUT_DOWN; break;
                case SDLK_LEFT: input=RECOMP_RUNTIME_UI_INPUT_LEFT; break;
                case SDLK_RIGHT: input=RECOMP_RUNTIME_UI_INPUT_RIGHT; break;
                case SDLK_z: case SDLK_RETURN: input=RECOMP_RUNTIME_UI_INPUT_ACCEPT; break;
                case SDLK_x: case SDLK_BACKSPACE: input=RECOMP_RUNTIME_UI_INPUT_BACK; break;
                default:return;
                }
                recomp_runtime_ui_handle_input(menu,input,1,e.key.repeat);
            }
            return;
        }
#endif
        if (e.type==SDL_KEYDOWN && !e.key.repeat) {
            const auto k=e.key.keysym.sym;
            held|=key(k);
            if (k==SDLK_F5) request();
            if (k==SDLK_F6) choose=true;
            if (k==SDLK_F7) rewind=true;
        }
    }
    void refresh(SDL_Window* owner) {
        std::lock_guard lock(guard);
        if (title!=displayed) {
            displayed=title;
            SDL_SetWindowTitle(owner,displayed.c_str());
        }
#ifdef GBARECOMP_EREADER
        if (menu) recomp_runtime_ui_set_status(menu,status.c_str());
#endif
    }
    void draw(SDL_Renderer* renderer) {
#ifdef GBARECOMP_EREADER
        if (!menu || !recomp_runtime_ui_is_open(menu)) return;
        if (!overlay) overlay=SDL_CreateTexture(renderer,SDL_PIXELFORMAT_ARGB8888,
                                                 SDL_TEXTUREACCESS_STREAMING,width,height);
        void* pixels{};
        int pitch{};
        if (!overlay || SDL_LockTexture(overlay,nullptr,&pixels,&pitch)!=0)
            throw std::runtime_error(SDL_GetError());
        std::memset(pixels,0,size_t(height)*pitch);
        recomp_runtime_ui_render_argb8888(menu,pixels,width,height,pitch);
        SDL_UnlockTexture(overlay);
        SDL_RenderCopy(renderer,overlay,nullptr,nullptr);
#endif
    }
    bool request() {
        if (!available.exchange(false)) return false;
        scan=true;
        return true;
    }
    bool ready() const { return available.load(); }
    unsigned index() const { return next; }
    bool select(const char* path) {
        uint8_t data[5824];
        char file[4096]{}, error[256]{};
        const int count=load(path,data,sizeof(data),file,sizeof(file),error,sizeof(error));
        loading=count==-2;
        if (count==0 || loading) return false;
        if (count!=1872 && count!=2912 && count!=3744 && count!=5824) {
            problem=*error ? error : "Cannot read this card";
            return false;
        }
        std::string label=file;
        const auto slash=label.find_last_of("/\\");
        if (slash!=std::string::npos) label.erase(0,slash+1);
        if (auto ext=label.rfind('.');ext!=std::string::npos) label.resize(ext);
        if (auto pos=label.rfind(" - ");pos!=std::string::npos) label.erase(0,pos+3);
        name=std::move(label);
        strips.assign(data,data+count);
        length=count>2912 ? count/2 : count;
        next=0;
        problem.clear();
        scan=false;
        return true;
    }
    unsigned update(gba::EReader& sensor) {
        if (load && choose.exchange(false) && !loading) select("");
        else if (loading) select(nullptr);
        if (rewind.exchange(false)) { next=0; scan=false; problem.clear(); }
        if (scan.exchange(false) && !loading && length && sensor.ready()) {
            if (sensor.insert({strips.data()+next*length,length})) {
                next=(next+1)%(strips.size()/length);
                problem.clear();
            }
        }
        const bool can_scan=!loading && length && sensor.ready();
        std::lock_guard lock(guard);
        available=can_scan;
        status=problem.empty() ? (name.empty() ? "No card selected" : name) : problem;
        if (can_scan) status="Strip "+std::to_string(next+1)+"  |  "+status;
        title="e-Reader  |  Esc: Menu  |  "+status;
        return held.load()|tap.exchange(0);
    }
};
} // namespace gbarecomp
