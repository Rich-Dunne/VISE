#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "pad_merge.hpp"

namespace {

using XInputGetStateFn = DWORD(WINAPI*)(DWORD dwUserIndex, void* pState);
using XInputSetStateFn = DWORD(WINAPI*)(DWORD dwUserIndex, void* pVibration);
using XInputGetCapabilitiesFn = DWORD(WINAPI*)(DWORD dwUserIndex, DWORD dwFlags, void* pCapabilities);
using XInputGetCapabilitiesExFn = DWORD(WINAPI*)(DWORD dwReserved, DWORD dwUserIndex, DWORD dwFlags, void* pCapabilities);
using XInputEnableFn = void(WINAPI*)(BOOL enable);
using XInputGetBatteryInformationFn = DWORD(WINAPI*)(DWORD dwUserIndex, BYTE devType, void* pBatteryInformation);
using XInputGetKeystrokeFn = DWORD(WINAPI*)(DWORD dwUserIndex, DWORD dwReserved, void* pKeystroke);
using XInputGetAudioDeviceIdsFn = DWORD(WINAPI*)(
    DWORD dwUserIndex,
    LPWSTR pRenderDeviceId,
    UINT* pRenderCount,
    LPWSTR pCaptureDeviceId,
    UINT* pCaptureCount);

struct CoreStatusInfo {
    std::uint32_t size;
    std::int32_t state;
    std::uint32_t loaded_plugins;
    std::uint32_t failed_plugins;
    std::uint64_t matched_image_base;
};

static_assert(sizeof(CoreStatusInfo) == 24, "CoreStatusInfo must match vise_core_status_info_t");

constexpr std::int32_t kCoreStateStopped = 0;

using ViseCoreBootstrapFn = int(__cdecl*)(const wchar_t* root_dir);
using ViseCoreShutdownFn = void(__cdecl*)(void);
using ViseCoreGetStatusFn = int(__cdecl*)(CoreStatusInfo* out_status);

struct XInputGamepadRaw {
    std::uint16_t wButtons;
    std::uint8_t bLeftTrigger;
    std::uint8_t bRightTrigger;
    std::int16_t sThumbLX;
    std::int16_t sThumbLY;
    std::int16_t sThumbRX;
    std::int16_t sThumbRY;
};

static_assert(sizeof(XInputGamepadRaw) == 12, "XInputGamepadRaw must match XINPUT_GAMEPAD");

struct XInputStateRaw {
    std::uint32_t dwPacketNumber;
    XInputGamepadRaw Gamepad;
};

static_assert(sizeof(XInputStateRaw) == 16, "XInputStateRaw must match XINPUT_STATE");

struct XInputVibrationRaw {
    std::uint16_t wLeftMotorSpeed;
    std::uint16_t wRightMotorSpeed;
};

static_assert(sizeof(XInputVibrationRaw) == 4, "XInputVibrationRaw must match XINPUT_VIBRATION");

struct XInputCapabilitiesRaw {
    std::uint8_t Type;
    std::uint8_t SubType;
    std::uint16_t Flags;
    XInputGamepadRaw Gamepad;
    XInputVibrationRaw Vibration;
};

static_assert(sizeof(XInputCapabilitiesRaw) == 20, "XInputCapabilitiesRaw must match XINPUT_CAPABILITIES");

struct RealXInput {
    HMODULE module = nullptr;
    XInputGetStateFn get_state = nullptr;
    XInputGetStateFn get_state_ex = nullptr;
    XInputSetStateFn set_state = nullptr;
    XInputGetCapabilitiesFn get_capabilities = nullptr;
    XInputGetCapabilitiesExFn get_capabilities_ex = nullptr;
    XInputEnableFn enable = nullptr;
    XInputGetBatteryInformationFn get_battery_information = nullptr;
    XInputGetKeystrokeFn get_keystroke = nullptr;
    XInputGetAudioDeviceIdsFn get_audio_device_ids = nullptr;
};

HMODULE g_self_module = nullptr;

INIT_ONCE g_real_xinput_once = INIT_ONCE_STATIC_INIT;
RealXInput g_real_xinput{};

std::atomic<bool> g_detaching{false};
std::atomic<std::uint16_t> g_suppress_button_mask{0u};
std::atomic<std::uint32_t> g_suppress_epoch{0u};
// g_suppress_button_mask is the effective mask: the mask last set through
// vise_xinput_set_suppress_mask (the menu's), plus every button while any
// overlay holds a vise_xinput_claim_suppress claim. Guarded by g_suppress_lock.
SRWLOCK g_suppress_lock = SRWLOCK_INIT;
std::uint16_t g_owner_suppress_mask = 0u;
std::int32_t g_full_suppress_claims = 0;
std::atomic<bool> g_xinput_enabled{true};
std::atomic<std::uint32_t> g_enable_epoch{0u};
std::atomic<HMODULE> g_core_module{nullptr};
std::atomic<ViseCoreShutdownFn> g_core_shutdown{nullptr};
std::atomic<ViseCoreGetStatusFn> g_core_get_status{nullptr};

constexpr std::uint32_t kMaxXInputSlots = 4u;
constexpr DWORD kXUserIndexAny = 0x000000FFu;
constexpr DWORD kXInputFlagGamepad = 0x00000001u;
constexpr std::uint16_t kXInputButtonGuide = 0x0400u;
constexpr std::uint16_t kSuppressAllMask = 0xFFFFu;
constexpr std::uint64_t kPhysicalPadFreshWindowMs = 2000u;

SRWLOCK g_virtual_pad_lock = SRWLOCK_INIT;
XInputGamepadRaw g_virtual_pad_state{};
std::uint32_t g_virtual_pad_packet = 1u;
std::atomic<bool> g_virtual_pad_enabled{false};
// vise::xinput::virtual_pad_mode_*; written under g_virtual_pad_lock.
std::atomic<std::uint32_t> g_virtual_pad_mode{vise::xinput::virtual_pad_mode_fallback};
// Single atomic per slot: 0 = disconnected, non-zero = GetTickCount64() (>= 1) when last seen.
std::atomic<std::uint64_t> g_physical_pad_last_seen_ms[kMaxXInputSlots]{0u, 0u, 0u, 0u};

template <typename Fn>
Fn resolve_proc(HMODULE module, const char* name) noexcept
{
    if (module == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<Fn>(GetProcAddress(module, name));
}

BOOL CALLBACK init_real_xinput(PINIT_ONCE, PVOID, PVOID*) noexcept
{
    wchar_t sys_dir[MAX_PATH] = {};
    const UINT dir_len = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (dir_len == 0 || dir_len >= MAX_PATH) {
        return TRUE;
    }

    constexpr wchar_t kDllName[] = L"xinput1_4.dll";
    constexpr std::size_t kDllNameLen = (sizeof(kDllName) / sizeof(kDllName[0])) - 1;
    wchar_t full_path[MAX_PATH + 32] = {};

    std::size_t pos = 0;
    for (UINT i = 0; i < dir_len; ++i) {
        full_path[pos++] = sys_dir[i];
    }
    if (pos > 0 && full_path[pos - 1] != L'\\' && full_path[pos - 1] != L'/') {
        full_path[pos++] = L'\\';
    }
    for (std::size_t i = 0; i <= kDllNameLen; ++i) {
        full_path[pos++] = kDllName[i];
    }

    HMODULE module = LoadLibraryW(full_path);
    if (module == nullptr) {
        return TRUE;
    }
    if (module == g_self_module) {
        FreeLibrary(module);
        return TRUE;
    }

    g_real_xinput.module = module;
    g_real_xinput.get_state = resolve_proc<XInputGetStateFn>(module, "XInputGetState");
    g_real_xinput.get_state_ex = reinterpret_cast<XInputGetStateFn>(
        GetProcAddress(module, reinterpret_cast<LPCSTR>(static_cast<std::uintptr_t>(100u))));
    g_real_xinput.get_capabilities_ex = reinterpret_cast<XInputGetCapabilitiesExFn>(
        GetProcAddress(module, reinterpret_cast<LPCSTR>(static_cast<std::uintptr_t>(108u))));
    g_real_xinput.set_state = resolve_proc<XInputSetStateFn>(module, "XInputSetState");
    g_real_xinput.get_capabilities = resolve_proc<XInputGetCapabilitiesFn>(module, "XInputGetCapabilities");
    g_real_xinput.enable = resolve_proc<XInputEnableFn>(module, "XInputEnable");
    g_real_xinput.get_battery_information =
        resolve_proc<XInputGetBatteryInformationFn>(module, "XInputGetBatteryInformation");
    g_real_xinput.get_keystroke = resolve_proc<XInputGetKeystrokeFn>(module, "XInputGetKeystroke");
    g_real_xinput.get_audio_device_ids =
        resolve_proc<XInputGetAudioDeviceIdsFn>(module, "XInputGetAudioDeviceIds");
    return TRUE;
}

void ensure_real_xinput_loaded() noexcept
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return;
    }
    InitOnceExecuteOnce(&g_real_xinput_once, &init_real_xinput, nullptr, nullptr);
}

bool is_cmd_whitespace(wchar_t ch) noexcept
{
    return ch == L' ' || ch == L'\t';
}

wchar_t to_ascii_lower(wchar_t ch) noexcept
{
    if (ch >= L'A' && ch <= L'Z') {
        return static_cast<wchar_t>(ch + (L'a' - L'A'));
    }
    return ch;
}

bool equals_ascii_icase(const wchar_t* token, std::size_t len, const wchar_t* lower_literal) noexcept
{
    std::size_t i = 0;
    while (i < len && lower_literal[i] != L'\0') {
        if (to_ascii_lower(token[i]) != lower_literal[i]) {
            return false;
        }
        ++i;
    }
    return i == len && lower_literal[i] == L'\0';
}

bool is_env_flag_enabled(const wchar_t* name) noexcept
{
    wchar_t buf[32] = {};
    constexpr DWORD kBufChars = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
    const DWORD len = GetEnvironmentVariableW(name, buf, kBufChars);
    if (len == 0u) {
        return false;
    }
    if (len >= kBufChars) {
        return true;
    }
    std::size_t start = 0u;
    std::size_t end = static_cast<std::size_t>(len);
    while (start < end && is_cmd_whitespace(buf[start])) {
        ++start;
    }
    while (end > start && is_cmd_whitespace(buf[end - 1u])) {
        --end;
    }
    const std::size_t trimmed_len = end - start;
    if (trimmed_len == 0u) {
        return false;
    }
    const wchar_t* trimmed = buf + start;
    if (equals_ascii_icase(trimmed, trimmed_len, L"0") ||
        equals_ascii_icase(trimmed, trimmed_len, L"false") ||
        equals_ascii_icase(trimmed, trimmed_len, L"off") ||
        equals_ascii_icase(trimmed, trimmed_len, L"no")) {
        return false;
    }
    return true;
}

bool should_skip_core_bootstrap_env() noexcept
{
    return is_env_flag_enabled(L"VISE_XINPUT_NO_BOOTSTRAP") ||
           is_env_flag_enabled(L"VISE_DISABLE_BOOTSTRAP");
}

bool is_utility_subcommand_token(const wchar_t* token, std::size_t len) noexcept
{
    static constexpr const wchar_t* kUtilityTokens[] = {
        L"shaders",
        L"prepare-shaders",
        L"warm",
        L"translate",
        L"precache",
        L"replay",
        L"nvprofile",
        L"nv-profile",
        L"help",
        L"--help",
        L"-h",
    };
    for (const wchar_t* candidate : kUtilityTokens) {
        if (equals_ascii_icase(token, len, candidate)) {
            return true;
        }
    }
    return false;
}

bool should_skip_core_bootstrap(const wchar_t* cmd_line) noexcept
{
    if (cmd_line == nullptr) {
        return false;
    }

    const wchar_t* p = cmd_line;
    while (is_cmd_whitespace(*p)) {
        ++p;
    }

    // Skip argv[0] (the host executable path) so directory names in the path never trigger a match.
    bool in_quotes = false;
    while (*p != L'\0') {
        if (*p == L'"') {
            in_quotes = !in_quotes;
            ++p;
            continue;
        }
        if (!in_quotes && is_cmd_whitespace(*p)) {
            break;
        }
        ++p;
    }

    // Scan standalone CLI argument tokens (argv[1..N]) for non-gameplay runner utility invocations.
    while (*p != L'\0') {
        while (is_cmd_whitespace(*p)) {
            ++p;
        }
        if (*p == L'\0') {
            break;
        }

        wchar_t token[32] = {};
        std::size_t token_len = 0;
        bool overflow = false;
        in_quotes = false;

        auto push_char = [&](wchar_t ch) noexcept {
            if (token_len < (sizeof(token) / sizeof(token[0]))) {
                token[token_len++] = ch;
            } else {
                overflow = true;
            }
        };

        while (*p != L'\0') {
            if (!in_quotes && is_cmd_whitespace(*p)) {
                break;
            }

            if (*p == L'\\') {
                std::size_t backslashes = 0;
                while (*p == L'\\') {
                    ++backslashes;
                    ++p;
                }
                if (*p == L'"') {
                    for (std::size_t i = 0; i < backslashes / 2; ++i) {
                        push_char(L'\\');
                    }
                    if ((backslashes % 2) != 0) {
                        push_char(L'"');
                        ++p;
                    } else if (in_quotes && p[1] == L'"') {
                        push_char(L'"');
                        p += 2;
                    } else {
                        in_quotes = !in_quotes;
                        ++p;
                    }
                } else {
                    for (std::size_t i = 0; i < backslashes; ++i) {
                        push_char(L'\\');
                    }
                }
                continue;
            }

            if (*p == L'"') {
                if (in_quotes && p[1] == L'"') {
                    push_char(L'"');
                    p += 2;
                } else {
                    in_quotes = !in_quotes;
                    ++p;
                }
                continue;
            }

            push_char(*p);
            ++p;
        }

        if (!overflow && token_len > 0 && is_utility_subcommand_token(token, token_len)) {
            return true;
        }
    }

    return false;
}

std::wstring get_module_directory(HMODULE module)
{
    std::wstring path(260, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
        if (len == 0) {
            return {};
        }
        if (len < path.size()) {
            path.resize(len);
            break;
        }
        if (path.size() >= 32768) {
            return {};
        }
        path.resize(path.size() * 2);
    }

    const std::size_t sep = path.find_last_of(L"\\/");
    if (sep == std::wstring::npos) {
        return {};
    }
    if (sep == 2 && path[1] == L':') {
        path.resize(3);
    } else {
        path.resize(sep);
    }
    return path;
}

void bootstrap_core()
{
    const std::wstring adapter_dir = get_module_directory(g_self_module);
    if (adapter_dir.empty()) {
        return;
    }

    std::wstring core_dll_path = adapter_dir;
    if (core_dll_path.back() != L'\\' && core_dll_path.back() != L'/') {
        core_dll_path.push_back(L'\\');
    }
    core_dll_path.append(L"vise_core.dll");

    HMODULE core_mod = LoadLibraryExW(
        core_dll_path.c_str(),
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (core_mod == nullptr) {
        return;
    }

    const auto bootstrap_fn = resolve_proc<ViseCoreBootstrapFn>(core_mod, "vise_core_bootstrap");
    const auto shutdown_fn = resolve_proc<ViseCoreShutdownFn>(core_mod, "vise_core_shutdown");
    const auto get_status_fn = resolve_proc<ViseCoreGetStatusFn>(core_mod, "vise_core_get_status");

    g_core_shutdown.store(shutdown_fn, std::memory_order_release);
    g_core_get_status.store(get_status_fn, std::memory_order_release);
    g_core_module.store(core_mod, std::memory_order_release);

    if (bootstrap_fn != nullptr) {
        bootstrap_fn(adapter_dir.c_str());
    }
}

// The thread owns a reference to this DLL, taken in DllMain. A host that unloads
// the proxy mid-boot therefore cannot unmap this code or reach the
// DLL_PROCESS_DETACH teardown until the boot is done.
DWORD WINAPI bootstrap_thread_proc(LPVOID)
{
    bootstrap_core();
    FreeLibraryAndExitThread(g_self_module, 0);
}

std::uint64_t current_nonzero_tick_ms() noexcept
{
    const std::uint64_t now = GetTickCount64();
    return (now == 0u) ? 1u : now;
}

void record_physical_poll(DWORD user_index, DWORD res) noexcept
{
    if (user_index >= kMaxXInputSlots) {
        return;
    }
    if (res == ERROR_SUCCESS) {
        g_physical_pad_last_seen_ms[user_index].store(current_nonzero_tick_ms(), std::memory_order_release);
    } else if (res == ERROR_DEVICE_NOT_CONNECTED) {
        g_physical_pad_last_seen_ms[user_index].store(0u, std::memory_order_release);
    }
}

void apply_suppress_mask(XInputStateRaw* state) noexcept
{
    if (state == nullptr) {
        return;
    }
    const std::uint16_t mask = g_suppress_button_mask.load(std::memory_order_acquire);
    if (mask == kSuppressAllMask) {
        state->Gamepad = XInputGamepadRaw{};
    } else if (mask != 0u) {
        state->Gamepad.wButtons =
            static_cast<std::uint16_t>(state->Gamepad.wButtons & static_cast<std::uint16_t>(~mask));
    }
}

// In merge mode, adds the enabled virtual pad to the real pad state read for
// slot 0. Returns what to add to dwPacketNumber so that a change of the virtual
// pad shows as a new packet, or 0 when nothing was merged.
std::uint32_t merge_virtual_pad(XInputStateRaw* state, bool allow_guide) noexcept
{
    if (g_virtual_pad_mode.load(std::memory_order_acquire) != vise::xinput::virtual_pad_mode_merge ||
        !g_virtual_pad_enabled.load(std::memory_order_acquire)) {
        return 0u;
    }

    XInputGamepadRaw pad{};
    std::uint32_t packet = 0u; // g_virtual_pad_packet is never 0
    AcquireSRWLockShared(&g_virtual_pad_lock);
    if (g_virtual_pad_enabled.load(std::memory_order_relaxed) &&
        g_virtual_pad_mode.load(std::memory_order_relaxed) == vise::xinput::virtual_pad_mode_merge) {
        pad = g_virtual_pad_state;
        packet = g_virtual_pad_packet;
    }
    ReleaseSRWLockShared(&g_virtual_pad_lock);
    if (packet == 0u) {
        return 0u;
    }

    // While XInputEnable(FALSE) is in effect the real pad reads as neutral, and so
    // does the virtual one.
    if (g_xinput_enabled.load(std::memory_order_acquire)) {
        if (!allow_guide) {
            pad.wButtons = static_cast<std::uint16_t>(
                pad.wButtons & static_cast<std::uint16_t>(~kXInputButtonGuide));
        }
        state->Gamepad = vise::xinput::merge_pads(state->Gamepad, pad);
    }
    return packet + g_enable_epoch.load(std::memory_order_acquire);
}

DWORD query_xinput_state_impl(
    XInputGetStateFn real_fn,
    DWORD dwUserIndex,
    void* pState,
    bool allow_guide) noexcept
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (pState == nullptr) {
        return ERROR_BAD_ARGUMENTS;
    }
    if (dwUserIndex >= kMaxXInputSlots) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    DWORD res = ERROR_DEVICE_NOT_CONNECTED;
    if (real_fn != nullptr) {
        res = real_fn(dwUserIndex, pState);
        record_physical_poll(dwUserIndex, res);
    }

    if (res == ERROR_SUCCESS) {
        auto* out_state = static_cast<XInputStateRaw*>(pState);
        const std::uint32_t merged_packet = (dwUserIndex == 0u) ? merge_virtual_pad(out_state, allow_guide) : 0u;
        apply_suppress_mask(out_state);
        out_state->dwPacketNumber += g_suppress_epoch.load(std::memory_order_acquire) + merged_packet;
        return ERROR_SUCCESS;
    }

    if (dwUserIndex == 0u && g_virtual_pad_enabled.load(std::memory_order_acquire)) {
        XInputStateRaw out{};
        bool active = false;
        AcquireSRWLockShared(&g_virtual_pad_lock);
        active = g_virtual_pad_enabled.load(std::memory_order_relaxed);
        if (active) {
            out.dwPacketNumber = g_virtual_pad_packet;
            out.Gamepad = g_virtual_pad_state;
        }
        ReleaseSRWLockShared(&g_virtual_pad_lock);

        if (active) {
            if (!g_xinput_enabled.load(std::memory_order_acquire)) {
                out.Gamepad = XInputGamepadRaw{};
            } else {
                if (!allow_guide) {
                    out.Gamepad.wButtons = static_cast<std::uint16_t>(
                        out.Gamepad.wButtons & static_cast<std::uint16_t>(~kXInputButtonGuide));
                }
                apply_suppress_mask(&out);
            }
            out.dwPacketNumber += g_suppress_epoch.load(std::memory_order_acquire) +
                                  g_enable_epoch.load(std::memory_order_acquire);
            *static_cast<XInputStateRaw*>(pState) = out;
            return ERROR_SUCCESS;
        }
    }

    return res;
}

} // namespace

extern "C" {

DWORD WINAPI vise_proxy_XInputGetState(DWORD dwUserIndex, void* pState)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    ensure_real_xinput_loaded();
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return query_xinput_state_impl(g_real_xinput.get_state, dwUserIndex, pState, false);
}

DWORD WINAPI vise_proxy_XInputGetStateEx(DWORD dwUserIndex, void* pState)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    ensure_real_xinput_loaded();
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    XInputGetStateFn fn = (g_real_xinput.get_state_ex != nullptr)
        ? g_real_xinput.get_state_ex
        : g_real_xinput.get_state;
    return query_xinput_state_impl(fn, dwUserIndex, pState, true);
}

DWORD WINAPI vise_proxy_XInputGetCapabilitiesEx(DWORD dwReserved, DWORD dwUserIndex, DWORD dwFlags, void* pCapabilities)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (pCapabilities == nullptr) {
        return ERROR_BAD_ARGUMENTS;
    }
    if (dwUserIndex >= kMaxXInputSlots) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    ensure_real_xinput_loaded();
    if (g_detaching.load(std::memory_order_acquire) || g_real_xinput.get_capabilities_ex == nullptr) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_real_xinput.get_capabilities_ex(dwReserved, dwUserIndex, dwFlags, pCapabilities);
}

// Caller holds g_suppress_lock exclusively.
static void publish_suppress_mask_locked() noexcept
{
    const auto mask = static_cast<std::uint16_t>(
        g_owner_suppress_mask | (g_full_suppress_claims > 0 ? kSuppressAllMask : 0u));
    const std::uint16_t prev = g_suppress_button_mask.exchange(mask, std::memory_order_acq_rel);
    if (prev != mask) {
        g_suppress_epoch.fetch_add(1u, std::memory_order_release);
    }
}

void WINAPI vise_proxy_set_suppress_mask(std::uint16_t mask)
{
    AcquireSRWLockExclusive(&g_suppress_lock);
    g_owner_suppress_mask = mask;
    publish_suppress_mask_locked();
    ReleaseSRWLockExclusive(&g_suppress_lock);
}

// Adds (claim != 0) or drops (claim == 0) one counted claim to suppress every
// button, stick and trigger, independent of the mask set above.
void WINAPI vise_proxy_claim_suppress(std::int32_t claim)
{
    AcquireSRWLockExclusive(&g_suppress_lock);
    if (claim != 0) {
        ++g_full_suppress_claims;
    } else if (g_full_suppress_claims > 0) {
        --g_full_suppress_claims;
    }
    publish_suppress_mask_locked();
    ReleaseSRWLockExclusive(&g_suppress_lock);
}

std::uint32_t __cdecl vise_proxy_get_suppress_mask(void)
{
    return static_cast<std::uint32_t>(g_suppress_button_mask.load(std::memory_order_acquire));
}

DWORD WINAPI vise_proxy_get_raw_state(DWORD dwUserIndex, void* pState)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (pState == nullptr) {
        return ERROR_BAD_ARGUMENTS;
    }
    if (dwUserIndex >= kMaxXInputSlots) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    ensure_real_xinput_loaded();
    if (g_real_xinput.get_state != nullptr) {
        const DWORD res = g_real_xinput.get_state(dwUserIndex, pState);
        record_physical_poll(dwUserIndex, res);
        return res;
    }
    return ERROR_DEVICE_NOT_CONNECTED;
}

void __cdecl vise_proxy_set_virtual_pad(const XInputGamepadRaw* pad, std::int32_t enabled)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return;
    }
    const bool enable_flag = (enabled != 0);
    XInputGamepadRaw next{};
    if (enable_flag && pad != nullptr) {
        next = *pad;
    }

    AcquireSRWLockExclusive(&g_virtual_pad_lock);
    if (g_detaching.load(std::memory_order_acquire)) {
        g_virtual_pad_enabled.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_virtual_pad_lock);
        return;
    }
    const bool prev_enabled = g_virtual_pad_enabled.load(std::memory_order_relaxed);
    const bool changed = (prev_enabled != enable_flag) ||
                         (std::memcmp(&g_virtual_pad_state, &next, sizeof(next)) != 0);
    if (changed) {
        g_virtual_pad_state = next;
        ++g_virtual_pad_packet;
        if (g_virtual_pad_packet == 0u) {
            g_virtual_pad_packet = 1u;
        }
    }
    g_virtual_pad_enabled.store(enable_flag, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_virtual_pad_lock);
}

// Sets how the virtual pad combines with a real pad on slot 0. Returns 1, or 0
// for an unknown mode (nothing changes).
std::int32_t __cdecl vise_proxy_set_virtual_pad_mode(std::uint32_t mode)
{
    if (mode != vise::xinput::virtual_pad_mode_fallback && mode != vise::xinput::virtual_pad_mode_merge) {
        return 0;
    }
    AcquireSRWLockExclusive(&g_virtual_pad_lock);
    const std::uint32_t prev = g_virtual_pad_mode.exchange(mode, std::memory_order_acq_rel);
    if (prev != mode) {
        // What slot 0 reads may change with the mode: show it as a new packet.
        ++g_virtual_pad_packet;
        if (g_virtual_pad_packet == 0u) {
            g_virtual_pad_packet = 1u;
        }
    }
    ReleaseSRWLockExclusive(&g_virtual_pad_lock);
    return 1;
}

std::uint32_t __cdecl vise_proxy_get_virtual_pad_mode(void)
{
    return g_virtual_pad_mode.load(std::memory_order_acquire);
}

std::int32_t __cdecl vise_proxy_has_physical_pad(std::uint32_t user_index)
{
    if (user_index >= kMaxXInputSlots) {
        return 0;
    }
    const std::uint64_t last_seen = g_physical_pad_last_seen_ms[user_index].load(std::memory_order_acquire);
    if (last_seen == 0u) {
        return 0;
    }
    const std::uint64_t now = current_nonzero_tick_ms();
    if (now < last_seen || (now - last_seen) > kPhysicalPadFreshWindowMs) {
        return 0;
    }
    return 1;
}

DWORD WINAPI vise_proxy_XInputSetState(DWORD dwUserIndex, void* pVibration)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (pVibration == nullptr) {
        return ERROR_BAD_ARGUMENTS;
    }
    if (dwUserIndex >= kMaxXInputSlots) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    ensure_real_xinput_loaded();
    DWORD res = ERROR_DEVICE_NOT_CONNECTED;
    if (g_real_xinput.set_state != nullptr) {
        res = g_real_xinput.set_state(dwUserIndex, pVibration);
        if (res == ERROR_SUCCESS) {
            return ERROR_SUCCESS;
        }
    }
    if (dwUserIndex == 0u && g_virtual_pad_enabled.load(std::memory_order_acquire)) {
        return ERROR_SUCCESS;
    }
    return res;
}

DWORD WINAPI vise_proxy_XInputGetCapabilities(DWORD dwUserIndex, DWORD dwFlags, void* pCapabilities)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (pCapabilities == nullptr) {
        return ERROR_BAD_ARGUMENTS;
    }
    if ((dwFlags & ~kXInputFlagGamepad) != 0u) {
        return ERROR_BAD_ARGUMENTS;
    }
    if (dwUserIndex >= kMaxXInputSlots) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    ensure_real_xinput_loaded();
    DWORD res = ERROR_DEVICE_NOT_CONNECTED;
    if (g_real_xinput.get_capabilities != nullptr) {
        res = g_real_xinput.get_capabilities(dwUserIndex, dwFlags, pCapabilities);
        if (res == ERROR_SUCCESS) {
            return ERROR_SUCCESS;
        }
    }
    if (dwUserIndex == 0u && g_virtual_pad_enabled.load(std::memory_order_acquire)) {
        XInputCapabilitiesRaw caps{};
        caps.Type = 0x01u;    // XINPUT_DEVTYPE_GAMEPAD
        caps.SubType = 0x01u; // XINPUT_DEVSUBTYPE_GAMEPAD
        caps.Flags = 0u;
        caps.Gamepad.wButtons = 0xF3FFu;
        caps.Gamepad.bLeftTrigger = 0xFFu;
        caps.Gamepad.bRightTrigger = 0xFFu;
        caps.Gamepad.sThumbLX = static_cast<std::int16_t>(-64);
        caps.Gamepad.sThumbLY = static_cast<std::int16_t>(-64);
        caps.Gamepad.sThumbRX = static_cast<std::int16_t>(-64);
        caps.Gamepad.sThumbRY = static_cast<std::int16_t>(-64);
        caps.Vibration.wLeftMotorSpeed = 0u;
        caps.Vibration.wRightMotorSpeed = 0u;
        *static_cast<XInputCapabilitiesRaw*>(pCapabilities) = caps;
        return ERROR_SUCCESS;
    }
    return res;
}

void WINAPI vise_proxy_XInputEnable(BOOL enable)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return;
    }
    const bool next_enabled = (enable != FALSE);
    const bool prev_enabled = g_xinput_enabled.exchange(next_enabled, std::memory_order_acq_rel);
    if (prev_enabled != next_enabled) {
        g_enable_epoch.fetch_add(1u, std::memory_order_release);
    }
    ensure_real_xinput_loaded();
    if (g_real_xinput.enable != nullptr) {
        g_real_xinput.enable(enable);
    }
}

DWORD WINAPI vise_proxy_XInputGetBatteryInformation(DWORD dwUserIndex, BYTE devType, void* pBatteryInformation)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (pBatteryInformation == nullptr) {
        return ERROR_BAD_ARGUMENTS;
    }
    if (dwUserIndex >= kMaxXInputSlots) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    ensure_real_xinput_loaded();
    if (g_real_xinput.get_battery_information != nullptr) {
        return g_real_xinput.get_battery_information(dwUserIndex, devType, pBatteryInformation);
    }
    return ERROR_DEVICE_NOT_CONNECTED;
}

DWORD WINAPI vise_proxy_XInputGetKeystroke(DWORD dwUserIndex, DWORD dwReserved, void* pKeystroke)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (pKeystroke == nullptr) {
        return ERROR_BAD_ARGUMENTS;
    }
    if (dwUserIndex >= kMaxXInputSlots && dwUserIndex != kXUserIndexAny) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    ensure_real_xinput_loaded();
    if (g_real_xinput.get_keystroke != nullptr) {
        return g_real_xinput.get_keystroke(dwUserIndex, dwReserved, pKeystroke);
    }
    return ERROR_DEVICE_NOT_CONNECTED;
}

DWORD WINAPI vise_proxy_XInputGetAudioDeviceIds(
    DWORD dwUserIndex,
    LPWSTR pRenderDeviceId,
    UINT* pRenderCount,
    LPWSTR pCaptureDeviceId,
    UINT* pCaptureCount)
{
    if (g_detaching.load(std::memory_order_acquire)) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (dwUserIndex >= kMaxXInputSlots) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    ensure_real_xinput_loaded();
    if (g_real_xinput.get_audio_device_ids != nullptr) {
        return g_real_xinput.get_audio_device_ids(
            dwUserIndex,
            pRenderDeviceId,
            pRenderCount,
            pCaptureDeviceId,
            pCaptureCount);
    }
    return ERROR_DEVICE_NOT_CONNECTED;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID lpv_reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_module = hinst;
        DisableThreadLibraryCalls(hinst);
        if (!should_skip_core_bootstrap_env() && !should_skip_core_bootstrap(GetCommandLineW())) {
            HMODULE thread_ref = nullptr;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                   reinterpret_cast<LPCWSTR>(&bootstrap_thread_proc), &thread_ref)) {
                const HANDLE thread = CreateThread(nullptr, 0, &bootstrap_thread_proc, nullptr, 0, nullptr);
                if (thread != nullptr) {
                    CloseHandle(thread);
                } else {
                    FreeLibrary(thread_ref);
                }
            }
        }
        return TRUE;
    }

    if (reason == DLL_PROCESS_DETACH) {
        if (lpv_reserved != nullptr) {
            return TRUE;
        }

        g_detaching.store(true, std::memory_order_release);
        g_virtual_pad_enabled.store(false, std::memory_order_release);
        g_suppress_button_mask.store(0u, std::memory_order_release);

        HMODULE core_mod = g_core_module.exchange(nullptr, std::memory_order_acq_rel);
        if (core_mod != nullptr) {
            const auto get_status_fn = g_core_get_status.exchange(nullptr, std::memory_order_acq_rel);
            const auto shutdown_fn = g_core_shutdown.exchange(nullptr, std::memory_order_acq_rel);

            bool core_stopped = false;
            if (get_status_fn != nullptr) {
                CoreStatusInfo status{};
                status.size = sizeof(status);
                if (get_status_fn(&status) != 0 && status.state == kCoreStateStopped) {
                    core_stopped = true;
                }
            }

            if (core_stopped) {
                if (shutdown_fn != nullptr) {
                    shutdown_fn();
                }
                FreeLibrary(core_mod);
            }
        }

        if (g_real_xinput.module != nullptr) {
            HMODULE real_mod = g_real_xinput.module;
            g_real_xinput = RealXInput{};
            FreeLibrary(real_mod);
        }
    }

    return TRUE;
}

} // extern "C"
