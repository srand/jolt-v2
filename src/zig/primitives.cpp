#include "zig/primitives.hpp"
#include "files/paths.hpp"

#include "cxx/googletest.hpp"

#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace jolt::zig {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }
ValueType strings() { return ValueType::ListOf(str()); }
ValueType paths() { return ValueType::ListOf(path()); }

FieldDecl field(std::string name, ValueType type, bool required = false, std::vector<std::string> allowed = {}) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    d.allowed = std::move(allowed);
    return d;
}

// The fields both kinds have: the root source, optimize, args, and cc's:
// the headers, incpaths and defines of the dependencies' headers artifacts,
// and their archives, shared libraries and libs (ZIG-001 rules 3 and 7).
std::vector<FieldDecl> common() {
    return {field("root", path(), true),
            field("optimize", ValueType::EnumOf({"Debug", "ReleaseSafe", "ReleaseFast", "ReleaseSmall"})),
            field("args", strings()),
            field("cc", boolean()),
            field("headers", paths()),
            field("incpaths", paths()),
            field("defines", strings()),
            field("archives", paths()),
            field("shared_libs", paths()),
            field("libs", strings())};
}

const std::vector<FieldDecl> buildFields = [] {
    auto f = common();
    f.push_back(field("name", str()));
    f.push_back(field("library", boolean()));
    f.push_back(field("shared", boolean()));
    return f;
}();

const std::vector<FieldDecl> testFields = [] {
    auto f = common();
    f.push_back(field("filter", str()));
    return f;
}();

const std::vector<FieldDecl> noFields;

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
std::string getString(const FieldValues& f, const std::string& name, std::string fallback = {}) {
    const Value* v = get(f, name);
    return v ? v->Plain() : fallback;
}
bool getBool(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->b;
}
std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v) return {};
    return v->items;
}
// A path field: a list of one path, or a path.
std::optional<Value> getPath(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v) return std::nullopt;
    if (v->kind == Value::Kind::list) return v->items.size() == 1 ? std::optional(v->items.front()) : std::nullopt;
    return *v;
}

Value text(std::string s) { return Value::String(std::move(s)); }
Value withPath(std::string prefix, const Value& p) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    return v;
}
Value withPlaceholder(std::string prefix, std::string name, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}

// Zig's name of a Jolt arch, if it has a target for it without a
// definition's target (ZIG-001 rule 5).
std::optional<std::string> zigArch(const std::string& arch) {
    if (arch == "amd64") return "x86_64";
    if (arch == "arm64") return "aarch64";
    if (arch == "riscv32" || arch == "riscv64") return arch;
    return std::nullopt;
}

std::string zigOs(const std::string& os) { return os == "none" ? std::string("freestanding") : os; }

// The Jolt arch and os of a Zig target triple <arch>-<os>[.<versions>][-<abi>],
// as far as Jolt names them: for ZIG-002 rule 5's check.
std::pair<std::string, std::string> joltPlatform(const std::string& target) {
    std::string arch = target.substr(0, target.find('-'));
    std::string rest = target.find('-') == std::string::npos ? std::string() : target.substr(target.find('-') + 1);
    std::string os = rest.substr(0, rest.find_first_of("-."));
    if (arch == "x86_64") arch = "amd64";
    else if (arch == "aarch64") arch = "arm64";
    if (os == "freestanding") os = "none";
    return {arch, os};
}

// The file name of a program or library <name> for the os (ZIG-001 rule 8).
std::string outputName(const std::string& name, const std::string& os, bool library, bool shared) {
    if (!library) return os == "windows" && !name.ends_with(".exe") ? name + ".exe" : name;
    if (os == "windows") return name + (shared ? ".dll" : ".lib");
    if (!shared) return "lib" + name + ".a";
    return "lib" + name + (os == "macos" ? ".dylib" : ".so");
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "zig.build" || kind == "zig.test"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "zig.build") return buildFields;
    if (kind == "zig.test") return testFields;
    return noFields;
}

std::variant<std::string, std::string> Target(const Context& ctx) {
    using R = std::variant<std::string, std::string>;
    if (!ctx.zig_target.empty()) return R(std::in_place_index<0>, ctx.zig_target);
    auto arch = zigArch(ctx.target_arch);
    if (!arch) {
        return R(std::in_place_index<1>,
                 std::format("the task \"{}\" builds Zig for the configuration \"{}\", whose arch \"{}\" has no default Zig target; define a zig "
                             "toolchain with target, as toolchain zig_mcu : zig {{ target = \"thumb-freestanding-eabi\" }}",
                             ctx.task_name, ctx.config_name, ctx.target_arch));
    }
    return R(std::in_place_index<0>, *arch + "-" + zigOs(ctx.target_os));
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    if (!IsPrimitive(kind)) return std::format("there is no primitive named \"{}\"", kind);
    auto target = Target(ctx);
    if (target.index() == 1) return std::get<1>(target);
    const std::string base = std::get<0>(target);
    const bool test = kind == "zig.test";
    // Zig tests run on the execution platform (ZIG-002 rule 5).
    if (test) {
        bool other = (!ctx.exec_os.empty() && ctx.exec_os != ctx.target_os) || (!ctx.exec_arch.empty() && ctx.exec_arch != ctx.target_arch);
        std::string what = std::format("its os \"{}\" and arch \"{}\"", ctx.target_os, ctx.target_arch);
        if (!other && !ctx.zig_target.empty()) {
            auto [arch, os] = joltPlatform(ctx.zig_target);
            other = (!ctx.exec_arch.empty() && arch != ctx.exec_arch) || (!ctx.exec_os.empty() && os != ctx.exec_os);
            what = std::format("its zig toolchain's target \"{}\"", ctx.zig_target);
        }
        if (other) {
            return std::format("the task \"{}\" uses rule.zig.test in the configuration \"{}\", which builds for {}, but runs its jobs on {} {}: Zig "
                               "tests run only for the execution platform",
                               ctx.task_name, ctx.config_name, what, ctx.exec_os, ctx.exec_arch);
        }
    }
    auto root = getPath(f, "root");
    if (!root || root->text.empty()) return std::string("the job needs its root source file, in root");
    const bool cc = getBool(f, "cc");
    const bool library = !test && getBool(f, "library");
    const bool shared = library && getBool(f, "shared");
    // With cc and a C/C++ toolchain a task provides, the abi isn't known
    // when the task is evaluated: the zig toolchain's definition must set
    // the target (ZIG-001 rule 5).
    if (cc && ctx.zig_target.empty() && !ctx.cxx_task_toolchain.empty()) {
        return std::format("the task \"{}\" uses cc = true in the configuration \"{}\", whose C/C++ toolchain \"{}\" a task provides (DSL-016), so the "
                           "abi to build for isn't known when the task is evaluated; define a zig toolchain with target, as toolchain zig_sdk : zig "
                           "{{ target = \"x86_64-linux-gnu\" }}",
                           ctx.task_name, ctx.config_name, ctx.cxx_task_toolchain);
    }

    Command c;
    // Its declared inputs: for a workspace root, every file below the
    // root's directory (ZIG-001 rule 6); for one in a job's output or a
    // dependency's artifact, that file, whose producer's whole output the
    // job reads. A workspace root that doesn't exist is an error (ZIG-001
    // rule 3).
    if (root->producer.empty()) {
        std::string dir = filepath::Dir(root->text).str();
        if (ctx.files_below) {
            auto below = ctx.files_below(dir);
            const std::string want = filepath::Clean(root->text).str();
            if (std::find(below.begin(), below.end(), want) == below.end() && (!ctx.read_file || !ctx.read_file(root->text))) {
                return std::format("the task \"{}\" names the root source file \"{}\", which doesn't exist", ctx.task_name, root->text);
            }
            for (const auto& b : below) c.inputs.push_back(Value::Path(b));
        } else {
            c.inputs.push_back(*root);
        }
    } else {
        c.inputs.push_back(*root);
    }
    if (cc) {
        for (const char* list : {"headers", "archives", "shared_libs"}) {
            for (const auto& p : getList(f, list)) c.inputs.push_back(p);
        }
    }

    std::string name;
    if (!test) {
        name = getString(f, "name");
        if (name.empty()) {
            std::string b = filepath::Base(root->text).str();
            name = b.ends_with(".zig") ? b.substr(0, b.size() - 4) : b.substr(0, b.rfind('.') == std::string::npos ? b.size() : b.rfind('.'));
        }
        c.outputs.push_back(outputName(name, ctx.target_os, library, shared));
    } else {
        c.outputs.push_back(ctx.task_name + ".xml");
    }

    c.run.push_back(withPlaceholder("", HelperPlaceholder));
    c.run.push_back(text(test ? "test" : "build"));
    c.run.push_back(withPlaceholder("--zig=", ZigPlaceholder));
    c.run.push_back(withPlaceholder("--tmp=", "tmp"));
    if (test) {
        c.run.push_back(text("--suite=" + ctx.task_name));
        c.run.push_back(withPlaceholder("--report=", "out", "/" + c.outputs.front()));
    }
    c.run.push_back(text("--"));
    c.run.push_back(text(test ? "test" : library ? "build-lib" : "build-exe"));
    c.run.push_back(withPath("", *root));
    if (!test) {
        c.run.push_back(text("--name"));
        c.run.push_back(text(name));
    }
    if (shared) c.run.push_back(text("-dynamic"));
    // A static library holds what it needs of compiler_rt, so that a C/C++
    // link of it needs nothing of zig (ZIG-001 rule 8).
    if (library && !shared) c.run.push_back(text("-fcompiler-rt"));
    c.run.push_back(text("-O"));
    c.run.push_back(text(getString(f, "optimize", "Debug")));
    c.run.push_back(text("-target"));
    // With cc in a configuration that names a C/C++ toolchain, and no
    // target of the definition's, the abi of that toolchain's target.
    if (cc && ctx.zig_target.empty() && ctx.has_cxx_toolchain) c.run.push_back(withPlaceholder(base, AbiPlaceholder));
    else c.run.push_back(text(base));
    c.run.push_back(text("--cache-dir"));
    c.run.push_back(withPlaceholder("", "tmp", "/zig-cache"));
    c.run.push_back(text("--global-cache-dir"));
    c.run.push_back(withPlaceholder("", "tmp", "/zig-global-cache"));
    if (!test) c.run.push_back(withPlaceholder("-femit-bin=", "out", "/" + c.outputs.front()));
    if (cc) {
        for (const auto& p : getList(f, "incpaths")) {
            c.run.push_back(text("-I"));
            c.run.push_back(withPath("", p));
        }
        for (const auto& d : getList(f, "defines")) c.run.push_back(text("-D" + d.Plain()));
        for (const char* list : {"archives", "shared_libs"}) {
            for (const auto& p : getList(f, list)) c.run.push_back(withPath("", p));
        }
        for (const auto& l : getList(f, "libs")) c.run.push_back(text("-l" + l.Plain()));
        c.run.push_back(text("-lc"));
    }
    // A program finds the shared libraries it links in its lib artifact,
    // ../lib, and a shared library those it needs beside it (DSL-037 rule
    // 12).
    if (ctx.target_os != "windows" && !test && (shared || (!library && cc && !getList(f, "shared_libs").empty()))) {
        const std::string origin = ctx.target_os == "macos" ? "@loader_path" : "$ORIGIN";
        c.run.push_back(text("-rpath"));
        c.run.push_back(text(shared ? origin : origin + "/../lib"));
    }
    if (test) {
        if (std::string filter = getString(f, "filter"); !filter.empty()) {
            c.run.push_back(text("--test-filter"));
            c.run.push_back(text(filter));
        }
    }
    for (const auto& a : getList(f, "args")) c.run.push_back(text(a.Plain()));
    return c;
}

std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report, const std::string& output) {
    auto withOutput = [&](std::string head) {
        std::string out = output;
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        return out.empty() ? head : head + ":\n" + out;
    };
    std::string mode = "zig test";
    for (const auto& a : job.run) {
        if (a.IsPlainString() && (a.Plain() == "build-exe" || a.Plain() == "build-lib")) mode = "zig " + a.Plain();
    }
    if (job.kind != "zig.test") return withOutput(std::format("{} exited with code {}", mode, exit_code));
    // The tests didn't run, as when the compile failed: zig's output.
    if (!report) return withOutput(std::format("zig test exited with code {} and ran no tests", exit_code));
    auto parsed = cxx::googletest::ParseReport(*report);
    if (auto* e = std::get_if<std::string>(&parsed)) return std::format("zig test exited with code {}, and its report can't be read: {}", exit_code, *e);
    std::string failed;
    for (const auto& s : std::get<std::vector<cxx::googletest::Suite>>(parsed)) {
        for (const auto& t : s.cases) {
            if (t.failed) failed += (failed.empty() ? "" : ", ") + t.name;
        }
    }
    if (failed.empty()) return withOutput(std::format("zig test exited with code {}, and its report names no failed test", exit_code));
    return "zig test failed: " + failed;
}

}  // namespace jolt::zig
