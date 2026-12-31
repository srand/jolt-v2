#include "cmake/cmake.hpp"

#include "cmake/native.hpp"
#include "cxx/fields.hpp"
#include "pkgconfig/pkgconfig.hpp"

#include <algorithm>
#include <format>

namespace jolt::cmake {

using namespace rulefields;  // cxx/fields.hpp

using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

const std::vector<FieldDecl> fields = {
    srcdirField(),
    field("options", ValueType::ListOf(str())),
    field("build_type", ValueType::EnumOf({"Debug", "Release", "RelWithDebInfo", "MinSizeRel"})),
    field("generator", str(), {"Ninja", "Unix Makefiles"}),
    field("targets", ValueType::ListOf(str())),
    field("shared", ValueType::Of(ValueType::Kind::boolean)),
    field("libs", ValueType::ListOf(str())),
    // The pkg-config modules that name its libraries (CMAKE-001).
    field("pkgconfig", ValueType::ListOf(str())),
    field("programs", ValueType::ListOf(str())),
    // The install trees of its dependencies, for find_package.
    field("prefix_path", ValueType::ListOf(ValueType::Of(ValueType::Kind::path))),
    field("shared_deps", ValueType::Of(ValueType::Kind::boolean)),
    // Those whose pkg-config files Jolt's pkg-config finds (PKGCONFIG-001).
    field("pkgconfig_path", ValueType::ListOf(ValueType::Of(ValueType::Kind::path))),
};

// A library or program name: one file name.
bool plainName(const std::string& n) { return !n.empty() && n != "." && n != ".." && n.find('/') == std::string::npos && n.find('\\') == std::string::npos; }

// CMAKE_<LANG>_FLAGS with the prefix maps of CXX-001: the job's
// machine-specific directories appear under fixed paths in what it builds.
Value prefixMapFlags(const std::string& lang) {
    arg a;
    a.text("-DCMAKE_" + lang + "_FLAGS=");
    bool first = true;
    for (auto [name, fixed] : {std::pair{"ws", "/jolt/ws"}, std::pair{"out", "/jolt/out"}, std::pair{"deps", "/jolt/deps"},
                               std::pair{"tmp", "/jolt/tmp"}, std::pair{"home", "/jolt/home"}}) {
        a.text(std::string(first ? "" : " ") + "-ffile-prefix-map=").placeholder(name).text(std::string("=") + fixed);
        first = false;
    }
    return a.v;
}

}  // namespace


const std::vector<FieldDecl>& Fields() { return fields; }

std::optional<std::string> CheckToolchain(const Context& ctx, const std::string& rule) {
    if (ctx.toolchain == "gcc" || ctx.toolchain == "clang") return std::nullopt;
    return std::format("the task \"{}\" can't use rule.{} in the configuration \"{}\": its toolchain is {}, which rule.{} doesn't support", ctx.task_name,
                       rule, ctx.config_name, ctx.toolchain, rule);
}

std::variant<std::vector<Value>, std::string> SourceInputs(const FieldValues& f, const Context& ctx, const std::string& project) {
    const Value& srcdir = f.at("srcdir");
    if (!srcdir.producer.empty()) {
        // A directory of a dependency's artifact: the job reads it, staged,
        // and its project file is checked once it is (CMAKE-001).
        if (!srcdir.text.ends_with("/")) return std::format("srcdir \"{}\" of the task \"{}\" names a file, not a directory", srcdir.text, ctx.task_name);
        return std::vector<Value>{srcdir};
    }
    // Every file below srcdir is an input (CMAKE-001).
    std::vector<std::string> files = ctx.files_below ? ctx.files_below(srcdir.text) : std::vector<std::string>{};
    std::string lists = srcdir.text == "." || srcdir.text.empty() ? project : srcdir.text + "/" + project;
    if (std::find(files.begin(), files.end(), lists) == files.end()) {
        return std::format("the directory \"{}\" of the task \"{}\" has no {}", srcdir.text, ctx.task_name, project);
    }
    std::vector<Value> inputs;
    for (const auto& file : files) inputs.push_back(Value::Path(file));
    return inputs;
}

std::vector<Value> LinkDirs(const FieldValues& f, const std::string& target_os) {
    if (!f.contains("shared_deps") || !f.at("shared_deps").b || target_os == "windows" || target_os == "macos") return {};
    auto prefixes = getList(f, "pkgconfig_path");
    return prefixes.empty() ? getList(f, "prefix_path") : prefixes;
}

std::vector<Value> CacheEntries(const FieldValues& f, const Context& ctx, const std::string& make, bool prefix_maps) {
    std::vector<Value> run;
    auto text = [](std::string s) { return Value::String(std::move(s)); };
    bool shared = f.contains("shared") && f.at("shared").b;
    run.push_back(text("-DCMAKE_BUILD_TYPE=" + getString(f, "build_type", "Release")));
    run.push_back(text("-DCMAKE_INSTALL_PREFIX=/install"));
    run.push_back(text("-DCMAKE_INSTALL_LIBDIR=lib"));
    run.push_back(text(std::string("-DBUILD_SHARED_LIBS=") + (shared ? "ON" : "OFF")));
    run.push_back(arg().text("-DCMAKE_C_COMPILER=").placeholder("toolchain.cc").v);
    run.push_back(arg().text("-DCMAKE_CXX_COMPILER=").placeholder("toolchain.cxx").v);
    run.push_back(arg().text("-DCMAKE_AR=").placeholder("toolchain.ar").v);
    if (ctx.sysroot) run.push_back(arg().text("-DCMAKE_SYSROOT=").placeholder("toolchain.sysroot").v);
    if (auto prefixes = getList(f, "prefix_path"); !prefixes.empty()) {
        arg a;
        a.text("-DCMAKE_PREFIX_PATH=");
        for (std::size_t k = 0; k < prefixes.size(); ++k) {
            if (k) a.text(";");
            a.path(prefixes[k]);
        }
        run.push_back(a.v);
    }
    run.push_back(arg().text("-DCMAKE_MAKE_PROGRAM=").placeholder("host." + make).v);
    if (auto dirs = LinkDirs(f, ctx.target_os); !dirs.empty()) {
        for (const char* what : {"EXE", "SHARED", "MODULE"}) {
            arg a;
            a.text(std::format("-DCMAKE_{}_LINKER_FLAGS=", what));
            for (std::size_t k = 0; k < dirs.size(); ++k) a.text(std::string(k ? " " : "") + LinkDirOption).path(dirs[k]).text("/lib");
            run.push_back(a.v);
        }
    }
    if (prefix_maps) {
        run.push_back(prefixMapFlags("C"));
        run.push_back(prefixMapFlags("CXX"));
    }
    // Archives without timestamps, owners or modes (CXX-004).
    // Apple's ar can't leave them out: Jolt does, once the job ran.
    const std::string_view D = ctx.target_os == "macos" ? "" : "D";
    for (const char* lang : {"C", "CXX"}) {
        run.push_back(text(std::format("-DCMAKE_{}_ARCHIVE_CREATE=<CMAKE_AR> qc{} <TARGET> <LINK_FLAGS> <OBJECTS>", lang, D)));
        run.push_back(text(std::format("-DCMAKE_{}_ARCHIVE_APPEND=<CMAKE_AR> q{} <TARGET> <LINK_FLAGS> <OBJECTS>", lang, D)));
        run.push_back(text(std::format("-DCMAKE_{}_ARCHIVE_FINISH=<CMAKE_AR> s{} <TARGET>", lang, D)));
    }
    // Shared libraries named lib<name>.so, found beside executables (CXX-003).
    run.push_back(text("-DCMAKE_PLATFORM_NO_VERSIONED_SONAME=ON"));
    if (ctx.target_os == "macos") run.push_back(arg().text("-DCMAKE_USER_MAKE_RULES_OVERRIDE=").placeholder("tmp").text(std::string("/") + PlatformFile).v);
    for (const auto& o : getList(f, "options")) run.push_back(text("-D" + o.Plain()));
    return run;
}

std::vector<std::pair<std::string, std::vector<Value>>> PlatformFiles(const Context& ctx) {
    if (ctx.target_os != "macos") return {};
    return {{PlatformFile, {Value::String("set(CMAKE_SHARED_LIBRARY_RUNTIME_C_FLAG \"-Wl,-rpath,\")")}}};
}

std::variant<std::vector<std::string>, std::string> InstallOutputs(const FieldValues& f, const Context& ctx) {
    bool shared = f.contains("shared") && f.at("shared").b;
    std::vector<std::string> outputs = {"install/", "install/include/"};
    // With pkgconfig, its libraries as its installed modules give them
    // (CMAKE-001, MESON-001), which the install job writes.
    if (auto modules = getList(f, "pkgconfig"); !modules.empty()) {
        if (auto e = native::CheckLibraries(f, ctx.task_name)) return e->message;
        for (const auto& m : modules) {
            if (m.Plain().empty()) return std::string("pkgconfig lists an empty module name");
        }
        outputs.push_back(pkgconfig::LibsFile);
    }
    std::string ext = !shared ? ".a" : ctx.target_os == "macos" ? ".dylib" : ".so";
    for (const auto& l : getList(f, "libs")) {
        if (!plainName(l.Plain())) return std::format("\"{}\" in libs isn't a library name, as the linker's -l takes it", l.Plain());
        outputs.push_back("install/lib/lib" + l.Plain() + ext);
        // A shared library also at the top of ${out}, so that it is placed
        // beside the executables that link it (CXX-003).
        if (shared) outputs.push_back("lib" + l.Plain() + ext);
    }
    for (const auto& p : getList(f, "programs")) {
        if (!plainName(p.Plain())) return std::format("\"{}\" in programs isn't the name of a program in bin", p.Plain());
        // The rules' bin artifact names it the same way.
        const bool exe = ctx.target_os == "windows" && !p.Plain().ends_with(".exe");
        outputs.push_back("install/bin/" + p.Plain() + (exe ? ".exe" : ""));
    }
    return outputs;
}

std::vector<std::pair<std::string, std::vector<Value>>> PkgConfigFiles(const std::vector<Value>& prefixes) {
    if (prefixes.empty()) return {};
    std::vector<Value> lines;
    for (const auto& p : prefixes) {
        for (const char* sub : {"/lib/pkgconfig", "/share/pkgconfig"}) lines.push_back(arg().path(p).text(sub).v);
    }
    return {{pkgconfig::PathFile, std::move(lines)}};
}

std::vector<std::pair<std::string, std::vector<Value>>> LibrariesFiles(const FieldValues& f, const std::vector<Value>& prefixes, bool paths) {
    auto modules = getList(f, "pkgconfig");
    if (modules.empty()) return {};
    std::vector<std::pair<std::string, std::vector<Value>>> files;
    if (paths) files = PkgConfigFiles(prefixes);
    std::vector<Value> lines;
    for (const auto& m : modules) lines.push_back(Value::String(m.Plain()));
    files.emplace_back(pkgconfig::ModulesFile, std::move(lines));
    return files;
}

std::vector<std::pair<std::vector<Value>, std::string>> InstallSteps(const FieldValues& f, const Context& ctx, const Value& build_dir) {
    bool shared = f.contains("shared") && f.at("shared").b;
    std::string ext = !shared ? ".a" : ctx.target_os == "macos" ? ".dylib" : ".so";
    auto cmake = [] { return arg().placeholder("host.cmake").v; };
    auto text = [](std::string s) { return Value::String(std::move(s)); };
    std::vector<std::pair<std::vector<Value>, std::string>> steps;
    // install, below ${out}: the prefix /install becomes ${out}/install.
    steps.push_back({{cmake(), text("-E"), text("env"), arg().text("DESTDIR=").placeholder("out").v, cmake(), text("--install"), build_dir}, "install"});
    // install/include exists even if the project installs no headers.
    steps.push_back({{cmake(), text("-E"), text("make_directory"), arg().placeholder("out").text("/install/include").v}, "install"});
    if (shared) {
        for (const auto& l : getList(f, "libs")) {
            steps.push_back({{cmake(), text("-E"), text("copy"), arg().placeholder("out").text("/install/lib/lib" + l.Plain() + ext).v,
                              arg().placeholder("out").text("/lib" + l.Plain() + ext).v},
                             "install"});
        }
    }
    return steps;
}

std::variant<Command, std::string> Translate(const FieldValues& f, const Context& ctx) {
    if (auto e = CheckToolchain(ctx, "cmake")) return *e;
    const Value& srcdir = f.at("srcdir");

    Command c;
    auto inputs = SourceInputs(f, ctx);
    if (auto* e = std::get_if<std::string>(&inputs)) return *e;
    c.inputs = std::get<std::vector<Value>>(inputs);

    // The installed tree, and the files it must hold.
    auto outputs = InstallOutputs(f, ctx);
    if (auto* e = std::get_if<std::string>(&outputs)) return *e;
    c.outputs = std::get<std::vector<std::string>>(outputs);

    std::string generator = getString(f, "generator", "Ninja");
    std::string make = generator == "Ninja" ? "ninja" : "make";
    c.hosts = {"cmake", make};
    // Ninja and make run the project's commands with /bin/sh.
    c.system_programs = {"/bin/sh"};
    c.files = PkgConfigFiles(getList(f, "pkgconfig_path"));
    // Its pkg-config modules, which name its libraries (CMAKE-001).
    for (auto& lf : LibrariesFiles(f, {}, /*paths=*/false)) c.files.push_back(std::move(lf));
    for (auto& pf : PlatformFiles(ctx)) c.files.push_back(std::move(pf));
    auto cmake = [] { return arg().placeholder("host.cmake").v; };
    auto text = [](std::string s) { return Value::String(std::move(s)); };
    auto step = [&](const std::string& name, std::size_t before) { c.steps.emplace_back(name, c.run.size() - before); };

    // configure: the rule's cache entries, then the task's options, which
    // may override them.
    std::size_t at = c.run.size();
    c.run.push_back(cmake());
    c.run.push_back(text("-S"));
    c.run.push_back(arg().path(srcdir).v);
    c.run.push_back(text("-B"));
    c.run.push_back(arg().placeholder("tmp").text("/build").v);
    c.run.push_back(text("-G"));
    c.run.push_back(text(generator));
    for (auto& v : CacheEntries(f, ctx, make, /*prefix_maps=*/true)) c.run.push_back(std::move(v));
    step("configure", at);

    // build, on the job's CPUs (DSL-014).
    at = c.run.size();
    c.run.push_back(cmake());
    c.run.push_back(text("--build"));
    c.run.push_back(arg().placeholder("tmp").text("/build").v);
    c.run.push_back(text("--parallel"));
    c.run.push_back(arg().placeholder("cpus").v);
    if (auto targets = getList(f, "targets"); !targets.empty()) {
        c.run.push_back(text("--target"));
        for (const auto& t : targets) c.run.push_back(text(t.Plain()));
    }
    step("build", at);

    // install, below ${out}.
    for (auto& [args, name] : InstallSteps(f, ctx, arg().placeholder("tmp").text("/build").v)) {
        at = c.run.size();
        for (auto& v : args) c.run.push_back(std::move(v));
        step(name, at);
    }
    return c;
}

}  // namespace jolt::cmake
