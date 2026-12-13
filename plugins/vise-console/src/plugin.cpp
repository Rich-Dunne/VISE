#include "console_engine.hpp"
#include "input_hold.hpp"
#include "log_file.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace {
namespace fs = std::filesystem;
using vise::console::Engine;
using vise::console::LogFile;

struct Settings {
    uint32_t toggle = 0xC0;
    bool log = true;
    bool show_log = true;
    size_t lines = 256;
    float height = 0.42f;
};

bool enabled(const std::string& value)
{
    return value != "0" && value != "false" && value != "off";
}

fs::path pluginDirectory()
{
#ifdef _WIN32
    HMODULE self{};
    static const char marker = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, &marker, &self)) {
        wchar_t path[32768]{};
        const auto n = GetModuleFileNameW(self, path, static_cast<DWORD>(std::size(path)));
        if (n && n < std::size(path))
            return fs::path(path).parent_path();
    }
#endif
    return fs::current_path() / "plugins";
}

Settings settings(const fs::path& file)
{
    Settings config;
    std::ifstream input(file);
    for (std::string line; std::getline(input, line);) {
        line = line.substr(0, line.find_first_of(";#"));
        std::erase_if(line, [](char c) { return c == ' ' || c == '\t' || c == '\r'; });
        const auto pos = line.find('=');
        if (pos == line.npos)
            continue;
        const auto key = line.substr(0, pos), value = line.substr(pos + 1);
        if (key == "log_calls") {
            config.log = enabled(value);
            continue;
        }
        if (key == "show_log") {
            config.show_log = enabled(value);
            continue;
        }
        try {
            size_t end = 0;
            const auto n = std::stoul(value, &end, 0);
            if (!n || end != value.size())
                continue;
            if (key == "toggle_vk" && n <= 255)
                config.toggle = static_cast<uint32_t>(n);
            if (key == "max_output_lines")
                config.lines = n;
            if (key == "height_percent" && n >= 20 && n <= 95)
                config.height = static_cast<float>(n) / 100.0f;
        } catch (const std::exception&) {
            // Ignore malformed settings independently.
        }
    }
    return config;
}

#ifdef _WIN32
bool guardedCopy(void* dest, const void* src, size_t count)
{
#ifdef _MSC_VER
    __try {
        std::memcpy(dest, src, count);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#else
    SIZE_T copied = 0;
    return ReadProcessMemory(GetCurrentProcess(), src, dest, count, &copied) && copied == count;
#endif
}

bool readMemory(uint64_t address, std::span<uint8_t> bytes)
{
    while (!bytes.empty()) {
        MEMORY_BASIC_INFORMATION region{};
        auto src = reinterpret_cast<const void*>(address);
        if (!VirtualQuery(src, &region, sizeof(region)) || region.State != MEM_COMMIT ||
            (region.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
            return false;
        constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                   PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (!(region.Protect & readable))
            return false;
        const size_t offset = static_cast<size_t>(address - reinterpret_cast<uintptr_t>(region.BaseAddress));
        if (offset >= region.RegionSize)
            return false;
        const size_t n = std::min(bytes.size(), region.RegionSize - offset);
        if (!guardedCopy(bytes.data(), src, n))
            return false;
        bytes = bytes.subspan(n);
        address += n;
    }
    return true;
}

uint64_t moduleBase(const std::string& name)
{
    return reinterpret_cast<uintptr_t>(GetModuleHandleA(name == "module" ? nullptr : name.c_str()));
}

char translate(uint32_t vk, bool shift)
{
    if (vk >= 'A' && vk <= 'Z')
        return static_cast<char>(vk + (shift ? 0 : 32));
    if (vk >= '0' && vk <= '9')
        return shift ? ")!@#$%^&*("[vk - '0'] : static_cast<char>(vk);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
        return static_cast<char>('0' + vk - VK_NUMPAD0);
    if (vk == VK_SPACE)
        return ' ';
    if (vk >= VK_OEM_1 && vk <= VK_OEM_3)
        return (shift ? ":+<_>?~" : ";=,-./`")[vk - VK_OEM_1];
    if (vk >= VK_OEM_4 && vk <= VK_OEM_7)
        return (shift ? "{|}\"" : "[\\]'")[vk - VK_OEM_4];
    return 0;
}

template <class Fn>
Fn exported(const wchar_t* module, const char* name)
{
    HMODULE handle = ::GetModuleHandleW(module);
    return handle ? reinterpret_cast<Fn>(reinterpret_cast<void*>(::GetProcAddress(handle, name))) : nullptr;
}

bool keyDown(uint32_t vk)
{
    return vk && (::GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
}

struct Mouse {
    bool inside = false, down = false;
    float x = 0, y = 0;
};

// The pointer in viewport pixels while the game window has focus.
Mouse readMouse(float width, float height)
{
    Mouse mouse;
    HWND window = ::GetForegroundWindow();
    DWORD pid = 0;
    if (!window || (::GetWindowThreadProcessId(window, &pid), pid != ::GetCurrentProcessId()))
        return mouse;
    POINT point{};
    RECT client{};
    if (!::GetCursorPos(&point) || !::ScreenToClient(window, &point) || !::GetClientRect(window, &client) ||
        client.right <= 0 || client.bottom <= 0)
        return mouse;
    mouse.x = static_cast<float>(point.x) * width / static_cast<float>(client.right);
    mouse.y = static_cast<float>(point.y) * height / static_cast<float>(client.bottom);
    mouse.inside = mouse.x >= 0 && mouse.y >= 0 && mouse.x < width && mouse.y < height;
    mouse.down = keyDown(::GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON);
    return mouse;
}
#else
constexpr std::nullptr_t readMemory = nullptr;
constexpr std::nullptr_t moduleBase = nullptr;
bool keyDown(uint32_t) { return false; }
struct Mouse {
    bool inside = false, down = false;
    float x = 0, y = 0;
};
Mouse readMouse(float, float) { return {}; }
#endif

// While the console is open it owns the game's input: VISE swallows the keys it
// types with, every plugin sees is_menu_open (vise-mnk stops turning keys and the
// mouse into pad input), and the xinput1_4 proxy hides the controller from the game.
class GameInput {
public:
    GameInput()
    {
#ifdef _WIN32
        capture_ = exported<Toggle>(L"vise_core.dll", "vise_core_set_input_capture");
        claim_ = exported<MenuOpen>(L"vise_core.dll", "vise_core_claim_menu_open");
        if (!claim_) // Older cores: one shared flag.
            menu_ = exported<MenuOpen>(L"vise_core.dll", "vise_core_set_menu_open");
        suppress_ = exported<Claim>(L"xinput1_4.dll", "vise_xinput_claim_suppress");
        if (!suppress_) // Older proxies: one shared mask.
            pad_ = exported<PadMask>(L"xinput1_4.dll", "vise_xinput_set_suppress_mask");
#endif
    }

    // shared: another VISE menu already holds input, so leave its state alone.
    void hold(bool on, bool shared) const
    {
        if (capture_)
            capture_(on ? 1 : 0);
        // Counted claims combine with the menu's own state, so they are always ours to add.
        if (claim_)
            claim_(on ? 1 : 0);
        if (suppress_)
            suppress_(on ? 1 : 0);
        if (shared)
            return;
        if (menu_)
            menu_(on ? 1 : 0);
        if (pad_)
            pad_(on ? 0xFFFFu : 0u);
    }

private:
    using Toggle = void (VISE_CALL *)(int);
    using MenuOpen = void (VISE_CALL *)(int32_t);
#ifdef _WIN32
    using PadMask = void (WINAPI *)(uint16_t);
    using Claim = void (WINAPI *)(int32_t);
#else
    using PadMask = void (*)(uint16_t);
    using Claim = void (*)(int32_t);
#endif
    Toggle capture_ = nullptr;
    MenuOpen claim_ = nullptr;
    MenuOpen menu_ = nullptr;
    Claim suppress_ = nullptr;
    PadMask pad_ = nullptr;
};

struct State {
    vise::Host host;
    vise_handle_t tick{}, hud{}, key{};
    Settings config;
    Engine engine;
    std::mutex editor;
    bool open = false;
    std::string input;
    vise::console::Completion completion;
    uint64_t log_sequence = 0;
    bool host_log = false;
    std::optional<LogFile> log_file;
    double log_poll = 0;
    GameInput game;
    vise::console::InputHold runner_input; // For runners that read input themselves.
    bool captured = false, shared = false;
    uint32_t release_vk = 0;
    vise::console::Resize resize; // Overlay thread only.
    uint64_t closes = 0;          // Editor lock.
    uint64_t closes_seen = 0;     // Overlay thread only, read with the editor lock.

    State(vise::Host api, Settings prefs)
        : host(api), config(prefs), engine([api](uint64_t hash, vise::NativeCall& args) {
              return api.invoke_native(hash, args);
          }, readMemory, moduleBase, prefs.lines)
    {
        engine.show_log(prefs.show_log);
        resize.height = prefs.height;
    }

    static void VISE_CALL onLogLine(void* user, uint64_t, vise_log_level_t level,
                                    vise_str_view_t message)
    {
        static_cast<Engine*>(user)->log(level, std::string_view(message.data, message.len));
    }

    // Script thread only. Lines are read while hidden so "log on" starts from now.
    void pollLog(double dt)
    {
        if (host_log) {
            (void)host.read_log(log_sequence, onLogLine, &engine, &log_sequence);
        } else if (log_file && (log_poll += dt) >= 0.25) {
            log_poll = 0;
            log_file->poll([this](vise_log_level_t level, std::string_view text) {
                engine.log(level, text);
            });
        }
    }

    void edit(std::string text)
    {
        input = std::move(text);
        completion.update(engine.catalog, input);
    }

    // Editor lock held. Closing keeps input held until the key that closed the
    // console is released, so its key-up and held state never reach the game.
    void setOpen(bool next, uint32_t vk = 0)
    {
        if (open == next)
            return;
        open = next;
        release_vk = next ? 0 : vk;
        if (!next)
            ++closes; // The overlay ends any resize drag, even if reopened before it draws.
        if (next && !captured) {
            shared = host.is_menu_open();
            game.hold(true, shared);
            runner_input.set(true);
            captured = true;
        }
        releaseInput();
    }

    // Editor lock held.
    void releaseInput(bool now = false)
    {
        if (open || !captured || (!now && keyDown(release_vk)))
            return;
        game.hold(false, shared);
        runner_input.set(false);
        captured = false;
    }

    void unregister()
    {
        {
            std::lock_guard lock(editor);
            setOpen(false);
            releaseInput(true);
        }
        if (key.id)
            host.unregister_key(key);
        if (hud.id)
            host.unregister_hud(hud);
        if (tick.id)
            host.unregister_tick(tick);
    }
};

std::mutex lifecycle;
std::shared_ptr<State> active;

std::shared_ptr<State> current()
{
    std::lock_guard lock(lifecycle);
    return active;
}

void disableGameControlsWhileOpen(const vise::Host& host)
{
    static constexpr uint64_t kDisableControlAction = 0xF863094301664992ULL;
    static constexpr std::string_view kControls[] = {
        "INPUT_MOVE_LR", "INPUT_MOVE_UD", "INPUT_MOVE_UP_ONLY", "INPUT_MOVE_DOWN_ONLY",
        "INPUT_MOVE_LEFT_ONLY", "INPUT_MOVE_RIGHT_ONLY", "INPUT_SPRINT", "INPUT_JUMP",
        "INPUT_DUCK", "INPUT_ENTER", "INPUT_VEH_EXIT", "INPUT_VEH_ACCELERATE",
        "INPUT_VEH_BRAKE", "INPUT_VEH_MOVE_LR", "INPUT_VEH_MOVE_UD", "INPUT_VEH_HANDBRAKE",
        "INPUT_VEH_HORN", "INPUT_VEH_ATTACK", "INPUT_VEH_AIM", "INPUT_ATTACK", "INPUT_AIM",
        "INPUT_RELOAD", "INPUT_COVER", "INPUT_MELEE_ATTACK_LIGHT", "INPUT_MELEE_ATTACK_HEAVY",
        "INPUT_PHONE", "INPUT_CELLPHONE_CANCEL", "INPUT_OPEN_WHEEL_MENU", "INPUT_CHARACTER_WHEEL",
        "INPUT_SELECT_WEAPON", "INPUT_NEXT_CAMERA", "INPUT_LOOK_BEHIND", "INPUT_CONTEXT",
        "INPUT_CONTEXT_Y", "INPUT_HUD_SPECIAL", "INPUT_SPECIAL_ABILITY",
        "INPUT_FRONTEND_PAUSE", "INPUT_FRONTEND_PAUSE_ALTERNATE", "INPUT_FRONTEND_UP",
        "INPUT_FRONTEND_DOWN", "INPUT_FRONTEND_LEFT", "INPUT_FRONTEND_RIGHT",
        "INPUT_FRONTEND_ACCEPT", "INPUT_FRONTEND_CANCEL", "INPUT_FRONTEND_X", "INPUT_FRONTEND_Y",
        "INPUT_GAME_MENU_UP", "INPUT_GAME_MENU_DOWN", "INPUT_GAME_MENU_LEFT", "INPUT_GAME_MENU_RIGHT",
        "INPUT_GAME_MENU_ACCEPT", "INPUT_GAME_MENU_CANCEL", "INPUT_GAME_MENU_OPTION",
        "INPUT_GAME_MENU_TAB_LEFT", "INPUT_GAME_MENU_TAB_RIGHT",
    };
    static const auto kHashes = [] {
        std::vector<uint32_t> out;
        out.reserve(std::size(kControls));
        for (const auto name : kControls) {
            uint32_t h = 0u;
            for (const char ch : name) {
                const auto c = static_cast<unsigned char>(ch >= 'A' && ch <= 'Z' ? (ch + 32) : ch);
                h += c;
                h += (h << 10);
                h ^= (h >> 6);
            }
            h += (h << 3);
            h ^= (h >> 11);
            h += (h << 15);
            out.push_back(h);
        }
        return out;
    }();
    for (const int32_t group : {0, 2}) {
        for (const uint32_t hash : kHashes) {
            vise::NativeCall args{};
            (void)args.push_i32(group);
            (void)args.push_u32(hash);
            (void)args.push_bool(true);
            (void)host.invoke_native(kDisableControlAction, args);
        }
    }
}

void VISE_CALL onTick(void*, double dt) try
{
    if (auto state = current()) {
        state->pollLog(dt);
        bool holding = false;
        {
            std::lock_guard lock(state->editor);
            state->releaseInput();
            holding = state->captured;
        }
        if (holding)
            disableGameControlsWhileOpen(state->host);
        state->engine.drain();
    }
} catch (...) {}

void VISE_CALL onKey(void*, uint32_t vk, int32_t down, uint32_t mods) try
{
    auto s = current();
    if (!down || !s)
        return;
    std::lock_guard lock(s->editor);
    if (vk == s->config.toggle) {
        if (!(mods & VISE_KEY_MOD_REPEAT))
            s->setOpen(!s->open, vk);
        return;
    }
#ifdef _WIN32
    if (!s->open || (mods & (VISE_KEY_MOD_CTRL | VISE_KEY_MOD_ALT)))
        return;
    switch (vk) {
    case VK_ESCAPE: s->setOpen(false, vk); break;
    case VK_RETURN:
        s->engine.submit(s->input);
        s->edit({});
        break;
    case VK_BACK:
        if (!s->input.empty())
            s->edit(s->input.substr(0, s->input.size() - 1));
        break;
    case VK_UP:
    case VK_DOWN: s->edit(s->engine.navigate(vk == VK_UP ? -1 : 1, s->input)); break;
    case VK_PRIOR:
    case VK_NEXT: s->engine.scroll(vk == VK_PRIOR ? 6 : -6); break;
    case VK_TAB: s->completion.cycle(s->input); break;
    default:
        if (const char c = translate(vk, (mods & VISE_KEY_MOD_SHIFT) != 0); c && s->input.size() < 1024)
            s->edit(s->input + c);
    }
#endif
} catch (...) {}

void VISE_CALL onHud(void*, const vise_draw_api_v1* d) try
{
    auto s = current();
    if (!s || !d || d->size < sizeof(*d) || !d->draw_rect || !d->draw_text)
        return;
    std::string input;
    std::vector<std::string> suggestions;
    {
        std::lock_guard lock(s->editor);
        if (s->closes != s->closes_seen) {
            s->closes_seen = s->closes;
            s->resize.cancel();
        }
        if (!s->open) {
            s->resize.cancel(); // Overlay thread, like every other use of resize.
            return;
        }
        input = s->input;
        const auto& matches = s->completion.matches;
        for (size_t i = 0; i < std::min<size_t>(4, matches.size()); ++i)
            suggestions.push_back(matches[(s->completion.next + i) % matches.size()]);
    }
    const float w = d->viewport_width;
    const Mouse mouse = readMouse(w, d->viewport_height);
    const bool grip = s->resize.update(mouse.inside || s->resize.dragging ? mouse.y : -1e6f,
                                       mouse.down, d->viewport_height);
    const float h = d->viewport_height * s->resize.height;
    if (w < 180 || h < 90)
        return;
    struct Color { float r, g, b; };
    constexpr Color mint{0.29f, 0.93f, 0.8f}, white{0.91f, 0.94f, 1.0f};
    constexpr Color gray{0.63f, 0.71f, 0.84f}, red{1, 0.44f, 0.53f};
    constexpr Color amber{1, 0.78f, 0.38f}, blue{0.55f, 0.75f, 1}, dim{0.47f, 0.53f, 0.63f};
    auto color = [&](std::string_view line) {
        if (line.starts_with("[ERROR] ") || line.starts_with('!'))
            return red;
        if (line.starts_with("[WARN] "))
            return amber;
        if (line.starts_with("[INFO] "))
            return blue;
        if (line.starts_with("[DEBUG] ") || line.starts_with("[TRACE] "))
            return dim;
        return line.starts_with('>') ? gray : line.starts_with('=') ? mint : white;
    };
    auto text = [d](float x, float y, std::string_view str, Color c, int align = VISE_TEXT_ALIGN_LEFT) {
        d->draw_text(d->ctx, x, y, vise::view(str), 1.0f, c.r, c.g, c.b, 1, align);
    };
    auto width = [d](std::string_view str) {
        float x = static_cast<float>(str.size()) * 8, y = 0;
        if (d->measure_text)
            d->measure_text(d->ctx, vise::view(str), 1, &x, &y);
        return x;
    };
    d->draw_rect(d->ctx, 0, 0, w, h, .035f, .046f, .08f, .92f, 0);
    d->draw_rect(d->ctx, 0, 0, w, 32, .09f, .12f, .18f, .98f, 0);
    text(16, 8, "VISE  /  NATIVE CONSOLE", mint);
    text(w - 16, 8, std::to_string(s->engine.catalog.size()) + " natives", gray, VISE_TEXT_ALIGN_RIGHT);
    float y = h - 56;
    auto lines = s->engine.visible(static_cast<size_t>((h - 70) / 19));
    if (lines.empty())
        text(16, y, "Type help for commands    /    Tab completes names    /    Esc closes", gray);
    for (auto it = lines.rbegin(); it != lines.rend(); ++it, y -= 19)
        text(16, y, *it, color(*it));
    d->draw_rect(d->ctx, 0, h - 32, w, 32, .07f, .09f, .14f, 1, 0);
    d->draw_rect(d->ctx, 0, h - (grip ? 4.0f : 2.0f), w, grip ? 6.0f : 2.0f, mint.r, mint.g, mint.b, 1, 0);
    text(16, h - 25, ">", mint);
    std::string_view tail(input);
    while (!tail.empty() && width(tail) > w - 52)
        tail.remove_prefix(std::min<size_t>(8, tail.size()));
    text(34, h - 25, tail, white);
    using namespace std::chrono;
    if (duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count() % 1000 < 550)
        d->draw_rect(d->ctx, 36 + width(tail), h - 24, 2, 15, mint.r, mint.g, mint.b, 1, 0);
    if (!suggestions.empty()) {
        const float left = std::max(8.f, w - 480);
        y = h - 40 - 20 * static_cast<float>(suggestions.size());
        d->draw_rect(d->ctx, left, y - 5, w - left - 8, h - 32 - y, .10f, .14f, .21f, 1, 5);
        for (const auto& match : suggestions) {
            text(left + 10, y, match, &match == &suggestions.front() ? mint : white);
            y += 20;
        }
    }
    if (mouse.inside && d->draw_line) {
        // The game hides the system pointer, so draw one: a resize arrow over the edge.
        const float x = mouse.x, my = mouse.y;
        auto line = [d](float x1, float y1, float x2, float y2, Color c, float t) {
            d->draw_line(d->ctx, x1, y1, x2, y2, c.r, c.g, c.b, 1, t);
        };
        for (const auto& [c, t] : {std::pair{Color{0, 0, 0}, 4.f}, std::pair{white, 2.f}}) {
            if (grip) {
                line(x, my - 11, x, my + 11, c, t);
                line(x - 5, my - 6, x, my - 11, c, t);
                line(x + 5, my - 6, x, my - 11, c, t);
                line(x - 5, my + 6, x, my + 11, c, t);
                line(x + 5, my + 6, x, my + 11, c, t);
            } else {
                line(x, my, x, my + 16, c, t);
                line(x, my, x + 11, my + 11, c, t);
                line(x, my + 16, x + 4, my + 12, c, t);
                line(x + 4, my + 12, x + 11, my + 11, c, t);
            }
        }
    }
} catch (...) {}
} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) try
{
    if (!host || host->size < offsetof(vise_host_api_v1, register_pause_entry) ||
        host->abi_major != 1 || host->abi_minor < 4)
        return VISE_ERR_ABI_MISMATCH;
    if (!host->unregister_tick || !host->unregister_key || !host->unregister_hud)
        return VISE_ERR_NOT_SUPPORTED;
    if (auto status = vise::fill_info(info, "vise-console", "1.0.0", "VISE"); status != VISE_OK)
        return status;
    info->abi_minor = 4;
    const auto dir = pluginDirectory();
    const vise::Host api(host);
    auto s = std::make_shared<State>(api, settings(dir / "vise-console.ini"));
    const auto root = dir.parent_path();
    if (!s->engine.catalog.load(root / "profiles" / "1.0.2.1.json"))
        api.log(VISE_LOG_WARN, "vise-console: missing native map, raw hashes available");
    if (s->config.log && !s->engine.open_log(root / "vise_console.log"))
        api.log(VISE_LOG_WARN, "vise-console: cannot open vise_console.log");
    s->host_log = api.has_capability("log_read");
    if (!s->host_log)
        s->log_file.emplace(root / "vise.log");
    {
        std::lock_guard lock(lifecycle);
        if (active)
            return VISE_ERR_ALREADY_REGISTERED;
        active = s;
    }
    auto status = api.register_tick(onTick, nullptr, &s->tick);
    if (status == VISE_OK)
        status = api.register_hud(onHud, nullptr, &s->hud);
    if (status == VISE_OK)
        status = api.register_key(onKey, nullptr, &s->key);
    if (status != VISE_OK) {
        {
            std::lock_guard lock(lifecycle);
            active.reset();
        }
        s->unregister();
        return status;
    }
    api.log(VISE_LOG_INFO, "vise-console ready");
    return VISE_OK;
} catch (...) {
    return VISE_ERR_INTERNAL;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    std::shared_ptr<State> s;
    {
        std::lock_guard lock(lifecycle);
        if (!active || active->host.get() != host)
            return;
        s = std::move(active);
    }
    s->unregister();
}
