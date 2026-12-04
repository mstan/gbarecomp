#pragma once
#include <cstdint>

// Generated immutable code, including copied-RAM routines, belongs to one
// exact cartridge image. A profile never falls through to another cart table.
struct DispatchEntry {
    uint32_t addr;
    uint8_t thumb;
    uint8_t resume;
    void (*fn)(void);
};
struct RuntimeNativeRamTemplate;
struct RuntimeNativeRamEntry;
namespace gba { struct Mp2kNativeBinding; }
struct RuntimeNativeImageRange {
    uint32_t offset;
    uint32_t size;
};
struct RuntimeNativeImageDependencies {
    const RuntimeNativeImageRange* ranges;
    uint32_t count;
    bool complete;
};
struct RuntimeNativeProgram {
    const DispatchEntry* dispatch;
    uint32_t dispatch_count;
    const RuntimeNativeRamTemplate* ram_templates;
    uint32_t ram_template_count;
    const RuntimeNativeRamEntry* ram_entries;
    uint32_t ram_entry_count;
    const RuntimeNativeImageDependencies* image_dependencies = nullptr;
    const gba::Mp2kNativeBinding* mp2k_bindings = nullptr;
    uint32_t mp2k_binding_count = 0;
    // Old generated aggregate initializers remain unavailable by default.
    bool guest_instruction_accounting = false;
};

// Null restores the executable's original cart and RAM-template tables.
// Called once before publishing the cartridge or constructing machine state.
extern "C" void runtime_select_native_program(const RuntimeNativeProgram* program);
extern "C" void runtime_register_native_image_dependencies(
    const RuntimeNativeImageDependencies* dependencies);
extern "C" const RuntimeNativeImageDependencies* runtime_native_image_dependencies();
extern "C" void runtime_register_native_mp2k_bindings(
    const gba::Mp2kNativeBinding* bindings, uint32_t count);
extern "C" const gba::Mp2kNativeBinding* runtime_native_mp2k_bindings(uint32_t* count);
extern "C" void runtime_register_compiled_guest_instruction_accounting(
    bool bios, bool available);
