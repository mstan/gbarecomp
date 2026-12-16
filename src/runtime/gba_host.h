// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct GbaHost GbaHost;
// Version of every declaration below. The embedding host checks it once
// before gba_host_create and refuses a mismatched library; out-structs
// also carry their caller's size so a stale layout is refused per call.
#define GBA_HOST_ABI_VERSION 8u
uint32_t gba_host_abi_version(void);
// path = named card, "" opens picker, NULL polls. Positive strip byte
// count, 0 cancelled, -1 invalid, -2 picker pending.
typedef int (*GbaHostCardLoader)(const char*,uint8_t*,unsigned,char*,unsigned,char*,unsigned);
// Ten SDL scancodes in GBA key register order. A physical gamepad
// supplies the existing per-field key mask instead of local keyboard events.
void gba_host_reader_files(GbaHost*,GbaHostCardLoader,const int* keys,bool pad);
bool gba_host_reader_ready(GbaHost*);
unsigned gba_host_reader_strip(GbaHost*);
bool gba_host_reader_scan(GbaHost*);
#if GBARECOMP_HOST_REVIEW
bool gba_host_reader_card(GbaHost*,const char* path);
bool gba_host_reader_capture(GbaHost*,uint8_t* rgb);
#endif
// All calls use the same host thread. Timestamps are absolute GBA cycles.
// Bit i attaches a machine to port i. Gaps stay physically disconnected.
GbaHost* gba_host_create_ports(unsigned mask, const char* identity, bool hidden, bool muted);
// A single optional device. Probes and cancelled downloads do not open
// a window or audio device. Output starts after the multiboot handoff.
GbaHost* gba_host_create_accessory(unsigned port, const char* identity, bool hidden, bool muted);
GbaHost* gba_host_create(unsigned count, const char* identity, bool hidden, bool muted);

// Optional world-space margin objects. A begin/end pair replaces one port's
// display list. Objects are resolved from EWRAM on the simulation thread.
void gba_host_begin_objects(GbaHost*, unsigned port);
void gba_host_add_object(GbaHost*, unsigned port, int x, int y, unsigned bank,
                         unsigned frame, unsigned parts, unsigned priority);
void gba_host_end_objects(GbaHost*, unsigned port);

// Host-cost stages inside gba_host_transfer_begin and gba_host_update. The
// observer (optional) is called on the same thread whenever the library
// changes stage, and with GBA_HOST_STAGE_RETURN just before it returns.
// It must not call back into this library. Observation only: installing
// it changes no guest-visible behaviour.
enum GbaHostStage {
    GBA_HOST_STAGE_RETURN = 0,
    GBA_HOST_STAGE_ADVANCE,   // GBA execution catching up to the caller's clock
    GBA_HOST_STAGE_PROTOCOL,  // Joy Bus / JoyBoot transaction itself
    GBA_HOST_STAGE_EVENTS,    // window event pump
    GBA_HOST_STAGE_DRAW,      // presenter: GL planes, draws, context switch and swap
    GBA_HOST_STAGE_AUDIO,     // audio drain, resample and queue
};
typedef void (*GbaHostStageFn)(void* user, unsigned stage);
void gba_host_set_stage_observer(GbaHost*, GbaHostStageFn, void* user);

// Why a transfer produced no response (GbaHostTransfer.reason).
enum GbaHostTransferReason {
    GBA_HOST_TRANSFER_OK = 0,
    GBA_HOST_TRANSFER_NO_BUFFER,      // empty command
    GBA_HOST_TRANSFER_NOT_JOY_MODE,   // RCNT bits 14-15 != 3
    GBA_HOST_TRANSFER_SERIAL_DEVICE,  // a link-cable/wireless endpoint owns SIO
    GBA_HOST_TRANSFER_SIZE,           // command/response length mismatch
    GBA_HOST_TRANSFER_UNKNOWN_COMMAND,
    GBA_HOST_TRANSFER_BOOT_PHASE,     // JoyBoot: command not valid in this phase
    GBA_HOST_TRANSFER_BOOT_LENGTH,    // JoyBoot: bad length key
    GBA_HOST_TRANSFER_BOOT_CAPACITY,  // JoyBoot: image larger than EWRAM window
    GBA_HOST_TRANSFER_BOOT_DOWNLOAD,  // JoyBoot: data word outside the download
    GBA_HOST_TRANSFER_BOOT_CRC,       // JoyBoot: checksum mismatch, back to waiting
    GBA_HOST_TRANSFER_OTHER,
    GBA_HOST_TRANSFER_REASONS
};
// One transaction as the handheld saw it. Registers are raw I/O bytes read
// without side effects: before = after catching up, before the command;
// after = when the reply is prepared. Set size = sizeof(GbaHostTransfer).
typedef struct GbaHostTransfer {
    uint32_t size;
    uint8_t command, tx, rx, result;          // result: 1 response, 0 none
    uint8_t reason, phase_before, phase_after, halted;
    uint16_t rcnt_before, rcnt_after, joycnt_before, joycnt_after;
    uint16_t joystat_before, joystat_after, ie, if_reg;
    uint32_t pc, cpsr;                        // handheld CPU at the transaction
    uint64_t gba_cycle;                       // handheld session clock
    uint8_t out[5], in[5];                    // first bytes sent / received
} GbaHostTransfer;
// 1 response, 0 no response, -1 terminal execution error.
int gba_host_transfer(GbaHost*, unsigned port, uint64_t now, uint8_t* bytes, unsigned tx, unsigned rx);
// The same transaction at its two Joy Bus points: begin at the cycle the
// console's request has arrived (reply in place, *finish for end), end at
// the cycle the reply has left (JOYCNT flag, JOY interrupt). begin returns
// as gba_host_transfer; end returns 0, or -1 on a terminal error.
int gba_host_transfer_begin(GbaHost*, unsigned port, uint64_t now, uint8_t* bytes, unsigned tx, unsigned rx,
                            uint32_t* finish, GbaHostTransfer* record);
int gba_host_transfer_end(GbaHost*, unsigned port, uint64_t now, uint32_t finish);
// 1 continue, 0 window closed, -1 terminal error.
int gba_host_update(GbaHost*, uint64_t now, const uint16_t* keys);

// Cumulative per-port counters. Set size = sizeof(GbaHostStatus) first.
enum { GBA_HOST_YIELD_KINDS = 7 };
// yields[]: 0 returned, 1 deadline, 2 unsafe instruction (I/O), 3 reference
// instruction mode, 4 IRQ entry, 5 IRQ return, 6 left the machine halted.
typedef struct GbaHostStatus {
    uint32_t size;
    uint64_t frames, transfers;
    uint32_t phase, received, pc, buttons, command, failures;
    uint64_t run_until, passes, slices, cycles, halted_skips, halt_wakes;
    uint64_t yields[GBA_HOST_YIELD_KINDS];
    uint64_t native_frames, presents;
    uint64_t gl_frames, gl_vram_bytes, gl_plane_bytes, gl_draws;
    uint64_t failure_reasons[GBA_HOST_TRANSFER_REASONS];
} GbaHostStatus;
bool gba_host_status(GbaHost*, unsigned port, GbaHostStatus*);
// Library-wide counters shared by every port. Set size first.
typedef struct GbaHostTotals {
    uint32_t size;
    uint64_t presenter_ns; // Completed draws, including swaps. May overlap simulation.
    uint64_t instruction_ticks, block_boundaries, bus_calls, device_runs, scanlines;
} GbaHostTotals;
bool gba_host_totals(GbaHost*, GbaHostTotals*);
// Same-host multiboot checkpoints. The owner captures and restores all ports
// between Joy Bus operations. A failed restore must abort or restore a backup.
typedef struct GbaHostCheckpoint GbaHostCheckpoint;
GbaHostCheckpoint* gba_host_capture(GbaHost*);
bool gba_host_restore(GbaHost*, const GbaHostCheckpoint*);
uint32_t gba_host_checkpoint_digest(const GbaHostCheckpoint*);
void gba_host_checkpoint_close(GbaHostCheckpoint*);
void gba_host_replaying(GbaHost*, bool);
void gba_host_destroy(GbaHost*);
#ifdef __cplusplus
}
#endif
