#include "console_engine.hpp"

#include <vise/native_registry.hpp>
#include <vise_game.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace vise::console {
namespace {
using namespace std::string_view_literals;
using Error = std::runtime_error;
namespace fs = std::filesystem;

std::string upper(std::string_view text)
{
    std::string result(text);
    for (char& c : result)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    return result;
}

std::string hex(uint64_t value, int width = 16)
{
    std::ostringstream s;
    s << "0x" << std::uppercase << std::hex << std::setfill('0') << std::setw(width) << value;
    return s.str();
}

std::string result(uint64_t value)
{
    std::ostringstream s;
    s << hex(value) << " (i64=" << std::bit_cast<int64_t>(value)
      << ", f32=" << std::bit_cast<float>(static_cast<uint32_t>(value)) << ')';
    return s.str();
}

template<class T>
T number(std::string_view text, int base = 10)
{
    if (text.empty())
        throw Error("missing number");
    T value{};
    if constexpr (std::is_floating_point_v<T>) {
        std::istringstream input{std::string(text)};
        input.imbue(std::locale::classic());
        if (input >> std::noskipws >> value && input.eof() && std::isfinite(value))
            return value;
    } else {
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, value, base);
        if (parsed.ec == std::errc{} && parsed.ptr == end)
            return value;
    }
    throw Error("invalid number or variable: " + std::string(text));
}

uint64_t integer(std::string_view text)
{
    if (text.starts_with("0x") || text.starts_with("0X"))
        return number<uint64_t>(text.substr(2), 16);
    return number<uint64_t>(text);
}

std::string_view trim(std::string_view s)
{
    const auto start = s.find_first_not_of(" \t\r\n");
    return start == s.npos ? ""sv : s.substr(start, s.find_last_not_of(" \t\r\n") - start + 1);
}

std::string unquote(std::string_view s)
{
    if (s.size() < 2 || s.front() != '"' || s.back() != '"')
        throw Error("expected quoted string");
    std::string value;
    for (size_t i = 1; i < s.size() - 1; ++i) {
        if (s[i] == '"')
            throw Error("unexpected quote");
        if (s[i] == '\\' && (s[i+1] == '"' || s[i+1] == '\\'))
            ++i;
        value += s[i];
    }
    return value;
}

// Only split at top level. Quoted spaces and vector commas belong to the expression.
std::vector<std::string> tokens(std::string_view line)
{
    std::vector<std::string> words;
    bool quoted = false, grouped = false;
    size_t start = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quoted && c == '\\') {
            ++i;
        } else if (c == '"') {
            quoted = !quoted;
        } else if (!quoted && (c == '(' || c == ')')) {
            if (grouped == (c == '('))
                throw Error("invalid parentheses");
            grouped = c == '(';
        } else if (!quoted && !grouped && (c == ' ' || c == '\t' || c == '=')) {
            if (i > start)
                words.emplace_back(line.substr(start, i - start));
            if (c == '=')
                words.emplace_back("=");
            start = i + 1;
        }
    }
    if (quoted || grouped)
        throw Error("unclosed quote or parenthesis");
    if (start < line.size())
        words.emplace_back(line.substr(start));
    return words;
}

// The registry validates verified_x64_sig but discards it. Retain the optional
// display hints from flat, validated native records in the generated map.
std::map<std::string, std::string> hints(std::string_view json)
{
    std::map<std::string, std::string> found;
    constexpr auto key = "\"verified_x64_sig\""sv;
    for (auto pos = json.find(key); pos != json.npos; pos = json.find(key, pos + key.size())) {
        const auto start = json.rfind('{', pos);
        if (start == json.npos)
            continue;
        auto record = json.substr(start, json.find('}', pos) - start);
        auto field = [record](std::string_view name) {
            auto i = record.find(name);
            if (i == record.npos || (i = record.find('"', i + name.size())) == record.npos)
                return std::string{};
            return std::string(record.substr(i + 1, record.find('"', i + 1) - i - 1));
        };
        found[upper(field("\"name\""))] = field(key);
    }
    return found;
}
} // namespace

bool Catalog::load(const fs::path& profile)
{
    const auto dir = profile.parent_path();
    std::vector<fs::path> paths{dir / ("natives." + profile.filename().string()), profile};
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const auto& file = entry.path();
        if (file.extension() == ".json" && file.filename() != "natives.example.json")
            paths.push_back(file);
    }
    std::sort(paths.begin() + 2, paths.end());
    for (const auto& path : paths) {
        if (fs::file_size(path, ec) > 16u * 1024u * 1024u || ec)
            continue;
        std::ifstream in(path, std::ios::binary);
        const std::string json(std::istreambuf_iterator<char>{in}, {});
        auto map = core::parse_native_map_json(json);
        if (!map)
            continue;
        auto signatures = hints(json);
        Catalog next;
        for (const auto& entry : map.entries) {
            if (!entry.hash || entry.name.empty())
                continue;
            const auto name = upper(entry.name);
            auto it = signatures.find(name);
            next.entries_.emplace(name, Native{entry.hash, it == signatures.end() ? "" : it->second});
            next.aliases_[name.substr(name.rfind(':') + 1)].push_back(name);
        }
        if (next.size()) {
            *this = std::move(next);
            return true;
        }
    }
    return false;
}

bool Catalog::contains(std::string_view qualified) const
{
    return entries_.contains(upper(qualified));
}

Native Catalog::resolve(std::string_view name) const
{
    const auto key = upper(name);
    if (key.starts_with("0X") && key.size() == 18)
        return {integer(key), {}};
    if (auto it = entries_.find(key); it != entries_.end())
        return it->second;
    if (auto it = aliases_.find(key); it != aliases_.end()) {
        if (it->second.size() == 1)
            return entries_.at(it->second.front());
        std::string message = "ambiguous:";
        for (const auto& match : it->second)
            message += " " + match;
        throw Error(message);
    }
    throw Error("unknown native: " + key);
}

std::vector<std::string> Catalog::complete(std::string_view prefix) const
{
    const auto key = upper(prefix);
    std::vector<std::string> first, rest;
    for (const auto& entry : entries_) {
        const auto& name = entry.first;
        if (name.starts_with(key) || std::string_view(name).substr(name.rfind(':') + 1).starts_with(key))
            first.push_back(name);
        else if (name.find(key) != name.npos)
            rest.push_back(name);
    }
    first.insert(first.end(), rest.begin(), rest.end());
    return first;
}

void Completion::update(const Catalog& catalog, std::string_view text)
{
    next = 0;
    matches.clear();
    if (!text.empty() && text.find(' ') == text.npos)
        matches = catalog.complete(text);
}

void Completion::cycle(std::string& input)
{
    if (!matches.empty()) {
        input = matches[next];
        next = (next + 1) % matches.size();
    }
}

Engine::Engine(Invoke invoke, Reader read, Module module, size_t limit)
    : invoke_(std::move(invoke)), read_(std::move(read)), module_(std::move(module)),
      limit_(std::clamp<size_t>(limit, 1, 256))
{
}

bool Resize::update(float y, bool down, float viewport)
{
    if (!(viewport > 0) || !std::isfinite(y))
        return dragging = was_down = false;
    const bool hover = std::abs(y - height * viewport) <= grip;
    if (!down)
        dragging = false;
    else if (!was_down && hover)
        dragging = true; // Only a press that starts on the edge drags it.
    was_down = down;
    if (dragging)
        height = std::clamp(y / viewport, min, max);
    return hover || dragging;
}

bool Engine::open_log(const fs::path& file)
{
    log_.open(file, std::ios::app);
    return log_.is_open();
}

void Engine::submit(std::string line)
{
    if (trim(line).empty())
        return;
    std::lock_guard lock(mutex_);
    queue_.push_back(line);
    history_.push_back(std::move(line));
    if (history_.size() > 64)
        history_.pop_front();
    index_ = history_.size();
    draft_.clear();
    offset_ = 0;
}

void Engine::drain()
{
    std::deque<std::string> pending;
    {
        std::lock_guard lock(mutex_);
        pending.swap(queue_);
    }
    for (const auto& line : pending) {
        me_.reset();
        print("> " + line);
        try {
            execute(line);
        } catch (const std::exception& e) {
            print(std::string("! ") + e.what());
        }
    }
    if (!pending.empty() && log_.is_open())
        log_.flush();
}

void Engine::print(const std::string& text)
{
    if (log_.is_open())
        log_ << text << '\n';
    append(text);
}

void Engine::append(std::string text)
{
    std::lock_guard lock(mutex_);
    output_.push_back(std::move(text));
    if (output_.size() > limit_)
        output_.pop_front();
    if (offset_)
        offset_ = std::min(offset_ + 1, output_.size() - 1);
}

void Engine::log(vise_log_level_t level, std::string_view message)
{
    if (!show_log_)
        return;
    static constexpr std::string_view labels[] = {"[TRACE] ", "[DEBUG] ", "[INFO] ", "[WARN] ", "[ERROR] "};
    const auto index = static_cast<size_t>(level);
    std::string text(index < std::size(labels) ? labels[index] : "[LOG] "sv);
    text.reserve(text.size() + message.size());
    for (const char c : message)
        text += c == '\t' ? ' ' : (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) ? '?' : c;
    append(std::move(text));
}

std::string Engine::navigate(int direction, const std::string& current)
{
    std::lock_guard lock(mutex_);
    if (index_ == history_.size())
        draft_ = current;
    if (direction < 0 && index_)
        --index_;
    else if (direction > 0 && index_ < history_.size())
        ++index_;
    return index_ == history_.size() ? draft_ : history_[index_];
}

void Engine::scroll(int lines)
{
    std::lock_guard lock(mutex_);
    const int maxOffset = std::max(0, static_cast<int>(output_.size()) - 1);
    offset_ = static_cast<size_t>(std::clamp(static_cast<int64_t>(offset_) + lines,
                                            int64_t{0}, int64_t{maxOffset}));
}

std::vector<std::string> Engine::visible(size_t rows) const
{
    std::lock_guard lock(mutex_);
    const auto end = output_.end() - static_cast<ptrdiff_t>(offset_);
    return {end - static_cast<ptrdiff_t>(std::min(rows, output_.size() - offset_)), end};
}

std::string Engine::display(const Value& value)
{
    if (auto p = std::get_if<uint64_t>(&value))
        return result(*p);
    if (auto p = std::get_if<float>(&value))
        return std::to_string(*p);
    if (auto p = std::get_if<std::string>(&value))
        return "\"" + *p + "\"";
    if (auto p = std::get_if<NativeHandle>(&value))
        return hex(p->lo) + " " + hex(p->hi);
    const auto v = std::get<Vec3>(value);
    std::ostringstream s;
    s << "vec3(" << v.x << ", " << v.y << ", " << v.z << ')';
    return s.str();
}

NativeCall Engine::call(const std::string& name, NativeCall args, bool implicit)
{
    const auto native = catalog.resolve(name);
    const auto status = invoke_(native.hash, args);
    if (status != VISE_OK)
        throw Error(name + ": " + vise_status_name(status));
    if (implicit) {
        if (log_.is_open())
            log_ << name << " => " << result(args.return_u64()) << '\n';
        if (!args.ctx.return_count)
            throw Error(name + ": missing result");
    } else {
        last_ = args.return_u64();
        print("= " + result(last_));
    }
    return args;
}

Engine::Value Engine::expression(const std::string& token)
{
    const auto key = upper(token);
    const std::string_view text(token);
    if (key == "$LAST" || key == "$_")
        return last_;
    if (key == "TRUE" || key == "FALSE")
        return uint64_t(key == "TRUE");
    if (key == "ME" || key == "VEH" || key == "POS") {
        auto handle = [](const NativeCall& c) -> Value {
            if (c.ctx.return_count == 1)
                return c.return_u64();
            return c.return_handle();
        };
        if (!me_)
            me_ = handle(call("PLAYER::PLAYER_PED_ID", {}, true));
        if (key == "ME")
            return *me_;
        NativeCall args;
        if (auto h = std::get_if<NativeHandle>(&*me_))
            args.push_handle(*h);
        else
            args.push_u64(std::get<uint64_t>(*me_));
        if (key == "VEH") {
            args.push_bool(false);
            constexpr auto name = "PED::GET_VEHICLE_PED_IS_IN";
            return handle(call(catalog.contains(name) ? name : "PED::GET_VEHICLE_PED_IS_USING",
                               args, true));
        }
        if (args.ctx.arg_count == 2)
            args.push_bool(true); // SDK coords(alive) for the two-cell Scarlett handle.
        auto coords = call("ENTITY::GET_ENTITY_COORDS", args, true);
        if (coords.ctx.return_count == 3)
            return Vec3{coords.return_f32(0), coords.return_f32(1), coords.return_f32(2)};
        if (coords.ctx.return_count < 2)
            throw Error("missing vector result");
        return coords.return_vec3();
    }
    if (auto it = vars_.find(token); it != vars_.end())
        return it->second;
    if (text.starts_with('"'))
        return unquote(text);
    if (text.ends_with(')')) {
        auto body = trim(text.substr(0, text.size() - 1).substr(text.find('(') + 1));
        if (key.starts_with("JOAAT("))
            return uint64_t(game::joaat32(unquote(body)));
        if (key.starts_with("MM3("))
            return game::model_hash64(unquote(body));
        if (key.starts_with("VEC3(")) {
            const auto x = body.find(',');
            const auto y = body.find(',', x + 1);
            if (x == body.npos || y == body.npos)
                throw Error("expected vec3(x, y, z)");
            return Vec3{number<float>(trim(body.substr(0, x))),
                        number<float>(trim(body.substr(x + 1, y - x - 1))),
                        number<float>(trim(body.substr(y + 1)))};
        }
    }
    if (key.starts_with("0X"))
        return integer(text);
    if (text.find_first_of(".eE") != text.npos)
        return number<float>(text);
    if (text.starts_with('-'))
        return static_cast<uint64_t>(number<int64_t>(text));
    return integer(text);
}

void Engine::peek(const std::vector<std::string>& words)
{
    if (words.size() < 2 || words.size() > 3)
        throw Error("peek address|module+rva [bytes]");
    auto addr = std::string_view(words[1]);
    uint64_t base = 0;
    if (auto plus = addr.find('+'); plus != addr.npos) {
        if (!module_ || !(base = module_(words[1].substr(0, plus))))
            throw Error("unknown module");
        addr.remove_prefix(plus + 1);
    }
    const auto rva = integer(addr);
    const auto count = words.size() == 3 ? std::clamp<uint64_t>(integer(words[2]), 1, 256) : 64;
    if (rva > UINT64_MAX - base || count - 1 > UINT64_MAX - (base + rva))
        throw Error("address overflow");
    const auto start = base + rva;
    std::array<uint8_t, 256> data{};
    if (!start || !read_ || !read_(start, std::span(data).first(static_cast<size_t>(count))))
        throw Error("unreadable range");
    for (size_t i = 0; i < count; i += 16) {
        std::string row = hex(start + i) + "  ", ascii;
        for (size_t j = i; j < i + 16; ++j) {
            if (j >= count) {
                row += "   ";
                continue;
            }
            const auto c = data[j];
            row += hex(c, 2).substr(2) + " ";
            ascii += c >= 32 && c < 127 ? static_cast<char>(c) : '.';
        }
        print(row + " |" + ascii + "|");
    }
}

void Engine::execute(const std::string& line)
{
    const auto words = tokens(line);
    if (words.empty())
        return;
    const auto cmd = upper(words[0]);
    const auto rest = trim(trim(line).substr(cmd.size()));
    if (cmd == "HELP") {
        print("NAME | NS::NAME | 0x<16 hex>  [me veh pos $last number true \"text\" vec3(x,y,z)]");
        print("joaat(\"text\")  mm3(\"text\")  out:int  out:float  out:vec3");
        print("find query   hash text   peek address|module+rva [bytes]   set name = expr   vars   history   clear");
        print("log [on|off]   show or hide vise.log lines");
    } else if (cmd == "LOG") {
        const auto mode = upper(rest);
        if (mode == "ON" || mode == "OFF")
            show_log(mode == "ON");
        else if (!mode.empty())
            throw Error("log [on|off]");
        print(std::string("= vise.log lines ") + (showing_log() ? "shown" : "hidden"));
    } else if (cmd == "CLEAR") {
        std::lock_guard lock(mutex_);
        output_.clear();
        offset_ = 0;
    } else if (cmd == "HISTORY") {
        std::deque<std::string> copy;
        {
            std::lock_guard lock(mutex_);
            copy = history_;
        }
        for (const auto& entry : copy)
            print(entry);
    } else if (cmd == "FIND") {
        if (rest.empty())
            throw Error("find pattern");
        auto matches = catalog.complete(rest);
        for (const auto& name : matches) {
            const auto native = catalog.resolve(name);
            print(name + " (" + hex(native.hash) + ")" + (native.hint.empty() ? "" : " " + native.hint));
        }
        print(std::to_string(matches.size()) + " matches");
    } else if (cmd == "HASH") {
        const auto text = rest.starts_with('"') ? unquote(rest) : std::string(rest);
        print("joaat=" + hex(game::joaat32(text), 8) + "  mm3_64=" + hex(game::model_hash64(text)));
    } else if (cmd == "PEEK") {
        peek(words);
    } else if (cmd == "SET") {
        constexpr auto letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_"sv;
        if (words.size() != 4 || words[2] != "=" || letters.find(words[1][0]) == letters.npos ||
            words[1].find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != std::string::npos)
            throw Error("set name = expression");
        auto name = upper(words[1]);
        if (name == "ME" || name == "VEH" || name == "POS" || name == "TRUE" || name == "FALSE")
            throw Error("reserved variable");
        vars_[words[1]] = expression(words[3]);
        print(words[1] + " = " + display(vars_.at(words[1])));
    } else if (cmd == "VARS") {
        print("$last = " + result(last_));
        for (const auto& [name, value] : vars_)
            print(name + " = " + display(value));
    } else if (cmd == "ME" || cmd == "VEH" || cmd == "POS" || cmd == "$LAST" || cmd == "$_" ||
               vars_.contains(words[0])) {
        print(display(expression(words[0])));
    } else {
        // Keep all pointed-to storage stable until the synchronous host call returns.
        struct alignas(16) OutputBuf {
            std::array<std::byte, 16> bytes{};
        };
        std::array<OutputBuf, VISE_NATIVE_MAX_ARGS> output_bufs{};
        std::array<std::string, VISE_NATIVE_MAX_ARGS> output_types{};
        size_t used = 0;
        std::deque<std::string> strings;
        NativeCall args;
        auto push = [&](uint64_t slot) {
            if (!args.push_u64(slot))
                throw Error("too many argument slots");
        };
        auto pushFloat = [&](float f) { push(std::bit_cast<uint32_t>(f)); };
        for (size_t i = 1; i < words.size(); ++i) {
            const auto& word = words[i];
            if (word == "out:int" || word == "out:float" || word == "out:vec3") {
                if (used == output_bufs.size())
                    throw Error("too many outputs");
                output_types[used] = word;
                push(reinterpret_cast<uintptr_t>(output_bufs[used].bytes.data()));
                ++used;
                continue;
            }
            auto v = expression(word);
            if (auto n = std::get_if<uint64_t>(&v)) {
                push(*n);
            } else if (auto f = std::get_if<float>(&v)) {
                pushFloat(*f);
            } else if (auto s = std::get_if<std::string>(&v)) {
                strings.push_back(std::move(*s));
                push(reinterpret_cast<uintptr_t>(strings.back().c_str()));
            } else if (auto h = std::get_if<NativeHandle>(&v)) {
                push(h->lo);
                push(h->hi);
            } else {
                const auto vec = std::get<Vec3>(v);
                pushFloat(vec.x);
                pushFloat(vec.y);
                pushFloat(vec.z);
            }
        }
        call(words[0], args, false);
        for (size_t i = 0; i < used; ++i) {
            const auto& out_type = output_types[i];
            const auto prefix = out_type + " = ";
            const auto bits = std::bit_cast<std::array<uint32_t, 4>>(output_bufs[i].bytes);
            if (out_type == "out:int")
                print(prefix + std::to_string(std::bit_cast<int32_t>(bits[0])));
            else if (out_type == "out:float")
                print(prefix + display(std::bit_cast<float>(bits[0])));
            else
                print(prefix + display(Vec3{std::bit_cast<float>(bits[0]), std::bit_cast<float>(bits[1]),
                                            std::bit_cast<float>(bits[2])}));
        }
    }
}
} // namespace vise::console
