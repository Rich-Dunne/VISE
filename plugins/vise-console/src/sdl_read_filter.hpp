#pragma once

#include <cstdint>
#include <cstring>

namespace vise::console {

// Runners such as LarpCity and Vodka read every controller (Xbox ones too)
// through the SDL3 they load, polling SDL_GetGamepadButton and
// SDL_GetGamepadAxis, so the xinput1_4 proxy cannot hide them. SDL3 builds its
// exports on its dynamic API: each export is a single indirect jump through a
// pointer in SDL's jump table. While input is held the console points the two
// getters' entries at filters that report rest to calls coming from the runner
// executable and pass every other caller (VISE plugins such as vise-menu)
// through, so SDL's mappings and state stay untouched.
//
// Portable helpers; the filters and the patching live in input_hold.cpp.

// The jump-table entry behind an SDL export: `jmp qword ptr [rip+disp32]`,
// with or without a REX.W prefix (or a leading endbr64). nullptr for any other code (an SDL built
// without its dynamic API), which the console then leaves alone.
inline void** sdlJumpSlot(const uint8_t* code)
{
    if (!code)
        return nullptr;
    size_t at = 0;
    if (code[0] == 0xF3 && code[1] == 0x0F && code[2] == 0x1E && code[3] == 0xFA)
        at = 4; // endbr64, in builds with control-flow protection.
    if (code[at] == 0x48)
        ++at;
    if (code[at] != 0xFF || code[at + 1] != 0x25)
        return nullptr;
    int32_t disp = 0;
    std::memcpy(&disp, code + at + 2, sizeof(disp));
    const uint8_t* next = code + at + 6;
    return reinterpret_cast<void**>(const_cast<uint8_t*>(next + disp));
}

// True when an address lies in [base, base + size): the runner executable's
// image, for a filter's return address.
inline bool inImage(const void* address, const void* base, size_t size)
{
    const auto at = reinterpret_cast<uintptr_t>(address), start = reinterpret_cast<uintptr_t>(base);
    return base && at >= start && at - start < size;
}

} // namespace vise::console
