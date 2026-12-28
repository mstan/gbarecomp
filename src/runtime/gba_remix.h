/* SPDX-License-Identifier: MIT
 * Engine-level 2D runtime visual remix hook for gbarecomp.
 * Zero-cost no-op when no remix plugin is enabled or loaded.
 */
#ifndef GBA_REMIX_H
#define GBA_REMIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "recomp_remix_abi.h"

#ifdef __cplusplus
namespace gba {
class GbaPpu;
}

extern "C" {
#endif

void gba_remix_init(const char* game_id, const char* display_name, bool enabled);
bool gba_remix_is_active(void);
void gba_remix_poll(bool* paused_io);
void gba_remix_set_netplay(bool active);
void gba_remix_shutdown_plugin(void);

#ifdef __cplusplus
}

namespace gbarecomp {

void gba_remix_prepare_frame(gba::GbaPpu* ppu);
void gba_remix_on_frame(const gba::GbaPpu& ppu, const uint8_t* rgb888, int width, int height);
bool gba_remix_get_hd_frame_rgb888(const uint8_t** out_rgb, int* out_width, int* out_height);
void gba_remix_shutdown(gba::GbaPpu* ppu);

}  // namespace gbarecomp
#endif

#endif /* GBA_REMIX_H */
