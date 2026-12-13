#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace {

struct XInputGamepadRaw {
    std::uint16_t wButtons;
    std::uint8_t bLeftTrigger;
    std::uint8_t bRightTrigger;
    std::int16_t sThumbLX;
    std::int16_t sThumbLY;
    std::int16_t sThumbRX;
    std::int16_t sThumbRY;
};

static_assert(sizeof(XInputGamepadRaw) == 12u);

struct XInputStateRaw {
    std::uint32_t dwPacketNumber;
    XInputGamepadRaw Gamepad;
};

static_assert(sizeof(XInputStateRaw) == 16u);

struct XInputVibrationRaw {
    std::uint16_t wLeftMotorSpeed;
    std::uint16_t wRightMotorSpeed;
};

static_assert(sizeof(XInputVibrationRaw) == 4u);

struct XInputCapabilitiesRaw {
    std::uint8_t Type;
    std::uint8_t SubType;
    std::uint16_t Flags;
    XInputGamepadRaw Gamepad;
    XInputVibrationRaw Vibration;
};

static_assert(sizeof(XInputCapabilitiesRaw) == 20u);

struct XInputBatteryRaw {
    std::uint8_t BatteryType;
    std::uint8_t BatteryLevel;
};

struct XInputKeystrokeRaw {
    std::uint16_t VirtualKey;
    wchar_t Unicode;
    std::uint16_t Flags;
    std::uint8_t UserIndex;
    std::uint8_t HidCode;
};

using XInputGetStateFn = DWORD(WINAPI*)(DWORD, void*);
using XInputSetStateFn = DWORD(WINAPI*)(DWORD, void*);
using XInputGetCapabilitiesFn = DWORD(WINAPI*)(DWORD, DWORD, void*);
using XInputEnableFn = void(WINAPI*)(BOOL);
using XInputGetBatteryFn = DWORD(WINAPI*)(DWORD, BYTE, void*);
using XInputGetKeystrokeFn = DWORD(WINAPI*)(DWORD, DWORD, void*);
using XInputGetAudioDeviceIdsFn = DWORD(WINAPI*)(DWORD, LPWSTR, UINT*, LPWSTR, UINT*);
using SetSuppressMaskFn = void(WINAPI*)(std::uint16_t);
using ClaimSuppressFn = void(WINAPI*)(std::int32_t);
using GetSuppressMaskFn = std::uint32_t(__cdecl*)(void);
using GetRawStateFn = DWORD(WINAPI*)(DWORD, void*);
using SetVirtualPadFn = void(__cdecl*)(const XInputGamepadRaw*, std::int32_t);
using HasPhysicalPadFn = std::int32_t(__cdecl*)(std::uint32_t);
using SetVirtualPadModeFn = std::int32_t(__cdecl*)(std::uint32_t);
using GetVirtualPadModeFn = std::uint32_t(__cdecl*)(void);

constexpr std::uint32_t kVirtualPadModeFallback = 0u;
constexpr std::uint32_t kVirtualPadModeMerge = 1u;

constexpr std::uint16_t kBtnDpadUp = 0x0001u;
constexpr std::uint16_t kBtnDpadDown = 0x0002u;
constexpr std::uint16_t kBtnDpadLeft = 0x0004u;
constexpr std::uint16_t kBtnDpadRight = 0x0008u;
constexpr std::uint16_t kBtnGuide = 0x0400u;
constexpr std::uint16_t kBtnA = 0x1000u;
constexpr std::uint16_t kBtnB = 0x2000u;
constexpr std::uint16_t kBtnX = 0x4000u;
constexpr std::uint16_t kBtnY = 0x8000u;
constexpr std::uint16_t kMenuSuppressMask =
    kBtnDpadUp | kBtnDpadDown | kBtnDpadLeft | kBtnDpadRight | kBtnA | kBtnB | kBtnX;

int fail(const char* msg)
{
    std::fprintf(stderr, "vise_xinput_proxy_tests FAIL: %s\n", msg);
    return 1;
}

template <typename Fn>
bool resolve_export(HMODULE mod, const char* name, Fn& out) noexcept
{
    out = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(mod, name)));
    return out != nullptr;
}

struct ScopedModule {
    HMODULE handle = nullptr;
    ~ScopedModule()
    {
        if (handle != nullptr) {
            FreeLibrary(handle);
        }
    }
    bool unload() noexcept
    {
        if (handle == nullptr) {
            return true;
        }
        HMODULE h = handle;
        handle = nullptr;
        return FreeLibrary(h) != 0;
    }
};

std::wstring utf8_to_wide(const char* s)
{
    if (s == nullptr || *s == '\0') {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (needed <= 1) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), needed);
    return out;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        return fail("missing path to xinput1_4.dll");
    }

    // Ensure the proxy never attempts to bootstrap vise_core.dll during unit testing.
    SetEnvironmentVariableW(L"VISE_XINPUT_NO_BOOTSTRAP", L"1");

    const std::wstring dll_path = utf8_to_wide(argv[1]);
    if (dll_path.empty()) {
        return fail("invalid DLL path argument");
    }

    ScopedModule proxy{LoadLibraryExW(
        dll_path.c_str(),
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)};
    if (proxy.handle == nullptr) {
        std::fprintf(stderr, "LoadLibraryExW failed with error %lu\n",
                     static_cast<unsigned long>(GetLastError()));
        return fail("could not load xinput1_4.dll");
    }

    // Confirm no core bootstrap occurred.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (GetModuleHandleW(L"vise_core.dll") != nullptr) {
        return fail("VISE_XINPUT_NO_BOOTSTRAP=1 failed to suppress vise_core.dll bootstrap");
    }

    XInputGetStateFn get_state = nullptr;
    XInputGetStateFn get_state_ex = nullptr;
    XInputSetStateFn set_state = nullptr;
    XInputGetCapabilitiesFn get_caps = nullptr;
    XInputEnableFn xinput_enable = nullptr;
    XInputGetBatteryFn get_battery = nullptr;
    XInputGetKeystrokeFn get_keystroke = nullptr;
    XInputGetAudioDeviceIdsFn get_audio = nullptr;
    SetSuppressMaskFn set_suppress_mask = nullptr;
    GetSuppressMaskFn get_suppress_mask = nullptr;
    ClaimSuppressFn claim_suppress = nullptr;
    GetRawStateFn get_raw_state = nullptr;
    SetVirtualPadFn set_virtual_pad = nullptr;
    HasPhysicalPadFn has_physical_pad = nullptr;
    SetVirtualPadModeFn set_virtual_pad_mode = nullptr;
    GetVirtualPadModeFn get_virtual_pad_mode = nullptr;

    if (!resolve_export(proxy.handle, "XInputGetState", get_state) ||
        !resolve_export(proxy.handle, "XInputSetState", set_state) ||
        !resolve_export(proxy.handle, "XInputGetCapabilities", get_caps) ||
        !resolve_export(proxy.handle, "XInputEnable", xinput_enable) ||
        !resolve_export(proxy.handle, "XInputGetBatteryInformation", get_battery) ||
        !resolve_export(proxy.handle, "XInputGetKeystroke", get_keystroke) ||
        !resolve_export(proxy.handle, "XInputGetAudioDeviceIds", get_audio) ||
        !resolve_export(proxy.handle, "vise_xinput_set_suppress_mask", set_suppress_mask) ||
        !resolve_export(proxy.handle, "vise_xinput_get_suppress_mask", get_suppress_mask) ||
        !resolve_export(proxy.handle, "vise_xinput_claim_suppress", claim_suppress) ||
        !resolve_export(proxy.handle, "vise_xinput_get_raw_state", get_raw_state) ||
        !resolve_export(proxy.handle, "vise_xinput_set_virtual_pad", set_virtual_pad) ||
        !resolve_export(proxy.handle, "vise_xinput_has_physical_pad", has_physical_pad) ||
        !resolve_export(proxy.handle, "vise_xinput_set_virtual_pad_mode", set_virtual_pad_mode) ||
        !resolve_export(proxy.handle, "vise_xinput_get_virtual_pad_mode", get_virtual_pad_mode)) {
        return fail("missing expected named export on xinput1_4.dll");
    }

    get_state_ex = reinterpret_cast<XInputGetStateFn>(reinterpret_cast<void*>(
        GetProcAddress(proxy.handle, reinterpret_cast<LPCSTR>(static_cast<std::uintptr_t>(100u)))));
    if (get_state_ex == nullptr) {
        return fail("missing ordinal @100 (XInputGetStateEx) export on xinput1_4.dll");
    }

    // SDL2 and SDL3 load XInputGetCapabilitiesEx by ordinal.
    using GetCapabilitiesExFn = DWORD(WINAPI*)(DWORD, DWORD, DWORD, void*);
    const auto get_caps_ex = reinterpret_cast<GetCapabilitiesExFn>(reinterpret_cast<void*>(
        GetProcAddress(proxy.handle, reinterpret_cast<LPCSTR>(static_cast<std::uintptr_t>(108u)))));
    if (get_caps_ex == nullptr) {
        return fail("missing ordinal @108 (XInputGetCapabilitiesEx) export on xinput1_4.dll");
    }
    {
        unsigned char caps_ex[32]{};
        if (get_caps_ex(1u, 0u, 0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetCapabilitiesEx(1, 0, 0, nullptr) must return ERROR_BAD_ARGUMENTS");
        if (get_caps_ex(1u, 4u, 0u, caps_ex) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("XInputGetCapabilitiesEx(>=4) must return ERROR_DEVICE_NOT_CONNECTED");
    }

    // 1. Null-pointer and invalid user-index safety (virtual pad disabled).
    {
        XInputStateRaw st{};
        XInputCapabilitiesRaw caps{};
        XInputVibrationRaw vib{};
        XInputBatteryRaw batt{};
        XInputKeystrokeRaw ks{};

        if (get_state(0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetState(0, nullptr) must return ERROR_BAD_ARGUMENTS");
        if (get_state_ex(0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetStateEx(0, nullptr) must return ERROR_BAD_ARGUMENTS");
        if (get_raw_state(0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("vise_xinput_get_raw_state(0, nullptr) must return ERROR_BAD_ARGUMENTS");
        if (get_caps(0u, 0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetCapabilities(0, 0, nullptr) must return ERROR_BAD_ARGUMENTS");
        if (get_caps(0u, 0x10u, &caps) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetCapabilities(0, invalidFlags, &caps) must return ERROR_BAD_ARGUMENTS");
        if (set_state(0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputSetState(0, nullptr) must return ERROR_BAD_ARGUMENTS");
        if (get_battery(0u, 0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetBatteryInformation(0, 0, nullptr) must return ERROR_BAD_ARGUMENTS");
        if (get_keystroke(0u, 0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetKeystroke(0, 0, nullptr) must return ERROR_BAD_ARGUMENTS");

        constexpr DWORD kInvalidSlots[] = {4u, 5u, 254u, 0xFFFFFFFFu};
        for (DWORD idx : kInvalidSlots) {
            if (get_state(idx, &st) != ERROR_DEVICE_NOT_CONNECTED)
                return fail("XInputGetState(>=4) must return ERROR_DEVICE_NOT_CONNECTED");
            if (get_state_ex(idx, &st) != ERROR_DEVICE_NOT_CONNECTED)
                return fail("XInputGetStateEx(>=4) must return ERROR_DEVICE_NOT_CONNECTED");
            if (get_raw_state(idx, &st) != ERROR_DEVICE_NOT_CONNECTED)
                return fail("vise_xinput_get_raw_state(>=4) must return ERROR_DEVICE_NOT_CONNECTED");
            if (get_caps(idx, 0u, &caps) != ERROR_DEVICE_NOT_CONNECTED)
                return fail("XInputGetCapabilities(>=4) must return ERROR_DEVICE_NOT_CONNECTED");
            if (set_state(idx, &vib) != ERROR_DEVICE_NOT_CONNECTED)
                return fail("XInputSetState(>=4) must return ERROR_DEVICE_NOT_CONNECTED");
            if (get_battery(idx, 0u, &batt) != ERROR_DEVICE_NOT_CONNECTED)
                return fail("XInputGetBatteryInformation(>=4) must return ERROR_DEVICE_NOT_CONNECTED");
            if (get_audio(idx, nullptr, nullptr, nullptr, nullptr) != ERROR_DEVICE_NOT_CONNECTED)
                return fail("XInputGetAudioDeviceIds(>=4) must return ERROR_DEVICE_NOT_CONNECTED");
            if (has_physical_pad(idx) != 0)
                return fail("vise_xinput_has_physical_pad(>=4) must return 0");
            if (get_keystroke(idx, 0u, &ks) != ERROR_DEVICE_NOT_CONNECTED)
                return fail("XInputGetKeystroke(>=4 != 0xFF) must return ERROR_DEVICE_NOT_CONNECTED");
        }
    }

    // 1b. Virtual pad mode: fallback by default, merge on request, unknown modes refused.
    if (get_virtual_pad_mode() != kVirtualPadModeFallback)
        return fail("the virtual pad mode must start as 0 (fallback: a real pad on slot 0 wins)");
    if (set_virtual_pad_mode(2u) != 0 || get_virtual_pad_mode() != kVirtualPadModeFallback)
        return fail("vise_xinput_set_virtual_pad_mode must refuse unknown modes and change nothing");
    if (set_virtual_pad_mode(kVirtualPadModeMerge) != 1 || get_virtual_pad_mode() != kVirtualPadModeMerge)
        return fail("vise_xinput_set_virtual_pad_mode(1) must switch to merge mode");
    if (set_virtual_pad_mode(kVirtualPadModeFallback) != 1 ||
        get_virtual_pad_mode() != kVirtualPadModeFallback)
        return fail("vise_xinput_set_virtual_pad_mode(0) must switch back to fallback mode");

    // 2. Detect whether a real physical controller is plugged into slot 0 on this host.
    XInputStateRaw probe{};
    const DWORD raw_slot0 = get_raw_state(0u, &probe);
    const bool physical_slot0 = (raw_slot0 == ERROR_SUCCESS);

    if (physical_slot0) {
        if (has_physical_pad(0u) != 1) {
            return fail("vise_xinput_has_physical_pad(0) must report 1 after physical ERROR_SUCCESS");
        }
        std::printf("note: physical controller detected on slot 0; verifying physical priority & suppress mask\n");

        // Merge mode adds the virtual pad to the real one: X and a pulled right trigger
        // show whatever the real pad does.
        XInputGamepadRaw merge_pad{};
        merge_pad.wButtons = kBtnX;
        merge_pad.bRightTrigger = 200u;
        set_virtual_pad(&merge_pad, 1);
        set_virtual_pad_mode(kVirtualPadModeMerge);
        XInputStateRaw merged{};
        if (get_state(0u, &merged) != ERROR_SUCCESS || (merged.Gamepad.wButtons & kBtnX) == 0u ||
            merged.Gamepad.bRightTrigger < 200u) {
            return fail("merge mode must add the virtual pad to the real pad on slot 0");
        }
        merge_pad.wButtons = kBtnY;
        set_virtual_pad(&merge_pad, 1);
        XInputStateRaw merged_next{};
        if (get_state(0u, &merged_next) != ERROR_SUCCESS || (merged_next.Gamepad.wButtons & kBtnY) == 0u ||
            merged_next.dwPacketNumber == merged.dwPacketNumber) {
            return fail("in merge mode a virtual pad change must show and advance dwPacketNumber");
        }
        set_virtual_pad_mode(kVirtualPadModeFallback);
        set_virtual_pad(nullptr, 0);
    } else {
        if (has_physical_pad(0u) != 0) {
            return fail("vise_xinput_has_physical_pad(0) must report 0 when no physical controller is connected");
        }

        // Disabled virtual pad -> ERROR_DEVICE_NOT_CONNECTED on slot 0.
        XInputStateRaw st{};
        XInputCapabilitiesRaw caps{};
        XInputVibrationRaw vib{1000u, 2000u};
        if (get_state(0u, &st) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("XInputGetState(0) must return ERROR_DEVICE_NOT_CONNECTED when virtual pad is disabled");
        if (get_state_ex(0u, &st) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("XInputGetStateEx(0) must return ERROR_DEVICE_NOT_CONNECTED when virtual pad is disabled");
        if (get_caps(0u, 0u, &caps) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("XInputGetCapabilities(0) must return ERROR_DEVICE_NOT_CONNECTED when virtual pad is disabled");
        if (set_state(0u, &vib) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("XInputSetState(0) must return ERROR_DEVICE_NOT_CONNECTED when virtual pad is disabled");

        // 3. Enable virtual pad: X button (0x4000) sets wButtons == 0x4000 with bRightTrigger == 0.
        XInputGamepadRaw x_pad{};
        x_pad.wButtons = kBtnX;
        x_pad.bLeftTrigger = 0u;
        x_pad.bRightTrigger = 0u;
        set_virtual_pad(&x_pad, 1);

        XInputStateRaw st1{};
        XInputStateRaw st1_ex{};
        if (get_state(0u, &st1) != ERROR_SUCCESS)
            return fail("XInputGetState(0) failed with virtual pad enabled");
        if (get_state_ex(0u, &st1_ex) != ERROR_SUCCESS)
            return fail("XInputGetStateEx(0) (@100) failed with virtual pad enabled");
        if (st1.Gamepad.wButtons != kBtnX || st1.Gamepad.bRightTrigger != 0u || st1.Gamepad.bLeftTrigger != 0u)
            return fail("X button (0x4000) must set wButtons == 0x4000 with triggers == 0 in XInputGetState");
        if (st1_ex.Gamepad.wButtons != kBtnX || st1_ex.Gamepad.bRightTrigger != 0u || st1_ex.Gamepad.bLeftTrigger != 0u)
            return fail("X button (0x4000) must set wButtons == 0x4000 with triggers == 0 in XInputGetStateEx");

        // Null-pointer safety must still hold while virtual pad is enabled!
        if (get_state(0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetState(0, nullptr) must return ERROR_BAD_ARGUMENTS while virtual pad enabled");
        if (get_state_ex(0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetStateEx(0, nullptr) must return ERROR_BAD_ARGUMENTS while virtual pad enabled");
        if (get_caps(0u, 0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputGetCapabilities(0, 0, nullptr) must return ERROR_BAD_ARGUMENTS while virtual pad enabled");
        if (set_state(0u, nullptr) != ERROR_BAD_ARGUMENTS)
            return fail("XInputSetState(0, nullptr) must return ERROR_BAD_ARGUMENTS while virtual pad enabled");

        // Capabilities & rumble on virtual pad slot 0.
        XInputCapabilitiesRaw vcaps{};
        if (get_caps(0u, 0u, &vcaps) != ERROR_SUCCESS)
            return fail("XInputGetCapabilities(0, 0) failed with virtual pad enabled");
        if (vcaps.Type != 0x01u || vcaps.SubType != 0x01u || vcaps.Gamepad.wButtons != 0xF3FFu ||
            vcaps.Gamepad.bLeftTrigger != 0xFFu || vcaps.Gamepad.bRightTrigger != 0xFFu) {
            return fail("XInputGetCapabilities(0) returned unexpected virtual gamepad capabilities");
        }
        if (get_caps(0u, 1u, &vcaps) != ERROR_SUCCESS)
            return fail("XInputGetCapabilities(0, XINPUT_FLAG_GAMEPAD) failed with virtual pad enabled");
        if (set_state(0u, &vib) != ERROR_SUCCESS)
            return fail("XInputSetState(0) must succeed with virtual pad enabled");

        // 4. Packet number stability on unchanged state and increment on state change.
        const std::uint32_t pkt1 = st1.dwPacketNumber;
        set_virtual_pad(&x_pad, 1);
        XInputStateRaw st_same{};
        if (get_state(0u, &st_same) != ERROR_SUCCESS || st_same.dwPacketNumber != pkt1) {
            return fail("dwPacketNumber must remain stable when virtual pad state is unchanged");
        }

        // Merge mode with no real pad on slot 0 returns the virtual pad alone.
        set_virtual_pad_mode(kVirtualPadModeMerge);
        XInputStateRaw st_merge_alone{};
        if (get_state(0u, &st_merge_alone) != ERROR_SUCCESS || st_merge_alone.Gamepad.wButtons != kBtnX ||
            st_merge_alone.Gamepad.bRightTrigger != 0u || st_merge_alone.Gamepad.sThumbLX != 0) {
            return fail("merge mode with an empty slot 0 must return the virtual pad alone");
        }
        set_virtual_pad_mode(kVirtualPadModeFallback);

        XInputGamepadRaw full_pad{};
        full_pad.wButtons = static_cast<std::uint16_t>(kBtnA | kBtnY | kBtnDpadUp | kBtnGuide);
        full_pad.bLeftTrigger = 111u;
        full_pad.bRightTrigger = 222u;
        full_pad.sThumbLX = 12000;
        full_pad.sThumbLY = -12000;
        full_pad.sThumbRX = 18000;
        full_pad.sThumbRY = -9000;
        set_virtual_pad(&full_pad, 1);

        XInputStateRaw st2{};
        XInputStateRaw st2_ex{};
        if (get_state(0u, &st2) != ERROR_SUCCESS || get_state_ex(0u, &st2_ex) != ERROR_SUCCESS)
            return fail("state read failed after virtual pad update");
        if (st2.dwPacketNumber <= pkt1)
            return fail("dwPacketNumber must increment when virtual pad state changes");
        if (st2.Gamepad.wButtons != static_cast<std::uint16_t>(kBtnA | kBtnY | kBtnDpadUp))
            return fail("XInputGetState must mask out Guide bit (0x0400) while preserving standard buttons");
        if (st2_ex.Gamepad.wButtons != full_pad.wButtons)
            return fail("XInputGetStateEx (@100) must preserve Guide bit (0x0400) and all buttons");
        if (st2.Gamepad.bLeftTrigger != 111u || st2.Gamepad.bRightTrigger != 222u ||
            st2.Gamepad.sThumbLX != 12000 || st2.Gamepad.sThumbLY != -12000 ||
            st2.Gamepad.sThumbRX != 18000 || st2.Gamepad.sThumbRY != -9000) {
            return fail("virtual pad triggers or thumbsticks mismatch");
        }

        // 5. Suppress mask: partial button mask vs full 0xFFFF suppression (sticks + triggers zeroed).
        if (get_suppress_mask() != 0u)
            return fail("initial suppress mask must be 0");

        const std::uint32_t pkt_before_mask = st2.dwPacketNumber;
        set_suppress_mask(kMenuSuppressMask);
        if (get_suppress_mask() != kMenuSuppressMask)
            return fail("vise_xinput_get_suppress_mask did not return kMenuSuppressMask");

        XInputStateRaw st_partial{};
        if (get_state(0u, &st_partial) != ERROR_SUCCESS)
            return fail("XInputGetState failed under partial suppress mask");
        if (st_partial.Gamepad.wButtons != kBtnY)
            return fail("partial suppress mask must strip masked buttons (A, DpadUp) and keep Y");
        if (st_partial.Gamepad.bRightTrigger != 222u || st_partial.Gamepad.sThumbLX != 12000)
            return fail("partial suppress mask must preserve unmasked triggers and sticks");
        if (st_partial.dwPacketNumber == pkt_before_mask)
            return fail("changing suppress mask must advance dwPacketNumber");

        set_suppress_mask(0xFFFFu);
        if (get_suppress_mask() != 0xFFFFu)
            return fail("vise_xinput_get_suppress_mask did not return 0xFFFF");

        XInputStateRaw st_full{};
        if (get_state(0u, &st_full) != ERROR_SUCCESS)
            return fail("XInputGetState failed under full 0xFFFF suppress mask");
        if (st_full.Gamepad.wButtons != 0u ||
            st_full.Gamepad.bLeftTrigger != 0u || st_full.Gamepad.bRightTrigger != 0u ||
            st_full.Gamepad.sThumbLX != 0 || st_full.Gamepad.sThumbLY != 0 ||
            st_full.Gamepad.sThumbRX != 0 || st_full.Gamepad.sThumbRY != 0) {
            return fail("full 0xFFFF suppress mask must cleanly zero buttons, triggers, and sticks");
        }

        set_suppress_mask(0u);
        if (get_suppress_mask() != 0u)
            return fail("clearing suppress mask must return 0");

        // Counted full-suppression claims combine with the set mask: a menu
        // writing its own mask every frame does not end another overlay's claim.
        claim_suppress(1);
        set_suppress_mask(0u);
        if (get_suppress_mask() != 0xFFFFu)
            return fail("a suppress claim must survive set_suppress_mask(0)");
        claim_suppress(1);
        claim_suppress(0);
        if (get_suppress_mask() != 0xFFFFu)
            return fail("suppress claims must be counted");
        set_suppress_mask(kMenuSuppressMask);
        if (get_suppress_mask() != 0xFFFFu)
            return fail("a held claim must keep full suppression over the set mask");
        claim_suppress(0);
        if (get_suppress_mask() != kMenuSuppressMask)
            return fail("releasing the last claim must leave the set mask");
        claim_suppress(0); // Extra releases are ignored.
        set_suppress_mask(0u);
        if (get_suppress_mask() != 0u)
            return fail("suppress mask must clear once claims and mask are gone");

        // 6. XInputEnable(FALSE) / XInputEnable(TRUE) behavior on virtual pad.
        xinput_enable(FALSE);
        XInputStateRaw st_disabled_api{};
        if (get_state(0u, &st_disabled_api) != ERROR_SUCCESS)
            return fail("XInputGetState(0) must still return ERROR_SUCCESS when XInputEnable(FALSE)");
        if (st_disabled_api.Gamepad.wButtons != 0u ||
            st_disabled_api.Gamepad.bLeftTrigger != 0u || st_disabled_api.Gamepad.bRightTrigger != 0u ||
            st_disabled_api.Gamepad.sThumbLX != 0 || st_disabled_api.Gamepad.sThumbRY != 0) {
            return fail("XInputEnable(FALSE) must zero virtual gamepad output");
        }
        xinput_enable(TRUE);
        XInputStateRaw st_reenabled{};
        if (get_state(0u, &st_reenabled) != ERROR_SUCCESS || st_reenabled.Gamepad.bRightTrigger != 222u) {
            return fail("XInputEnable(TRUE) must restore virtual gamepad output");
        }

        // 7. Multithreaded stress test: verify zero struct tearing & zero crashes.
        // Reset prior full_pad state before spawning readers so readers never observe
        // pre-stress fields (e.g. bRightTrigger == 222) before pad_writer's first write.
        set_suppress_mask(0u);
        set_virtual_pad(nullptr, 0);

        std::atomic<bool> stop{false};
        std::atomic<bool> torn_detected{false};
        std::atomic<DWORD> torn_res{0u};
        std::atomic<std::int16_t> torn_lx{0};
        std::atomic<std::int16_t> torn_ly{0};
        std::atomic<std::int16_t> torn_rx{0};
        std::atomic<std::int16_t> torn_ry{0};
        std::atomic<std::uint8_t> torn_rt{0u};

        std::thread pad_writer([&]() {
            for (int i = 1; i <= 4000; ++i) {
                if ((i % 17) == 0) {
                    set_virtual_pad(nullptr, 0);
                } else {
                    const std::int16_t val = static_cast<std::int16_t>((i % 30000) + 1);
                    XInputGamepadRaw gp{};
                    gp.wButtons = kBtnX;
                    gp.bLeftTrigger = static_cast<std::uint8_t>(i & 0xFF);
                    gp.bRightTrigger = 0u;
                    gp.sThumbLX = val;
                    gp.sThumbLY = static_cast<std::int16_t>(-val);
                    gp.sThumbRX = val;
                    gp.sThumbRY = static_cast<std::int16_t>(-val);
                    set_virtual_pad(&gp, 1);
                }
            }
            stop.store(true, std::memory_order_release);
        });

        std::thread mask_writer([&]() {
            std::size_t i = 0u;
            while (!stop.load(std::memory_order_acquire)) {
                const std::uint16_t masks[] = {0u, kMenuSuppressMask, 0xFFFFu};
                set_suppress_mask(masks[i++ % 3u]);
            }
            set_suppress_mask(0u);
        });

        auto reader_fn = [&]() {
            while (!stop.load(std::memory_order_acquire)) {
                XInputStateRaw s{};
                const DWORD r = get_state(0u, &s);
                if (r == ERROR_SUCCESS) {
                    // Coherent invariant holds for both active virtual state and 0xFFFF-suppressed state.
                    if (s.Gamepad.sThumbLX != static_cast<std::int16_t>(-s.Gamepad.sThumbLY) ||
                        s.Gamepad.sThumbRX != s.Gamepad.sThumbLX ||
                        s.Gamepad.sThumbRY != s.Gamepad.sThumbLY ||
                        s.Gamepad.bRightTrigger != 0u) {
                        if (!torn_detected.exchange(true, std::memory_order_acq_rel)) {
                            torn_res.store(r, std::memory_order_relaxed);
                            torn_lx.store(s.Gamepad.sThumbLX, std::memory_order_relaxed);
                            torn_ly.store(s.Gamepad.sThumbLY, std::memory_order_relaxed);
                            torn_rx.store(s.Gamepad.sThumbRX, std::memory_order_relaxed);
                            torn_ry.store(s.Gamepad.sThumbRY, std::memory_order_relaxed);
                            torn_rt.store(s.Gamepad.bRightTrigger, std::memory_order_relaxed);
                        }
                    }
                } else if (r != ERROR_DEVICE_NOT_CONNECTED) {
                    if (!torn_detected.exchange(true, std::memory_order_acq_rel)) {
                        torn_res.store(r, std::memory_order_relaxed);
                    }
                }
                XInputStateRaw s_ex{};
                (void)get_state_ex(0u, &s_ex);
                (void)get_suppress_mask();
            }
        };

        std::thread reader1(reader_fn);
        std::thread reader2(reader_fn);
        pad_writer.join();
        mask_writer.join();
        reader1.join();
        reader2.join();

        if (torn_detected.load(std::memory_order_acquire)) {
            std::fprintf(
                stderr,
                "torn snapshot: res=%lu lx=%d ly=%d rx=%d ry=%d rt=%u\n",
                static_cast<unsigned long>(torn_res.load(std::memory_order_relaxed)),
                static_cast<int>(torn_lx.load(std::memory_order_relaxed)),
                static_cast<int>(torn_ly.load(std::memory_order_relaxed)),
                static_cast<int>(torn_rx.load(std::memory_order_relaxed)),
                static_cast<int>(torn_ry.load(std::memory_order_relaxed)),
                static_cast<unsigned>(torn_rt.load(std::memory_order_relaxed)));
            return fail("concurrent read/write stress test detected torn state or unexpected error");
        }

        // 8. Disabling virtual pad returns ERROR_DEVICE_NOT_CONNECTED again.
        set_suppress_mask(0u);
        set_virtual_pad(nullptr, 0);
        if (get_state(0u, &st) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("XInputGetState(0) must return ERROR_DEVICE_NOT_CONNECTED after disabling virtual pad");
        if (get_state_ex(0u, &st) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("XInputGetStateEx(0) must return ERROR_DEVICE_NOT_CONNECTED after disabling virtual pad");
        if (get_caps(0u, 0u, &caps) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("XInputGetCapabilities(0) must return ERROR_DEVICE_NOT_CONNECTED after disabling virtual pad");
        if (set_state(0u, &vib) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("XInputSetState(0) must return ERROR_DEVICE_NOT_CONNECTED after disabling virtual pad");

        // Merge mode does not connect an empty slot 0 by itself.
        set_virtual_pad_mode(kVirtualPadModeMerge);
        if (get_state(0u, &st) != ERROR_DEVICE_NOT_CONNECTED)
            return fail("merge mode with the virtual pad off must leave an empty slot 0 disconnected");
        set_virtual_pad_mode(kVirtualPadModeFallback);
    }

    // 9. Suppress mask round-trip always works even if physical pad is present.
    set_suppress_mask(kMenuSuppressMask);
    if (get_suppress_mask() != kMenuSuppressMask)
        return fail("suppress mask round-trip failed");
    set_suppress_mask(0u);
    if (get_suppress_mask() != 0u)
        return fail("suppress mask reset failed");

    if (!proxy.unload()) {
        return fail("FreeLibrary(xinput1_4.dll) failed during clean teardown");
    }

    std::printf("vise_xinput_proxy_tests: all checks passed\n");
    return 0;
}
