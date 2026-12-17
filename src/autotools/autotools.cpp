#include "autotools/autotools.hpp"
#include "files/paths.hpp"

#include "cmake/cmake.hpp"
#include "cmake/native.hpp"
#include "pkgconfig/pkgconfig.hpp"

#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <format>
#include <string_view>

namespace jolt::autotools {

using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

FieldDecl field(std::string name, ValueType type, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    return d;
}

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }

// srcdir: a directory, in the workspace or in a job's output (DSL-002).
FieldDecl srcdirField() {
    FieldDecl d = field("srcdir", path(), true);
    d.directory = true;
    return d;
}

// What both jobs read of the task's dependencies (AUTOTOOLS-001 rules 5
// and 12): the files and include directories of their headers artifacts,
// the files of their archive artifacts and those files' directories, and
// the install trees whose pkg-config files Jolt's pkg-config searches.
std::vector<FieldDecl> withDependencies(std::vector<FieldDecl> fields) {
    for (const char* name : {"headers", "incpaths", "archives", "libdirs", "prefix_path"}) fields.push_back(field(name, ValueType::ListOf(path())));
    return fields;
}

const std::vector<FieldDecl> configureFields = withDependencies({
    srcdirField(),
    field("args", ValueType::ListOf(str())),
    field("cflags", ValueType::ListOf(str())),
    field("cxxflags", ValueType::ListOf(str())),
    field("ldflags", ValueType::ListOf(str())),
    field("shared", boolean()),
});

const std::vector<FieldDecl> buildFields = withDependencies({
    field("configured", ValueType::ListOf(path()), true),  // the configure job's build/
    srcdirField(),
    field("shared", boolean()),
    field("libs", ValueType::ListOf(str())),
    // The pkg-config modules that name its libraries (AUTOTOOLS-001 rule 11).
    field("pkgconfig", ValueType::ListOf(str())),
    field("programs", ValueType::ListOf(str())),
});

const std::vector<FieldDecl> noFields;

// An argument built from text, placeholders and paths.
struct arg {
    Value v = Value::String("");
    arg& text(std::string s) {
        if (!s.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(s)});
        return *this;
    }
    arg& placeholder(std::string name) {
        v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
        return *this;
    }
    arg& path(const Value& p) {
        v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
        return *this;
    }
};

std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    if (it == f.end()) return {};
    return it->second.items;
}

bool getBool(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it != f.end() && it->second.b;
}

Value text(std::string s) { return Value::String(std::move(s)); }

// Text between the parts of a variable's value: nothing before the first,
// a space before each other.
struct Spaced {
    bool first = true;
    std::string next() {
        std::string s = first ? "" : " ";
        first = false;
        return s;
    }
};

// CFLAGS=... or CXXFLAGS=...: --sysroot=<sysroot> if the toolchain has one,
// the prefix maps of CXX-001, so that the job's machine-specific
// directories appear under fixed paths in what it builds, then the task's
// flags (AUTOTOOLS-001 rules 5 and 8).
Value compileFlags(const std::string& var, const std::vector<Value>& flags, const Context& ctx) {
    arg a;
    a.text(var + "=");
    Spaced sp;
    if (ctx.sysroot) a.text(sp.next() + "--sysroot=").placeholder("toolchain.sysroot");
    for (auto [name, fixed] : {std::pair{"ws", "/jolt/ws"}, std::pair{"out", "/jolt/out"}, std::pair{"deps", "/jolt/deps"},
                               std::pair{"tmp", "/jolt/tmp"}, std::pair{"home", "/jolt/home"}}) {
        a.text(sp.next() + "-ffile-prefix-map=").placeholder(name).text(std::string("=") + fixed);
    }
    for (const auto& f : flags) a.text(sp.next() + f.Plain());
    return a.v;
}

// Arguments that name paths: "-I<dir>" or "-L<dir>".
void pathFlags(arg& a, const std::string& flag, const std::vector<Value>& paths, Spaced& sp) {
    for (const auto& p : paths) a.text(sp.next() + flag).path(p);
}

// The files of the dependencies' headers and archive artifacts, and the
// include directories of their headers artifacts: those of the workspace
// are inputs of the job, read by content; those of a job's output are
// listed in DepsFile, which stages them where the sandbox shows them, and
// count by their producer's fingerprint (AUTOTOOLS-001 rule 15). The build
// job names the include directories nowhere else, and make compiles with
// the -I flags that configure got (rules 5 and 13).
void dependencyFiles(const FieldValues& f, Command& c) {
    std::vector<Value> lines;
    for (const auto& v : getList(f, "incpaths")) {
        if (!v.producer.empty()) lines.push_back(arg().path(v).v);
    }
    for (const char* name : {"headers", "archives"}) {
        for (const auto& v : getList(f, name)) {
            if (v.producer.empty()) c.inputs.push_back(v);
            else lines.push_back(arg().path(v).v);
        }
    }
    if (!lines.empty()) c.files.emplace_back(DepsFile, std::move(lines));
}

// The pkg-config files of the install trees of the dependencies, which
// Jolt's pkg-config searches (PKGCONFIG-001).
void pkgConfigFiles(const FieldValues& f, Command& c) {
    for (auto& pc : cmake::PkgConfigFiles(getList(f, "prefix_path"))) c.files.push_back(std::move(pc));
}

// Both jobs run make, /bin/sh and the utilities (AUTOTOOLS-001 rule 14).
void programs(Command& c, bool autoreconf) {
    c.hosts = {"make"};
    for (const auto& u : Utilities()) c.hosts.push_back(u);
    if (autoreconf) {
        for (const auto& p : AutoreconfPrograms()) c.hosts.push_back(p);
    }
    c.system_programs = {"/bin/sh"};
}

void step(Command& c, const std::string& name, std::vector<Value> args) {
    c.steps.emplace_back(name, args.size());
    for (auto& v : args) c.run.push_back(std::move(v));
}

// The path of a file below the workspace directory dir ("." or "" for the
// workspace's root).
std::string below(const std::string& dir, const std::string& name) { return dir == "." || dir.empty() ? name : dir + "/" + name; }

std::string errText(const gopp::error& err) { return err ? std::string(err.Error().view()) : std::string(); }

std::string parentOf(const std::string& p) {
    auto at = p.rfind('/');
    return at == std::string::npos ? std::string() : p.substr(0, at);
}

// Copies the regular file from to to, with from's permissions and the
// owner's write permission, replacing to.
std::optional<std::string> copyFile(const std::string& from, const std::string& to) {
    auto [in, err] = os::Open(from);
    if (err) return std::format("can't copy {}: {}", from, errText(err));
    auto [fi, serr] = in->Stat();
    if (serr) {
        (void)in->Close();
        return std::format("can't copy {}: {}", from, errText(serr));
    }
    const os::FileMode mode = (fi->Mode() & os::ModePerm) | 0200;
    if (auto merr = os::MkdirAll(parentOf(to), 0777)) {
        (void)in->Close();
        return std::format("can't create the directory of {}: {}", to, errText(merr));
    }
    auto [out, oerr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, mode);
    if (oerr) {
        (void)in->Close();
        return std::format("can't write {}: {}", to, errText(oerr));
    }
    auto [n, cerr] = gopp::io::Copy(*out, *in);
    (void)n;
    (void)in->Close();
    if (!cerr) cerr = out->Chmod(mode);
    if (auto e = out->Close(); !cerr) cerr = e;
    if (cerr) return std::format("can't copy {} to {}: {}", from, to, errText(cerr));
    return std::nullopt;
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "autotools.configure" || kind == "autotools.build"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "autotools.configure") return configureFields;
    if (kind == "autotools.build") return buildFields;
    return noFields;
}

const std::vector<std::string>& Utilities() {
    static const std::vector<std::string> names = {
        "sed",   "grep",  "awk",   "expr",     "tr",      "cat",   "cp",   "mv",   "rm",    "ln",   "mkdir",  "rmdir",
        "chmod", "touch", "sort",  "uniq",     "head",    "tail",  "wc",   "cut",  "basename", "dirname", "uname", "test",
        "true",  "false", "env",   "printf",   "echo",    "find",  "xargs", "cmp", "diff",  "install", "ls",   "sleep",
    };
    return names;
}

const std::vector<std::string>& AutoreconfPrograms() {
    // perl isn't one: the configuration's perl toolchain runs them
    // (PERL-001 rule 10).
    static const std::vector<std::string> names = {"autoreconf", "autoconf", "autoheader", "autom4te", "aclocal", "automake", "libtoolize", "m4"};
    return names;
}

const std::vector<std::pair<std::string, std::string>>& PerlPrograms() {
    static const std::vector<std::pair<std::string, std::string>> programs = {
        {"autoreconf", ""},         {"autoconf", "AUTOCONF"}, {"autoheader", "AUTOHEADER"},
        {"autom4te", "AUTOM4TE"},   {"aclocal", "ACLOCAL"},   {"automake", "AUTOMAKE"},
    };
    return programs;
}

std::string WrapperFile(const std::string& program) { return "jolt-autotools-" + program; }

std::optional<dsl::HostDef> FallbackHost(const std::string& name) {
    const auto& u = Utilities();
    if (std::find(u.begin(), u.end(), name) == u.end()) return std::nullopt;
    dsl::HostDef h;
    h.name = name;
    h.file = "<autotools>";
    h.evaluated_dirs = std::vector<std::string>{};
    return h;
}

std::optional<std::string> CheckToolchain(const Context& ctx) {
    if (ctx.toolchain == "gcc" || ctx.toolchain == "clang") return std::nullopt;
    if (ctx.toolchain.empty()) {
        return std::format("the task \"{}\" can't use rule.autotools in the configuration \"{}\": it names no C/C++ toolchain, and rule.autotools "
                           "needs gcc or clang",
                           ctx.task_name, ctx.config_name);
    }
    return std::format("the task \"{}\" can't use rule.autotools in the configuration \"{}\": its toolchain is {}, which rule.autotools doesn't "
                       "support; it needs gcc or clang",
                       ctx.task_name, ctx.config_name, ctx.toolchain);
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    const Value& srcdir = f.at("srcdir");
    if (kind == "autotools.configure") {
        if (auto e = CheckToolchain(ctx)) return *e;
        // A srcdir in the workspace: every file below it is an input, and
        // it holds configure or configure.ac. One in a job's output is
        // read as that job's, and checked once staged (AUTOTOOLS-001 rule 3).
        bool autoreconf = false;
        if (!srcdir.producer.empty()) {
            if (!srcdir.text.ends_with("/")) return std::format("srcdir \"{}\" of the task \"{}\" names a file, not a directory", srcdir.text, ctx.task_name);
            c.inputs.push_back(srcdir);
            // Whether it has a configure is known once it is staged: the
            // job runs autoreconf only if it has none (Executor).
            autoreconf = true;
        } else {
            std::vector<std::string> files = ctx.files_below ? ctx.files_below(srcdir.text) : std::vector<std::string>{};
            auto has = [&](const std::string& name) { return std::find(files.begin(), files.end(), below(srcdir.text, name)) != files.end(); };
            if (!has("configure") && !has("configure.ac")) {
                return std::format("the directory \"{}\" of the task \"{}\" has neither configure nor configure.ac", srcdir.text, ctx.task_name);
            }
            autoreconf = !has("configure");
            for (const auto& file : files) c.inputs.push_back(Value::Path(file));
        }
        dependencyFiles(f, c);
        // Its artifact is the configured tree (AUTOTOOLS-001 rule 4).
        c.outputs = {"build/"};
        programs(c, autoreconf);
        pkgConfigFiles(f, c);
        if (autoreconf) {
            // autoreconf and the Perl programs it runs, each run by the
            // configuration's perl toolchain (PERL-001 rule 10), through a
            // wrapper in ${tmp} that autoreconf and the others are told of
            // (AUTOCONF, AUTOM4TE, ...), as each runs the next.
            std::vector<Value> run = {arg().placeholder("host.env").v};
            for (const auto& [program, variable] : PerlPrograms()) {
                c.files.emplace_back(WrapperFile(program), std::vector<Value>{text("#!/bin/sh"), arg()
                                                                                                    .text("exec ")
                                                                                                    .placeholder(PerlPlaceholder)
                                                                                                    .text(" ")
                                                                                                    .placeholder("host." + program)
                                                                                                    .text(" \"$@\"")
                                                                                                    .v});
                if (!variable.empty()) run.push_back(arg().text(variable + "=").placeholder("tmp").text("/" + WrapperFile(program)).v);
            }
            run.push_back(arg().placeholder("tmp").text("/" + WrapperFile("autoreconf")).v);
            run.push_back(text("-fi"));
            step(c, "autoreconf", std::move(run));
        }
        // ./configure, with the rule's arguments in order, then args.
        std::vector<Value> configure = {text("./configure"), text("--prefix=/")};
        const bool cross = (!ctx.exec_os.empty() && ctx.exec_os != ctx.target_os) || (!ctx.exec_arch.empty() && ctx.exec_arch != ctx.target_arch);
        if (cross) configure.push_back(arg().text("--host=").placeholder(TargetPlaceholder).v);
        if (getBool(f, "shared")) {
            configure.push_back(text("--enable-shared"));
            configure.push_back(text("--disable-static"));
        } else {
            configure.push_back(text("--enable-static"));
            configure.push_back(text("--disable-shared"));
        }
        configure.push_back(arg().text("CC=").placeholder("toolchain.cc").v);
        configure.push_back(arg().text("CXX=").placeholder("toolchain.cxx").v);
        configure.push_back(arg().text("AR=").placeholder("toolchain.ar").v);
        // The archiver indexes archives, in deterministic mode (CXX-004).
        configure.push_back(arg().text("RANLIB=").placeholder("toolchain.ar").text(" sD").v);
        {
            arg a;
            a.text("CPPFLAGS=");
            Spaced sp;
            pathFlags(a, "-I", getList(f, "incpaths"), sp);
            configure.push_back(a.v);
        }
        configure.push_back(compileFlags("CFLAGS", getList(f, "cflags"), ctx));
        configure.push_back(compileFlags("CXXFLAGS", getList(f, "cxxflags"), ctx));
        {
            arg a;
            a.text("LDFLAGS=");
            Spaced sp;
            if (ctx.sysroot) a.text(sp.next() + "--sysroot=").placeholder("toolchain.sysroot");
            pathFlags(a, "-L", getList(f, "libdirs"), sp);
            for (const auto& l : getList(f, "ldflags")) a.text(sp.next() + l.Plain());
            configure.push_back(a.v);
        }
        configure.push_back(text(std::string("PKG_CONFIG=") + pkgconfig::JobDir + "/bin/pkg-config"));
        for (const auto& a : getList(f, "args")) configure.push_back(text(a.Plain()));
        step(c, "configure", std::move(configure));
        return c;
    }
    if (kind == "autotools.build") {
        c.inputs = getList(f, "configured");
        if (c.inputs.empty()) return std::string("autotools.build needs the configure job's build directory in configured");
        if (!srcdir.producer.empty()) c.inputs.push_back(srcdir);
        dependencyFiles(f, c);
        auto outputs = cmake::InstallOutputs(f, ctx);
        if (auto* e = std::get_if<std::string>(&outputs)) return *e;
        c.outputs = std::get<std::vector<std::string>>(outputs);
        programs(c, false);
        pkgConfigFiles(f, c);
        // With pkgconfig, its modules, which name its libraries
        // (AUTOTOOLS-001 rule 11).
        for (auto& lf : cmake::LibrariesFiles(f, {}, /*paths=*/false)) c.files.push_back(std::move(lf));
        // make on the job's CPUs (DSL-014), then make install below ${out}.
        step(c, "make", {arg().placeholder("host.make").v, arg().text("-j").placeholder("cpus").v});
        step(c, "make install", {arg().placeholder("host.make").v, text("install"), arg().text("DESTDIR=").placeholder("out").text("/install").v});
        return c;
    }
    return std::format("there is no primitive named \"{}\"", kind);
}

std::int64_t FixedTime() { return 946684800; }  // 2000-01-01T00:00:00Z

std::optional<std::string> CopyFiles(const std::string& from, const std::vector<std::string>& rels, const std::string& to) {
    for (const auto& rel : rels) {
        if (auto e = copyFile(filepath::Join(from, rel).str(), filepath::Join(to, rel).str())) return e;
    }
    return std::nullopt;
}

std::optional<std::string> CopyTree(const std::string& from, const std::string& to) {
    std::optional<std::string> failed;
    auto err = filepath::WalkDir(from, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return err;
        auto [rel, rerr] = filepath::Rel(from, p);
        if (rerr) return rerr;
        const std::string target = rel.str() == "." ? to : filepath::Join(to, rel.str()).str();
        const os::FileMode t = d->Type();
        if (d->IsDir()) {
            if (auto merr = os::MkdirAll(target, 0777)) return merr;
            return nullptr;
        }
        if (t & os::ModeSymlink) {
            auto [link, lerr] = filepath::Readlink(p);
            if (lerr) return lerr;
            (void)os::Remove(target);
            return os::Symlink(link.view(), target);
        }
        if (auto e = copyFile(std::string(p), target)) {
            failed = *e;
            return filepath::SkipAll;
        }
        return nullptr;
    });
    if (failed) return failed;
    if (err) return std::format("can't copy {} to {}: {}", from, to, errText(err));
    return std::nullopt;
}

std::optional<std::string> Settle(const std::string& dir) {
    const auto when = gopp::time::Unix(FixedTime(), 0);
    auto err = filepath::WalkDir(dir, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return err;
        if (d->Type() & os::ModeSymlink) return nullptr;
        auto [fi, ierr] = d->Info();
        if (ierr) return ierr;
        if (!(fi->Mode() & 0200)) {
            if (auto cerr = os::Chmod(p, (fi->Mode() & os::ModePerm) | 0200)) return cerr;
        }
        return os::Chtimes(p, when, when);
    });
    if (err) return std::format("can't set the modification times below {}: {}", dir, errText(err));
    return std::nullopt;
}

bool IsPlatformProbe(const std::string& path) {
    static const char* const probes[] = {"/usr/bin/uname", "/bin/uname", "/bin/arch", "/usr/bin/arch", "/usr/convex/getsysinfo",
                                         "/usr/bin/oslevel", "/bin/universe", "/usr/bin/hostinfo", "/bin/machine"};
    for (const char* p : probes) {
        if (path == p) return true;
    }
    return false;
}

std::string EncodeAdded(const std::vector<std::pair<std::string, std::string>>& added) {
    std::string text;
    for (const auto& [file, a] : added) text += file + "\t" + a + "\n";
    return text;
}

std::vector<std::string> AddedWith(const std::string& text, const std::string& file) {
    std::vector<std::string> added;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t nl = text.find('\n', at);
        if (nl == std::string::npos) nl = text.size();
        const std::string_view line(text.data() + at, nl - at);
        at = nl + 1;
        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos || line.substr(0, tab) != file) continue;
        std::string a(line.substr(tab + 1));
        if (!a.empty() && std::find(added.begin(), added.end(), a) == added.end()) added.push_back(std::move(a));
    }
    return added;
}

std::string LastLines(const std::string& text, std::size_t n) {
    if (n == 0) return {};
    std::size_t end = text.size();
    // A last line without a newline counts as a line.
    std::size_t at = end;
    if (at > 0 && text[at - 1] == '\n') --at;
    std::size_t lines = 0;
    while (at > 0) {
        std::size_t nl = text.rfind('\n', at - 1);
        ++lines;
        if (nl == std::string::npos) return text;
        if (lines == n) return text.substr(nl + 1);
        at = nl;
    }
    return text;
}

}  // namespace jolt::autotools
