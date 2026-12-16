#pragma once
#include "gba_high_resolution.h"
#include <cstdint>
#include <memory>
#include <vector>
struct SDL_Renderer;
struct SDL_Texture;
namespace gba { class GbaNativeDrawFrame; }
namespace gbarecomp {
namespace runtime { class ColorLut; }

// GPU consumer of immutable presentation jobs. GL symbols are loaded from SDL;
// unsupported contexts report unavailable. Native graphics require success.
// No guest state or live memory is read here. Destroy before the SDL renderer.
struct MarginObject {
    int x, y;
    uint16_t a0, a1, a2;
};
struct MarginScene {
    MarginObject parts[128]{};
    unsigned count{};
};
class HdGpuRenderer {
public:
    HdGpuRenderer();
    ~HdGpuRenderer();
    bool initialize(SDL_Renderer*, SDL_Texture* activation_texture);
    bool available() const;
    SDL_Texture* render(const gba::GbaHighResolutionFrame::DrawFrame&,
                        const runtime::ColorLut*);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    SDL_Texture* render_native(const gba::GbaNativeDrawFrame&,
                               const runtime::ColorLut*, unsigned scale_override = 0,
                               unsigned presentation_width = 0,
                               unsigned hud_background = 4, unsigned hud_rows = 0,
                               unsigned camera_mask = 0,
                               const gba::GbaNativeDrawFrame* previous = nullptr,
                               const MarginScene* scene = nullptr,
                               unsigned previous_weight = 32768);
    SDL_Texture* native_display(const runtime::ColorLut*);
    bool readback_native(std::vector<uint8_t>& rgb);
#endif
    bool readback(std::vector<uint8_t>& rgb, unsigned& width, unsigned& height);
    unsigned width() const;
    unsigned height() const;
    void reset(bool context_lost = false);
    // Cumulative host-only presentation counters (zero without GL/native jobs).
    struct NativeStats {
        uint64_t frames = 0, vram_bytes = 0, plane_bytes = 0, draw_calls = 0;
    };
    NativeStats native_stats() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace gbarecomp
