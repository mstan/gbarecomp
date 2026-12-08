#include "multiplayer_launch.h"
#include "multiplayer_match.h"
#include "multiplayer_pacing.h"
#include "host_window.h"
#include "host_capture.h"
#include "gba_bios.h"
#include "bios_hle.h"
#include "sha1.h"
#include "runtime_stats.h"
#include "execution_coverage.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <fstream>
#include <stdexcept>

namespace gbarecomp {
namespace {
void configure_save(gba::GbaSave& save,const SaveConfiguration& config) {
    switch (config.type) {
    case gba::SaveType::SRAM: save.configure_sram(config.size); break;
    case gba::SaveType::EEPROM: save.configure_eeprom(config.size); break;
    case gba::SaveType::Flash512:
    case gba::SaveType::Flash1M: save.configure_flash(config.size); break;
    default: throw std::invalid_argument("netplay cartridge save type is not configured");
    }
}
void load_owner_save(gba::GbaSave& save,const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) return; // new cartridge
    std::ifstream input(path,std::ios::binary|std::ios::ate);
    if (!input) throw std::runtime_error("cannot open player's save: "+path.string());
    const auto size=input.tellg();
    if (size<=0 || size>128*1024) throw std::runtime_error("invalid player save length");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()),bytes.size()))
        throw std::runtime_error("cannot read player's save");
    const bool loaded=save.flash_enabled() ? save.load_flash_bytes(bytes.data(),bytes.size()) :
        save.sram_enabled() ? save.load_sram_bytes(bytes.data(),bytes.size()) :
        save.load_eeprom_bytes(bytes.data(),bytes.size());
    if (!loaded) throw std::runtime_error("player save does not fit the cartridge");
    save.clear_dirty();
}
int run(const GbaNetplayLaunch& launch,const GbaNetplayBoot& boot) {
    validate_gba_netplay_launch(launch);
    const bool scripted_input=capture::requested();
    std::vector<capture::InputEvent> input_events;
    if (scripted_input && !capture::load_script(&input_events))
        throw std::invalid_argument("invalid netplay input script");
    struct FinishCapture { ~FinishCapture() { capture::finish(); } } finish_capture;
    const auto checkpoint_path=launch.checkpoint_path.empty() ?
        boot.config_directory/"netplay"/("session-"+std::to_string(launch.session_id)+".paired") : launch.checkpoint_path;
    const auto checkpoint_absolute=std::filesystem::weakly_canonical(checkpoint_path);
    for (const auto& original:{boot.local_save,boot.rom_path,boot.bios_path})
        if (!original.empty() && checkpoint_absolute==std::filesystem::weakly_canonical(original))
            throw std::invalid_argument("paired checkpoint must not replace a cartridge save, ROM or BIOS");
    std::filesystem::create_directories(checkpoint_absolute.parent_path());
    if (!boot.bios || !boot.rom || boot.bios->sha1_hex()!=gba::GbaBios::kExpectedSha1 ||
        gba::sha1(boot.rom->data(),boot.rom->size()).hex()!=boot.expected_rom_sha1)
        throw std::invalid_argument("netplay asset verification failed");
    if (!valid_save_size(boot.save.type,boot.save.size))
        throw std::invalid_argument("invalid netplay save hardware");
    const unsigned players=launch.player_count;
    GbaSessionConfig config;
    GbaLinkGroup link{launch.medium,{}};
    for (unsigned id=0;id<players;++id) {
        const auto source = launch.single_pak && id != 0 ?
            GbaBootSource::Multiboot : GbaBootSource::Cartridge;
        config.machines.push_back({id,launch.program_id,boot.expected_rom_sha1,source});
        link.machines.push_back(id); // machine ID == cable port
        config.input_machines.push_back(launch.seat_machine[id]);
    }
    config.links={std::move(link)};
    GbaMultiplayerSession simulation(std::move(config));
    struct CoverageReport {
        GbaMultiplayerSession& simulation;
        unsigned players;
        ~CoverageReport() {
            gba::Mp2kNativeAudit total;
            for (unsigned id = 0; id < players; ++id) {
                const auto& audit = simulation.machine(id).bus.mp2k_native_audit();
                total.calls += audit.calls;
                total.native += audit.native;
                total.guest_family += audit.guest_family;
                total.guest_bytes += audit.guest_bytes;
                total.guest_window += audit.guest_window;
                total.guest_input += audit.guest_input;
            }
            report_execution_coverage(total, std::uncaught_exceptions() == 0);
            gba::bios_hle_report(stderr);
        }
    } coverage{simulation, players};
    simulation.set_native_slices(true);
    for (unsigned id=0;id<players;++id) {
        auto& m=simulation.machine(id);
        m.ppu.set_rasterization_enabled(false);
        m.bus.set_bios(boot.bios);
        if (m.descriptor.boot==GbaBootSource::Cartridge) {
            m.bus.set_rom(boot.rom->data(),boot.rom->size());
            configure_save(m.bus.save(),boot.save);
        } else m.bus.set_rom(nullptr,0);
        if (launch.setup_instance) launch.setup_instance(m);
    }
    if (launch.resume_path.empty() &&
        simulation.input_machine(launch.local_seat).descriptor.boot==GbaBootSource::Cartridge)
        load_owner_save(simulation.input_machine(launch.local_seat).bus.save(),boot.local_save);
    // Reject unsupported peripheral/enhancement state before opening transport.
    simulation.save_state();
    GbaNetplayMatchOptions options;
    options.network.local_slot=launch.local_seat;
    options.network.session_id=launch.session_id;
    options.network.input_delay=launch.input_delay;
    options.network.slot_count=static_cast<rnet_u8>(players);
    options.network.occupied_mask=(1u<<players)-1;
    options.prediction=launch.prediction; options.rollback=launch.rollback;
    options.force_turn=launch.force_turn;
    options.planned_finish_tick=boot.finish_tick;
    options.identity=std::string(launch.medium==GbaLinkMedium::Wireless ? "gba-wireless/1:" : "gba-cable/1:")+launch.program_id+":"+launch.build_identity+":"+
        boot.expected_rom_sha1+":"+boot.bios->sha1_hex()+":"+
        std::to_string(static_cast<unsigned>(boot.save.type))+":"+std::to_string(boot.save.size)+":"+
        gba_netplay_seat_identity(launch)+(gba::bios_hle_build_default() ? ":bios-hle" : ":bios-lle");
    const auto identity_digest=gba::sha1(reinterpret_cast<const std::uint8_t*>(options.identity.data()),options.identity.size());
    options.build_fingerprint=std::uint32_t(identity_digest.bytes[0])|
        (std::uint32_t(identity_digest.bytes[1])<<8)|(std::uint32_t(identity_digest.bytes[2])<<16)|
        (std::uint32_t(identity_digest.bytes[3])<<24);
    if (!options.build_fingerprint) options.build_fingerprint=1;
    // Wall time is sampled only here; startup exchanges each owner's seed.
    options.rtc_seed_seconds=std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if (!launch.resume_path.empty()) {
        GbaConfirmedCheckpoint saved;
        std::string error;
        if (!gba_load_checkpoint_archive(launch.resume_path,options.identity,saved,&error) ||
            !simulation.load_state(saved.state,&error)) throw std::runtime_error("cannot resume paired session: "+error);
        options.restored_pair=true;
    }
    std::unique_ptr<GbaNetplayPresentation> presentation;
    const bool adaptive = launch.view == GbaNetplayView::Adaptive;
    const unsigned initial_width = gba_netplay_view_width(launch.view, 0, 0,
                                                          launch.view_policy.max_width);
    presentation = std::make_unique<GbaNetplayPresentation>(launch.view_policy, boot.affine_filter, boot.internal_resolution);
    presentation->request_width(initial_width);
    simulation.input_machine(launch.local_seat).ppu.set_presentation_observer(presentation.get());
    struct DetachPresentation {
        GbaMultiplayerSession& simulation;
        unsigned seat;
        ~DetachPresentation() { simulation.input_machine(seat).ppu.set_presentation_observer(nullptr); }
    } detach{simulation, launch.local_seat};
    HostWindow window;
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    const auto graphics_error=[](const char* reason) {
        HostWindow::report_graphics_error(reason);
        return std::runtime_error(std::string("Native GPU graphics are required: ")+reason);
    };
    window.prefer_gpu_hd(true);
#endif
    if (!window.open(boot.scale,initial_width,160,boot.title.c_str(),boot.screen.c_str(),
            boot.linear_filter,boot.sharp_filter,adaptive,true,boot.audio_rate)) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        throw graphics_error("the netplay GPU window could not start");
#else
        throw std::runtime_error("cannot open netplay window");
#endif
    }
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    if (!window.hd_jobs_available())
        throw graphics_error("a compatible GPU renderer is required for netplay");
    // Only this host mirror has a GPU reader. Rollback machines and their
    // snapshots remain independent of window geometry and host pixels.
    presentation->set_native_pixel_reader([&](const auto& frame, auto& rgb) {
        if (!window.is_open() || !window.readback_native(frame,rgb) ||
            rgb.size()!=std::size_t(frame->width())*frame->height()*3)
            throw graphics_error("the GPU could not capture the netplay image");
        return true;
    });
#endif
    window.load_input_config(boot.config_directory.string().c_str(),false);
    window.set_fullscreen(boot.fullscreen); window.set_volume(boot.volume);
    window.set_fps_readout(boot.show_fps);
    // A peer must have a working presentation before opening either transport;
    // a graphics startup failure must not leave another player connecting.
    GbaNetplayMatch match(simulation,std::move(options));
    const auto transport=gba_netplay_transport(launch);
    if ((transport==GbaNetplayTransport::Hub ?
            rnet_session_start_lan_hub(match.transport(),launch.bind_endpoint.c_str()) :
            rnet_session_start_lan(match.transport(),launch.bind_endpoint.c_str(),launch.peer_endpoint.c_str())))
        throw std::runtime_error("cannot open netplay transport");
    std::uint16_t buttons=0;
    match.sample_local=[&](std::uint32_t tick) -> std::uint16_t {
        if (!scripted_input) return buttons;
        const auto next=std::upper_bound(input_events.begin(),input_events.end(),std::uint64_t(tick),
            [](std::uint64_t frame,const capture::InputEvent& event) { return frame<event.frame; });
        const auto keys=next==input_events.begin() ? std::uint16_t{0x3ff} : (next-1)->keyinput;
        return static_cast<std::uint16_t>(~keys&0x3ffu);
    };
    GbaNetplayPacer pacer;
    GbaNetplayOutput output;
    std::string previous_title;
    bool closing=false;
    // Always-on stage record for the netplay loop: simulation (including
    // rollback resimulation), presentation and audio push per forwarded tick,
    // printed with the unit counters on every exit.
    struct NetplayStages {
        std::chrono::steady_clock::duration sim{}, present{}, audio{};
        std::uint64_t forwarded=0;
        ~NetplayStages() {
            const double n=forwarded ? double(forwarded) : 1.0;
            const auto ms=[n](auto d) { return std::chrono::duration<double,std::milli>(d).count()/n; };
            std::fprintf(stderr,"[GBA-STAGES] path=netplay frames=%llu sim_ms=%.4f present_ms=%.4f audio_push_ms=%.4f\n",
                static_cast<unsigned long long>(forwarded),ms(sim),ms(present),ms(audio));
            gba_stage_report_units("netplay",forwarded);
        }
    } stages;    while (true) {
        if (launch.pump_lobby) launch.pump_lobby();
        const auto events=window.pump();
        if (events.terminating) return 0; // keep the previous durable pair
        if (events.quit) {
            if (closing || match.phase()==GbaNetplayMatch::Phase::Starting) return 0;
            closing=true; match.request_checkpoint();
        }
        if (events.save_slot && match.phase()==GbaNetplayMatch::Phase::Running) {
            closing=true; match.request_checkpoint();
        }
        buttons=static_cast<std::uint16_t>(~events.keyinput&0x3ff);
        if (events.toggle_fullscreen) window.set_fullscreen(window.fullscreen() ? 0 : 1);
        if (events.window_bigger) window.adjust_scale(1);
        if (events.window_smaller) window.adjust_scale(-1);
        if (events.volume_up) window.set_volume(window.volume()+5);
        if (events.volume_down) window.set_volume(window.volume()-5);
        if (events.toggle_fps) window.set_fps_readout(!window.fps_readout());
        if (adaptive && presentation) {
            int width=0, height=0;
            if (window.drawable_size(&width,&height))
                presentation->request_width(gba_netplay_view_width(launch.view,width,height,
                    launch.view_policy.max_width));
        }
        // Pause, turbo, rewind and single-machine load never reach this
        // simulation. A save hotkey requests a confirmed paired save-and-leave.
        const auto now=GbaNetplayPacer::Clock::now();
        const auto step=match.poll(pacer.ready(now));
        stages.sim+=GbaNetplayPacer::Clock::now()-now;
        if (step==GbaNetplayMatch::Step::Forward) { pacer.forwarded(now); ++stages.forwarded; }
        if (match.phase()==GbaNetplayMatch::Phase::Failed)
            throw std::runtime_error(match.error());
        if (match.checkpoint_pending() && !boot.finish_tick) closing=true;
        if (match.phase()==GbaNetplayMatch::Phase::CheckpointReady) {
            std::string error;
            if (!match.store_checkpoint(checkpoint_absolute,&error))
                throw std::runtime_error(error);
            std::printf("netplay agreed tick=%u bytes=%zu machine=%u\n",match.checkpoint().next_tick,
                match.checkpoint().state.size(),launch.seat_machine[launch.local_seat]);
            std::printf("netplay replay=%llu view=%u\n",static_cast<unsigned long long>(match.replay_ticks()),
                static_cast<unsigned>(launch.view));
            std::printf("netplay saved pair=%s\n",checkpoint_absolute.string().c_str());
            const auto until=GbaNetplayPacer::Clock::now()+std::chrono::seconds(1);
            while (GbaNetplayPacer::Clock::now()<until) {
                if (launch.pump_lobby) launch.pump_lobby();
                window.pump(); match.poll(false); pacer.idle();
            }
            return 0;
        }
        const auto connection=match.connection();
        const auto status=connection.phase==GbaConnectionPhase::Reconnecting ?
            "Reconnecting "+gba_netplay_seat_names(connection.seats)+" ("+std::to_string((connection.grace_remaining_ms+999)/1000)+"s)" :
            match.phase()==GbaNetplayMatch::Phase::Starting ? std::string("Connecting") :
            (closing || (match.checkpoint_pending() && !boot.finish_tick)) ?
                std::string("Saving and leaving - close again to discard") :
            "Link cable - Player "+std::to_string(launch.seat_machine[launch.local_seat]+1)+" - Shift+F1 save and leave";
        const auto title=boot.title+" - "+status;
        if (title!=previous_title) { window.set_title(title.c_str()); previous_title=title; }
        if (match.take_output(output)) {
            // Canonical consoles keep no raster. After a mid-frame restore,
            // wait for a complete private presentation, while audio advances.
            const auto present_start=std::chrono::steady_clock::now();
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
            if (const auto frame=presentation->native_frame()) {
                const unsigned width=presentation->logical_width();
                if (!window.set_surface_size(width,160))
                    throw graphics_error("the netplay GPU surface could not resize");
                window.set_view_margins((width-240)/2,(width-240)-(width-240)/2,0,0);
                if (!window.present_native(frame))
                    throw graphics_error("the GPU could not present the netplay frame");
            }
#else
            if (const auto* pixels=presentation->pixels()) {
                const unsigned width=presentation->logical_width();
                if (!window.set_surface_size(width,160))
                    throw std::runtime_error("cannot resize netplay presentation surface");
                window.set_view_margins((width-240)/2,(width-240)-(width-240)/2,0,0);
                window.present(pixels,presentation->width(),presentation->height());
            }
#endif
            const auto audio_start=std::chrono::steady_clock::now();
            stages.present+=audio_start-present_start;
            std::size_t offset=0;
            for (const auto& block:output.audio_blocks) {
                window.push_audio_block(output.audio.data()+offset,block.count,block.rate);
                offset+=block.count;
            }
            stages.audio+=std::chrono::steady_clock::now()-audio_start;
        }
        if (step==GbaNetplayMatch::Step::Idle) pacer.idle();
    }
}
}
std::shared_ptr<GbaNetplayLaunch> make_gba_netplay_launch(std::string program,std::string build,
    std::string content,void (*setup)(GbaInstance&)) {
    auto launch=std::make_shared<GbaNetplayLaunch>();
    launch->program_id=std::move(program); launch->build_identity=std::move(build);
    launch->content_sha256=std::move(content); launch->setup_instance=setup; launch->run=run;
    return launch;
}
}
