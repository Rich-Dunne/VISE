#include "input_hold.hpp"
#include "sdl_read_filter.hpp"
#include "sony_rest.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h> // _ReturnAddress
#endif

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <type_traits>

namespace vise::console {
namespace {

std::atomic<bool> held{false};

using AsyncKeyFn = SHORT(WINAPI*)(int);
using KeyboardFn = BOOL(WINAPI*)(PBYTE);
using RawInputFn = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);

std::atomic<AsyncKeyFn> asyncKeyOriginal{nullptr}, keyOriginal{nullptr};
std::atomic<KeyboardFn> keyboardOriginal{nullptr};
std::atomic<RawInputFn> rawInputOriginal{nullptr};

SHORT WINAPI heldAsyncKeyState(int vk)
{
    if (held.load(std::memory_order_acquire))
        return 0;
    const auto original = asyncKeyOriginal.load(std::memory_order_acquire);
    return original ? original(vk) : 0;
}

SHORT WINAPI heldKeyState(int vk)
{
    if (held.load(std::memory_order_acquire))
        return 0;
    const auto original = keyOriginal.load(std::memory_order_acquire);
    return original ? original(vk) : 0;
}

BOOL WINAPI heldKeyboardState(PBYTE keys)
{
    const auto original = keyboardOriginal.load(std::memory_order_acquire);
    const BOOL ok = original ? original(keys) : FALSE;
    if (ok && keys && held.load(std::memory_order_acquire))
        std::memset(keys, 0, 256);
    return ok;
}

UINT WINAPI heldRawInputData(HRAWINPUT input, UINT command, LPVOID data, PUINT size, UINT header)
{
    const auto original = rawInputOriginal.load(std::memory_order_acquire);
    const UINT read = original ? original(input, command, data, size, header) : static_cast<UINT>(-1);
    if (!held.load(std::memory_order_acquire) || command != RID_INPUT || !data ||
        read == static_cast<UINT>(-1) || read < sizeof(RAWINPUTHEADER))
        return read;
    auto* raw = static_cast<RAWINPUT*>(data);
    constexpr auto body = offsetof(RAWINPUT, data);
    if (raw->header.dwType == RIM_TYPEMOUSE && read >= body + sizeof(RAWMOUSE)) {
        raw->data.mouse.lLastX = raw->data.mouse.lLastY = 0;
        raw->data.mouse.usButtonFlags = raw->data.mouse.usButtonData = 0;
        raw->data.mouse.ulRawButtons = 0;
    } else if (raw->header.dwType == RIM_TYPEKEYBOARD && read >= body + sizeof(RAWKEYBOARD)) {
        raw->data.keyboard.VKey = 0xFF; // "No key", as fake keys report it.
        raw->data.keyboard.MakeCode = 0;
        raw->data.keyboard.Flags |= RI_KEY_BREAK;
        raw->data.keyboard.Message = WM_KEYUP;
    }
    return read;
}

// PlayStation pads read straight from HID (ReVIctory; LarpCity and Vodka
// without SDL3): their input reports are rewritten to read at rest. Reads are
// synchronous (ReVIctory) or overlapped and finished through
// GetOverlappedResult(Ex) (LarpCity, Vodka).
using ReadFileFn = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using OverlappedFn = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED, LPDWORD, BOOL);
using OverlappedExFn = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED, LPDWORD, DWORD, BOOL);
std::atomic<ReadFileFn> readFileOriginal{nullptr};
std::atomic<OverlappedFn> overlappedOriginal{nullptr};
std::atomic<OverlappedExFn> overlappedExOriginal{nullptr};

struct PendingRead {
    HANDLE handle;
    uint8_t* buffer;
    DWORD size;
    bool dualsense;
};
std::mutex padLock;
enum class Pad : uint8_t { other, dualshock4, dualsense };
std::unordered_map<HANDLE, Pad> padHandles; // Cleared when a hold starts.
std::unordered_map<OVERLAPPED*, PendingRead> pendingReads; // Sony reads still in flight.

Pad padOf(HANDLE handle)
{
    {
        std::lock_guard guard(padLock);
        if (const auto found = padHandles.find(handle); found != padHandles.end())
            return found->second;
    }
    Pad pad = Pad::other;
    // Never send a HID request to files or pipes: a synchronous request can
    // wait behind another thread's read on the same handle.
    const DWORD type = ::GetFileType(handle);
    if (type == FILE_TYPE_UNKNOWN || type == FILE_TYPE_CHAR) {
        struct Attributes {
            ULONG size;
            USHORT vendor, product, version;
        };
        using AttributesFn = BOOLEAN(WINAPI*)(HANDLE, Attributes*);
        HMODULE hid = ::GetModuleHandleW(L"hid.dll");
        auto attributes = hid ? reinterpret_cast<AttributesFn>(
                                    reinterpret_cast<void*>(::GetProcAddress(hid, "HidD_GetAttributes")))
                              : nullptr;
        Attributes info{sizeof(Attributes), 0, 0, 0};
        if (attributes && attributes(handle, &info) && info.vendor == 0x054C) {
            // DualSense and DualSense Edge; the rest (DualShock 4s, the DualShock 4
            // USB adapter) send DualShock 4 reports.
            pad = info.product == 0x0CE6 || info.product == 0x0DF2 ? Pad::dualsense : Pad::dualshock4;
        }
    }
    std::lock_guard guard(padLock);
    if (padHandles.size() > 256)
        padHandles.clear();
    padHandles[handle] = pad;
    return pad;
}

void finishRead(HANDLE handle, OVERLAPPED* overlapped, DWORD got)
{
    PendingRead read{};
    {
        std::lock_guard guard(padLock);
        const auto found = pendingReads.find(overlapped);
        if (found == pendingReads.end() || found->second.handle != handle)
            return;
        read = found->second;
        pendingReads.erase(found);
    }
    if (got && held.load(std::memory_order_acquire))
        (void)restSonyReport(read.buffer, got < read.size ? got : read.size, read.dualsense);
}

BOOL WINAPI heldReadFile(HANDLE handle, LPVOID buffer, DWORD size, LPDWORD got, LPOVERLAPPED overlapped)
{
    const auto original = readFileOriginal.load(std::memory_order_acquire);
    const BOOL ok = original ? original(handle, buffer, size, got, overlapped) : FALSE;
    if (!held.load(std::memory_order_acquire) || !buffer)
        return ok;
    const DWORD error = ::GetLastError();
    const bool started = overlapped ? ok || error == ERROR_IO_PENDING : ok && got && *got;
    const Pad pad = started ? padOf(handle) : Pad::other;
    if (pad != Pad::other) {
        const bool dualsense = pad == Pad::dualsense;
        if (!overlapped) {
            (void)restSonyReport(static_cast<uint8_t*>(buffer), *got < size ? *got : size, dualsense);
        } else {
            std::lock_guard guard(padLock);
            if (pendingReads.size() > 64)
                pendingReads.clear();
            pendingReads[overlapped] = {handle, static_cast<uint8_t*>(buffer), size, dualsense};
        }
    }
    ::SetLastError(error);
    return ok;
}

BOOL WINAPI heldOverlappedResult(HANDLE handle, LPOVERLAPPED overlapped, LPDWORD got, BOOL wait)
{
    const auto original = overlappedOriginal.load(std::memory_order_acquire);
    const BOOL ok = original ? original(handle, overlapped, got, wait) : FALSE;
    const DWORD error = ::GetLastError();
    if (ok && got && overlapped)
        finishRead(handle, overlapped, *got);
    ::SetLastError(error);
    return ok;
}

BOOL WINAPI heldOverlappedResultEx(HANDLE handle, LPOVERLAPPED overlapped, LPDWORD got, DWORD ms,
                                   BOOL alertable)
{
    const auto original = overlappedExOriginal.load(std::memory_order_acquire);
    const BOOL ok = original ? original(handle, overlapped, got, ms, alertable) : FALSE;
    const DWORD error = ::GetLastError();
    if (ok && got && overlapped)
        finishRead(handle, overlapped, *got);
    ::SetLastError(error);
    return ok;
}

LRESULT CALLBACK heldMessage(int code, WPARAM remove, LPARAM message)
{
    if (code == HC_ACTION && message && held.load(std::memory_order_acquire)) {
        auto* msg = reinterpret_cast<MSG*>(message);
        // Buttons, wheels and X buttons; pointer moves still pass for cursors.
        if (msg->message >= WM_LBUTTONDOWN && msg->message <= WM_MOUSELAST)
            msg->message = WM_NULL;
    }
    return ::CallNextHookEx(nullptr, code, remove, message);
}

struct Patch {
    void** slot;
    void* previous;
    void* hook;
};

std::mutex lock;
std::array<Patch, 32> patches{};
size_t patchCount = 0;
HHOOK messageHook = nullptr;

void writeSlot(void** slot, void* value)
{
    DWORD old = 0;
    if (::VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        *slot = value;
        DWORD ignored = 0;
        ::VirtualProtect(slot, sizeof(void*), old, &ignored);
    }
}

template <class Fn>
void patchImport(std::uint8_t* base, const IMAGE_IMPORT_DESCRIPTOR& desc, const char* name, Fn hook,
                 std::atomic<Fn>& original)
{
    const DWORD names = desc.OriginalFirstThunk ? desc.OriginalFirstThunk : desc.FirstThunk;
    auto* thunk = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + names);
    auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc.FirstThunk);
    for (; thunk->u1.AddressOfData; ++thunk, ++slots) {
        if (IMAGE_SNAP_BY_ORDINAL(thunk->u1.Ordinal))
            continue;
        const auto* import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + thunk->u1.AddressOfData);
        if (std::strcmp(reinterpret_cast<const char*>(import->Name), name) != 0)
            continue;
        auto** slot = reinterpret_cast<void**>(&slots->u1.Function);
        void* const current = *slot;
        if (!current || current == reinterpret_cast<void*>(hook) || patchCount == patches.size())
            return;
        // Calls go on to whatever the slot held, which may be another plugin's guard.
        Fn expected = nullptr;
        original.compare_exchange_strong(expected, reinterpret_cast<Fn>(current));
        writeSlot(slot, reinterpret_cast<void*>(hook));
        patches[patchCount++] = {slot, current, reinterpret_cast<void*>(hook)};
        return;
    }
}

void patchHost()
{
    auto* base = reinterpret_cast<std::uint8_t*>(::GetModuleHandleW(nullptr));
    if (!base)
        return;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size)
        return;
    // An executable may list user32.dll more than once (Vodka does, in two cases).
    for (auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
         desc->Name; ++desc) {
        const char* dll = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(dll, "kernel32.dll") == 0 || _strnicmp(dll, "api-ms-win-core-", 16) == 0) {
            patchImport<ReadFileFn>(base, *desc, "ReadFile", heldReadFile, readFileOriginal);
            patchImport<OverlappedFn>(base, *desc, "GetOverlappedResult", heldOverlappedResult,
                                      overlappedOriginal);
            patchImport<OverlappedExFn>(base, *desc, "GetOverlappedResultEx", heldOverlappedResultEx,
                                        overlappedExOriginal);
            continue;
        }
        if (_stricmp(dll, "user32.dll") != 0)
            continue;
        patchImport<AsyncKeyFn>(base, *desc, "GetAsyncKeyState", heldAsyncKeyState, asyncKeyOriginal);
        patchImport<AsyncKeyFn>(base, *desc, "GetKeyState", heldKeyState, keyOriginal);
        patchImport<KeyboardFn>(base, *desc, "GetKeyboardState", heldKeyboardState, keyboardOriginal);
        patchImport<RawInputFn>(base, *desc, "GetRawInputData", heldRawInputData, rawInputOriginal);
    }
}

void unpatchHost()
{
    for (size_t i = 0; i < patchCount; ++i) {
        auto& patch = patches[i];
        // A slot another guard has since chained onto stays as it is: that guard
        // calls on into us, which is safe because this module is pinned.
        if (*patch.slot == patch.hook)
            writeSlot(patch.slot, patch.previous);
    }
    patchCount = 0;
}

// The runner's own SDL3 controller getters (see sdl_read_filter.hpp).
using ButtonFn = bool (*)(void* gamepad, int button);
using AxisFn = int16_t (*)(void* gamepad, int axis);
std::atomic<ButtonFn> buttonOriginal{nullptr};
std::atomic<AxisFn> axisOriginal{nullptr};
std::atomic<uintptr_t> runnerBase{0};
std::atomic<size_t> runnerSize{0};

struct SlotPatch {
    void** slot = nullptr;
    void* previous = nullptr;
    void* filter = nullptr;
};
std::array<SlotPatch, 2> sdlPatches{};

bool fromRunner(const void* returnAddress)
{
    return inImage(returnAddress, reinterpret_cast<const void*>(runnerBase.load(std::memory_order_relaxed)),
                   runnerSize.load(std::memory_order_relaxed));
}

#if defined(_MSC_VER) && !defined(__clang__)
#define VISE_RETURN_ADDRESS() _ReturnAddress()
#define VISE_NOINLINE __declspec(noinline)
#else
#define VISE_RETURN_ADDRESS() __builtin_return_address(0)
#define VISE_NOINLINE __attribute__((noinline))
#endif

// Runner threads can be inside a hook or filter (blocked in ReadFile, say) when
// the console unloads, and resume in it afterwards, so once any is published
// this module stays mapped until the process exits.
void pinSelf();

// SDL's thunk jumps here, so the return address is the runner's call site.
VISE_NOINLINE bool heldGamepadButton(void* gamepad, int button)
{
    if (held.load(std::memory_order_acquire) && fromRunner(VISE_RETURN_ADDRESS()))
        return false;
    const auto original = buttonOriginal.load(std::memory_order_acquire);
    return original ? original(gamepad, button) : false;
}

VISE_NOINLINE int16_t heldGamepadAxis(void* gamepad, int axis)
{
    if (held.load(std::memory_order_acquire) && fromRunner(VISE_RETURN_ADDRESS()))
        return 0;
    const auto original = axisOriginal.load(std::memory_order_acquire);
    return original ? original(gamepad, axis) : int16_t{0};
}

bool writePointer(void** slot, void* value)
{
    DWORD protect = 0;
    if (!::VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protect))
        return false;
    reinterpret_cast<std::atomic<void*>*>(slot)->store(value, std::memory_order_release);
    DWORD ignored = 0;
    (void)::VirtualProtect(slot, sizeof(void*), protect, &ignored);
    return true;
}

template <class Fn>
void filterSdl(HMODULE sdl, size_t index, const char* name, Fn filter, std::atomic<Fn>& original)
{
    auto& patch = sdlPatches[index];
    if (patch.slot)
        return;
    void** slot = sdlJumpSlot(reinterpret_cast<const uint8_t*>(reinterpret_cast<void*>(::GetProcAddress(sdl, name))));
    MEMORY_BASIC_INFORMATION info{};
    // The entry must be SDL's own data, not some other jump.
    if (!slot || !::VirtualQuery(slot, &info, sizeof(info)) || info.AllocationBase != sdl)
        return;
    void* const current = *slot;
    if (!current || current == reinterpret_cast<void*>(filter))
        return;
    // Saved entries and forwarded calls point into SDL3, so keep it loaded too
    // (another plugin that loaded it may free it before the console shuts down).
    HMODULE pinned = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                              reinterpret_cast<LPCWSTR>(slot), &pinned) || pinned != sdl)
        return;
    original.store(reinterpret_cast<Fn>(current), std::memory_order_release);
    pinSelf();
    if (writePointer(slot, reinterpret_cast<void*>(filter)))
        patch = {slot, current, reinterpret_cast<void*>(filter)};
}

// Looked up on each hold: the runner may load SDL3 after the console. The
// filters stay in place afterwards and pass everything through while released.
void filterRunnerSdl()
{
    HMODULE sdl = ::GetModuleHandleW(L"SDL3.dll");
    if (!sdl)
        return;
    // Any SDL call fills SDL's jump table first (SDL_InitDynamicAPI), which would
    // overwrite an entry set before it. A runner that never started its gamepads
    // has nothing to filter yet.
    using WasInitFn = uint32_t (*)(uint32_t);
    const auto wasInit =
        reinterpret_cast<WasInitFn>(reinterpret_cast<void*>(::GetProcAddress(sdl, "SDL_WasInit")));
    constexpr uint32_t initGamepad = 0x2000u; // SDL_INIT_GAMEPAD
    if (!wasInit || !(wasInit(initGamepad) & initGamepad))
        return;
    filterSdl<ButtonFn>(sdl, 0, "SDL_GetGamepadButton", heldGamepadButton, buttonOriginal);
    filterSdl<AxisFn>(sdl, 1, "SDL_GetGamepadAxis", heldGamepadAxis, axisOriginal);
}

void unfilterRunnerSdl()
{
    for (auto& patch : sdlPatches) {
        // Left as it is if something else has replaced our entry since.
        if (patch.slot && *patch.slot == patch.filter)
            (void)writePointer(patch.slot, patch.previous);
        patch = {};
    }
}

void pinSelf()
{
    HMODULE self = nullptr;
    (void)::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                               reinterpret_cast<LPCWSTR>(&heldAsyncKeyState), &self);
}

} // namespace

InputHold::InputHold()
{
    std::lock_guard guard(lock);
    if (auto* base = reinterpret_cast<const std::uint8_t*>(::GetModuleHandleW(nullptr))) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
            base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        runnerSize.store(nt->OptionalHeader.SizeOfImage, std::memory_order_relaxed);
        runnerBase.store(reinterpret_cast<uintptr_t>(base), std::memory_order_relaxed);
    }
    patchHost();
    if (patchCount != 0)
        pinSelf();
}

InputHold::~InputHold()
{
    set(false);
    std::lock_guard guard(lock);
    unpatchHost();
    unfilterRunnerSdl();
}

void InputHold::set(bool hold)
{
    std::lock_guard guard(lock);
    if (hold && !held.load(std::memory_order_acquire)) {
        std::lock_guard pads(padLock);
        padHandles.clear(); // Handle values may have been reused since the last hold.
    }
    held.store(hold, std::memory_order_release);
    if (hold)
        filterRunnerSdl();
    if (hold && !messageHook) {
        HWND window = ::GetForegroundWindow();
        DWORD pid = 0;
        const DWORD thread = window ? ::GetWindowThreadProcessId(window, &pid) : 0;
        if (thread && pid == ::GetCurrentProcessId())
            messageHook = ::SetWindowsHookExW(WH_GETMESSAGE, heldMessage, nullptr, thread);
    } else if (!hold && messageHook) {
        ::UnhookWindowsHookEx(messageHook);
        messageHook = nullptr;
    }
}

bool InputHold::patched() const
{
    std::lock_guard guard(lock);
    return patchCount != 0;
}

} // namespace vise::console

#else

namespace vise::console {
InputHold::InputHold() = default;
InputHold::~InputHold() = default;
void InputHold::set(bool) {}
bool InputHold::patched() const { return false; }
} // namespace vise::console

#endif
