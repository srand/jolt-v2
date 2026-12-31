#include "meson/meson.hpp"

#include "cmake/cmake.hpp"
#include "cmake/native.hpp"
#include "cxx/fields.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <set>
#include <sstream>
#include <utility>

namespace jolt::meson {

using namespace rulefields;  // cxx/fields.hpp

using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

const std::vector<std::string> buildtypes = {"plain", "debug", "debugoptimized", "release", "minsize"};

const std::vector<FieldDecl> mesonFields = {
    srcdirField(),
    field("options", ValueType::ListOf(str())),
    field("buildtype", ValueType::EnumOf(buildtypes)),
    field("targets", ValueType::ListOf(str())),
    field("shared", boolean()),
    field("libs", ValueType::ListOf(str())),
    // The pkg-config modules that name its libraries (MESON-001).
    field("pkgconfig", ValueType::ListOf(str())),
    field("programs", ValueType::ListOf(str())),
    // The install trees of its dependencies, for dependency(..., method : 'cmake').
    field("prefix_path", ValueType::ListOf(path())),
    field("shared_deps", boolean()),
};

const std::vector<FieldDecl> configureFields = {
    srcdirField(),
    field("options", ValueType::ListOf(str())),
    field("buildtype", ValueType::EnumOf(buildtypes)),
    field("shared", boolean()),
    field("prefix_path", ValueType::ListOf(path())),
    field("shared_deps", boolean()),
};

const std::vector<FieldDecl> importFields = {
    field("configured", ValueType::ListOf(path()), {}, true),  // the configure job's build/
    srcdirField(),
    field("targets", ValueType::ListOf(str())),
    field("prefix_path", ValueType::ListOf(path())),
    field("shared_deps", boolean()),
};

const std::vector<FieldDecl> installFields = {
    field("configured", ValueType::ListOf(path()), {}, true),
    field("imported", ValueType::ListOf(path()), {}, true),  // the import job's result: the outputs of the jobs it creates
    srcdirField(),
    field("shared", boolean()),
    field("libs", ValueType::ListOf(str())),
    // The pkg-config modules that name its libraries, and the install
    // trees of the dependencies where their requirements are found
    // (MESON-001).
    field("pkgconfig", ValueType::ListOf(str())),
    field("pkgconfig_path", ValueType::ListOf(path())),
    field("programs", ValueType::ListOf(str())),
};

const std::vector<FieldDecl> noFields;

// <lang>_args with the prefix maps of CXX-001: the job's machine-specific
// directories appear under fixed paths in what it builds.
Value prefixMapArgs(const std::string& lang) {
    arg a;
    a.text("-D" + lang + "_args=[");
    bool first = true;
    for (auto [name, fixed] : {std::pair{"ws", "/jolt/ws"}, std::pair{"out", "/jolt/out"}, std::pair{"deps", "/jolt/deps"},
                               std::pair{"tmp", "/jolt/tmp"}, std::pair{"home", "/jolt/home"}}) {
        a.text(std::string(first ? "" : ", ") + "'-ffile-prefix-map=").placeholder(name).text(std::string("=") + fixed + "'");
        first = false;
    }
    a.text("]");
    return a.v;
}

// The step that installs the build directory build_dir below ${out}: the
// prefix /install becomes ${out}/install, without building anything.
std::vector<Value> installStep(const Value& build_dir) {
    return {arg().placeholder("host.meson").v, text("install"), text("-C"), build_dir, text("--no-rebuild"), text("--destdir"), arg().placeholder("out").v};
}

// The single-quoted strings of a line of NativeFile.
std::vector<std::string> quotedStrings(const std::string& line) {
    std::vector<std::string> out;
    for (std::size_t i = line.find('\''); i != std::string::npos; i = line.find('\'', i + 1)) {
        std::size_t end = line.find('\'', i + 1);
        if (end == std::string::npos) break;
        out.push_back(line.substr(i + 1, end - i - 1));
        i = end;
    }
    return out;
}

// Whether p is an absolute path, on any platform.
bool absolute(const std::string& p) { return p.starts_with("/") || cmake::ninja::IsWindowsAbsolute(p); }

// The words of a command, without the double quotes that Meson puts around
// one with a space on Windows.
std::vector<std::string> commandWords(const std::string& command) {
    std::vector<std::string> out;
    bool quoted = false, any = false;
    std::string word;
    for (char c : command + " ") {
        if (c == '"') {
            quoted = !quoted;
            any = true;
        } else if (!quoted && std::isspace(static_cast<unsigned char>(c))) {
            if (any || !word.empty()) out.push_back(std::exchange(word, {}));
            any = false;
        } else {
            word += c;
        }
    }
    return out;
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "meson" || kind == "meson.configure" || kind == "meson.import" || kind == "meson.install"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "meson") return mesonFields;
    if (kind == "meson.configure") return configureFields;
    if (kind == "meson.import") return importFields;
    if (kind == "meson.install") return installFields;
    return noFields;
}

std::optional<std::string> CheckPlatform(const Context& ctx) {
    if (auto e = cmake::CheckToolchain(ctx, "meson")) return e;
    bool cross = (!ctx.exec_os.empty() && ctx.exec_os != ctx.target_os) || (!ctx.exec_arch.empty() && ctx.exec_arch != ctx.target_arch);
    if (!cross) return std::nullopt;
    return std::format("the task \"{}\" can't use rule.meson in the configuration \"{}\": it builds for {}-{} on {}-{}, and cross-compiling Meson "
                       "projects isn't supported yet",
                       ctx.task_name, ctx.config_name, ctx.target_os, ctx.target_arch, ctx.exec_os, ctx.exec_arch);
}

std::vector<Value> Settings(const FieldValues& f, const Value& native_file, bool prefix_maps, const std::string& target_os) {
    const bool windows = target_os == "windows";
    // The rule's settings, by name, in order (MESON-001).
    std::vector<std::pair<std::string, Value>> settings;
    auto buildtype = f.find("buildtype");
    settings.emplace_back("buildtype", text("-Dbuildtype=" + (buildtype == f.end() ? std::string("release") : buildtype->second.Plain())));
    settings.emplace_back("prefix", text(std::string("-Dprefix=") + (windows ? "J:/install" : "/install")));
    settings.emplace_back("libdir", text("-Dlibdir=lib"));
    settings.emplace_back("default_library", text(std::string("-Ddefault_library=") + (getBool(f, "shared") ? "shared" : "static")));
    settings.emplace_back("wrap_mode", text("-Dwrap_mode=nodownload"));
    // The toolchain's compilers, archiver and sysroot (CXX-004), which
    // options can't name.
    settings.emplace_back("", text("--native-file"));
    settings.emplace_back("", native_file);
    if (auto prefixes = getList(f, "prefix_path"); !prefixes.empty()) {
        arg a;
        a.text("-Dcmake_prefix_path=[");
        for (std::size_t k = 0; k < prefixes.size(); ++k) a.text(k ? ", '" : "'").path(prefixes[k]).text("'");
        a.text("]");
        settings.emplace_back("cmake_prefix_path", a.v);
    }
    if (prefix_maps) {
        settings.emplace_back("c_args", prefixMapArgs("c"));
        settings.emplace_back("cpp_args", prefixMapArgs("cpp"));
    }
    if (auto dirs = cmake::LinkDirs(f, target_os); !dirs.empty()) {
        for (const char* name : {"c_link_args", "cpp_link_args"}) {
            arg a;
            a.text(std::format("-D{}=[", name));
            for (std::size_t k = 0; k < dirs.size(); ++k) a.text(std::string(k ? ", '" : "'") + cmake::LinkDirOption).path(dirs[k]).text("/lib'");
            a.text("]");
            settings.emplace_back(name, a.v);
        }
    }
    // An entry of options for one of them replaces it, so that each setting
    // reaches Meson once; the others follow.
    std::vector<Value> rest;
    for (const auto& o : getList(f, "options")) {
        std::string entry = o.Plain();
        std::string name = entry.substr(0, entry.find('='));
        auto it = std::find_if(settings.begin(), settings.end(), [&](const auto& s) { return !s.first.empty() && s.first == name; });
        if (it != settings.end()) it->second = text("-D" + entry);
        else rest.push_back(text("-D" + entry));
    }
    std::vector<Value> out;
    for (auto& [name, v] : settings) out.push_back(std::move(v));
    for (auto& v : rest) out.push_back(std::move(v));
    return out;
}

std::vector<Value> NativeFileLines(const Context& ctx) {
    auto program = [&](const std::string& key, const std::string& placeholder) {
        arg a;
        a.text(key + " = ['").placeholder(placeholder).text("'");
        // The sysroot with the compilers, for their compiles and links (DSL-005, DSL-016).
        if (ctx.sysroot && key != "ar") a.text(", '--sysroot=").placeholder("toolchain.sysroot").text("'");
        a.text("]");
        return a.v;
    };
    return {text("[binaries]"), program("c", "toolchain.cc"), program("cpp", "toolchain.cxx"), program("ar", "toolchain.ar")};
}

std::vector<std::pair<std::string, std::string>> ConfiguredPrograms(const std::string& native_file, const cmake::ninja::Graph& g) {
    std::vector<std::pair<std::string, std::string>> out;
    std::istringstream in(native_file);
    for (std::string line; std::getline(in, line);) {
        std::string key = line.substr(0, line.find('='));
        while (!key.empty() && key.back() == ' ') key.pop_back();
        std::string placeholder = key == "c" ? "toolchain.cc" : key == "cpp" ? "toolchain.cxx" : key == "ar" ? "toolchain.ar" : "";
        if (placeholder.empty()) continue;
        auto values = quotedStrings(line);
        for (std::size_t k = 0; k < values.size(); ++k) {
            if (k == 0 && absolute(values[k])) out.emplace_back(values[k], placeholder);
            if (values[k].starts_with("--sysroot=/")) out.emplace_back(values[k].substr(10), "toolchain.sysroot");
        }
    }
    // meson, or its interpreter and meson, before --internal.
    for (const auto& e : g.edges) {
        if (e.rule != "REGENERATE_BUILD") continue;
        std::vector<std::string> words = commandWords(e.command);
        words.erase(std::find(words.begin(), words.end(), "--internal"), words.end());
        if (words.size() == 1 && absolute(words[0])) out.emplace_back(words[0], "host.meson");
        if (words.size() == 2 && absolute(words[0]) && absolute(words[1])) {
            out.emplace_back(words[0], InterpreterPlaceholder);
            out.emplace_back(words[1], "host.meson");
        }
        break;
    }
    return out;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    namespace native = cmake::native;
    Command c;
    if (kind == "meson") {
        // One job that configures, builds and installs (MESON-001).
        if (auto e = CheckPlatform(ctx)) return *e;
        auto inputs = cmake::SourceInputs(f, ctx, "meson.build");
        if (auto* e = std::get_if<std::string>(&inputs)) return *e;
        c.inputs = std::get<std::vector<Value>>(inputs);
        auto outputs = cmake::InstallOutputs(f, ctx);
        if (auto* e = std::get_if<std::string>(&outputs)) return *e;
        c.outputs = std::get<std::vector<std::string>>(outputs);
        c.hosts = {"meson", "ninja"};
        // Ninja runs the project's commands with /bin/sh.
        c.system_programs = {"/bin/sh"};
        c.files = {{NativeFile, NativeFileLines(ctx)}};
        // The pkg-config files its dependencies installed (PKGCONFIG-001).
        for (auto& pc : cmake::PkgConfigFiles(getList(f, "prefix_path"))) c.files.push_back(std::move(pc));
        // Its pkg-config modules, which name its libraries (MESON-001).
        for (auto& lf : cmake::LibrariesFiles(f, {}, /*paths=*/false)) c.files.push_back(std::move(lf));
        auto build = [] { return arg().placeholder("tmp").text("/build").v; };
        auto step = [&](const std::string& name, std::vector<Value> args) {
            c.steps.emplace_back(name, args.size());
            for (auto& v : args) c.run.push_back(std::move(v));
        };
        // configure: the rule's settings, which options may replace.
        std::vector<Value> configure = {arg().placeholder("host.meson").v, text("setup"), text("--backend=ninja"), arg().path(f.at("srcdir")).v, build()};
        for (auto& v : Settings(f, arg().placeholder("tmp").text(std::string("/") + NativeFile).v, /*prefix_maps=*/true, ctx.target_os)) configure.push_back(std::move(v));
        step("configure", std::move(configure));
        // build, on the job's CPUs (DSL-014).
        std::vector<Value> compile = {arg().placeholder("host.meson").v, text("compile"), text("-C"), build(), text("-j"), arg().placeholder("cpus").v};
        for (const auto& t : getList(f, "targets")) compile.push_back(text(t.Plain()));
        step("build", std::move(compile));
        step("install", installStep(build()));
        return c;
    }
    if (kind == "meson.configure") {
        if (auto e = CheckPlatform(ctx)) return *e;
        auto inputs = cmake::SourceInputs(f, ctx, "meson.build");
        if (auto* e = std::get_if<std::string>(&inputs)) return *e;
        c.inputs = std::get<std::vector<Value>>(inputs);
        // Its artifact is the build directory (MESON-002).
        c.outputs = {"build/"};
        // find_program finds the task's host programs.
        c.hosts = {"meson", "ninja"};
        c.system_programs = {"/bin/sh"};
        c.files = {{NativeFile, NativeFileLines(ctx)}};
        // The pkg-config files its dependencies installed (PKGCONFIG-001).
        for (auto& pc : cmake::PkgConfigFiles(getList(f, "prefix_path"))) c.files.push_back(std::move(pc));
        // The source and build directories at their fixed paths. The prefix
        // maps of CXX-001 aren't passed: they would name this job's own
        // directories in every command of the graph, and the fixed paths
        // already make what is built the same on every machine.
        c.run = {arg().placeholder("host.meson").v, text("setup"), text("--backend=ninja"), text(native::SourceDir), text(native::BuildDir)};
        for (auto& v : Settings(f, text(std::string(native::BuildDir) + "/" + NativeFile), /*prefix_maps=*/false, ctx.target_os)) c.run.push_back(std::move(v));
        return c;
    }
    if (kind == "meson.import") {
        // Runs no command: Jolt reads the graph and creates its jobs.
        c.inputs = getList(f, "configured");
        if (c.inputs.empty()) return std::string("meson.import needs the configure job's build directory in configured");
        for (auto& v : native::SharedDependencies(f)) c.inputs.push_back(std::move(v));
        c.outputs = {native::EdgesFileOf(kind)};
        // The programs the imported jobs run (DSL-015).
        c.hosts = {"meson", "ninja"};
        return c;
    }
    if (kind == "meson.install") {
        const Value& srcdir = f.at("srcdir");
        c.inputs = getList(f, "configured");
        for (const auto& v : getList(f, "imported")) c.inputs.push_back(v);
        if (!srcdir.producer.empty()) c.inputs.push_back(srcdir);
        auto outputs = cmake::InstallOutputs(f, ctx);
        if (auto* e = std::get_if<std::string>(&outputs)) return *e;
        c.outputs = std::get<std::vector<std::string>>(outputs);
        c.hosts = {"meson"};
        // With pkgconfig, its modules and where their requirements are
        // found (MESON-001).
        c.files = cmake::LibrariesFiles(f, getList(f, "pkgconfig_path"), /*paths=*/true);
        c.run = installStep(text(native::BuildDir));
        c.steps.emplace_back("install", c.run.size());
        return c;
    }
    return std::format("there is no primitive named \"{}\"", kind);
}

namespace {

// A path relative to the build directory with its "." and ".." parts
// resolved; nothing if it leads outside the build directory.
std::optional<std::string> clean(const std::string& p) {
    std::vector<std::string> at;
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t slash = p.find('/', k);
        if (slash == std::string::npos) slash = p.size();
        std::string part = p.substr(k, slash - k);
        k = slash + 1;
        if (part.empty() || part == ".") continue;
        if (part != "..") {
            at.push_back(std::move(part));
        } else if (at.empty()) {
            return std::nullopt;
        } else {
            at.pop_back();
        }
    }
    std::string out;
    for (const auto& part : at) out += (out.empty() ? "" : "/") + part;
    return out;
}

// What the target of the link at path names, relative to the build
// directory; nothing if the target is absolute or leads outside it.
std::optional<std::string> named(const std::string& path, const std::string& target) {
    if (target.empty() || target.starts_with("/")) return std::nullopt;
    auto slash = path.rfind('/');
    return clean(slash == std::string::npos ? target : path.substr(0, slash) + "/" + target);
}

}  // namespace

std::vector<Link> SetupLinks(const std::vector<Link>& links, const std::function<bool(const std::string&)>& written, const cmake::ninja::Graph& g,
                             const std::string& build_dir) {
    // The outputs of the edges that run commands, relative to the build
    // directory.
    std::set<std::string> outputs;
    for (const auto& e : g.edges) {
        if (e.phony() || e.generator) continue;
        for (const auto& o : e.outputs) {
            if (o.starts_with("/") && !o.starts_with(build_dir + "/")) continue;
            if (auto rel = clean(o.starts_with("/") ? o.substr(build_dir.size() + 1) : o)) outputs.insert(*rel);
        }
    }
    std::map<std::string, std::string> byPath;
    for (const auto& [path, target] : links) byPath.emplace(path, target);
    std::vector<Link> out;
    for (const auto& [path, target] : links) {
        // LinksFile can't hold a tab or a line break.
        if (path.find_first_of("\t\n") != std::string::npos || target.find_first_of("\t\n") != std::string::npos) continue;
        // Followed through the other links, at most once each.
        std::optional<std::string> at = named(path, target);
        for (std::size_t n = 0; at && byPath.contains(*at) && n <= links.size(); ++n) at = named(*at, byPath.at(*at));
        if (!at || byPath.contains(*at) || written(*at) || !outputs.contains(*at)) continue;
        out.emplace_back(path, target);
    }
    return out;
}

std::string EncodeLinks(const std::vector<Link>& links) {
    std::string out;
    for (const auto& [path, target] : links) out += path + "\t" + target + "\n";
    return out;
}

std::vector<Link> ParseLinks(const std::string& text) {
    std::vector<Link> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        auto tab = line.find('\t');
        if (tab == std::string::npos || tab == 0 || tab + 1 == line.size()) continue;
        out.emplace_back(line.substr(0, tab), line.substr(tab + 1));
    }
    return out;
}

}  // namespace jolt::meson
