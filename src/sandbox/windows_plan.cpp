// The Windows sandbox's decisions (windows_plan.hpp), portable.
#include "sandbox/windows_plan.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <map>
#include <set>

namespace jolt::sandbox::win {

namespace {

bool sep(char c) { return c == '/' || c == '\\'; }

char lower(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

// p without separators at its end, its separators as '/' and in lower
// case: Windows's paths don't tell case or separators apart.
std::string key(const std::string& p) {
    std::string k;
    k.reserve(p.size());
    for (char c : p) k += sep(c) ? '/' : lower(c);
    while (k.size() > 1 && k.back() == '/' && !(k.size() == 3 && k[1] == ':')) k.pop_back();
    return k;
}

// Whether p is dir or below it.
bool within(const std::string& p, const std::string& dir) {
    const std::string kp = key(p), kd = key(dir);
    if (kp == kd) return true;
    if (!kp.starts_with(kd)) return false;
    return kd.ends_with("/") || kp[kd.size()] == '/';
}

// The directory that holds p, or nothing for a drive's root or a name
// without a directory.
std::string above(const std::string& p) {
    std::size_t end = p.size();
    while (end > 0 && sep(p[end - 1])) --end;
    while (end > 0 && !sep(p[end - 1])) --end;
    while (end > 0 && sep(p[end - 1])) --end;
    return end <= 2 ? std::string() : p.substr(0, end);
}

int rank(Access a) { return a == Access::write ? 4 : a == Access::read ? 3 : a == Access::list ? 2 : a == Access::enter ? 1 : 0; }

std::string valueOf(const std::vector<std::pair<std::string, std::string>>& env, std::string_view name) {
    for (const auto& [k, v] : env) {
        if (k.size() != name.size()) continue;
        if (std::equal(k.begin(), k.end(), name.begin(), [](char a, char b) { return lower(a) == lower(b); })) return v;
    }
    return {};
}

std::vector<std::string> splitList(const std::string& s) {
    std::vector<std::string> out;
    std::size_t at = 0;
    for (;;) {
        std::size_t semi = s.find(';', at);
        std::string part = s.substr(at, semi == std::string::npos ? std::string::npos : semi - at);
        if (!part.empty()) out.push_back(std::move(part));
        if (semi == std::string::npos) break;
        at = semi + 1;
    }
    return out;
}

}  // namespace

std::string ProfileName(long pid, std::uint64_t n, std::uint64_t random) { return std::format("jolt.{}.{}.{:016x}", pid, n, random); }

std::optional<long> ProfileProcess(std::string_view name) {
    if (!name.starts_with("jolt.")) return std::nullopt;
    name.remove_prefix(5);
    const std::size_t dot = name.find('.');
    if (dot == 0 || dot == std::string_view::npos) return std::nullopt;
    long pid = 0;
    auto [end, ec] = std::from_chars(name.data(), name.data() + dot, pid);
    if (ec != std::errc() || end != name.data() + dot || pid <= 0) return std::nullopt;
    // The rest: <n>.<random>.
    const std::string_view rest = name.substr(dot + 1);
    const std::size_t dot2 = rest.find('.');
    if (dot2 == 0 || dot2 == std::string_view::npos || dot2 + 1 == rest.size()) return std::nullopt;
    if (!std::all_of(rest.begin(), rest.begin() + static_cast<std::ptrdiff_t>(dot2), [](char c) { return c >= '0' && c <= '9'; })) return std::nullopt;
    if (!std::all_of(rest.begin() + static_cast<std::ptrdiff_t>(dot2) + 1, rest.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); })) {
        return std::nullopt;
    }
    return pid;
}

std::string ReadableOnce(const std::string& path, const std::function<bool(const std::string&)>& packages_read) {
    std::string out = path;
    for (std::string d = above(path); !d.empty(); d = above(d)) {
        if (!packages_read(d)) out = d;
    }
    return out;
}

std::string ReadableOnceHint(const std::string& path) {
    std::string p = path;
    std::replace(p.begin(), p.end(), '/', '\\');
    return std::format(
        "a job's sandbox can't read it, and you may not change its permissions. Install it in a directory of your own, or have an administrator run this "
        "once, which lets sandboxed programs read it: icacls \"{}\" /grant \"*S-1-15-2-1:(OI)(CI)(RX)\"",
        p);
}

std::string OnMachine(const Spec& spec, const std::string& p) {
    const std::pair<std::string, std::string>* best = nullptr;
    for (const auto& l : spec.drive_links) {
        if (within(p, l.first) && (!best || l.first.size() > best->first.size())) best = &l;
    }
    return best ? best->second + p.substr(best->first.size()) : p;
}

std::variant<std::vector<Grant>, std::string> Grants(const Spec& spec) {
    std::vector<Grant> out;
    std::map<std::string, std::size_t> at;  // key(path) -> index in out
    auto add = [&](const std::string& path, Access a) {
        if (path.empty()) return;
        auto [it, added] = at.emplace(key(path), out.size());
        if (added) {
            out.push_back(Grant{path, a});
        } else if (rank(a) > rank(out[it->second].access)) {
            out[it->second].access = a;
        }
    };
    for (const auto& m : spec.mounts) {
        if (!m.at.empty() && key(OnMachine(spec, m.at)) != key(m.path)) {
            return std::format("{} can't be shown at {}: on Windows a job sees each path at its own (SANDBOX-001 rule 18)", m.path, m.at);
        }
        add(m.path, m.writable ? Access::write : Access::read);
    }
    if (!spec.tmp_at.empty() && key(OnMachine(spec, spec.tmp_at)) != key(spec.tmp)) return std::format("{} can't be shown at {} on Windows", spec.tmp, spec.tmp_at);
    if (!spec.home_at.empty() && key(OnMachine(spec, spec.home_at)) != key(spec.home)) return std::format("{} can't be shown at {} on Windows", spec.home, spec.home_at);
    add(spec.tmp, Access::write);
    add(spec.home, Access::write);
    add(spec.drive, Access::read);
    // Its working directory, which it can enter but not list, unless a
    // directory granted above holds it (grants are inherited below a
    // directory). A file's grant covers no directory.
    if (!spec.cwd.empty()) {
        const std::string cwd = OnMachine(spec, spec.cwd);
        const bool covered = std::any_of(out.begin(), out.end(), [&](const Grant& g) { return within(cwd, g.path); });
        if (!covered) add(cwd, Access::enter);
    }
    // The directories above all of these, up to the watched directory that
    // holds them. A grant isn't inherited upwards, and a program asks
    // whether a directory exists before it uses one: gcc drops an include
    // directory it can't see, though it may read the headers in it.
    std::set<std::string> searched;
    for (const auto& d : splitList(valueOf(spec.env, "PATH"))) searched.insert(key(d));
    const std::size_t granted = out.size();
    for (std::size_t i = 0; i < granted; ++i) {
        const std::string path = out[i].path;
        for (std::string d = above(path); !d.empty(); d = above(d)) {
            const bool watched = std::any_of(spec.watched.begin(), spec.watched.end(), [&](const std::string& w) { return !w.empty() && within(d, w); });
            if (!watched && !spec.resolves_paths) break;
            if (auto it = at.find(key(d)); it != at.end() && it->second >= granted) break;  // and so are those above it
            // The directory of a program or a file it reads: zig finds itself in its own by listing it.
            const bool listed = searched.contains(key(d)) || (spec.resolves_paths && key(d) == key(above(path))) || std::any_of(spec.listed.begin(), spec.listed.end(), [&](const std::string& l) { return !l.empty() && within(d, l); });
            add(d, listed ? Access::list : watched ? Access::enter : Access::see);
        }
    }
    return out;
}

std::string NameOfItself(const std::string& argv0) {
    const std::string k = key(argv0);
    const std::string base = k.substr(k.rfind('/') + 1);
    std::string name = argv0;
    if (base == "cmd" || base == "cmd.exe") std::replace(name.begin(), name.end(), '/', '\\');
    return name;
}

std::vector<std::pair<std::string, std::string>> Environment(const Spec& spec, int machine_cpus) {
    std::vector<std::pair<std::string, std::string>> env;
    for (const auto& kv : spec.env) {
        if (key(kv.first) == "number_of_processors" || (!spec.tmp.empty() && key(kv.first) == "localappdata")) continue;
        env.push_back(kv);
    }
    const int n = spec.cpus.empty() ? machine_cpus : static_cast<int>(spec.cpus.size());
    env.emplace_back("NUMBER_OF_PROCESSORS", std::to_string(n));
    if (!spec.tmp.empty()) {
        std::string dir = spec.tmp;
        std::replace(dir.begin(), dir.end(), '/', '\\');
        env.emplace_back("LOCALAPPDATA", std::move(dir));
    }
    return env;
}

std::string ContainerTemp(const std::string& tmp, const std::string& profile) { return tmp + "/Packages/" + profile + "/AC/Temp"; }

std::variant<std::uint64_t, std::string> AffinityMask(const std::vector<int>& cpus) {
    std::uint64_t mask = 0;
    for (int c : cpus) {
        if (c < 0 || c >= 64) {
            return std::format("CPU {} is beyond the 64 CPUs of a processor group, which a job object's affinity holds", c);
        }
        mask |= std::uint64_t(1) << c;
    }
    return mask;
}

bool IsCmd(std::string_view program) {
    const std::string k = key(std::string(program));
    const std::string base = k.substr(k.rfind('/') + 1);
    return base == "cmd" || base == "cmd.exe";
}

namespace {

// The programs of a command of cmd.exe, each where a command can start, in
// quotes if it is a path with a drive letter without them.
std::string quotedPrograms(const std::string& c) {
    auto space = [](char ch) { return ch == ' ' || ch == '\t'; };
    std::string out;
    bool quoted = false, start = true;
    for (std::size_t k = 0; k < c.size();) {
        if (start && !quoted) {
            if (space(c[k]) || c[k] == '@' || c[k] == '(') {
                out += c[k++];
                continue;
            }
            start = false;
            if (key(c.substr(k, 4)) == "call" && k + 4 < c.size() && space(c[k + 4])) {
                out += c.substr(k, 4);
                k += 4;
                start = true;
                continue;
            }
            if (k + 2 < c.size() && std::isalpha(static_cast<unsigned char>(c[k])) && c[k + 1] == ':' && (c[k + 2] == '\\' || c[k + 2] == '/')) {
                std::size_t end = c.find_first_of(" \t&|<>()\"^", k);
                if (end == std::string::npos) end = c.size();
                if (end == c.size() || (c[end] != '"' && c[end] != '^')) {
                    std::string program = c.substr(k, end - k);
                    std::replace(program.begin(), program.end(), '/', '\\');
                    out += "\"" + program + "\"";
                    k = end;
                    continue;
                }
            }
        }
        const char ch = c[k];
        out += ch;
        ++k;
        if (ch == '"') quoted = !quoted;
        else if (!quoted && ch == '^' && k < c.size()) out += c[k++];
        else if (!quoted && (ch == '|' || (ch == '&' && !(k >= 2 && (c[k - 2] == '>' || c[k - 2] == '<'))))) start = true;  // not 2>&1
    }
    return out;
}

}  // namespace

std::string CmdLine(const std::string& line, const std::function<bool(const std::string&)>& is_file) {
    auto space = [](char ch) { return ch == ' ' || ch == '\t'; };
    // Its name, then its options, up to /C or /K: the rest is the command.
    std::size_t k = line.find_first_not_of(" \t");
    if (k == std::string::npos) return line;
    if (line[k] == '"') {
        k = line.find('"', k + 1);
        if (k == std::string::npos) return line;
        ++k;
    } else {
        while (k < line.size() && !space(line[k])) ++k;
    }
    const std::size_t named = k;
    bool strips = false;
    while (true) {
        while (k < line.size() && space(line[k])) ++k;
        if (k + 1 >= line.size() || line[k] != '/') return line;
        const char option = static_cast<char>(std::tolower(static_cast<unsigned char>(line[k + 1])));
        if (option == 'c' || option == 'k') break;
        if (option == 's') strips = true;
        for (++k; k < line.size() && !space(line[k]) && line[k] != '/';) ++k;
    }
    // Its first '/' starts its options, its own path's too.
    std::string before = line.substr(0, k);
    std::replace(before.begin(), before.begin() + static_cast<std::ptrdiff_t>(named), '/', '\\');
    const std::string option = line.substr(k, 2);
    k = line.find_first_not_of(" \t", k + 2);
    if (k == std::string::npos) return line;
    std::string command = line.substr(k);
    // Which quotes cmd.exe takes away ("cmd /?"): the first and the last,
    // unless there are two alone, around the path of a program.
    if (command.front() == '"') {
        const std::size_t second = command.find('"', 1);
        const bool two = second != std::string::npos && command.find('"', second + 1) == std::string::npos;
        const std::string inside = second == std::string::npos ? std::string() : command.substr(1, second - 1);
        const bool program = !strips && two && command.find_first_of("&<>()@^|") == std::string::npos && inside.find_first_of(" \t") != std::string::npos &&
                             is_file(inside);
        if (!program) {
            const std::size_t last = command.rfind('"');
            if (last > 0) command.erase(last, 1);
            command.erase(0, 1);
        }
    }
    return before + (strips ? "" : "/S ") + option + " \"" + quotedPrograms(command) + "\"";
}

std::string ProgramOf(std::string_view command_line) {
    const auto start = command_line.find_first_not_of(" \t");
    if (start == std::string_view::npos) return {};
    command_line.remove_prefix(start);
    if (command_line.front() == '"') {
        command_line.remove_prefix(1);
        return std::string(command_line.substr(0, command_line.find('"')));
    }
    return std::string(command_line.substr(0, command_line.find_first_of(" \t")));
}

std::optional<std::string> FindProgram(const std::string& argv0, const std::vector<std::pair<std::string, std::string>>& env,
                                       const std::function<bool(const std::string&)>& is_file) {
    if (argv0.empty()) return std::nullopt;
    std::vector<std::string> exts = splitList(valueOf(env, "PATHEXT"));
    if (exts.empty()) exts = {".COM", ".EXE", ".BAT", ".CMD"};
    const std::size_t base = argv0.find_last_of("/\\:");
    const std::string name = base == std::string::npos ? argv0 : argv0.substr(base + 1);
    const bool hasExt = name.find('.') != std::string::npos;
    auto in = [&](const std::string& dir) -> std::optional<std::string> {
        const std::string p = dir.empty() ? argv0 : (sep(dir.back()) ? dir + argv0 : dir + "\\" + argv0);
        if (hasExt && is_file(p)) return p;
        for (const auto& e : exts) {
            if (is_file(p + e)) return p + e;
        }
        return std::nullopt;
    };
    if (base != std::string::npos) return in("");
    for (const auto& dir : splitList(valueOf(env, "PATH"))) {
        if (auto p = in(dir)) return p;
    }
    return std::nullopt;
}

}  // namespace jolt::sandbox::win
