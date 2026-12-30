// gba_remix.h -- optional Visual Remix presentation adapter.
//
// Compile-time adapter for recomp-remix-api (recomp_remix_api.h). Built only
// when GBARECOMP_ENABLE_VISUAL_REMIX is set; a build without it contains none
// of this code.
//
// Presentation only, read-only inputs. The adapter is activated strictly by an
// enabled data-only .gbamod package that names the trusted plugin
// "gbarecomp.visual_remix". There is no runtime library loading, no
// environment variable, no config.ini key and no startup probe. With no remix
// package enabled, nothing is logged, no PPU observer is installed and the
// present-time hook is one null check.
#pragma once

#include <cstddef>
#include <cstdint>

namespace gba { class GbaPpu; }

namespace gbarecomp::remix {

inline constexpr char kPluginId[] = "gbarecomp.visual_remix";

// Register the plugin with the mod runtime. Call once before the catalog is
// initialized. Registration alone changes nothing.
void register_mod_plugin();

// Supply the running game's verified identity. Activates the package the mod
// runtime selected, if any; does not read the disk otherwise.
void set_identity(const char* game_id, const char* display_name);

// Activate directly from a package root (used by the plugin callback and by
// tests). Fails closed. Returns the RrmxStatus value; 0 is success.
int activate_package(const char* game_id, const char* display_name,
                     const char* package_root, char* error, std::size_t error_cap);

bool active() noexcept;

// While this object lives, an active remix observes `ppu` through its
// read-only PresentationObserver seam to list the picture's layers and
// sprites. The observer is installed only while a package is active and only
// when the PPU has no observer of its own. Destroys the remix context first.
class PpuBinding {
public:
    explicit PpuBinding(gba::GbaPpu& ppu);
    ~PpuBinding();
    PpuBinding(const PpuBinding&) = delete;
    PpuBinding& operator=(const PpuBinding&) = delete;
};

// Process one finished RGB888 picture. The input is never modified. Returns
// the remixed RGB888 picture and its size, or nullptr when inactive or when
// the core produced nothing, so ordinary presentation continues. The pointer
// stays valid until the next call.
const std::uint8_t* process(const std::uint8_t* rgb888, unsigned width, unsigned height,
                            unsigned* out_width, unsigned* out_height);

// Build version text. With no core linked this returns `base` itself (the
// same pointer, null included) and leaves `out` untouched.
const char* format_build_version(const char* base, char* out, std::size_t cap);

// Destroy the remix context first, then release every host buffer.
void shutdown();

}  // namespace gbarecomp::remix
