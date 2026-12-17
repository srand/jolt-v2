#include "cxx/primitives.hpp"

#include "cmake/cmake.hpp"
#include "cmake/native.hpp"
#include "cxx/googletest.hpp"
#include "cxx/modules.hpp"
#include "oci/oci.hpp"
#include "download/download.hpp"
#include "golang/modules.hpp"
#include "golang/primitives.hpp"
#include "rust/crates.hpp"
#include "rust/primitives.hpp"
#include "download/git.hpp"
#include "meson/meson.hpp"
#include "autotools/autotools.hpp"
#include "patch/patch.hpp"
#include "files/files.hpp"
#include "flatbuffers/primitives.hpp"
#include "protobuf/primitives.hpp"
#include "python/pytest.hpp"
#include "zig/primitives.hpp"

#include <algorithm>
#include <format>
#include <memory>
#include <utility>

#include <gopp/path/filepath.hpp>

namespace jolt::cxx {

namespace filepath = gopp::filepath;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

CandidateHeaders::CandidateHeaders(std::vector<Value> headers) {
    if (headers.empty()) return;
    auto d = std::make_shared<Data>();
    std::vector<std::pair<std::size_t, std::size_t>> byHash;  // (hash, index into headers)
    byHash.reserve(headers.size());
    for (std::size_t k = 0; k < headers.size(); ++k) byHash.emplace_back(dsl::ValueHash{}(headers[k]), k);
    std::sort(byHash.begin(), byHash.end());
    // A header listed again: among those of one hash, one equal to a header
    // listed before it.
    std::vector<bool> repeated(headers.size(), false);
    for (std::size_t a = 0; a < byHash.size();) {
        std::size_t b = a + 1;
        while (b < byHash.size() && byHash[b].first == byHash[a].first) ++b;
        for (std::size_t i = a + 1; i < b; ++i) {
            for (std::size_t j = a; j < i && !repeated[byHash[i].second]; ++j) {
                if (!repeated[byHash[j].second] && headers[byHash[j].second] == headers[byHash[i].second]) repeated[byHash[i].second] = true;
            }
        }
        a = b;
    }
    std::vector<std::size_t> at(headers.size());  // each kept header's index in the list
    for (std::size_t k = 0; k < headers.size(); ++k) {
        if (repeated[k]) continue;
        at[k] = d->list.size();
        d->list.push_back(std::move(headers[k]));
    }
    for (const auto& [h, k] : byHash) {
        if (!repeated[k]) d->index.emplace_back(h, at[k]);
    }
    std::sort(d->index.begin(), d->index.end());
    data_ = std::move(d);
}

const std::vector<Value>& CandidateHeaders::Values() const {
    static const std::vector<Value> none;
    return data_ ? data_->list : none;
}

std::shared_ptr<const std::vector<Value>> CandidateHeaders::Shared() const {
    if (!data_) return nullptr;
    return std::shared_ptr<const std::vector<Value>>(data_, &data_->list);
}

bool CandidateHeaders::Contains(const Value& v) const {
    if (!data_) return false;
    std::size_t h = dsl::ValueHash{}(v);
    auto it = std::lower_bound(data_->index.begin(), data_->index.end(), std::pair<std::size_t, std::size_t>{h, 0});
    for (; it != data_->index.end() && it->first == h; ++it) {
        if (data_->list[it->second] == v) return true;
    }
    return false;
}

dsl::ValueList CandidateHeaders::InputsOf(const Value& source, const std::vector<Value>& own) const {
    // The compile's own candidates first, after its source: the candidate
    // headers stay one shared tail.
    std::vector<Value> head{source};
    for (const auto& c : own) {
        if (Contains(c) || std::find(head.begin(), head.end(), c) != head.end()) continue;
        head.push_back(c);
    }
    if (!data_) return dsl::ValueList(std::move(head));
    if (!Contains(source)) return dsl::ValueList(std::move(head), std::shared_ptr<const std::vector<Value>>(data_, &data_->list));
    if (head.size() > 1) {
        // A source that is a candidate header too: once, first.
        for (const auto& h : data_->list) {
            if (!(h == source)) head.push_back(h);
        }
        return head;
    }
    // A source that is a candidate header too: once, first.
    std::vector<Value> inputs{source};
    for (const auto& h : data_->list) {
        if (!(h == source)) inputs.push_back(h);
    }
    return inputs;
}

namespace {

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }
ValueType strings() { return ValueType::ListOf(str()); }
ValueType paths() { return ValueType::ListOf(path()); }

FieldDecl field(std::string name, ValueType type, std::vector<std::string> allowed = {}, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.allowed = std::move(allowed);
    d.required = required;
    return d;
}

const std::vector<FieldDecl> compileFields = {
    field("source", path(), {}, true),
    field("language", str(), {"", "c", "c++", "asm"}),  // "": by the source's extension
    field("std", str(), {"c11", "c17", "c23", "c++17", "c++20", "c++23", "c++26"}),
    field("optimize", str(), {"none", "debug", "speed", "size"}),
    field("debug_info", boolean()),
    field("warnings", str(), {"default", "all", "error"}),
    field("pic", boolean()),
    field("visibility", str(), {"default", "hidden"}),
    field("defines", strings()),
    field("incpaths", paths()),
    field("flags", strings()),
    // Files it may read besides its source, staged and counted as candidate
    // headers (CXX-004 rule 2, IDENT-002 rules 2 and 15).
    field("candidates", paths()),
};

const std::vector<FieldDecl> archiveFields = {
    field("objects", paths(), {}, true),
    field("name", str()),    // names the file; the task's name if empty (CXX-002)
    field("output", str()),  // lib<name>.a by default
};

const std::vector<FieldDecl> linkFields = {
    field("type", str(), {"executable", "shared"}),
    field("objects", paths(), {}, true),
    field("archives", paths()),
    field("shared_libs", paths()),
    field("runtime", paths()),  // what the shared libraries need at run time, for the linker to find
    field("libs", strings()),
    field("ldflags", strings()),
    field("debug_info", boolean()),
    field("name", str()),    // names the file; the task's name if empty (CXX-002, CXX-003)
    field("output", str()),  // <name>, or lib<name>.so for a shared library, by default
};

const std::vector<FieldDecl> noFields;

// An argument of plain text.
Value text(std::string s) { return Value::String(std::move(s)); }

// An argument made of a text prefix and a path, staged on the machine that
// runs the job.
Value withPath(std::string prefix, const Value& p) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    return v;
}

// An argument made of a text prefix and a placeholder, then a text suffix.
Value withPlaceholder(std::string prefix, std::string name, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}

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

// The object a compile writes: the source's path relative to the task's
// directory, with .o appended (.obj with msvc), so that sources with the same
// name in different directories don't collide (CXX-004). A generated
// source's path is relative to its producer's output directory.
std::string objectName(const Value& source, const Context& ctx) {
    std::string rel = source.text;
    if (source.producer.empty() && !ctx.task_dir.empty()) {
        auto [r, err] = filepath::Rel(ctx.task_dir, source.text);
        if (!err && r != ".." && !r.starts_with("../")) rel = r.str();
    }
    return rel + (ctx.toolchain == "msvc" ? ".obj" : ".o");
}

// The job's machine-specific directories appear in what it builds under
// fixed paths (CXX-001). The real directories stay placeholders, so the
// fingerprint doesn't change.
void prefixMaps(Command& c) {
    for (auto [name, fixed] : {std::pair{"ws", "/jolt/ws"}, std::pair{"out", "/jolt/out"}, std::pair{"deps", "/jolt/deps"},
                               std::pair{"tmp", "/jolt/tmp"}, std::pair{"home", "/jolt/home"}}) {
        c.run.push_back(withPlaceholder("-ffile-prefix-map=", name, std::string("=") + fixed));
    }
}

// What a compile command is for: an object (CXX-004), the scan result of a
// cxx.scan job, or an object of a source that provides or imports modules
// (CXX-006).
enum class Mode { compile, scan, modules };

// The checks of CXX-006 for a task with cxx.modules = true: C++20 or later,
// and a toolchain whose scanner and modules Jolt supports.
std::optional<std::string> modulesSupported(const FieldValues& f, const Context& ctx) {
    if (ctx.toolchain != "gcc" && ctx.toolchain != "clang") {
        return std::format("the task \"{}\" uses C++20 modules (cxx.modules = true), which the toolchain \"{}\" of the configuration \"{}\" doesn't "
                           "support; use gcc or clang",
                           ctx.task_name, ctx.toolchain, ctx.config_name);
    }
    std::string std = getString(f, "std");
    if (!std.starts_with("c++") || std == "c++17") {
        return std::format("the task \"{}\" uses C++20 modules (cxx.modules = true), which need cxx.std = \"c++20\" or later; its cxx.std is \"{}\"",
                           ctx.task_name, std);
    }
    return std::nullopt;
}

std::variant<Command, std::string> compile(const FieldValues& f, const Context& ctx, Mode mode = Mode::compile, const ModuleUse* use = nullptr) {
    Command c;
    const Value& source = f.at("source");
    std::string lang = getString(f, "language");
    if (lang.empty()) {
        auto l = LanguageOf(source.text);
        if (!l) return std::format("\"{}\" has no C, C++ or assembly extension; set its language", source.text);
        lang = *l;
    }
    if (mode != Mode::compile && lang != "c++") return std::format("\"{}\" isn't a C++ source; only C++ sources are scanned for modules", source.text);
    c.language = lang;
    std::string obj = objectName(source, ctx);
    std::string scanned = ScanResultName(source, ctx);
    const bool clang = ctx.toolchain == "clang";
    c.outputs.push_back(mode == Mode::scan ? scanned : obj);
    // Its candidates, which count as candidate headers (IDENT-002 rule 2),
    // after its source.
    std::vector<Value> own;
    for (const auto& v : getList(f, "candidates")) {
        if (v.kind == Value::Kind::path) own.push_back(v);
    }
    c.inputs = ctx.candidate_headers.InputsOf(source, own);

    // clang's scanner runs with the compile's command after it (CXX-006).
    if (mode == Mode::scan && clang) {
        c.run.push_back(withPlaceholder("", "toolchain.scan_deps"));
        c.run.push_back(text("-format=p1689"));
        c.run.push_back(text("-o"));
        c.run.push_back(withPlaceholder("", "out", "/" + scanned));
        c.run.push_back(text("--"));
    }
    // A module unit's BMI (CXX-006).
    std::string bmi;
    if (mode == Mode::modules && use && use->provides) {
        bmi = modules::BmiName(*use->provides, ctx.toolchain);
        c.outputs.push_back(bmi);
    }
    // The driver, and the arguments for language and std (CXX-004).
    c.run.push_back(withPlaceholder("", lang == "c" || lang == "asm" ? "toolchain.cc" : "toolchain.cxx"));
    if (ctx.sysroot) c.run.push_back(withPlaceholder("--sysroot=", "toolchain.sysroot"));  // CXX-004
    c.run.push_back(text("-x"));
    // clang compiles a module unit as c++-module (CXX-006).
    c.run.push_back(text(lang == "c" ? "c" : lang == "c++" ? (clang && !bmi.empty() ? "c++-module" : "c++") : "assembler-with-cpp"));
    std::string std = getString(f, "std");
    if (!std.empty() && lang != "asm") {
        bool cxxStd = std.starts_with("c++");
        if (cxxStd != (lang == "c++")) return std::format("std = \"{}\" doesn't apply to {} source \"{}\"", std, lang, source.text);
        c.run.push_back(text("-std=" + std));
    }
    // Then optimize, debug_info, warnings, pic and visibility.
    std::string opt = getString(f, "optimize");
    if (opt == "none") c.run.push_back(text("-O0"));
    if (opt == "debug") c.run.push_back(text("-Og"));
    if (opt == "speed") c.run.push_back(text("-O2"));
    if (opt == "size") c.run.push_back(text("-Os"));
    if (getBool(f, "debug_info")) c.run.push_back(text("-g"));
    std::string warn = getString(f, "warnings");
    if (warn == "all" || warn == "error") {
        c.run.push_back(text("-Wall"));
        c.run.push_back(text("-Wextra"));
    }
    if (warn == "error") c.run.push_back(text("-Werror"));
    if (getBool(f, "pic") && ctx.target_os == "linux") c.run.push_back(text("-fPIC"));
    if (getString(f, "visibility") == "hidden") c.run.push_back(text("-fvisibility=hidden"));
    // The defines, the incpaths, and the raw flags last, so that they can
    // override the rest.
    for (const auto& d : getList(f, "defines")) c.run.push_back(text("-D" + d.Plain()));
    for (const auto& i : getList(f, "incpaths")) c.run.push_back(withPath("-I", i));
    if (mode == Mode::scan) {
        // gcc's scanner is its preprocessor, which writes the scan result in
        // P1689 beside a dependency file it needs (CXX-006).
        if (!clang) {
            c.run.push_back(text("-fmodules-ts"));
            c.run.push_back(text("-E"));
            c.run.push_back(text("-MD"));
            c.run.push_back(text("-MF"));
            c.run.push_back(withPlaceholder("", "tmp", "/deps.d"));
            c.run.push_back(text("-MT"));
            c.run.push_back(text(obj));
            c.run.push_back(text("-fdeps-format=p1689r5"));
            c.run.push_back(withPlaceholder("-fdeps-file=", "out", "/" + scanned));
            c.run.push_back(text("-fdeps-target=" + obj));
        }
        for (const auto& fl : getList(f, "flags")) c.run.push_back(fl);
        if (clang) c.run.push_back(text("-c"));
        c.run.push_back(withPath("", source));
        c.run.push_back(text("-o"));
        // clang's scanner names the object in the scan result; gcc's
        // preprocessed output isn't kept.
        c.run.push_back(clang ? text(obj) : withPlaceholder("", "tmp", "/scan.ii"));
        return c;
    }
    // The headers it read, for IDENT-002, and the fixed paths (CXX-001).
    c.run.push_back(text("-MD"));
    c.run.push_back(text("-MF"));
    c.run.push_back(withPlaceholder("", "tmp", "/deps.d"));
    prefixMaps(c);
    if (mode == Mode::modules && use) {
        // Where its BMI goes and where those it imports are (CXX-006): gcc
        // reads both from a module mapper file, clang from its arguments.
        if (clang) {
            // A BMI holds the files it was made from, which its importers'
            // sandboxes don't have.
            if (!bmi.empty()) c.run.push_back(text("-fmodules-embed-all-files"));
            if (!bmi.empty()) c.run.push_back(withPlaceholder("-fmodule-output=", "out", "/" + bmi));
            for (const auto& i : use->imports) c.run.push_back(withPath("-fmodule-file=" + i.name + "=", i.bmi));
        } else {
            std::vector<Value> lines;
            if (!bmi.empty()) lines.push_back(withPlaceholder(*use->provides + " ", "out", "/" + bmi));
            for (const auto& i : use->imports) lines.push_back(withPath(i.name + " ", i.bmi));
            c.files.emplace_back("module.map", std::move(lines));
            c.run.push_back(text("-fmodules-ts"));
            c.run.push_back(withPlaceholder("-fmodule-mapper=", "tmp", "/module.map"));
            // The mapper's path, which is the job's own, out of the debug
            // information's producer string (CXX-001).
            c.run.push_back(text("-gno-record-gcc-switches"));
        }
    }
    for (const auto& fl : getList(f, "flags")) c.run.push_back(fl);
    c.run.push_back(text("-c"));
    c.run.push_back(withPath("", source));
    c.run.push_back(text("-o"));
    c.run.push_back(withPlaceholder("", "out", "/" + obj));
    return c;
}

// A task name in a file name, percent-encoded as in ENGINE-004 (CXX-002).
std::string encoded(const std::string& s) {
    std::string out;
    for (unsigned char ch : s) {
        if (ch == '%' || ch == '+' || ch == '=' || ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' ||
            ch == '|' || ch < 0x20) {
            out += std::format("%{:02X}", ch);
        } else {
            out += static_cast<char>(ch);
        }
    }
    return out;
}

// The name a library's or executable's files are named after.
std::string nameOf(const FieldValues& f, const Context& ctx) {
    std::string n = getString(f, "name");
    return n.empty() ? ctx.task_name : n;
}

std::variant<Command, std::string> archive(const FieldValues& f, const Context& ctx) {
    Command c;
    std::string out = getString(f, "output", "lib" + encoded(nameOf(f, ctx)) + ".a");
    c.outputs.push_back(out);
    // ar in deterministic mode: no timestamps, owners or modes (CXX-004).
    c.run.push_back(withPlaceholder("", "toolchain.ar"));
    c.run.push_back(text("rcsD"));
    c.run.push_back(withPlaceholder("", "out", "/" + out));
    for (const auto& o : getList(f, "objects")) {
        c.inputs.push_back(o);
        c.run.push_back(withPath("", o));
    }
    return c;
}

std::variant<Command, std::string> link(const FieldValues& f, const Context& ctx) {
    Command c;
    bool shared = getString(f, "type", "executable") == "shared";
    const bool windows = ctx.target_os == "windows";
    std::string ext = ctx.target_os == "macos" ? ".dylib" : windows ? ".dll" : ".so";
    std::string base = encoded(nameOf(f, ctx));
    std::string out = getString(f, "output", shared ? (windows ? base : "lib" + base) + ext : base);
    c.outputs.push_back(out);
    // On Windows a shared library is <name>.dll and its import library
    // <name>.lib, in that order (CXX-002).
    std::string implib;
    if (shared && windows) {
        implib = (out.ends_with(".dll") ? out.substr(0, out.size() - 4) : out) + ".lib";
        c.outputs.push_back(implib);
    }
    // The C++ driver if any of its objects was compiled as C++ (CXX-004).
    bool cxx = false;
    for (const auto& o : getList(f, "objects")) {
        if (ctx.object_language && ctx.object_language(o) == std::optional<std::string>("c++")) cxx = true;
    }
    c.run.push_back(withPlaceholder("", cxx ? "toolchain.cxx" : "toolchain.cc"));
    if (ctx.sysroot) c.run.push_back(withPlaceholder("--sysroot=", "toolchain.sysroot"));  // CXX-004
    if (shared) {
        c.run.push_back(text("-shared"));
        // A DLL has no soname; the linker writes its import library.
        if (windows) c.run.push_back(withPlaceholder("-Wl,--out-implib,", "out", "/" + implib));
        else c.run.push_back(text("-Wl,-soname," + out));
    }
    // Shared libraries beside it are found without any setting (CXX-003).
    c.run.push_back(text("-Wl,-rpath,$ORIGIN"));
    if (getBool(f, "debug_info")) c.run.push_back(text("-g"));
    prefixMaps(c);
    c.run.push_back(text("-o"));
    c.run.push_back(withPlaceholder("", "out", "/" + out));
    // The linker checks the libraries the shared libraries need, where they
    // are staged.
    std::vector<std::string> dirs;
    for (const auto& p : getList(f, "runtime")) {
        std::string dir = filepath::Dir(p.text).str();
        Value d = p.producer.empty() ? Value::Path(dir) : Value::Generated(p.producer, dir);
        std::string key = d.producer + "|" + d.text;
        if (std::find(dirs.begin(), dirs.end(), key) != dirs.end()) continue;
        dirs.push_back(key);
        c.run.push_back(withPath("-Wl,-rpath-link,", d));
    }
    // Objects, archives in dependency order, shared libraries, libs, and
    // ldflags last (CXX-003 rule 3, CXX-004 rule 14). With gcc and clang
    // except on macOS, the archives, shared libraries and libs are in one
    // link group, so that archives that need each other resolve whatever
    // their order; a link without any has no group.
    for (const auto& p : getList(f, "objects")) {
        c.inputs.push_back(p);
        c.run.push_back(withPath("", p));
    }
    const auto archives = getList(f, "archives"), sharedLibs = getList(f, "shared_libs"), libs = getList(f, "libs");
    const bool group = LinkGroups(ctx.toolchain, ctx.target_os) && (!archives.empty() || !sharedLibs.empty() || !libs.empty());
    if (group) c.run.push_back(text(StartGroup));
    for (const auto* list : {&archives, &sharedLibs}) {
        for (const auto& p : *list) {
            c.inputs.push_back(p);
            c.run.push_back(withPath("", p));
        }
    }
    for (const auto& l : libs) c.run.push_back(text("-l" + l.Plain()));
    if (group) c.run.push_back(text(EndGroup));
    for (const auto& p : getList(f, "runtime")) c.inputs.push_back(p);
    for (const auto& l : getList(f, "ldflags")) c.run.push_back(l);
    return c;
}

}  // namespace

bool IsPrimitive(const std::string& kind) {
    return kind == "cxx.compile" || kind == "cxx.scan" || kind == "cxx.archive" || kind == "cxx.link" || kind == "cmake" || kind == "http" || kind == "patch" || kind == "git" || kind == "tree" || kind == "archive" || golang::IsPrimitive(kind) || rust::IsPrimitive(kind) || cmake::native::IsPrimitive(kind) ||
           meson::IsPrimitive(kind) || autotools::IsPrimitive(kind) || googletest::IsPrimitive(kind) || oci::IsPrimitive(kind) || protobuf::IsPrimitive(kind) ||
           flatbuffers::IsPrimitive(kind) || python::IsPytest(kind) || zig::IsPrimitive(kind);
}

bool RunsNoCommand(const std::string& kind) {
    return kind == "http" || kind == "patch" || kind == "git" || kind == "tree" || kind == "archive" || kind == "go.modules" || kind == "go.report" || kind == "rust.crates" || kind == "rust.report" || cmake::native::IsImport(kind) ||
           kind == "googletest.report" || kind == "pytest.report" || oci::IsPrimitive(kind);
}

bool CreatesJobs(const std::string& kind) {
    return cmake::native::IsImport(kind) || kind == "cxx.scan" || kind == "googletest.list" || kind == "go.list" || kind == "rust.list" || kind == "pytest.list";
}

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "cmake") return cmake::Fields();
    if (kind == "http") return download::Fields();
    if (kind == "patch") return patch::Fields();  // PATCH-001
    if (kind == "tree") return files::TreeFields();  // FILES-001
    if (kind == "archive") return files::ArchiveFields();  // FILES-002
    if (kind == "git") return git::Fields();  // DOWNLOAD-002
    if (kind == "go.modules") return golang::ModulesFields();  // GO-003
    if (golang::IsPrimitive(kind)) return golang::Fields(kind);  // GO-001, GO-002
    if (rust::IsPrimitive(kind)) return rust::Fields(kind);      // RUST-001, RUST-002, RUST-003
    if (cmake::native::IsPrimitive(kind)) return cmake::native::Fields(kind);  // CMAKE-002
    if (meson::IsPrimitive(kind)) return meson::Fields(kind);                  // MESON-001, MESON-002
    if (autotools::IsPrimitive(kind)) return autotools::Fields(kind);          // AUTOTOOLS-001
    if (googletest::IsPrimitive(kind)) return googletest::Fields(kind);        // CXX-007, CXX-008
    if (oci::IsPrimitive(kind)) return oci::Fields(kind);                // DOCKER-002, DOCKER-003
    if (protobuf::IsPrimitive(kind)) return protobuf::Fields();          // PROTO-001, PROTO-002
    if (flatbuffers::IsPrimitive(kind)) return flatbuffers::Fields();    // FLATBUF-001
    if (python::IsPytest(kind)) return python::PytestFields(kind);       // PYTHON-002
    if (zig::IsPrimitive(kind)) return zig::Fields(kind);                 // ZIG-001, ZIG-002
    if (kind == "cxx.compile" || kind == "cxx.scan") return compileFields;  // CXX-006: the settings of its compile
    if (kind == "cxx.archive") return archiveFields;
    if (kind == "cxx.link") return linkFields;
    return noFields;
}

std::variant<Command, std::string> ModuleCompile(const FieldValues& fields, const Context& ctx, const ModuleUse& use) {
    if (auto e = modulesSupported(fields, ctx)) return *e;
    return compile(fields, ctx, Mode::modules, &use);
}

std::string ObjectName(const Value& source, const Context& ctx) { return objectName(source, ctx); }

std::string ScanResultName(const Value& source, const Context& ctx) {
    std::string obj = objectName(source, ctx);
    return obj.substr(0, obj.rfind('.')) + ".ddi";
}

std::optional<std::string> LanguageOf(const std::string& p) {
    // The extension of the file name, none for a dotfile (".c"), as
    // std::filesystem's extension().
    std::string base = filepath::Base(p).str();
    std::size_t dot = base.rfind('.');
    std::string ext = dot == std::string::npos || dot == 0 ? "" : base.substr(dot);
    if (ext == ".c") return "c";
    if (ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".c++") return "c++";
    if (ext == ".S" || ext == ".s") return "asm";
    return std::nullopt;
}

bool CandidatesCountByContent(const std::string& language, const std::string& toolchain) { return language == "asm" || toolchain == "msvc"; }

bool LinkGroups(const std::string& toolchain, const std::string& target_os) {
    return (toolchain == "gcc" || toolchain == "clang") && target_os != "macos";
}

namespace {

bool isText(const Value& v, std::string_view t) {
    return v.segments.size() == 1 && v.segments[0].kind == Segment::Kind::text && v.segments[0].text == t;
}

}  // namespace

std::optional<std::size_t> FlagsAt(const std::string& kind, std::span<const Value> run, std::size_t nflags) {
    // A compile's run ends with its flags, then -c, its source, -o and its
    // object; gcc's scan's with its flags, its source, -o and its
    // preprocessed output, clang's like a compile's (compile).
    if (kind != "cxx.compile" && kind != "cxx.scan") return std::nullopt;
    if (run.size() < 4 || !isText(run[run.size() - 2], "-o")) return std::nullopt;
    const bool clangScan = kind == "cxx.scan" && !run[0].segments.empty() && run[0].segments[0].kind == Segment::Kind::placeholder &&
                           run[0].segments[0].text == "toolchain.scan_deps";
    const std::size_t tail = kind == "cxx.compile" || clangScan ? 4 : 3;
    if (tail == 4 && !isText(run[run.size() - 4], "-c")) return std::nullopt;
    if (run.size() < tail + nflags) return std::nullopt;
    return run.size() - tail - nflags;
}

std::optional<LibsAt> LinkLibsAt(std::span<const Value> run, std::size_t nldflags) {
    if (run.size() < nldflags) return std::nullopt;
    const std::size_t at = run.size() - nldflags;
    if (at > 0 && isText(run[at - 1], EndGroup)) return LibsAt{at - 1, true};
    return LibsAt{at, false};
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& fields, const Context& ctx) {
    if (kind == "cmake") return cmake::Translate(fields, ctx);  // CMAKE-001
    if (cmake::native::IsPrimitive(kind)) return cmake::native::Translate(kind, fields, ctx);  // CMAKE-002
    if (meson::IsPrimitive(kind)) return meson::Translate(kind, fields, ctx);                  // MESON-001, MESON-002
    if (autotools::IsPrimitive(kind)) return autotools::Translate(kind, fields, ctx);          // AUTOTOOLS-001
    if (googletest::IsPrimitive(kind)) return googletest::Translate(kind, fields, ctx);        // CXX-007, CXX-008
    if (oci::IsPrimitive(kind)) return oci::Translate(kind, fields, ctx);                // DOCKER-002, DOCKER-003
    if (protobuf::IsPrimitive(kind)) return protobuf::Translate(fields, ctx);            // PROTO-001, PROTO-002
    if (flatbuffers::IsPrimitive(kind)) return flatbuffers::Translate(fields, ctx);      // FLATBUF-001
    if (python::IsPytest(kind)) return python::TranslatePytest(kind, fields, ctx);       // PYTHON-002
    if (kind == "http") {
        // Executes no command: Jolt sends the request (DOWNLOAD-001).
        auto j = download::Check(fields, ctx.task_name);
        if (auto* e = std::get_if<download::FieldError>(&j)) return e->message;
        Command c;
        c.outputs = download::Outputs(std::get<download::Job>(j));
        return c;
    }
    if (kind == "patch") {
        // Executes no command: Jolt copies dir and applies the patches
        // (PATCH-001). Its inputs are the patch files and dir: a directory
        // of another job's output, or the files and links below a
        // workspace directory.
        auto j = patch::Check(fields, ctx.task_name);
        if (auto* e = std::get_if<patch::FieldError>(&j)) return e->message;
        const patch::Job& pj = std::get<patch::Job>(j);
        Command c;
        c.inputs = pj.patches;
        if (!pj.dir.producer.empty()) {
            c.inputs.push_back(pj.dir);
        } else if (const auto& below = ctx.entries_below ? ctx.entries_below : ctx.files_below) {
            for (const auto& f : below(pj.dir.text.empty() ? std::string(".") : pj.dir.text)) c.inputs.push_back(Value::Path(f));
        }
        c.outputs = patch::Outputs();
        return c;
    }
    if (kind == "tree") {
        // Executes no command: Jolt lays out the tree (FILES-001). Its
        // inputs are its sources: a path of another job's output, which it
        // waits for, a workspace file, or the files and links below a
        // workspace directory.
        auto j = files::CheckTree(fields, ctx.task_name);
        if (auto* e = std::get_if<files::FieldError>(&j)) return e->message;
        Command c;
        const auto& below = ctx.entries_below ? ctx.entries_below : ctx.files_below;
        for (const auto& e : std::get<files::TreeJob>(j).entries) {
            std::vector<std::string> inside;
            if (e.source.producer.empty() && below) inside = below(e.source.text.empty() ? std::string(".") : e.source.text);
            if (inside.empty()) c.inputs.push_back(e.source);
            for (const auto& f : inside) c.inputs.push_back(Value::Path(f));
        }
        c.outputs = files::TreeOutputs();
        return c;
    }
    if (kind == "archive") {
        // Executes no command: Jolt packs dir (FILES-002). Its inputs are
        // dir: a directory of another job's output, or the files and links
        // below a workspace directory.
        auto j = files::CheckArchive(fields, ctx.task_name);
        if (auto* e = std::get_if<files::FieldError>(&j)) return e->message;
        const files::ArchiveJob& aj = std::get<files::ArchiveJob>(j);
        Command c;
        if (!aj.dir.producer.empty()) {
            c.inputs.push_back(aj.dir);
        } else if (const auto& below = ctx.entries_below ? ctx.entries_below : ctx.files_below) {
            for (const auto& f : below(aj.dir.text.empty() ? std::string(".") : aj.dir.text)) c.inputs.push_back(Value::Path(f));
        }
        c.outputs = files::ArchiveOutputs(aj);
        return c;
    }
    if (kind == "git") {
        // Executes no command of the recipe: Jolt runs git (DOWNLOAD-002).
        auto j = git::Check(fields, ctx.task_name);
        if (auto* e = std::get_if<git::FieldError>(&j)) return e->message;
        Command c;
        c.outputs = git::Outputs(std::get<git::Job>(j));
        return c;
    }
    if (kind == "go.modules") {
        // Executes no command: Jolt fetches the modules go.sum lists
        // (GO-003). Its inputs are go.mod and go.sum.
        auto j = golang::CheckModules(fields, ctx.task_name);
        if (auto* e = std::get_if<golang::FieldError>(&j)) return e->message;
        Command c;
        for (const auto& p : golang::ModulesInputs(std::get<golang::ModulesJob>(j))) c.inputs.push_back(Value::Path(p));
        c.outputs = golang::ModulesOutputs();
        return c;
    }
    if (golang::IsPrimitive(kind)) return golang::Translate(kind, fields, ctx);  // GO-001, GO-002
    if (kind == "rust.crates") {
        // Executes no command: Jolt fetches the crates Cargo.lock locks
        // (RUST-003). Its input is Cargo.lock.
        auto j = rust::CheckCrates(fields, ctx.task_name);
        if (auto* e = std::get_if<rust::FieldError>(&j)) return e->message;
        Command c;
        c.inputs.push_back(Value::Path(rust::CratesInput(std::get<rust::CratesJob>(j))));
        c.outputs = rust::CratesOutputs();
        return c;
    }
    if (rust::IsPrimitive(kind)) return rust::Translate(kind, fields, ctx);  // RUST-001, RUST-002
    if (zig::IsPrimitive(kind)) return zig::Translate(kind, fields, ctx);    // ZIG-001, ZIG-002
    if (kind == "cxx.scan") {
        if (auto e = modulesSupported(fields, ctx)) return *e;  // CXX-006
        return compile(fields, ctx, Mode::scan);
    }
    if (ctx.toolchain != "gcc" && ctx.toolchain != "clang") {
        return std::format("{} with the {} toolchain isn't implemented yet", kind, ctx.toolchain);
    }
    if (kind == "cxx.compile") return compile(fields, ctx);
    if (kind == "cxx.archive") return archive(fields, ctx);
    if (kind == "cxx.link") return link(fields, ctx);
    return std::format("there is no primitive named \"{}\"", kind);
}

}  // namespace jolt::cxx
