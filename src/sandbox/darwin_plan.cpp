#include "sandbox/darwin_plan.hpp"

#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <charconv>
#include <format>
#include <set>

namespace jolt::sandbox::mac {

namespace {

bool under(std::string_view path, std::string_view dir) {
    if (dir == "/") return path.starts_with('/');
    return path == dir || (path.size() > dir.size() && path.starts_with(dir) && path[dir.size()] == '/');
}
bool underAny(std::string_view path, const std::vector<std::string>& dirs) {
    return std::any_of(dirs.begin(), dirs.end(), [&](const auto& d) { return under(path, d); });
}

std::string join(const std::string& dir, std::string_view name) { return dir == "/" ? "/" + std::string(name) : dir + "/" + std::string(name); }

// path's elements, last first.
void pushElements(std::string_view path, std::vector<std::string>& out) {
    std::vector<std::string> v;
    for (std::size_t at = 0; at <= path.size();) {
        auto slash = std::min(path.find('/', at), path.size());
        if (slash > at) v.emplace_back(path.substr(at, slash - at));
        at = slash + 1;
    }
    out.insert(out.end(), v.rbegin(), v.rend());
}

std::string_view base(std::string_view path) { return path.substr(path.rfind('/') + 1); }

void add(std::vector<std::string>& out, std::set<std::string>& seen, std::string s) {
    if (seen.insert(s).second) out.push_back(std::move(s));
}

}  // namespace

std::string Resolve(const std::string& path, const Files& files, std::vector<std::string>* steps) {
    std::vector<std::string> rest;
    pushElements(path, rest);
    std::string at = "/";
    int links = 0;
    while (!rest.empty()) {
        std::string name = std::move(rest.back());
        rest.pop_back();
        if (name == ".") continue;
        if (name == "..") {
            at = at.substr(0, std::max<std::size_t>(at.rfind('/'), 1));
            continue;
        }
        if (steps) steps->push_back(at);
        std::string next = join(at, name);
        // As the kernel's, a chain of links has an end.
        if (auto target = links < 40 ? files.readlink(next) : std::nullopt) {
            ++links;
            if (steps) steps->push_back(next);
            pushElements(*target, rest);
            if (target->starts_with('/')) at = "/";
            continue;
        }
        at = std::move(next);
    }
    return at;
}

bool Access::Reads(std::string_view path) const { return underAny(path, readable); }

std::variant<Access, std::string> AccessOf(const Spec& spec, const Files& files) {
    Access a;
    std::set<std::string> readable, writable, passed, listed;
    auto allow = [&](const std::string& path, bool write) {
        if (path.empty() || !files.exists(path)) return;
        std::vector<std::string> steps;
        const std::string real = Resolve(path, files, &steps);
        for (auto& s : steps) add(a.passed, passed, std::move(s));
        add(a.readable, readable, real);
        if (!files.is_dir(real)) add(a.listed, listed, real.substr(0, std::max<std::size_t>(real.rfind('/'), 1)));
        if (write) add(a.writable, writable, real);
    };
    for (const auto& m : spec.mounts) {
        if (!m.at.empty() && m.at != m.path) {
            return std::format("{} can't be shown at {}: a job sees every path at its real one on macOS (SANDBOX-001 rule 18)", m.path, m.at);
        }
        allow(m.path, m.writable);
    }
    // macOS' /bin/sh only runs the shell that this link names, bash as it
    // comes: a job that may run the one runs the other.
    if (a.Reads("/bin/sh")) allow("/private/var/select/sh", false);
    allow(spec.tmp, true);
    allow(spec.home, true);
    // Name resolution's and TLS' files, for a job with the network
    // (SANDBOX-004 rule 3).
    if (spec.network) {
        for (const char* f : {"/etc/resolv.conf", "/etc/hosts", "/etc/ssl"}) allow(f, false);
    }
    // Its working directory can be entered, whatever is in it.
    if (!spec.cwd.empty()) {
        std::vector<std::string> steps;
        const std::string real = Resolve(spec.cwd, files, &steps);
        for (auto& s : steps) add(a.passed, passed, std::move(s));
        add(a.passed, passed, real);
        add(a.listed, listed, real);
    }
    // What it may only read within what it may write.
    for (const auto& m : spec.mounts) {
        if (m.writable || !files.exists(m.path)) continue;
        std::string real = Resolve(m.path, files);
        if (!writable.contains(real) && underAny(real, a.writable)) a.kept.push_back(std::move(real));
    }
    for (const auto& w : spec.watched) {
        if (w.starts_with('/')) a.watched.push_back(Resolve(w, files));
    }
    return a;
}

std::string Quote(std::string_view text) {
    std::string out = "\"";
    for (char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + '"';
}

namespace {

// (<head> (<filter> "<path>")...), or nothing without paths.
void rule(std::string& out, std::string_view head, std::string_view filter, const std::vector<std::string>& paths) {
    if (paths.empty()) return;
    out += std::format("(allow {}", head);
    for (const auto& p : paths) out += std::format("\n  ({} {})", filter, Quote(p));
    out += ")\n";
}

}  // namespace

// The text encoding settings that Apple's frameworks read below the user's
// home, one of the watched directories.
static constexpr std::string_view frameworksFile = "/.CFUserTextEncoding";

std::string Profile(const Spec& spec, const Access& access, std::string_view tag) {
    const std::string logged = tag.empty() ? "(with no-log)" : std::format("(with message {})", Quote(tag));
    // What Violations never reports isn't logged either: it would only take
    // the place of the pump's denials (LogGaps). Before the rules that allow
    // some of it, as the last one that matches counts.
    std::string out =
        "(version 1)\n(deny file-read* file-map-executable mach* iokit* ipc* sysctl* system* user-preference* process-info* signal "
        "distributed-notification-post (with no-report))\n";
    if (!access.watched.empty()) {
        out += std::format("(deny file-read* file-map-executable {}", logged);
        for (const auto& w : access.watched) out += std::format("\n  (subpath {})", Quote(w));
        out += ")\n(deny file-read* (with no-report)";
        for (const auto& w : access.watched) out += std::format("\n  (literal {})", Quote(w + std::string(frameworksFile)));
        out += ")\n";
    }
    out += std::format("(import \"system.sb\")\n(deny default {})\n", logged);
    // Its own processes, and semaphores and shared memory between them.
    out +=
        "(allow process-fork)\n(allow process-info* (target same-sandbox))\n(allow signal (target same-sandbox))\n(allow sysctl-read)\n"
        "(allow ipc-posix-sem* ipc-posix-shm*)\n";
    // Whether a path exists, so that one that doesn't gives ENOENT and
    // isn't a denial (SANDBOX-001 rules 7 and 14); the status of one that
    // does, and all else of it, is denied outside what the job reads.
    out += "(allow file-test-existence)\n";
    rule(out, "file-read* file-map-executable process-exec*", "subpath", access.readable);
    rule(out, "file-read-metadata", "literal", access.passed);
    rule(out, "file-read-data", "literal", access.listed);
    rule(out, "file-write* file-ioctl network*", "subpath", access.writable);
    if (!access.kept.empty()) {
        out += std::format("(deny file-write* {}", logged);
        for (const auto& k : access.kept) out += std::format("\n  (subpath {})", Quote(k));
        out += ")\n";
    }
    // The devices and files of SANDBOX-002, besides system.sb's, and what
    // /bin/sh reads of the machine: which shell it is.
    out +=
        "(allow file-read* file-write-data file-ioctl\n  (literal \"/dev/null\") (literal \"/dev/zero\") (literal \"/dev/random\") (literal "
        "\"/dev/urandom\")\n  (subpath \"/dev/fd\") (literal \"/dev/stdin\") (literal \"/dev/stdout\") (literal \"/dev/stderr\"))\n"
        "(allow file-read* (literal \"/private/etc/hosts\") (literal \"/private/etc/ssl/openssl.cnf\") (literal \"/private/var/select/sh\"))\n"
        "(allow file-read-metadata (literal \"/dev\") (literal \"/private\") (literal \"/private/etc\") (literal \"/private/var\") (literal \"/private/tmp\"))\n";
    if (spec.network) {
        out += "(allow network*)\n(system-network)\n";
    } else {
        // Outbound only to the loopback: a filter on the local address, too,
        // would let any connection through.
        out += "(allow network-outbound (remote ip \"localhost:*\"))\n(allow network-bind network-inbound (local ip \"localhost:*\"))\n";
    }
    return out;
}

namespace {
constexpr std::string_view pumpPrefix = "/private/tmp/jolt-pump-";
}

std::string PumpPath(const PumpEntry& e) { return std::format("{}{}-{}-{}", pumpPrefix, e.id, e.seq, e.time); }

std::optional<PumpEntry> ParsePumpPath(std::string_view path) {
    if (!path.starts_with(pumpPrefix)) return std::nullopt;
    path.remove_prefix(pumpPrefix.size());
    const auto a = path.find('-'), b = a == std::string_view::npos ? a : path.find('-', a + 1);
    if (b == std::string_view::npos || a == 0) return std::nullopt;
    PumpEntry e;
    e.id = path.substr(0, a);
    auto number = [](std::string_view s, auto& out) {
        auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
        return ec == std::errc{} && p == s.data() + s.size();
    };
    if (!number(path.substr(a + 1, b - a - 1), e.seq) || !number(path.substr(b + 1), e.time)) return std::nullopt;
    return e;
}

std::string PumpProfile() {
    return std::format("(version 1)\n(allow default)\n(deny file-write-create (with message {}) (regex #\"^{}\"))\n", Quote(PumpTag), pumpPrefix);
}

void LogGaps::Known(std::int64_t time) {
    gaps_.push_back({time, time, Unlogged});
    started_ = time;
    any_ = true;
}

void LogGaps::See(const PumpEntry& e) {
    now_ = std::max(now_, e.time);
    const bool own = e.id == own_;
    auto [it, first] = last_.try_emplace(e.id, e);
    long missing = first ? 0 : e.seq - it->second.seq - 1;
    std::int64_t from = first ? e.time : it->second.time;
    // Another build's pump that has just started: the first it made aren't
    // logged. This one's may have been made before the log was read.
    if (first && !own && e.seq <= 2 * Unlogged) missing = e.seq;
    if (first && own) searching_ = e.time;
    it->second = e;
    if (missing > 0) {
        any_ = true;
        // One start of a minute shows in each pump that made denials then.
        if (!gaps_.empty() && gaps_.back().missing < Unlogged && from <= gaps_.back().to + Second) {
            gaps_.back().from = std::min(gaps_.back().from, from);
            gaps_.back().to = std::max(gaps_.back().to, e.time);
            gaps_.back().missing += missing;
        } else {
            gaps_.push_back({from, e.time, missing});
        }
        started_ = gaps_.back().from;
        return;
    }
    if (!own) return;
    if (started_ && e.time > gaps_.back().to + Minute + 2 * Second) {
        // The minute is over, and the next one's start took none of the
        // pump's: eight others'.
        unknown_.push_back({*started_ + Minute, e.time, 0});
        started_ = std::nullopt;
        searching_ = e.time;
    } else if (!started_ && e.time > searching_ + Minute + 2 * Second) {
        if (any_) unknown_.push_back({searching_, e.time, 0});
        else logs_all_ = true;
        searching_ = e.time;
    }
}

LogGaps::Answer LogGaps::Between(std::int64_t from, std::int64_t to) const {
    if (logs_all_) return Answer::Complete;
    auto meets = [&](const Gap& g) { return g.from <= to && g.to >= from; };
    if (std::any_of(unknown_.begin(), unknown_.end(), meets)) return Answer::Incomplete;
    for (const auto& g : gaps_) {
        if (!meets(g) || g.missing >= Unlogged) continue;
        // Another pump's next entry may account for the rest.
        return &g == &gaps_.back() && now_ < g.to + Second ? Answer::Pending : Answer::Incomplete;
    }
    // Past the minute, the next one's start is yet to show.
    if (started_ && to >= *started_ + Minute) return Answer::Pending;
    return Answer::Complete;
}

std::optional<std::string> FindProgram(const std::string& argv0, const std::vector<std::pair<std::string, std::string>>& env,
                                       const std::function<bool(const std::string&)>& is_file) {
    if (argv0.find('/') != std::string::npos) return argv0;
    if (argv0.empty()) return std::nullopt;
    for (const auto& [k, v] : env) {
        if (k != "PATH") continue;
        for (std::size_t at = 0; at <= v.size();) {
            const auto colon = std::min(v.find(':', at), v.size());
            if (colon > at) {
                std::string p = gopp::filepath::Join(v.substr(at, colon - at), argv0).str();
                if (is_file(p)) return p;
            }
            at = colon + 1;
        }
    }
    return std::nullopt;
}

std::optional<Denial> ParseDenial(std::string_view message) {
    constexpr std::string_view start = "Sandbox: ", verb = ") deny(";
    const auto s = message.find(start);
    if (s == std::string_view::npos || (s != 0 && !message.substr(0, s).ends_with(" for "))) return std::nullopt;
    message.remove_prefix(s + start.size());
    Denial d;
    // The tag is the last line, as a path may hold a newline.
    if (auto nl = message.rfind('\n'); nl != std::string_view::npos) {
        d.tag = message.substr(nl + 1);
        message = message.substr(0, nl);
    }
    const auto v = message.find(verb);
    if (v == std::string_view::npos) return std::nullopt;
    const auto open = message.rfind('(', v);
    if (open == std::string_view::npos) return std::nullopt;
    d.program = message.substr(0, open);
    const std::string_view pid = message.substr(open + 1, v - open - 1);
    if (auto [p, ec] = std::from_chars(pid.data(), pid.data() + pid.size(), d.pid); ec != std::errc{} || p != pid.data() + pid.size()) return std::nullopt;
    const auto close = message.find(") ", v + verb.size());
    if (close == std::string_view::npos) return std::nullopt;
    message.remove_prefix(close + 2);
    const auto space = message.find(' ');
    d.operation = message.substr(0, space);
    if (space != std::string_view::npos) d.target = message.substr(space + 1);
    return d;
}

std::vector<Violation> Violations(const std::vector<Denial>& denials, const Spec& spec, const Access& access, const Files& files) {
    // Whether the job's PATH has a program of that name that it can run: a
    // search of PATH then goes on to it (SANDBOX-001 rule 6). macOS doesn't
    // say what a process ran after a denial.
    auto runs = [&](std::string_view name) {
        return FindProgram(std::string(name), spec.env, [&](const std::string& p) { return files.exists(p) && access.Reads(Resolve(p, files)); }).has_value();
    };
    std::vector<Violation> out;
    auto report = [&](std::string what, std::string target) {
        Violation v{std::move(what), std::move(target)};
        if (std::find(out.begin(), out.end(), v) == out.end()) out.push_back(std::move(v));
    };
    for (const auto& d : denials) {
        const std::string_view op = d.operation;
        if (op.starts_with("network-outbound")) {
            if (d.target == "/private/var/run/mDNSResponder") {
                report("lookup", std::format("a host name ({})", d.program));
            } else if (d.target.starts_with("remote:")) {
                report("connect", std::format("port {} ({})", d.target.substr(d.target.rfind(':') + 1), d.program));
            }
            continue;
        }
        if (!d.target.starts_with('/')) continue;
        if (op.starts_with("process-exec")) {
            if (files.exists(d.target) && !runs(base(d.target))) report("execute", d.target);
        } else if (op.starts_with("file-write")) {
            // A device can't be written or made: opening it is reading it,
            // and no job's directory is below /dev (SANDBOX-001 rule 7).
            if (!under(d.target, "/dev")) report("write", d.target);
        } else if (op.starts_with("file-read") || op == "file-map-executable") {
            if (!underAny(d.target, access.watched) || !files.exists(d.target)) continue;
            // Not the program's doing (SANDBOX-001 rule 14).
            if (std::any_of(access.watched.begin(), access.watched.end(), [&](const auto& w) { return d.target == w + std::string(frameworksFile); })) continue;
            report(op == "file-read-data" && files.is_dir(d.target) ? "list" : "read", d.target);
        }
    }
    return out;
}

}  // namespace jolt::sandbox::mac
