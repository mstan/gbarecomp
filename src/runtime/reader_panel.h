// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <utility>
#include <mutex>
#include <string>
#include <vector>
#include <filesystem>
#include <SDL.h>
#include <cstring>
#ifdef GBARECOMP_EREADER
#include <recomp_runtime_ui.h>
#ifdef _WIN32
#include <SDL_syswm.h>
#endif
#endif

namespace gbarecomp {
// UI events are produced by the window owner. Only the simulation thread
// touches the cartridge, advances the strip index or delivers a scan.
class ReaderPanel {
    std::atomic_uint held{}, tap{};
    std::array<int,10> bindings{};
    bool controls_changed{}, use_pad{};
    std::atomic_bool menu_open{};
    std::atomic_bool scan{}, choose{}, rewind{}, available{};
    std::string name, problem;
    std::vector<uint8_t> strips;
    unsigned length{}, next{};
    bool loading{};
    std::mutex guard;
    std::string title, displayed;
    std::string status;
    static constexpr size_t max_recent=5;
    using History=std::vector<std::string>;
    History recent;
    std::string active, pending;
    std::filesystem::path selected_file, history_file;

    static std::string card_name(std::string label) {
        const auto slash=label.find_last_of("/\\");
        if (slash!=std::string::npos) label.erase(0,slash+1);
        if (auto ext=label.rfind('.');ext!=std::string::npos) label.resize(ext);
        if (auto pos=label.rfind(" - ");pos!=std::string::npos) label.erase(0,pos+3);
        for (const std::string suffix : {" (USA, Australia)", " (USA)"})
            if (label.size()>suffix.size() && !label.compare(label.size()-suffix.size(),suffix.size(),suffix))
                label.resize(label.size()-suffix.size());
        return label;
    }
    static bool same(const std::string& a,const std::string& b) {
#ifdef _WIN32
        auto x=std::filesystem::u8path(a).lexically_normal().native();
        auto y=std::filesystem::u8path(b).lexically_normal().native();
        return CompareStringOrdinal(x.c_str(),-1,y.c_str(),-1,TRUE)==CSTR_EQUAL;
#else
        return a==b;
#endif
    }
    static bool save(const std::filesystem::path& file,const std::string& data) {
        auto tmp=file;
        tmp+=".tmp";
        std::ofstream out(tmp,std::ios::binary|std::ios::trunc);
        if (!out) return false;
        out<<data;
        out.close();
        std::error_code error;
        if (out) {
            std::filesystem::rename(tmp,file,error);
            if (!error) return true;
        }
        std::filesystem::remove(tmp,error);
        return false;
    }
    void remember(bool from_history) {
        if (active.find_first_of("\r\n")!=std::string::npos) return;
        if (from_history && !history_file.empty() &&
            !save(selected_file,active))
            problem="Could not remember card";
        History snapshot;
        {
            std::lock_guard lock(guard);
            if (!recent.empty() && same(recent.front(),active)) return;
            recent.erase(std::remove_if(recent.begin(),recent.end(),
                [&](const auto& path){return same(path,active);}),recent.end());
            recent.insert(recent.begin(),active);
            if (recent.size()>max_recent) recent.resize(max_recent);
            snapshot=recent;
        }
        if (history_file.empty()) return;
        std::string lines;
        for (const auto& path:snapshot) lines+=path+"\n";
        if (!save(history_file,lines)) problem="Could not save recent cards";
    }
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
        {"down","Controls","Down","Down arrow",RECOMP_RUNTIME_UI_ACTION},
        {"r","Controls","R","S",RECOMP_RUNTIME_UI_ACTION},
        {"l","Controls","L","A",RECOMP_RUNTIME_UI_ACTION}
    };
    // All menu objects and their backing strings belong to the video thread.
    History shown;
    std::array<std::string,max_recent> labels;
    std::vector<RecompRuntimeUiItem> rows;
    bool invoke(size_t index) {
        if (index>=rows.size()) return false;
        if (index>=std::size(items)) {
            std::lock_guard lock(guard);
            pending=shown.at(index-std::size(items));
        } else if (index==0) choose=true;
        else if (index==1 && !request()) return false;
        else if (index==2) rewind=true;
        else if (index>=4) tap=1u<<(index-4);
        recomp_runtime_ui_close(menu);
        menu_open=false;
        return true;
    }
#ifdef _WIN32
    HWND hwnd{};
    HMENU bar{}, cards{};
    bool scan_enabled{};
    static constexpr UINT first_command=0x6200;
    void remove_bar() {
        if (!bar) return;
        SetMenu(hwnd,nullptr);
        DestroyMenu(bar);
        bar=cards=nullptr;
    }
    void build_bar() {
        if (!hwnd) return;
        HMENU replacement=CreateMenu();
        cards=CreatePopupMenu();
        HMENU history=CreatePopupMenu(), buttons=CreatePopupMenu();
        AppendMenuW(replacement,MF_POPUP,UINT_PTR(cards),L"&Card");
        AppendMenuW(replacement,MF_POPUP,UINT_PTR(history),L"&Recent cards");
        AppendMenuW(replacement,MF_POPUP,UINT_PTR(buttons),L"C&ontrols");
        for (size_t i=0;i<rows.size();i++) {
            if (i==3) continue; // Resume is only meaningful in the overlay.
            const bool entry=i>=std::size(items);
            std::string label=rows[i].label;
            if (!entry && rows[i].description[0]) label+="\t"+std::string(rows[i].description);
            for (size_t pos=0;(pos=label.find('&',pos))!=std::string::npos;pos+=2)
                label.insert(pos,"&");
            auto wide=reinterpret_cast<wchar_t*>(SDL_iconv_string("UTF-16LE","UTF-8",label.c_str(),label.size()+1));
            if (wide) AppendMenuW(entry ? history : (i<3 ? cards : buttons),MF_STRING,first_command+i,wide);
            SDL_free(wide);
        }
        if (shown.empty()) AppendMenuW(history,MF_GRAYED,0,L"No recent cards");
        scan_enabled=ready();
        if (!scan_enabled) EnableMenuItem(cards,first_command+1,MF_BYCOMMAND|MF_GRAYED);
        if (!SetMenu(hwnd,replacement)) {
            DestroyMenu(replacement);
            cards=bar ? GetSubMenu(bar,0) : nullptr;
            return;
        }
        if (bar) DestroyMenu(bar);
        bar=replacement;
        DrawMenuBar(hwnd);
    }
#endif
    void rebuild() {
        if (menu) recomp_runtime_ui_destroy(menu);
        shown=recent;
        rows.assign(std::begin(items),std::end(items));
        for (size_t i=0;i<bindings.size();++i)
            rows[4+i].description=SDL_GetScancodeName(SDL_Scancode(bindings[i]));
        controls_changed=false;
        static constexpr const char* keys[]={"recent1","recent2","recent3","recent4","recent5"};
        for (size_t i=0;i<shown.size();++i) {
            labels[i]=card_name(shown[i]);
            rows.push_back({keys[i],"Recent cards",labels[i].c_str(),"Scan when ready",RECOMP_RUNTIME_UI_ACTION});
        }
        RecompRuntimeUiConfig cfg{};
        cfg.title="e-Reader";
        cfg.theme="gba";
        cfg.accept_label="Enter";
        cfg.back_label="Esc";
        cfg.items=rows.data();
        cfg.item_count=rows.size();
        cfg.callbacks.context=this;
        cfg.callbacks.is_enabled=[](void* ctx,const RecompRuntimeUiItem* item) -> int {
            auto& panel=*static_cast<ReaderPanel*>(ctx);
            return item!=panel.rows.data()+1 || panel.ready();
        };
        cfg.callbacks.run_action=[](void* ctx,const RecompRuntimeUiItem* item) -> int {
            auto& panel=*static_cast<ReaderPanel*>(ctx);
            return panel.invoke(item-panel.rows.data());
        };
        menu=recomp_runtime_ui_create(&cfg);
        if (!menu) throw std::runtime_error("Cannot create the e-Reader menu");
#ifdef _WIN32
        build_bar();
#endif
    }
#endif
    unsigned key(SDL_Scancode code) {
        if (code==SDL_SCANCODE_UNKNOWN) return 0;
        std::lock_guard lock(guard);
        unsigned mask=0;
        for (size_t i=0;i<bindings.size();++i)
            if (bindings[i]==int(code)) mask|=1u<<i;
        return mask;
    }
public:
    GbaHostCardLoader load{};
    bool accepts_pad() const { return use_pad && !menu_open.load(); }
    void initialize(GbaHostCardLoader loader,const int* keys,bool pad) {
        load=loader;
        use_pad=pad;
        {
            std::lock_guard lock(guard);
            std::copy_n(keys,bindings.size(),bindings.begin());
            controls_changed=true;
        }
        if (const char* file=std::getenv("GCNLLR_READER_CARD_FILE"); file && *file) {
            selected_file=std::filesystem::u8path(file);
            history_file=selected_file.parent_path()/"reader-recent.txt";
            std::ifstream in(history_file,std::ios::binary);
            std::lock_guard lock(guard);
            char line[4096];
            while (recent.size()<max_recent && in.getline(line,sizeof(line))) {
                std::string path=line;
                if (!path.empty() && path.back()=='\r') path.pop_back();
                if (path.empty() || std::any_of(recent.begin(),recent.end(),
                    [&](const auto& entry){return same(entry,path);})) continue;
                recent.push_back(path);
            }
        }
        if (const char* path=std::getenv("GCNLLR_READER_CARD"); load && path && *path)
            select(path);
    }
    void open(SDL_Window* owner) {
#ifdef GBARECOMP_EREADER
        window=owner;
#ifdef _WIN32
        SDL_SysWMinfo info{};
        SDL_VERSION(&info.version);
        if (SDL_GetWindowWMInfo(owner,&info) && info.subsystem==SDL_SYSWM_WINDOWS) {
            hwnd=info.info.win.window;
            SDL_EventState(SDL_SYSWMEVENT,SDL_ENABLE);
        }
#endif
        std::lock_guard lock(guard);
        rebuild();
#endif
    }
    void close() {
#ifdef GBARECOMP_EREADER
#ifdef _WIN32
        remove_bar();
        hwnd=nullptr;
#endif
        if (overlay) SDL_DestroyTexture(overlay);
        if (menu) recomp_runtime_ui_destroy(menu);
        overlay=nullptr;
        menu=nullptr;
        window=nullptr;
#endif
    }
    void events(const SDL_Event& e) {
        if (e.type==SDL_WINDOWEVENT && e.window.event==SDL_WINDOWEVENT_FOCUS_LOST) held=0;
        if (e.type==SDL_KEYUP) held&=~key(e.key.keysym.scancode);
#ifdef GBARECOMP_EREADER
#ifdef _WIN32
        if (menu && e.type==SDL_SYSWMEVENT && e.syswm.msg && e.syswm.msg->subsystem==SDL_SYSWM_WINDOWS) {
            const auto& msg=e.syswm.msg->msg.win;
            if (msg.hwnd==hwnd && msg.msg==WM_COMMAND && !msg.lParam &&
                LOWORD(msg.wParam)>=first_command)
                invoke(LOWORD(msg.wParam)-first_command);
            return;
        }
#endif
        if (menu && e.type==SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym==SDLK_ESCAPE) {
            held=0;
            recomp_runtime_ui_handle_input(menu,RECOMP_RUNTIME_UI_INPUT_TOGGLE,1,0);
            menu_open=recomp_runtime_ui_is_open(menu);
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
            menu_open=recomp_runtime_ui_is_open(menu);
            return;
        }
#endif
        if (e.type==SDL_KEYDOWN && !e.key.repeat) {
            const auto k=e.key.keysym.sym;
            if (k==SDLK_F5) request();
            else if (k==SDLK_F6) choose=true;
            else if (k==SDLK_F7) rewind=true;
            else held|=key(e.key.keysym.scancode);
        }
    }
    void refresh(SDL_Window* owner) {
        std::lock_guard lock(guard);
        if (title!=displayed) {
            displayed=title;
            SDL_SetWindowTitle(owner,displayed.c_str());
        }
#ifdef GBARECOMP_EREADER
        if (menu && (controls_changed || shown!=recent) && !recomp_runtime_ui_is_open(menu)) rebuild();
#ifdef _WIN32
        if (cards && scan_enabled!=ready()) {
            scan_enabled=ready();
            EnableMenuItem(cards,first_command+1,MF_BYCOMMAND|(scan_enabled?MF_ENABLED:MF_GRAYED));
        }
#endif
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
    bool select(const char* path,bool from_history=false) {
        uint8_t data[5824];
        char file[4096]{}, error[256]{};
        const int count=load(path,data,sizeof(data),file,sizeof(file),error,sizeof(error));
        loading=count==-2;
        if (count==0 || loading) return false;
        if (count!=1872 && count!=2912 && count!=3744 && count!=5824) {
            problem=*error ? error : "Cannot read this card";
            return false;
        }
        const bool continuing=from_history && same(active,file) && size_t(count)==strips.size() &&
                              std::equal(strips.begin(),strips.end(),data);
        active=file;
        name=card_name(active);
        strips.assign(data,data+count);
        length=count>2912 ? count/2 : count;
        if (!continuing) next=0;
        problem.clear();
        remember(from_history);
        scan=false;
        return true;
    }
    unsigned update(gba::EReader& sensor) {
        if (loading) select(nullptr);
        else if (load && choose.exchange(false)) select("");
        else if (load) {
            std::string path;
            {
                std::lock_guard lock(guard);
                pending.swap(path);
            }
            if (!path.empty()) {
                scan=false;
                const bool ready_now=sensor.ready();
                if (select(path.c_str(),true) && ready_now) scan=true;
            }
        }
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
