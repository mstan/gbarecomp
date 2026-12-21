// A DirectInput-style racing wheel (raw joystick, no standard mapping) must be
// listed by the launcher and drive the GBA with no setup.
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <recomp_input_sdl_wheel.h>
#include "host_window.h"
#include "launcher_input.h"
#include "consoles/gba/gba_pad_binds.h"
#include <cstdio>
#include <filesystem>
#include <string>

#if !SDL_VERSION_ATLEAST(2,24,0)
int main() {return 77;}
#else
static int failures = 0;
static void check(bool yes,const char* what) {if(!yes) {std::fprintf(stderr,"FAIL: %s\n",what);++failures;}}
constexpr unsigned A=1,B=2,Right=16,Left=32;

int main(int argc,char** argv) {
    const std::string dir=argc>1?argv[1]:"racing-wheel-fixture";
    std::filesystem::create_directories(dir);
    const std::string ini=dir+"/input.ini";
    std::filesystem::remove(ini);std::filesystem::remove(dir+"/config.ini");
    SDL_setenv("SDL_VIDEODRIVER","dummy",1);SDL_setenv("SDL_AUDIODRIVER","dummy",1);
    SDL_SetHint(SDL_HINT_RENDER_DRIVER,"software");
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT,"0x044f/0xb66e");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS,"1");
    SDL_SetMainReady();
    check(SDL_Init(SDL_INIT_GAMECONTROLLER)==0,"SDL init");
    gbarecomp::HostWindow window;
    check(window.open(1),"dummy host window open");
    window.load_input_config(dir.c_str());
    auto pump=[&] {SDL_JoystickUpdate();SDL_PumpEvents();window.pump();return window.pump();};
    pump();

    // Plugged in after the game started, pedals not reported yet.
    SDL_VirtualJoystickDesc desc{};
    desc.version=SDL_VIRTUAL_JOYSTICK_DESC_VERSION;desc.type=SDL_JOYSTICK_TYPE_WHEEL;
    desc.naxes=4;desc.nbuttons=13;desc.nhats=1;desc.vendor_id=0x044f;desc.product_id=0xb66e;
    desc.name="Thrustmaster T300RS Racing wheel";
    const int device=SDL_JoystickAttachVirtualEx(&desc);check(device>=0,"virtual wheel attached");
    check(!SDL_IsGameController(device),"SDL alone does not treat the wheel as a controller");
    SDL_Joystick* wheel=SDL_JoystickOpen(device);check(wheel!=nullptr,"virtual wheel open");
    if(device<0||!wheel) return 1;
    pump();
    auto ev=pump();
    check((ev.keyinput&0x3ffu)==0x3ffu && !ev.rewind && !ev.fast_forward,"untouched wheel presses nothing");

    LauncherPad pads[LNG_MAX_PADS];int found=-1;
    const int count=launcher_input_poll(pads,LNG_MAX_PADS,0);
    for(int i=0;i<count;++i) if(pads[i].id==(uint32_t)SDL_JoystickInstanceID(wheel)) found=i;
    check(found>=0,"launcher lists the wheel");
    check(found>=0 && pads[found].is_wheel,"launcher knows it is a wheel");
    check(launcher_input_gamepad_at_rest((uint32_t)SDL_JoystickInstanceID(wheel)),"untouched pedals do not block bind capture");

    auto axis=[&](int a,int value) {check(SDL_JoystickSetVirtualAxis(wheel,a,(Sint16)value)==0,"set axis");return pump();};
    axis(1,32767);ev=axis(2,32767);
    check((ev.keyinput&0x3ffu)==0x3ffu,"released pedals press nothing");
    // 40 degrees of a 900 degree wheel.
    ev=axis(0,-2912);check((ev.keyinput&(Left|Right))==Right,"small left turn steers left");
    ev=axis(0,2912);check((ev.keyinput&(Left|Right))==Left,"small right turn steers right");
    ev=axis(0,900);check((ev.keyinput&(Left|Right))==(Left|Right),"centre play does not steer");
    ev=axis(2,-32768);
    check(!(ev.keyinput&A)&&(ev.keyinput&B),"throttle is A");
    check(!ev.fast_forward,"throttle does not fast-forward");
    ev=axis(2,32767);check((ev.keyinput&A)!=0,"throttle releases");
    ev=axis(1,-32768);
    check(!(ev.keyinput&B)&&(ev.keyinput&A),"brake is B");
    check(!ev.rewind,"brake does not rewind");
    axis(1,32767);

    char guid[40],label[48];SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(wheel),guid,sizeof guid);
    rui_pad_binds_label(&kRuiGbaPadSpec,ini.c_str(),guid,14,label,sizeof label);
    check(!std::string(label).compare("righttrigger+"),"launcher shows the wheel default");
    rui_pad_binds_label(&kRuiGbaPadSpec,ini.c_str(),"some-other-pad",14,label,sizeof label);
    check(!std::string(label).compare("(unbound)"),"gamepads keep their defaults");
    // A player's own bind survives, and Reset returns to the wheel layout.
    rui_pad_binds_set(&kRuiGbaPadSpec,ini.c_str(),guid,14,0,0,0);
    window.load_input_config(dir.c_str());
    ev=axis(2,-32768);check((ev.keyinput&A)!=0,"cleared throttle stays cleared");axis(2,32767);
    rui_pad_binds_reset(&kRuiGbaPadSpec,ini.c_str(),guid);
    window.load_input_config(dir.c_str());
    ev=axis(2,-32768);check((ev.keyinput&A)==0,"reset restores the wheel layout");axis(2,32767);

    // Unplug mid-race with the throttle down, then plug back in.
    axis(2,-32768);SDL_JoystickClose(wheel);launcher_input_shutdown();
    check(SDL_JoystickDetachVirtual(device)==0,"virtual wheel detached");
    ev=pump();ev=pump();check((ev.keyinput&0x3ffu)==0x3ffu,"unplugging releases everything");
    const int again=SDL_JoystickAttachVirtualEx(&desc);wheel=SDL_JoystickOpen(again);check(wheel!=nullptr,"wheel reattached");
    pump();axis(1,32767);axis(2,32767);ev=axis(0,-20000);
    check(!(ev.keyinput&Left),"reattached wheel steers again");
    SDL_JoystickClose(wheel);window.close();SDL_Quit();
    if(!failures) std::puts("racing wheel contract PASS");
    return failures!=0;
}
#endif
