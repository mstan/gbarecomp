#include <recomp_persistence/atomic_file.h>
// snapshot.cpp — save-state container orchestrator. See snapshot.h.
//
// Container layout (all little-endian):
//
//   magic   "GBAS"              4 bytes
//   version u32                 == kSnapshotVersion
//   rom_sha1 40 bytes           ASCII hex; the load-time gate
//   section_count u32
//   sections[]                  each: tag u32 | payload_len u32 | payload
//
// Each subsystem owns its payload via serialize()/deserialize(); this
// file only frames them and enforces the header gate. Sections are
// keyed by a FourCC tag and looked up by tag on load. The declared section
// table must consume the complete container; unframed trailing bytes are
// rejected before any live subsystem is restored.

#include "snapshot.h"
#include "mod_state.h"
#include "file_replace.h"
#include <memory>

#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <unordered_map>
#include <vector>

#include "gba_bus.h"
#include "gba_ppu.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include "runtime_context.h"

// Defined in runtime_arm.cpp: 0 while the firmware boot intro runs.
extern "C" uint32_t g_bios_cart_started;

namespace gbarecomp::debug {

namespace {

constexpr char kMagic[4] = {'G', 'B', 'A', 'S'};

// FourCC section tags.
constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}
constexpr uint32_t TAG_CPU   = fourcc('C', 'P', 'U', '0');
constexpr uint32_t TAG_BUS   = fourcc('B', 'U', 'S', '0');
constexpr uint32_t TAG_IO    = fourcc('I', 'O', '_', '0');
constexpr uint32_t TAG_AUDIO = fourcc('A', 'U', 'D', '0');
constexpr uint32_t TAG_SAVE  = fourcc('S', 'A', 'V', '0');
constexpr uint32_t TAG_PPU   = fourcc('P', 'P', 'U', '0');
constexpr uint32_t TAG_META  = fourcc('M', 'E', 'T', 'A');
constexpr uint32_t TAG_MODS  = fourcc('M', 'O', 'D', 'S');
constexpr uint32_t TAG_TIME  = fourcc('T', 'I', 'M', 'E');

constexpr std::size_t kRomSha1Len = 40;

// Copy up to 40 hex chars of `sha1` into `buf[40]`, zero-padding the
// remainder. Shared by the write path and the load-time gate compare.
void fill_rom_sha1(char* buf, const char* sha1) {
    std::size_t n = 0;
    if (sha1) {
        for (; n < kRomSha1Len && sha1[n]; ++n) buf[n] = sha1[n];
    }
    for (std::size_t i = n; i < kRomSha1Len; ++i) buf[i] = 0;
}

// Append a tagged, length-prefixed section to `out`. `fill` writes the
// payload into a scratch writer; we copy its bytes in framed.
template <typename Fill>
void add_section(SnapshotWriter& out, uint32_t tag, Fill&& fill) {
    SnapshotWriter payload;
    fill(payload);
    out.u32(tag);
    out.u32(static_cast<uint32_t>(payload.size()));
    out.bytes(payload.buffer().data(), payload.size());
}

void serialize_cpu(SnapshotWriter& w,const SnapshotContext& ctx) {
    w.bytes(&g_cpu, sizeof(g_cpu));
    w.u32(g_bios_cart_started);
    char firmware_sha[kRomSha1Len];
    const auto* firmware=ctx.bus->bios();
    fill_rom_sha1(firmware_sha,firmware&&firmware->loaded()?firmware->sha1_hex().c_str():nullptr);
    w.bytes(firmware_sha,kRomSha1Len);
    uint32_t depth = runtime_call_stack_depth();
    const uint32_t* data = runtime_call_stack_data();
    w.u32(depth);
    for (uint32_t i = 0; i < depth; ++i) w.u32(data[i]);
    std::vector<RuntimeSwiContinuation> swi;
    runtime_capture_swi_context(swi);
    w.u32(static_cast<uint32_t>(swi.size()));
    for (const auto& slot : swi) { w.u32(slot.continuation); w.u32(slot.return_pc); }
}

bool deserialize_cpu(SnapshotReader& r,const SnapshotContext& ctx,bool commit,bool* firmware_mismatch=nullptr) {
    ArmCpuState cpu{};
    r.bytes(&cpu, sizeof(cpu));
    const uint32_t cart_started=r.u32();
    char firmware_sha[kRomSha1Len],expected_firmware[kRomSha1Len];
    r.bytes(firmware_sha,kRomSha1Len);
    if (!r.ok() || cart_started>1u) return false;
    const auto* firmware=ctx.bus->bios();
    fill_rom_sha1(expected_firmware,firmware&&firmware->loaded()?firmware->sha1_hex().c_str():nullptr);
    if (std::memcmp(firmware_sha,expected_firmware,kRomSha1Len)!=0) {
        if(firmware_mismatch)*firmware_mismatch=true;
        return false;
    }
    uint32_t depth = r.u32();
    if (!r.ok() || depth > 1024 || depth > r.remaining() / 4u) return false;
    std::vector<uint32_t> entries(depth, 0);
    for (uint32_t i = 0; i < depth; ++i) entries[i] = r.u32();
    const uint32_t count = r.u32();
    if (!r.ok() || count > kRuntimeSwiLimit || count > r.remaining() / 8u) return false;
    std::vector<RuntimeSwiContinuation> swi(count);
    for (auto& slot : swi) { slot.continuation = r.u32(); slot.return_pc = r.u32(); }
    if (!r.ok() || r.remaining() != 0) return false;
    if (commit) {
        g_cpu = cpu;
        g_bios_cart_started=cart_started;
        runtime_call_stack_restore(entries.data(), depth);
        runtime_restore_swi_context(swi);
    }
    return true;
}

void serialize_meta(SnapshotWriter& w, const SnapshotContext& ctx) {
    w.u64(ctx.taken          ? *ctx.taken          : 0);
    w.u64(ctx.cycles_elapsed ? *ctx.cycles_elapsed : 0);
    w.u64(ctx.vblank_count   ? *ctx.vblank_count   : 0);
}

void deserialize_meta(SnapshotReader& r, const SnapshotContext& ctx) {
    uint64_t taken  = r.u64();
    uint64_t cycles = r.u64();
    uint64_t vblank = r.u64();
    if (ctx.taken)          *ctx.taken          = taken;
    if (ctx.cycles_elapsed) *ctx.cycles_elapsed = cycles;
    if (ctx.vblank_count)   *ctx.vblank_count   = vblank;
}

}  // namespace

bool save_state_bytes(std::vector<uint8_t>* out, const SnapshotContext& ctx,
                      std::string* err) {
    if (!out) {
        if (err) *err = "snapshot: output buffer not provided";
        return false;
    }
    if (!ctx.bus || !ctx.ppu) {
        if (err) *err = "snapshot: bus/ppu not wired";
        return false;
    }

    char sha1[kRomSha1Len];
    fill_rom_sha1(sha1, ctx.rom_sha1);

    // A non-empty provider catalog requires its exact MODS identity on load.
    SnapshotWriter mods;
    const bool has_mod_state = ctx.mod_state && ctx.mod_state->size() != 0;
    if (has_mod_state && !ctx.mod_state->serialize(mods, err)) return false;

    SnapshotWriter w;
    w.bytes(kMagic, 4);
    w.u32(kSnapshotVersion);
    w.bytes(sha1, kRomSha1Len);
    w.u32(has_mod_state ? 9 : 8);  // section_count

    add_section(w, TAG_CPU,   [&](SnapshotWriter& s) { serialize_cpu(s,ctx); });
    add_section(w, TAG_BUS,   [&](SnapshotWriter& s) { ctx.bus->serialize(s); });
    add_section(w, TAG_IO,    [&](SnapshotWriter& s) { ctx.bus->io().serialize(s); });
    add_section(w, TAG_AUDIO, [&](SnapshotWriter& s) { ctx.bus->audio().serialize(s); });
    add_section(w, TAG_SAVE,  [&](SnapshotWriter& s) { ctx.bus->save().serialize(s); });
    add_section(w, TAG_PPU,   [&](SnapshotWriter& s) { ctx.ppu->serialize(s); });
    add_section(w, TAG_META,  [&](SnapshotWriter& s) { serialize_meta(s, ctx); });
    add_section(w, TAG_TIME, [&](SnapshotWriter& s) {
        RuntimeTimingContext timing;
        runtime_capture_timing_context(timing);
        s.u64(timing.cycles); s.u64(timing.vblank_starts); s.u64(timing.yielded_vblank);
        s.u64(timing.pending_cycles); s.u64(static_cast<uint64_t>(timing.event_budget));
    });
    if (has_mod_state) {
        w.u32(TAG_MODS);
        w.u32(static_cast<uint32_t>(mods.size()));
        w.bytes(mods.buffer().data(), mods.size());
    }

    *out = w.take_buffer();
    return true;
}

bool save_state(const char* path, const SnapshotContext& ctx, std::string* err) {
    std::vector<uint8_t> blob;
    if (!save_state_bytes(&blob, ctx, err)) return false;

    if (!recomp_atomic_file_store(path, blob.data(), blob.size())) {
        if (err) *err = "snapshot: atomic publication failed: " + std::string(path);
        return false;
    }
    return true;
}


bool load_state_bytes(const uint8_t* data, std::size_t size,
                      const SnapshotContext& ctx, std::string* err) {
    if (!ctx.bus || !ctx.ppu) {
        if (err) *err = "snapshot: bus/ppu not wired";
        return false;
    }

    if (!data || size == 0) {
        if (err) *err = "snapshot: empty/unreadable memory state";
        return false;
    }

    SnapshotReader head(data, size);
    char magic[4];
    head.bytes(magic, 4);
    if (std::memcmp(magic, kMagic, 4) != 0) {
        if (err) *err = "snapshot: bad magic (not a GBAS file)";
        return false;
    }
    uint32_t version = head.u32();
    if (version != kSnapshotVersion) {
        if (err) {
            *err = "snapshot: version mismatch (file v" +
                   std::to_string(version) + ", runtime v" +
                   std::to_string(kSnapshotVersion) + ")";
        }
        return false;
    }
    char file_sha1[kRomSha1Len];
    head.bytes(file_sha1, kRomSha1Len);
    if (ctx.rom_sha1 && *ctx.rom_sha1) {
        char want[kRomSha1Len];
        fill_rom_sha1(want, ctx.rom_sha1);
        if (std::memcmp(file_sha1, want, kRomSha1Len) != 0) {
            if (err) *err = "snapshot: ROM SHA-1 mismatch (state was saved "
                            "against a different ROM)";
            return false;
        }
    }
    uint32_t section_count = head.u32();
    if (!head.ok()) {
        if (err) *err = "snapshot: truncated header";
        return false;
    }

    // A section needs at least its tag and length.  Check that up front so a
    // malicious count cannot make the structural parser walk past the file.
    if (section_count > head.remaining() / 8u) {
        if (err) *err = "snapshot: impossible section count";
        return false;
    }

    // Index sections by tag → (offset, len) within blob.
    struct Span { std::size_t off; std::size_t len; };
    std::unordered_map<uint32_t, Span> sections;
    std::size_t cursor = size - head.remaining();
    for (uint32_t i = 0; i < section_count; ++i) {
        SnapshotReader sr(data + cursor, size - cursor);
        uint32_t tag = sr.u32();
        uint32_t len = sr.u32();
        if (!sr.ok()) {
            if (err) *err = "snapshot: truncated section header";
            return false;
        }
        const std::size_t payload_off = cursor + 8;
        if (payload_off > size || len > size - payload_off) {
            if (err) *err = "snapshot: section overruns file";
            return false;
        }
        if (sections.find(tag) != sections.end()) {
            if (err) *err = "snapshot: duplicate section";
            return false;
        }
        sections[tag] = Span{payload_off, len};
        cursor = payload_off + len;
    }

    if (cursor != size) {
        if (err) *err = "snapshot: trailing container data";
        return false;
    }

    // All gameplay-relevant sections must be present. META is advisory.
    const uint32_t required[] = {TAG_CPU, TAG_BUS, TAG_IO,
                                 TAG_AUDIO, TAG_SAVE, TAG_PPU, TAG_TIME};
    for (uint32_t tag : required) {
        if (sections.find(tag) == sections.end()) {
            if (err) *err = "snapshot: missing required section";
            return false;
        }
    }

    // MODS preflight happens after the immutable container/header checks, but
    // before CPU, bus, device, or provider restoration.  Thus a provider
    // catalog/schema mismatch cannot partially mutate guest state.
    const bool active_mod_catalog = ctx.mod_state && ctx.mod_state->size() != 0;
    auto mods_it = sections.find(TAG_MODS);
    if (active_mod_catalog && mods_it == sections.end()) {
        if (err) *err = "snapshot: missing MODS section for active mod catalog";
        return false;
    }
    if (mods_it != sections.end()) {
        SnapshotReader mods_reader(data + mods_it->second.off, mods_it->second.len);
        ModStateRegistry empty_catalog;
        const ModStateRegistry& catalog = ctx.mod_state ? *ctx.mod_state : empty_catalog;
        if (!catalog.preflight(mods_reader, err)) {
            if (err && err->empty()) *err = "snapshot: MODS preflight failed";
            return false;
        }
    }

    auto reader_for = [&](uint32_t tag) -> SnapshotReader {
        auto it = sections.find(tag);
        const uint8_t* base = (it == sections.end())
            ? nullptr : data + it->second.off;
        std::size_t len = (it == sections.end()) ? 0 : it->second.len;
        return SnapshotReader(base, len);
    };

    RuntimeTimingContext timing;
    {
        if (sections.at(TAG_TIME).len != 40) {
            if (err) *err = "snapshot: invalid timing section size";
            return false;
        }
        auto r = reader_for(TAG_TIME);
        timing.cycles=r.u64(); timing.vblank_starts=r.u64(); timing.yielded_vblank=r.u64();
        timing.pending_cycles=r.u64(); timing.event_budget=static_cast<int64_t>(r.u64());
        if (timing.pending_cycles > gba::GbaPpu::kCyclesPerFrame ||
            timing.event_budget < 0 || timing.event_budget > gba::GbaPpu::kCyclesPerFrame) {
            if (err) *err = "snapshot: invalid pending device timing";
            return false;
        }
    }

    {
        SnapshotReader r = reader_for(TAG_CPU);
        bool firmware_mismatch=false;
        if (!deserialize_cpu(r,ctx,false,&firmware_mismatch)) {
            if (err) *err=firmware_mismatch?"snapshot: BIOS selection differs from the saved state":"snapshot: invalid CPU continuation";
            return false;
        }
    }
    {
        // Stereo PCM changes the audio payload. Validate its bounded ring and
        // cursors before touching any live CPU, memory, or persistent progress.
        auto staged = std::make_unique<gba::GbaAudio>();
        auto r = reader_for(TAG_AUDIO);
        staged->deserialize(r);
        if (!r.ok() || r.remaining() != 0) {
            if (err) *err = "snapshot: invalid audio payload";
            return false;
        }
    }
    { SnapshotReader r = reader_for(TAG_CPU);   deserialize_cpu(r,ctx,true); }
    { SnapshotReader r = reader_for(TAG_BUS);   ctx.bus->deserialize(r); }
    { SnapshotReader r = reader_for(TAG_IO);    ctx.bus->io().deserialize(r); }
    // WAITCNT arrived with the IO page; re-derive the bus wait-state table.
    ctx.bus->refresh_waitstates();
    { SnapshotReader r = reader_for(TAG_AUDIO); ctx.bus->audio().deserialize(r); }
    { SnapshotReader r = reader_for(TAG_SAVE);  ctx.bus->save().deserialize(r); }
    { SnapshotReader r = reader_for(TAG_PPU);   ctx.ppu->deserialize(r); }
    if (sections.find(TAG_META) != sections.end()) {
        SnapshotReader r = reader_for(TAG_META);
        deserialize_meta(r, ctx);
    }
    if (mods_it != sections.end() && ctx.mod_state && ctx.mod_state->size() != 0) {
        SnapshotReader mods_reader(data + mods_it->second.off, mods_it->second.len);
        // A matching payload was already preflighted above.  Restore is a
        // provider contract, not a recoverable error path: guest state is now
        // live, so continuing after a provider violation would be unsafe.
        if (!ctx.mod_state->restore(mods_reader, err)) std::abort();
    }
    runtime_restore_timing_context(timing);

    return true;
}

bool load_state(const char* path, const SnapshotContext& ctx, std::string* err) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        if (err) *err = std::string("snapshot: cannot open for read: ") + path;
        return false;
    }
    const std::streamoff file_size = f.tellg();
    if (file_size <= 0) {
        if (err) *err = std::string("snapshot: empty/unreadable: ") + path;
        return false;
    }
    std::vector<uint8_t> blob(static_cast<std::size_t>(file_size));
    f.seekg(0, std::ios::beg);
    f.read(reinterpret_cast<char*>(blob.data()),
           static_cast<std::streamsize>(blob.size()));
    if (!f) {
        if (err) *err = std::string("snapshot: read failed: ") + path;
        return false;
    }
    return load_state_bytes(blob.data(), blob.size(), ctx, err);
}

}  // namespace gbarecomp::debug
