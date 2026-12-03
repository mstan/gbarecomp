#pragma once
#include <array>
#include <cstdint>

namespace gen3 {
// Reviewed, ROM-specific data layouts supplied by the title. The renderer
// never executes reference-decomp code or writes to guest memory.
struct MapLayout {
    unsigned bytes = 24;
    unsigned border_dimensions = 0; // optional byte-sized width/height offset
    unsigned attributes = 16, attribute_bytes = 2, layer_shift = 12;
    unsigned primary_metatiles = 512, layer_mask = 0xF;
};
struct TiledWeather {
    std::uint32_t address = 0;
    unsigned current_offset = 0, loaded_offset = 0, sprite_offset = 0;
    unsigned kind = 0, sprite_count = 0;
};
struct Profile {
    const char* name;
    MapLayout map_layout;
    std::uint32_t main, overworld, map_header, backup_map, save_block, camera, map_groups;
    bool indirect_save;
    std::uint32_t objects, sprites, offset_x, offset_y, windows;
    std::uint32_t doors;
    unsigned door_count;
    std::uint32_t graphics, facing, face_anims, priorities, palette_sets, reflection_type, special_palette;
    unsigned graphics_count, movement_count;
    unsigned templates_offset, flags_offset, vars_offset, flag_count;
    std::uint32_t special_flags;
    // A zero windows address selects published tile-frame rectangles.
    std::uint32_t standard_frame, dialogue_frame, cursor_sprites;
    unsigned subsprite_stride = 4;
    std::array<unsigned, 3> excluded_graphics{0xFFFF, 0xFFFF, 0xFFFF};
    unsigned door_tall_type = 0xFF, door_wide_type = 0xFF;
    unsigned door_first_tile = 1016, door_wide_first_tile = 1008;
    TiledWeather weather;
    const char* mod_package = nullptr;
    std::array<const char*, 2> activation_plugins{};
};
const Profile& game_profile(); // implemented and hash-gated by the title
} // namespace gen3
