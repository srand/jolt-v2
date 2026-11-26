#include "dsl/config.hpp"

#include "dsl/eval.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>

namespace jolt::dsl {

const std::vector<std::string>& KnownOses() {
    static const std::vector<std::string> v{"linux", "macos", "windows", "none"};
    return v;
}
const std::vector<std::string>& KnownArches() {
    static const std::vector<std::string> v{"amd64", "arm64", "armv6m", "armv7m", "armv7em",
                                            "armv8m.main", "riscv32", "riscv64", "xtensa"};
    return v;
}
const std::vector<std::string>& KnownToolchains() {
    static const std::vector<std::string> v{"gcc", "clang", "msvc"};
    return v;
}

namespace {

struct Fail {
    Error err;
};

std::string joinQuoted(const std::vector<std::string>& v) {
    std::string s;
    for (std::size_t k = 0; k < v.size(); ++k) {
        if (k) s += k + 1 == v.size() ? " or " : ", ";
        s += "\"" + v[k] + "\"";
    }
    return s;
}

std::string joined(const std::vector<std::string>& parts) {
    std::string s;
    for (std::size_t k = 0; k < parts.size(); ++k) s += (k ? "." : "") + parts[k];
    return s;
}

class Loader {
public:
    explicit Loader(const File& f) : f_(f), ctx_{f.path, {}, nullptr} {}

    std::map<std::string, Config> Load() {
        std::map<std::string, Config> out;
        for (const auto& s : f_.stmts) {
            if (s.kind != Stmt::Kind::block || s.keyword != "config") continue;
            if (!s.label || s.label->kind != Expr::Kind::name || !s.label->parts.empty()) {
                fail(s.pos, "a configuration needs a name: config <name> { ... }");
            }
            const std::string& name = s.label->text;
            if (name == "host") fail(s.label->pos, "host is the builtin configuration of the client machine; choose another name");
            if (auto it = out.find(name); it != out.end()) {
                fail(s.label->pos, std::format("the configuration \"{}\" is also defined on line {}", name, it->second.pos.line));
            }
            out.emplace(name, config(s, name));
        }
        return out;
    }

private:
    const File& f_;
    EvalContext ctx_;

    [[noreturn]] void fail(Pos pos, std::string msg) const { throw Fail{Error{f_.path, pos, std::move(msg)}}; }

    std::string fixed(const Stmt& s, const std::string& cfg, const std::string& attr, const std::vector<std::string>& known) const {
        auto r = Evaluate(*s.value, Scope(), ctx_, ValueType::Of(ValueType::Kind::string));
        if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
        Value v = std::get<Value>(r);
        std::string val = v.Plain();
        if (!v.IsPlainString() || std::find(known.begin(), known.end(), val) == known.end()) {
            fail(s.value->pos, std::format("the configuration \"{}\" has {} = \"{}\"; {} is one of {}", cfg, attr, val, attr,
                                           joinQuoted(known)));
        }
        return val;
    }

    Config config(const Stmt& s, const std::string& name) {
        Config c;
        c.name = name;
        c.pos = s.pos;
        bool has_exec = false;
        for (const auto& st : s.body->stmts) {
            if (st.kind == Stmt::Kind::block && st.keyword == "exec" && !st.label) {
                if (has_exec) fail(st.pos, std::format("the configuration \"{}\" has more than one exec block", name));
                has_exec = true;
                std::string os, arch;
                for (const auto& e : st.body->stmts) {
                    if (e.kind != Stmt::Kind::assign || e.op != "=" || e.target.size() != 1 ||
                        (e.target[0] != "os" && e.target[0] != "arch")) {
                        fail(e.pos, "an exec block sets only os and arch");
                    }
                    if (e.target[0] == "os") os = fixed(e, name, "exec os", KnownOses());
                    else arch = fixed(e, name, "exec arch", KnownArches());
                }
                if (os.empty() || arch.empty()) fail(st.pos, std::format("the exec block of \"{}\" must set both os and arch", name));
                if (os == "none") fail(st.pos, std::format("the exec block of \"{}\" must name an OS that runs jobs, not none", name));
                c.exec_os = os;
                c.exec_arch = arch;
                continue;
            }
            if (st.kind != Stmt::Kind::assign || st.op != "=") {
                fail(st.pos, "a configuration holds attributes, written as name = value, and an optional exec block");
            }
            std::string attr = joined(st.target);
            if (c.attrs.contains(attr)) fail(st.pos, std::format("the attribute \"{}\" is set twice", attr));
            if (attr == "os") {
                c.attrs[attr] = Value::String(fixed(st, name, "os", KnownOses()));
            } else if (attr == "arch") {
                c.attrs[attr] = Value::String(fixed(st, name, "arch", KnownArches()));
            } else if (attr == "toolchain") {
                c.attrs[attr] = Value::String(fixed(st, name, "toolchain", KnownToolchains()));
            } else {
                auto r = Evaluate(*st.value, Scope(), ctx_);
                if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
                c.attrs[attr] = std::get<Value>(r);
            }
        }
        for (const char* req : {"os", "arch", "toolchain"}) {
            if (!c.attrs.contains(req)) fail(s.pos, std::format("the configuration \"{}\" has no {}; os, arch and toolchain are required", name, req));
        }
        std::string os = c.attrs["os"].Plain();
        if (!has_exec) {
            if (os == "none") fail(s.pos, std::format("the configuration \"{}\" has os = \"none\", so an exec block is required", name));
            c.exec_os = os;
            c.exec_arch = c.attrs["arch"].Plain();
        }
        return c;
    }
};

std::string machineOs() {
#if defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#else
    return "none";
#endif
}

std::string machineArch() {
#if defined(__x86_64__) || defined(_M_X64)
    return "amd64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#else
    return "none";
#endif
}

// The first executable named name on PATH.
std::optional<std::filesystem::path> onPath(const std::string& name) {
    const char* path = std::getenv("PATH");
    if (!path) return std::nullopt;
    std::string p = path;
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t colon = p.find(':', k);
        if (colon == std::string::npos) colon = p.size();
        std::filesystem::path cand = std::filesystem::path(p.substr(k, colon - k)) / name;
        std::error_code ec;
        if (colon > k && std::filesystem::is_regular_file(cand, ec)) return cand;
        k = colon + 1;
    }
    return std::nullopt;
}

}  // namespace

std::variant<std::map<std::string, Config>, Error> LoadConfigs(const File& workspace) {
    try {
        return Loader(workspace).Load();
    } catch (const Fail& e) {
        return e.err;
    }
}

std::variant<Config, std::string> HostConfig() {
    Config c;
    c.name = "host";
    c.host = true;
    std::string os = machineOs(), arch = machineArch();
    c.attrs["os"] = Value::String(os);
    c.attrs["arch"] = Value::String(arch);
    c.exec_os = os;
    c.exec_arch = arch;
    std::string toolchain;
    if (auto cc = onPath("cc")) {
        std::error_code ec;
        auto real = std::filesystem::canonical(*cc, ec);
        std::string name = (ec ? *cc : real).filename().string();
        toolchain = name.find("clang") != std::string::npos ? "clang" : "gcc";
    } else if (onPath("gcc")) {
        toolchain = "gcc";
    } else if (onPath("clang")) {
        toolchain = "clang";
    }
    if (toolchain.empty()) {
        return std::string("no toolchain found for the builtin configuration host; set default_config in jolt.workspace");
    }
    c.attrs["toolchain"] = Value::String(toolchain);
    return c;
}

}  // namespace jolt::dsl
