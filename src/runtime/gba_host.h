// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct GbaHost GbaHost;
// All calls use the same host thread. Timestamps are absolute GBA cycles.
GbaHost* gba_host_create(unsigned count, const char* identity, bool hidden, bool muted);
// 1 response, 0 no response, -1 terminal execution error.
int gba_host_transfer(GbaHost*, unsigned port, uint64_t now, uint8_t* bytes, unsigned tx, unsigned rx);
// 1 continue, 0 window closed, -1 terminal error.
int gba_host_update(GbaHost*, uint64_t now, const uint16_t* keys);
typedef struct GbaHostStatus {
    uint64_t frames, transfers;
    uint32_t phase, received, pc, buttons, command, failures;
} GbaHostStatus;
bool gba_host_status(GbaHost*, unsigned port, GbaHostStatus*);
void gba_host_destroy(GbaHost*);
#ifdef __cplusplus
}
#endif
