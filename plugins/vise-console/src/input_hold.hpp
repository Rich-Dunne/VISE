#pragma once

namespace vise::console {

// Keeps the game from seeing the keyboard and mouse while the console is open,
// for runners that read input themselves instead of through window messages
// (Vodka, for one, polls GetAsyncKeyState and reads the mouse as raw input on
// its own thread). While held:
// - the host executable's own imports of GetAsyncKeyState, GetKeyState and
//   GetKeyboardState report every key and mouse button up, and its
//   GetRawInputData reports no mouse motion, buttons or keys;
// - mouse button and wheel messages for the game window's thread are dropped
//   before they are dispatched (WH_GETMESSAGE);
// - controllers the runner reads through its SDL3 (LarpCity, Vodka) report
//   rest to the runner only: SDL3's jump-table entries for SDL_GetGamepadButton
//   and SDL_GetGamepadAxis are filtered by caller (sdl_read_filter.hpp);
// - PlayStation pads the runner reads straight from HID (ReVIctory) report
//   rest: the executable's ReadFile and GetOverlappedResult(Ex) imports
//   rewrite their input reports (restSonyReport).
// Only the host executable's import slots are patched, so VISE and its plugins
// still read real input. A no-op off Windows.
class InputHold {
public:
    InputHold();
    ~InputHold();
    InputHold(const InputHold&) = delete;
    InputHold& operator=(const InputHold&) = delete;

    void set(bool hold);
    bool patched() const;
};

} // namespace vise::console
