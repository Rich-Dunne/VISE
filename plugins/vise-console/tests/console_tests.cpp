#include "console_engine.hpp"
#include "sdl_read_filter.hpp"
#include "sony_rest.hpp"
#include "log_file.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>
#include <iostream>
#include <stdexcept>

VISE_PLUGIN_ENTRY(const vise_host_api_v1*, vise_plugin_info_v1*);
VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1*);

namespace {
using namespace vise::console;
constexpr uint64_t raw = 0x123456789ABCDEF0ull;
constexpr uint64_t player = 0x6471F11FF69D8A77ull;

#define CHECK(test) do { if (!(test)) throw std::runtime_error( \
    std::to_string(__LINE__) + ": " #test); } while (false)

bool contains(const Engine& e, std::string_view text)
{
    const auto lines = e.visible();
    return std::any_of(lines.begin(), lines.end(), [&](const auto& line) {
        return line.find(text) != line.npos;
    });
}

void run(Engine& e, const std::string& line)
{
    e.submit(line);
    e.drain();
}

void catalogTests(const std::filesystem::path& path)
{
    Engine e({});
    CHECK(e.catalog.load(path));
    CHECK(e.catalog.size() >= 6800);
    CHECK(e.catalog.resolve("player::Player_Ped_Id").hash == player);
    CHECK(e.catalog.resolve("player_ped_id").hash == player);
    CHECK(e.catalog.resolve("0x123456789abcdef0").hash == raw);
    CHECK(e.catalog.resolve("IS_SPECIAL_ABILITY_ENABLED").hint == "h,i32->b");
    const auto matches = e.catalog.complete("ped");
    CHECK(matches.size() > 100);
    auto middle = std::partition_point(matches.begin(), matches.end(), [](const auto& name) {
        return name.starts_with("PED") || name.find("::PED") != name.npos;
    });
    CHECK(middle != matches.end() && middle != matches.begin());
    CHECK(std::is_sorted(matches.begin(), middle));
    CHECK(std::is_sorted(middle, matches.end()));
    run(e, "find player_ped_id");
    CHECK(contains(e, "PLAYER::PLAYER_PED_ID (0x6471F11FF69D8A77)"));
    std::ofstream("ambiguous.json") << R"({"schema":"vise.native_map.v1","build":"test","natives":[
        {"name":"A::TEST","hash":"0x0000000000000001"},
        {"name":"B::TEST","hash":"0x0000000000000002"}]})";
    CHECK(e.catalog.load("ambiguous.json"));
    Completion tab;
    std::string input = "tes";
    tab.update(e.catalog, input);
    tab.cycle(input);
    CHECK(input == "A::TEST");
    tab.cycle(input);
    CHECK(input == "B::TEST");
    tab.cycle(input);
    CHECK(input == "A::TEST");
    run(e, "test");
    CHECK(contains(e, "ambiguous: A::TEST B::TEST"));
}

uint32_t bits(float f) { return std::bit_cast<uint32_t>(f); }

void argumentTests()
{
    int calls = 0;
    Engine e([&](uint64_t hash, vise::NativeCall& c) {
        CHECK(hash == raw);
        const auto& a = c.ctx.args;
        CHECK(c.ctx.size == sizeof(c.ctx) && c.ctx.arg_count == 15);
        CHECK(a[0] == UINT64_MAX && a[1] == bits(2.5f) && a[2] == 1 && a[3] == 0);
        CHECK(std::string_view(reinterpret_cast<const char*>(a[4])) == "hello world");
        CHECK(a[5] == 0xFEED && a[6] == 0x072B3FF4 && a[7] == 0xB2106F480E0DA5D6ull);
        CHECK(a[8] == bits(1) && a[9] == bits(-2) && a[10] == bits(3.5f));
        CHECK(a[11] == UINT64_MAX && a[14] % 16 == 0);
        *reinterpret_cast<int32_t*>(a[12]) = -42;
        *reinterpret_cast<float*>(a[13]) = 4.25f;
        *reinterpret_cast<vise::Vec3*>(a[14]) = {7, 8, 9};
        c.ctx.return_count = 1;
        c.ctx.returns[0] = UINT64_MAX;
        ++calls;
        return VISE_OK;
    });
    CHECK(e.open_log("console-test.log"));
    e.submit(R"(0x123456789ABCDEF0 -1 2.5 true false "hello world" 0xFEED joaat("PLAYER_JASON") mm3("ADDER") vec3(1, -2, 3.5) 18446744073709551615 out:int out:float out:vec3)");
    CHECK(calls == 0);
    e.drain();
    CHECK(calls == 1);
    CHECK(contains(e, "out:int = -42") && contains(e, "out:float = 4.25"));
    CHECK(contains(e, "out:vec3 = vec3(7, 8, 9)"));
    std::ifstream log("console-test.log");
    std::string text(std::istreambuf_iterator<char>{log}, {});
    CHECK(text.find("hello world") != text.npos && text.find("i64=-1, f32=") != text.npos);
    run(e, "hash adder");
    CHECK(contains(e, "joaat=0xB779A091  mm3_64=0xB2106F480E0DA5D6"));
    run(e, "0x123456789ABCDEF0 vec3(1, 2)");
    run(e, "0x123456789ABCDEF0 \"oops");
    run(e, "0x123456789ABCDEF0 1.2bad");
    std::string longLine = "0x123456789ABCDEF0";
    for (int i = 0; i < 33; ++i)
        longLine += " 0";
    run(e, longLine);
    CHECK(calls == 1 && contains(e, "! too many argument slots"));
}

void variableTests(const std::filesystem::path& profile)
{
    int peds = 0, direct = 0;
    Catalog names;
    CHECK(names.load(profile));
    const auto veh = names.resolve("GET_VEHICLE_PED_IS_USING").hash;
    const auto pos = names.resolve("GET_ENTITY_COORDS").hash;
    Engine e([&](uint64_t hash, vise::NativeCall& c) {
        auto& ctx = c.ctx;
        ctx.return_count = 2;
        if (hash == player) {
            ++peds;
            ctx.returns[0] = 11;
            ctx.returns[1] = 22;
        } else if (hash == veh || hash == pos) {
            CHECK(ctx.arg_count == 3 && ctx.args[0] == 11 && ctx.args[1] == 22);
            CHECK(ctx.args[2] == static_cast<uint64_t>(hash == pos));
            ctx.returns[0] = hash == veh ? 33 : bits(1) | (uint64_t(bits(2)) << 32);
            ctx.returns[1] = hash == veh ? 44 : bits(3);
        } else {
            CHECK(hash == raw);
            if (direct == 1) {
                constexpr uint64_t expected[] = {11, 22, 33, 44, 11, 22, 0x3f800000,
                                                 0x40000000, 0x40400000, 7, 99, 99};
                CHECK(ctx.arg_count == std::size(expected));
                CHECK(std::equal(std::begin(expected), std::end(expected), ctx.args));
            }
            ctx.returns[0] = 99;
            ++direct;
        }
        return VISE_OK;
    });
    e.catalog = std::move(names);
    e.submit("0x123456789ABCDEF0");
    e.submit("set x = 7");
    e.submit("0x123456789ABCDEF0 me veh me pos x $last $_");
    e.submit("vars");
    e.drain();
    CHECK(direct == 2 && peds == 1 && contains(e, "x = 0x0000000000000007"));
    run(e, "pos");
    CHECK(peds == 2 && contains(e, "vec3(1, 2, 3)"));
}

void bufferTests()
{
    size_t read = 0;
    Engine e({}, [&](uint64_t address, std::span<uint8_t> data) {
        if (address != 0x1010)
            return false;
        read = data.size();
        data.front() = 'A';
        return true;
    }, [](const auto& name) { return name == "module" ? 0x1000u : 0u; });
    run(e, "peek module+0x10 999");
    CHECK(read == 256 && contains(e, "41 00 00") && contains(e, "|A..."));
    run(e, "peek 0x1010 0");
    CHECK(read == 1);
    run(e, "peek 0x2000");
    run(e, "peek 0xffffffffffffffff 2");
    CHECK(contains(e, "unreadable range") && contains(e, "address overflow"));
    run(e, "clear");
    CHECK(e.visible().empty());
    for (int i = 0; i < 150; ++i)
        e.submit("hash " + std::to_string(i));
    e.drain();
    CHECK(e.visible().size() == 256);
    CHECK(e.navigate(-1, "draft") == "hash 149");
    CHECK(e.navigate(1, "") == "draft");
    for (int i = 0; i < 64; ++i)
        e.navigate(-1, "");
    CHECK(e.navigate(-1, "") == "hash 86");
    e.scroll(2);
    CHECK(e.visible(2).front() == "> hash 148");
    e.scroll(-2);
    CHECK(e.visible(2).front() == "> hash 149");
}

struct Fixture {
    vise_key_fn key{};
    vise_hud_fn hud{};
    vise_tick_fn tick{};
    int removed = 0;
    int calls = 0;
    int labels = 0;
    std::string rendered;
};

void pluginTests()
{
    Fixture f;
    vise_host_api_v1 api{};
    api.ctx = &f;
    api.size = offsetof(vise_host_api_v1, register_pause_entry);
    api.abi_major = 1;
    api.abi_minor = 4;
    api.register_key = [](void* p, vise_key_fn fn, void*, vise_handle_t* h) {
        static_cast<Fixture*>(p)->key = fn;
        h->id = 1;
        return VISE_OK;
    };
    api.register_tick = [](void* p, vise_tick_fn fn, void*, vise_handle_t* h) {
        static_cast<Fixture*>(p)->tick = fn;
        h->id = 2;
        return VISE_OK;
    };
    api.register_hud = [](void* p, vise_hud_fn fn, void*, vise_handle_t* h) {
        static_cast<Fixture*>(p)->hud = fn;
        h->id = 3;
        return VISE_OK;
    };
    api.unregister_key = api.unregister_hud = api.unregister_tick = [](void* p, vise_handle_t) {
        ++static_cast<Fixture*>(p)->removed;
        return VISE_OK;
    };
    api.invoke_native = [](void* p, uint64_t hash, vise_native_ctx_v1*) {
        if (hash == raw)
            ++static_cast<Fixture*>(p)->calls;
        return VISE_OK;
    };
    vise_plugin_info_v1 info{};
    CHECK(vise_plugin_init(&api, &info) == VISE_OK && info.abi_minor == 4);
    CHECK(f.key && f.tick && f.hud);
    f.key(nullptr, 0xC0, 1, 0);
    vise_draw_api_v1 d{};
    d.size = sizeof(d);
    d.ctx = &f;
    d.viewport_width = 1280;
    d.viewport_height = 720;
    d.draw_rect = [](void*, float, float, float, float, float, float, float, float, float) {};
    d.draw_text = [](void* p, float, float, vise_str_view_t text, float, float, float, float, float, int32_t) {
        auto& fixture = *static_cast<Fixture*>(p);
        ++fixture.labels;
        fixture.rendered += vise::view(text);
    };
    f.hud(nullptr, &d);
    CHECK(f.labels > 0);
#ifdef _WIN32
    auto type = [&](std::string_view line) {
        for (char c : line)
            f.key(nullptr, static_cast<uint32_t>(c), 1, 0);
        f.key(nullptr, 13, 1, 0);
    };
    type("0X123456789ABCDEF0");
    CHECK(!f.calls);
    f.tick(nullptr, 0);
    CHECK(f.calls == 1);
    const char sample[] = "VISE";
    type("PEEK " + std::to_string(reinterpret_cast<uintptr_t>(sample)) + " 4");
    type("PEEK 1 4");
    f.tick(nullptr, 0);
    f.hud(nullptr, &d);
    CHECK(f.rendered.find("|VISE|") != std::string::npos);
    CHECK(f.rendered.find("unreadable range") != std::string::npos);
    f.key(nullptr, 27, 1, 0);
    f.labels = 0;
    f.hud(nullptr, &d);
    CHECK(f.labels == 0);
#endif
    vise_plugin_shutdown(&api);
    CHECK(f.removed == 3);
    api.register_key = nullptr;
    CHECK(vise_plugin_init(&api, &info) == VISE_ERR_NOT_SUPPORTED);
    CHECK(f.removed == 5);
}

void engineLogTests()
{
    const auto file = std::filesystem::path("console_log_test.log");
    std::filesystem::remove(file);
    {
        Engine e({});
        CHECK(e.open_log(file));
        e.log(VISE_LOG_WARN, "tab\there\x01");
        CHECK(contains(e, "[WARN] tab here?"));
        e.log(VISE_LOG_ERROR, "");
        CHECK(e.visible(1).front() == "[ERROR] ");
        run(e, "log off");
        CHECK(contains(e, "= vise.log lines hidden"));
        e.log(VISE_LOG_INFO, "while hidden");
        CHECK(!contains(e, "while hidden"));
        run(e, "LOG");
        CHECK(e.visible(1).front() == "= vise.log lines hidden");
        run(e, "log maybe");
        CHECK(contains(e, "! log [on|off]"));
        run(e, "log on");
        e.log(VISE_LOG_DEBUG, "back");
        CHECK(e.visible(1).front() == "[DEBUG] back");
        run(e, "help");
        CHECK(contains(e, "log [on|off]   show or hide vise.log lines")); // The help row itself.
    }
    std::ifstream in(file);
    const std::string written((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(written.find("> log off") != std::string::npos);
    CHECK(written.find("tab") == std::string::npos); // Host lines stay out of vise_console.log.
    in.close();
    std::filesystem::remove(file);
}

struct LogHost {
    vise_key_fn key{};
    vise_hud_fn hud{};
    vise_tick_fn tick{};
    std::vector<std::pair<vise_log_level_t, std::string>> lines;
    std::vector<uint64_t> cursors;
    std::string rendered;
    vise_host_api_v1 api{};
    vise_draw_api_v1 draw{};

    explicit LogHost(bool readable)
    {
        api.ctx = this;
        api.abi_major = 1;
        api.abi_minor = readable ? 6 : 4;
        api.size = readable ? sizeof(api) : offsetof(vise_host_api_v1, register_pause_entry);
        api.register_key = [](void* p, vise_key_fn fn, void*, vise_handle_t* h) {
            static_cast<LogHost*>(p)->key = fn;
            h->id = 1;
            return VISE_OK;
        };
        api.register_tick = [](void* p, vise_tick_fn fn, void*, vise_handle_t* h) {
            static_cast<LogHost*>(p)->tick = fn;
            h->id = 2;
            return VISE_OK;
        };
        api.register_hud = [](void* p, vise_hud_fn fn, void*, vise_handle_t* h) {
            static_cast<LogHost*>(p)->hud = fn;
            h->id = 3;
            return VISE_OK;
        };
        api.unregister_key = api.unregister_hud = api.unregister_tick = [](void*, vise_handle_t) {
            return VISE_OK;
        };
        api.invoke_native = [](void*, uint64_t, vise_native_ctx_v1*) { return VISE_OK; };
        if (readable) {
            api.query_capability = [](void*, vise_str_view_t name, int32_t* out) {
                *out = vise::view(name) == "log_read";
                return VISE_OK;
            };
            api.read_log = [](void* p, uint64_t after, vise_log_line_fn fn, void* user, uint64_t* last) {
                auto& host = *static_cast<LogHost*>(p);
                host.cursors.push_back(after);
                *last = after;
                for (uint64_t i = after; i < host.lines.size(); ++i) {
                    const auto& [level, text] = host.lines[i];
                    fn(user, i + 1, level, vise::view(text));
                    *last = i + 1;
                }
                return VISE_OK;
            };
        }
        draw.size = sizeof(draw);
        draw.ctx = this;
        draw.viewport_width = 1280;
        draw.viewport_height = 720;
        draw.draw_rect = [](void*, float, float, float, float, float, float, float, float, float) {};
        draw.draw_text = [](void* p, float, float, vise_str_view_t text, float, float, float, float,
                            float, int32_t) {
            static_cast<LogHost*>(p)->rendered += std::string(vise::view(text)) + "\n";
        };
    }

    std::string screen()
    {
        rendered.clear();
        hud(nullptr, &draw);
        return rendered;
    }
};

void hostLogTests()
{
    LogHost host(true);
    host.lines = {{VISE_LOG_INFO, "core booted"}, {VISE_LOG_ERROR, "script failed"}};
    vise_plugin_info_v1 info{};
    CHECK(vise_plugin_init(&host.api, &info) == VISE_OK);
    host.key(nullptr, 0xC0, 1, 0);
    host.tick(nullptr, 0);
    auto screen = host.screen();
    CHECK(screen.find("[INFO] core booted\n") != std::string::npos);
    CHECK(screen.find("[ERROR] script failed\n") != std::string::npos);
    host.lines.emplace_back(VISE_LOG_WARN, "later");
    host.tick(nullptr, 0);
    host.tick(nullptr, 0);
    CHECK((host.cursors == std::vector<uint64_t>{0, 2, 3}));
    screen = host.screen();
    CHECK(screen.find("[WARN] later\n") != std::string::npos);
    const auto booted = screen.find("[INFO] core booted\n");
    CHECK(booted != std::string::npos && booted == screen.rfind("[INFO] core booted\n")); // Exactly once.
    vise_plugin_shutdown(&host.api);
}

// Moves an existing file aside and puts it back on scope exit, even when a check
// throws, so a test run never destroys a real vise.log.
void fileFollowTests();

struct KeepAside {
    std::filesystem::path path, aside;
    explicit KeepAside(std::filesystem::path file) : path(std::move(file)), aside(path)
    {
        aside += ".console-test-aside";
        std::error_code ec;
        if (std::filesystem::exists(path, ec))
            std::filesystem::rename(path, aside, ec);
        else
            aside.clear();
    }
    ~KeepAside()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        if (!aside.empty())
            std::filesystem::rename(aside, path, ec);
    }
};

void fileLogTests()
{
    // Without read_log the console follows vise.log beside plugins/. The plugin
    // finds that folder itself (beside the executable on Windows), so keep any
    // vise.log already there aside for the test.
    const auto path = std::filesystem::current_path() / "vise.log";
    const KeepAside kept(path);
    std::ofstream(path, std::ios::binary) << std::string(20 * 1024, 'x') << "\n[INFO] old\r\n[WARN] half";
    LogHost host(false);
    vise_plugin_info_v1 info{};
    CHECK(vise_plugin_init(&host.api, &info) == VISE_OK);
    host.key(nullptr, 0xC0, 1, 0);
    host.tick(nullptr, 0.1);
    CHECK(host.screen().find("[INFO] old") == std::string::npos); // Polls every 0.25 s.
    host.tick(nullptr, 0.2);
    auto screen = host.screen();
    CHECK(screen.find("[INFO] old\n") != std::string::npos);
    CHECK(screen.find("xxxx") == std::string::npos); // Cut-off first line is skipped.
    CHECK(screen.find("half") == std::string::npos);  // Partial line waits for its end.
    std::ofstream(path, std::ios::binary | std::ios::app) << " done\nplain\n";
    host.tick(nullptr, 0.3);
    screen = host.screen();
    CHECK(screen.find("[WARN] half done\n") != std::string::npos);
    CHECK(screen.find("[WARN] plain\n") != std::string::npos); // Continues the WARN message.
    std::ofstream(path, std::ios::binary | std::ios::trunc) << "[ERROR] new session\n";
    host.tick(nullptr, 0.3);
    CHECK(host.screen().find("[ERROR] new session\n") != std::string::npos);
    vise_plugin_shutdown(&host.api);
    fileFollowTests();
}

void fileFollowTests()
{
    // LogFile alone, on a file of its own in a fresh temporary folder.
    const auto dir = std::filesystem::temp_directory_path() /
                     ("vise-console-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    struct RemoveDir {
        std::filesystem::path dir;
        ~RemoveDir() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } const cleanup{dir};
    const auto path = dir / "vise.log";

    // A truncated file starts on a line, even if the backlog's cut line never ended.
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << std::string(20 * 1024, 'x');
        vise::console::LogFile file(path);
        std::vector<std::string> rows;
        auto collect = [&](vise_log_level_t, std::string_view text) { rows.emplace_back(text); };
        file.poll(collect);
        std::ofstream(path, std::ios::binary | std::ios::trunc) << "[ERROR] new session\n";
        file.poll(collect);
        CHECK(rows.size() == 1u && rows[0] == "new session");
    }

    // Continuation lines of a multi-line message keep its level; a new prefix resets it.
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc)
            << "untagged\n[ERROR] first\n  second\n[DEBUG] next\n  more\n";
        vise::console::LogFile file(path);
        std::vector<std::pair<vise_log_level_t, std::string>> rows;
        file.poll([&](vise_log_level_t level, std::string_view text) { rows.emplace_back(level, text); });
        CHECK((rows == std::vector<std::pair<vise_log_level_t, std::string>>{
                   {VISE_LOG_INFO, "untagged"}, {VISE_LOG_ERROR, "first"}, {VISE_LOG_ERROR, "  second"},
                   {VISE_LOG_DEBUG, "next"}, {VISE_LOG_DEBUG, "  more"}}));
    }

    // A huge line is kept to max_line bytes (on a UTF-8 boundary) across polls,
    // and the lines after it read normally.
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << "[INFO] start\n";
        vise::console::LogFile file(path);
        std::vector<std::string> rows;
        auto collect = [&](vise_log_level_t, std::string_view text) { rows.emplace_back(text); };
        file.poll(collect);
        const std::string big = "[WARN] " + std::string(vise::console::LogFile::max_line - 1, 'y') + "\xC3\xA9" +
                                std::string(200 * 1024, 'z');
        std::ofstream(path, std::ios::binary | std::ios::app) << big << "\n[INFO] after\n";
        for (int i = 0; i < 6; ++i)
            file.poll(collect); // 64 KB a poll.
        CHECK(rows.size() == 3u && rows[0] == "start" && rows[2] == "after");
        // The limit is on the message, after the prefix: the 2-byte character after
        // max_line - 1 bytes does not fit whole.
        CHECK(rows[1] == std::string(vise::console::LogFile::max_line - 1, 'y'));
    }

    // A replacement as long as the old file or longer is noticed too, and starts clean.
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << "[WARN] unfinished";
        vise::console::LogFile file(path);
        std::vector<std::pair<vise_log_level_t, std::string>> rows;
        auto collect = [&](vise_log_level_t level, std::string_view text) { rows.emplace_back(level, text); };
        file.poll(collect);
        std::ofstream(path, std::ios::binary | std::ios::trunc) << "[ERROR] new session\n";
        file.poll(collect);
        CHECK((rows == std::vector<std::pair<vise_log_level_t, std::string>>{{VISE_LOG_ERROR, "new session"}}));
        // Plain appends keep the cursor and the partial line.
        std::ofstream(path, std::ios::binary | std::ios::app) << "[INFO] par";
        file.poll(collect);
        std::ofstream(path, std::ios::binary | std::ios::app) << "tial\n";
        file.poll(collect);
        CHECK((rows.size() == 2u && rows[1] == std::pair<vise_log_level_t, std::string>{VISE_LOG_INFO, "partial"}));
    }

    // Only a CR right before the line break is dropped, also when the two arrive
    // in separate polls; a CR inside the line stays, even at the byte limit.
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << "[INFO] crlf\r";
        vise::console::LogFile file(path);
        std::vector<std::string> rows;
        auto collect = [&](vise_log_level_t, std::string_view text) { rows.emplace_back(text); };
        file.poll(collect);
        const std::string inner(vise::console::LogFile::max_line - 1, 'a');
        std::ofstream(path, std::ios::binary | std::ios::app) << "\n" << inner << "\rb\n";
        file.poll(collect);
        CHECK((rows == std::vector<std::string>{"crlf", inner + "\r"}));
    }

    // The backlog skips its first line only when it starts mid-line.
    for (const bool midLine : {false, true}) {
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << (midLine ? "ab" : "a\n");
            for (int i = 0; i < 128; ++i) {
                std::string row = "[WARN] row " + std::to_string(i) + " ";
                row.resize(127, '.');
                out << row << '\n';
            }
        }
        vise::console::LogFile file(path);
        std::vector<std::string> rows;
        file.poll([&](vise_log_level_t level, std::string_view text) {
            CHECK(level == VISE_LOG_WARN);
            rows.emplace_back(text);
        });
        CHECK(rows.size() == (midLine ? 127u : 128u));
        CHECK(rows.back().starts_with("row 127 "));
        CHECK(rows.front().starts_with(midLine ? "row 1 " : "row 0 "));
    }
    std::filesystem::remove(path);
}

void resizeTests()
{
    Resize r;
    const float vh = 1000;
    CHECK(!r.update(100, false, vh));         // Pointer away from the edge at 420.
    CHECK(r.update(424, false, vh));          // Hovering the edge.
    CHECK(r.update(424, true, vh) && r.dragging);
    CHECK(r.update(700, true, vh) && r.height == 0.7f);
    CHECK(r.update(990, true, vh) && r.height == Resize::max);
    CHECK(r.update(10, true, vh) && r.height == Resize::min);
    CHECK(!r.update(600, false, vh) && !r.dragging);
    // Closing mid-drag ends the drag; a press held through reopening starts none.
    {
        Resize closed;
        CHECK(closed.update(424, true, vh) && closed.dragging);
        const float kept = closed.height;
        closed.cancel();
        CHECK(!closed.dragging);
        CHECK(!closed.update(800, true, vh) && closed.height == kept);
        CHECK(!closed.update(800, false, vh) && closed.update(kept * vh, true, vh) && closed.dragging);
    }
    // A press that starts elsewhere and moves onto the edge does not drag.
    CHECK(!r.update(500, true, vh));
    CHECK(r.update(200, true, vh) && !r.dragging && r.height == Resize::min);
    CHECK(!r.update(300, false, vh));
    CHECK(!r.update(200, true, 0) && !r.dragging);
}


void sdlFilterTests()
{
    using vise::console::inImage;
    using vise::console::sdlJumpSlot;
    // SDL3's exports as built: `jmp qword ptr [rip+disp32]`, REX.W or not.
    alignas(8) uint8_t image[64]{};
    const uint8_t rex[] = {0x48, 0xFF, 0x25, 0x19, 0x00, 0x00, 0x00}; // Next at 7, slot at 32.
    const uint8_t plain[] = {0xFF, 0x25, 0x12, 0x00, 0x00, 0x00};      // Next at 14 (8 + 6), slot at 32.
    std::memcpy(image, rex, sizeof(rex));
    std::memcpy(image + 8, plain, sizeof(plain));
    CHECK(sdlJumpSlot(image) == reinterpret_cast<void**>(image + 32));
    CHECK(sdlJumpSlot(image + 8) == reinterpret_cast<void**>(image + 32));
    const uint8_t backwards[] = {0x48, 0xFF, 0x25, 0xF0, 0xFF, 0xFF, 0xFF}; // disp -16.
    std::memcpy(image + 40, backwards, sizeof(backwards));
    CHECK(sdlJumpSlot(image + 40) == reinterpret_cast<void**>(image + 47 - 16));
    const uint8_t cet[] = {0xF3, 0x0F, 0x1E, 0xFA, 0xFF, 0x25, 0x08, 0x00, 0x00, 0x00}; // Next at 34, slot at 42.
    std::memcpy(image + 24, cet, sizeof(cet));
    CHECK(sdlJumpSlot(image + 24) == reinterpret_cast<void**>(image + 42));
    const uint8_t body[] = {0x48, 0x89, 0x5C, 0x24, 0x08}; // A real prologue: not a thunk.
    std::memcpy(image + 16, body, sizeof(body));
    CHECK(sdlJumpSlot(image + 16) == nullptr && sdlJumpSlot(nullptr) == nullptr);
    // Callers are told apart by return address.
    CHECK(inImage(image + 10, image, sizeof(image)) && !inImage(image + 64, image, sizeof(image)));
    CHECK(!inImage(image, nullptr, 0));
}

void sonyRestTests()
{
    using vise::console::restSonyReport;
    using vise::console::sonyCrc32;
    CHECK(~sonyCrc32(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0xCBF43926u);
    auto pressed = [](size_t size, uint8_t id) {
        std::vector<uint8_t> r(size, 0xFF);
        r[0] = id;
        return r;
    };
    // DualSense USB: sticks 1-4, triggers 5-6, counter 7, buttons 8-10.
    auto usb = pressed(64, 0x01);
    CHECK(restSonyReport(usb.data(), usb.size(), true));
    CHECK((std::vector<uint8_t>(usb.begin(), usb.begin() + 11) ==
           std::vector<uint8_t>{0x01, 0x80, 0x80, 0x80, 0x80, 0, 0, 0xFF, 0x08, 0, 0}));
    CHECK(usb[11] == 0xFF); // Motion data and the rest are left alone.
    // DualShock 4, DualSense short Bluetooth: buttons 5-7 (counter kept), triggers 8-9.
    for (auto [size, dualsense] : {std::pair<size_t, bool>{64, false}, {78, true}}) {
        auto r = pressed(size, 0x01);
        CHECK(restSonyReport(r.data(), r.size(), dualsense));
        CHECK((std::vector<uint8_t>(r.begin(), r.begin() + 11) ==
               std::vector<uint8_t>{0x01, 0x80, 0x80, 0x80, 0x80, 0x08, 0, 0xFC, 0, 0, 0xFF}));
    }
    // Full Bluetooth reports keep a valid CRC-32 (seeded with 0xA1) in bytes 74-77.
    for (uint8_t id : {uint8_t{0x31}, uint8_t{0x11}}) {
        auto r = pressed(78, id);
        CHECK(restSonyReport(r.data(), r.size(), id == 0x31));
        const uint8_t prefix = 0xA1;
        const uint32_t crc = ~sonyCrc32(r.data(), 74, sonyCrc32(&prefix, 1));
        CHECK(r[74] == (crc & 0xFF) && r[77] == (crc >> 24));
        const size_t sticks = id == 0x31 ? 2 : 3;
        CHECK(r[sticks] == 0x80 && r[sticks + 3] == 0x80);
        CHECK(id == 0x31 ? r[6] == 0 && r[7] == 0 && r[9] == 0x08 && r[11] == 0
                         : r[7] == 0x08 && r[9] == 0 && r[10] == 0 && r[11] == 0);
    }
    auto other = pressed(64, 0x05);
    CHECK(!restSonyReport(other.data(), other.size(), true) && other[1] == 0xFF);
    auto shortReport = pressed(10, 0x01);
    CHECK(!restSonyReport(shortReport.data(), shortReport.size(), false) && shortReport[1] == 0xFF);
    CHECK(!restSonyReport(nullptr, 64, true));
}
} // namespace

int main(int argc, char** argv) try
{
    CHECK(argc == 2);
    catalogTests(argv[1]);
    argumentTests();
    variableTests(argv[1]);
    bufferTests();
    pluginTests();
    engineLogTests();
    hostLogTests();
    fileLogTests();
    resizeTests();
    sdlFilterTests();
    sonyRestTests();
    std::cout << "Console tests passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
