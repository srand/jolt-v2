#include "cxx/primitives.hpp"
#include "cxx/check.hpp"
#include "cxx/fields.hpp"
#include "files/paths.hpp"

#include "cmake/cmake.hpp"
#include "cmake/native.hpp"
#include "cmake/template.hpp"
#include "cmake/testrun.hpp"
#include "coverage/helper.hpp"
#include "cxx/config.hpp"
#include "cxx/embed.hpp"
#include "cxx/googletest.hpp"
#include "cxx/modules.hpp"
#include "cxx/resources.hpp"
#include "docs/docs.hpp"
#include "oci/oci.hpp"
#include "download/download.hpp"
#include "publish/github.hpp"
#include "publish/put.hpp"
#include "sbom/sbom.hpp"
#include "k8s/k8s.hpp"
#include "golang/modules.hpp"
#include "golang/primitives.hpp"
#include "rust/crates.hpp"
#include "rust/primitives.hpp"
#include "download/git.hpp"
#include "meson/meson.hpp"
#include "ninja/ninja.hpp"
#include "autotools/autotools.hpp"
#include "patch/patch.hpp"
#include "files/files.hpp"
#include "flatbuffers/primitives.hpp"
#include "protobuf/primitives.hpp"
#include "python/pytest.hpp"
#include "zig/primitives.hpp"
#include "dotnet/primitives.hpp"
#include "java/primitives.hpp"
#include "node/primitives.hpp"
#include "lint/lint.hpp"

#include <algorithm>
#include <format>
#include <memory>
#include <set>
#include <utility>

#include <gopp/path/filepath.hpp>

namespace jolt::cxx {

using namespace rulefields;  // cxx/fields.hpp
using rulefields::paths;       // not the namespace jolt::paths

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

std::string RunPath(const std::string& os, bool executable) {
    const std::string origin = os == "macos" ? "@loader_path" : "$ORIGIN";
    return "-Wl,-rpath," + origin + (executable ? "/../lib" : "");
}

using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

// The upper half of a value's hash, which a sorted list of hashes keeps
// the order of.
std::uint32_t upperHalf(std::size_t h) { return static_cast<std::uint32_t>(static_cast<std::uint64_t>(h) >> 32); }

}  // namespace

CandidateHeaders::CandidateHeaders(dsl::CowVector<Value> listed) {
    if (listed.empty()) return;
    auto d = std::make_shared<Data>();
    // Every header's hash, read where the list holds the header: a list
    // in runs isn't made for it.
    std::vector<std::size_t> hashes;
    hashes.reserve(listed.size());
    dsl::ForEachRun(listed, [&](std::span<const Value> run) {
        for (const Value& h : run) hashes.push_back(dsl::ValueHash{}(h));
    });
    std::vector<std::size_t> sorted = hashes;
    std::sort(sorted.begin(), sorted.end());
    if (std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end()) {
        // No two headers with one hash, so none listed again, which is the
        // usual case: the list as it is, and no value is copied.
        d->hashes.reserve(sorted.size());
        for (std::size_t h : sorted) d->hashes.push_back(upperHalf(h));
        d->list = std::move(listed);
        data_ = std::move(d);
        return;
    }
    // A header listed again: among those of one hash, one equal to a header
    // listed before it.
    const std::vector<Value>& headers = listed.Get();
    std::vector<std::pair<std::size_t, std::size_t>> byHash;  // (hash, index into headers)
    byHash.reserve(headers.size());
    for (std::size_t k = 0; k < headers.size(); ++k) byHash.emplace_back(hashes[k], k);
    std::sort(byHash.begin(), byHash.end());
    std::vector<bool> repeated(headers.size(), false);
    std::size_t repeats = 0;
    for (std::size_t a = 0; a < byHash.size();) {
        std::size_t b = a + 1;
        while (b < byHash.size() && byHash[b].first == byHash[a].first) ++b;
        for (std::size_t i = a + 1; i < b; ++i) {
            for (std::size_t j = a; j < i; ++j) {
                if (repeated[byHash[j].second]) continue;
                if (!(headers[byHash[j].second] == headers[byHash[i].second])) continue;
                repeated[byHash[i].second] = true;
                ++repeats;
                break;
            }
        }
        a = b;
    }
    d->hashes.reserve(headers.size() - repeats);
    for (const auto& [h, k] : byHash) {
        if (!repeated[k]) d->hashes.push_back(upperHalf(h));
    }
    if (repeats == 0) {
        d->list = std::move(listed);
        data_ = std::move(d);
        return;
    }
    std::vector<Value> list;
    list.reserve(headers.size() - repeats);
    for (std::size_t k = 0; k < headers.size(); ++k) {
        if (!repeated[k]) list.push_back(headers[k]);
    }
    d->list = dsl::CowVector<Value>(std::move(list));
    data_ = std::move(d);
}

const std::vector<Value>& CandidateHeaders::Values() const {
    static const std::vector<Value> none;
    return data_ ? data_->list.Get() : none;
}

const dsl::CowVector<Value>& CandidateHeaders::List() const {
    static const dsl::CowVector<Value> none;
    return data_ ? data_->list : none;
}

std::shared_ptr<const std::vector<Value>> CandidateHeaders::Shared() const { return data_ ? data_->list.Share() : nullptr; }

bool CandidateHeaders::Contains(const Value& v) const {
    if (!data_) return false;
    // Not among the hashes: not in the list, which is the answer for a
    // source that is no header. One that is among them is looked for.
    if (!std::binary_search(data_->hashes.begin(), data_->hashes.end(), upperHalf(dsl::ValueHash{}(v)))) return false;
    bool found = false;
    dsl::ForEachRun(data_->list, [&](std::span<const Value> run) {
        if (!found) found = std::find(run.begin(), run.end(), v) != run.end();
    });
    return found;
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
    if (!Contains(source)) return dsl::ValueList(std::move(head), data_->list);
    // A source that is a candidate header too: once, first.
    head.reserve(head.size() + data_->list.size());
    dsl::ForEachRun(data_->list, [&](std::span<const Value> run) {
        for (const auto& h : run) {
            if (!(h == source)) head.push_back(h);
        }
    });
    return head;
}

namespace {

const std::vector<FieldDecl> compileFields = {
    field("source", path(), {}, true),
    field("language", str(), {"", "c", "c++", "asm"}),  // "": by the source's extension
    field("std", str(), {"c11", "c17", "c23", "c++17", "c++20", "c++23", "c++26"}),
    field("optimize", ValueType::EnumOf({"off", "debug", "speed", "size"})),
    field("debug_info", boolean()),
    // With debug_info, "lines" keeps only functions and line tables
    // (CXX-018 rule 2); msvc has no such mode and gives full information.
    field("debug_level", ValueType::EnumOf({"full", "lines"})),
    field("warnings", ValueType::EnumOf({"default", "all", "error", "strict"})),
    // The sanitizers it is built with (CXX-011).
    field("sanitizers", strings()),
    field("pic", boolean()),
    field("visibility", ValueType::EnumOf({"default", "hidden"})),
    field("defines", strings()),
    field("incpaths", paths()),
    field("flags", strings()),
    // Files it may read besides its source, staged and counted as candidate
    // headers (CXX-004 rule 2, IDENT-002 rules 2 and 15).
    field("candidates", paths()),
    // Instrumented for coverage (COVERAGE-001 rule 2).
    field("coverage", boolean()),
    // Link-time optimization, hardening and frame pointers (CXX-013);
    // executable says that its source is an executable's, which hardening
    // compiles position-independent with -fPIE rather than -fPIC.
    field("lto", boolean()),
    field("hardening", boolean()),
    field("frame_pointers", boolean()),
    field("executable", boolean()),
    // The header it force-includes, and whether it uses the precompiled
    // header of the rule's cxx.pch job of its language, which then gives it
    // the field precompiled (CXX-016 rules 3 and 5).
    field("pch", ValueType::Optional(path())),
    field("pch_use", boolean()),
};

const std::vector<FieldDecl> archiveFields = {
    field("objects", paths(), {}, true),
    field("name", str()),    // names the file; the task's name if empty (CXX-002)
    field("output", str()),  // lib<name>.a by default
    // Its objects are LTO objects: the archiver that knows them (CXX-013
    // rule 3).
    field("lto", boolean()),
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
    field("sanitizers", strings()),  // CXX-011
    field("name", str()),    // names the file; the task's name if empty (CXX-002, CXX-003)
    field("output", str()),  // <name>, or lib<name>.so for a shared library, by default
    // Links the coverage runtime (COVERAGE-001 rule 2).
    field("coverage", boolean()),
    // Link-time optimization and hardening (CXX-013 rules 2 to 5).
    field("lto", boolean()),
    field("hardening", boolean()),
    // Splits the debug information into the debug artifact, compressed
    // (CXX-015).
    field("split_debug", boolean()),
    field("compress_debug", boolean()),
    // The program embeds the manifest of cxx.manifest: the link writes
    // and embeds none of its own (CXX-017 rule 8).
    field("manifest", boolean()),
};

// cxx.tidy (CXX-010): what a compile of its source gets from CXX-004 for
// clang (rule 3), and the checks given after those of the .clang-tidy
// files (rule 4).
const std::vector<FieldDecl> tidyFields = {
    field("source", path(), {}, true),
    field("language", str(), {"", "c", "c++", "asm"}),  // "": by the source's extension
    field("std", str(), {"c11", "c17", "c23", "c++17", "c++20", "c++23", "c++26"}),
    field("defines", strings()),
    field("incpaths", paths()),
    field("flags", strings()),
    field("candidates", paths()),
    field("checks", strings()),
    // The header it force-includes, never a precompiled header (CXX-016
    // rule 16).
    field("pch", ValueType::Optional(path())),
};

// coverage.report (COVERAGE-001 rules 9 to 11): the coverage data it
// merges, the test jobs' data files or the data/ directories of coverage
// artifacts, the sources its pages show, and the patterns of the files it
// doesn't list.
const std::vector<FieldDecl> coverageReportFields = {
    field("data", paths(), {}, true),
    field("sources", paths()),
    field("exclude", strings()),
};

const std::vector<FieldDecl> noFields;

// An argument made of a text prefix and a placeholder, then a text suffix.
Value withPlaceholder(std::string prefix, std::string name, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}

std::string getString(const FieldValues& f, const std::string& name, std::string fallback = {}) {
    const Value* v = get(f, name);
    return v ? v->Plain() : fallback;
}

// The sanitizers a compile or link is built with (CXX-011), in order.
std::vector<std::string> sanitizersOf(const FieldValues& f) {
    std::vector<std::string> out;
    for (const auto& v : getList(f, "sanitizers")) out.push_back(v.Plain());
    return out;
}

// The arguments of lto, hardening and frame_pointers for a compile of a
// source of lang (CXX-013 rules 2 to 7), which come after those of
// pic, visibility and the sanitizers, and before the defines (CXX-004 rule
// 11).
std::vector<std::string> optionCompileFlags(const FieldValues& f, const Context& ctx, const std::string& lang) {
    std::vector<std::string> out;
    const bool msvc = ctx.toolchain == "msvc", clang = ctx.toolchain == "clang";
    if (getBool(f, "lto")) out.push_back(msvc ? "/GL" : clang ? "-flto=thin" : "-flto=auto");
    if (getBool(f, "hardening")) {
        if (msvc) {
            out.insert(out.end(), {"/GS", "/guard:cf"});
        } else {
            out.push_back("-fstack-protector-strong");
            // _FORTIFY_SOURCE needs optimization.
            const std::string opt = getString(f, "optimize");
            if (!opt.empty() && opt != "off") out.insert(out.end(), {"-U_FORTIFY_SOURCE", "-D_FORTIFY_SOURCE=3"});
            if (lang == "c++") {
                out.push_back("-D_GLIBCXX_ASSERTIONS");
                if (clang) out.push_back("-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST");
            }
            if (ctx.target_arch == "amd64") out.push_back("-fcf-protection=full");
            if (ctx.target_arch == "arm64" && ctx.target_os == "linux") out.push_back("-mbranch-protection=standard");
            // Position-independent on Linux: an executable's sources -fPIE,
            // a static library's -fPIC; a shared library's already are.
            if (ctx.target_os == "linux" && !getBool(f, "pic")) out.push_back(getBool(f, "executable") ? "-fPIE" : "-fPIC");
        }
    }
    if (getBool(f, "frame_pointers") && !msvc) {
        // Once, if the sanitizers already keep them (CXX-011 rule 2).
        if (sanitizersOf(f).empty()) out.push_back("-fno-omit-frame-pointer");
        if (ctx.target_arch == "amd64" || ctx.target_arch == "arm64") out.push_back("-mno-omit-leaf-frame-pointer");
    }
    return out;
}

// The arguments of lto and hardening for a link (CXX-013 rules 2, 4 and
// 5), which come after its libs and before its ldflags (CXX-004 rule 14).
// lto is set for a link that links an archive built with LTO too (rule 3).
std::vector<std::string> optionLinkFlags(const FieldValues& f, const Context& ctx) {
    std::vector<std::string> out;
    const bool msvc = ctx.toolchain == "msvc", clang = ctx.toolchain == "clang";
    const bool shared = getString(f, "type", "executable") == "shared";
    if (getBool(f, "lto")) {
        if (msvc) {
            out.push_back("/LTCG");
        } else if (clang) {
            out.push_back("-flto=thin");
            if (ctx.target_os == "linux" || ctx.target_os == "windows") out.push_back("-fuse-ld=lld");
        } else {
            out.push_back("-flto=auto");
            // In one piece there: to compile several, GCC looks for make,
            // which no job may run (the machine's /usr/bin/make is Apple's
            // stand-in), and an audit would report it.
            if (ctx.target_os == "macos") out.push_back("-flto-partition=none");
        }
    }
    if (getBool(f, "hardening")) {
        if (msvc) {
            out.insert(out.end(), {"/guard:cf", "/DYNAMICBASE", "/HIGHENTROPYVA"});
            if (ctx.target_arch == "amd64") out.push_back("/CETCOMPAT");
        } else if (ctx.target_os == "linux") {
            if (!shared) out.push_back("-pie");
            out.push_back("-Wl,-z,relro,-z,now");
        }
    }
    return out;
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
// cxx.scan job, an object of a source that provides or imports modules
// (CXX-006), or the precompiled header of a cxx.pch job (CXX-016).
enum class Mode { compile, scan, modules, pch };

// The header a compile force-includes (CXX-016 rule 3), if it has one.
const Value* pchHeader(const FieldValues& f) {
    const Value* h = get(f, "pch");
    return h && h->kind == Value::Kind::path ? h : nullptr;
}

// The precompiled header a compile uses (CXX-016 rule 5), if it uses one.
const Value* precompiled(const FieldValues& f) {
    const Value* p = get(f, PrecompiledField);
    return p && p->kind == Value::Kind::path ? p : nullptr;
}

// The candidates of a compile: its candidates field, then the header it
// force-includes, which the compiler reads (or, with clang, checks that
// its precompiled header was made from) like a header it includes
// (CXX-016 rules 3 and 11, IDENT-002).
std::vector<Value> ownCandidates(const FieldValues& f) {
    std::vector<Value> own;
    for (const auto& v : getList(f, "candidates")) {
        if (v.kind == Value::Kind::path) own.push_back(v);
    }
    if (const Value* h = pchHeader(f)) {
        if (std::find(own.begin(), own.end(), *h) == own.end()) own.push_back(*h);
    }
    return own;
}

// A gcc or clang compile's force-include and precompiled header options,
// after its incpaths (CXX-016 rules 3, 6, 7 and 9): -include <header>,
// or, with the precompiled header, gcc's -include <its .gch without .gch>
// -Winvalid-pch, or clang's -include-pch <its .pch>.
void pchOptions(Command& c, const FieldValues& f, const Context& ctx) {
    const Value* h = pchHeader(f);
    if (!h) return;
    const Value* p = precompiled(f);
    if (p && ctx.toolchain == "clang") {
        c.run.push_back(text("-include-pch"));
        c.run.push_back(withPath("", *p));
        return;
    }
    c.run.push_back(text("-include"));
    if (!p) {
        c.run.push_back(withPath("", *h));
        return;
    }
    Value stem = withPath("", *p);
    stem.segments.push_back(Segment{Segment::Kind::placeholder, GchStemPlaceholder});
    c.run.push_back(std::move(stem));
    c.run.push_back(text("-Winvalid-pch"));
}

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
    if ((mode == Mode::scan || mode == Mode::modules) && lang != "c++") {
        return std::format("\"{}\" isn't a C++ source; only C++ sources are scanned for modules", source.text);
    }
    // A precompiled header is of a C or C++ header (CXX-016 rule 4).
    if (mode == Mode::pch && lang != "c" && lang != "c++") return std::format("the precompiled header \"{}\" is compiled as C or C++, not {}", source.text, lang);
    c.language = lang;
    std::string obj = mode == Mode::pch ? PchName(source.text, lang, ctx.toolchain) : objectName(source, ctx);
    std::string scanned = ScanResultName(source, ctx);
    const bool clang = ctx.toolchain == "clang";
    c.outputs.push_back(mode == Mode::scan ? scanned : obj);
    // Its candidates, which count as candidate headers (IDENT-002 rule 2),
    // after its source.
    c.inputs = ctx.candidate_headers.InputsOf(source, mode == Mode::pch ? getList(f, "candidates") : ownCandidates(f));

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
    // clang compiles a module unit as c++-module (CXX-006), and a header
    // is precompiled as c-header or c++-header, by clang without a
    // timestamp (CXX-016 rules 6 and 7).
    if (mode == Mode::pch) {
        c.run.push_back(text(lang == "c" ? "c-header" : "c++-header"));
        if (clang) {
            c.run.push_back(text("-Xclang"));
            c.run.push_back(text("-fno-pch-timestamp"));
        }
    } else {
        c.run.push_back(text(lang == "c" ? "c" : lang == "c++" ? (clang && !bmi.empty() ? "c++-module" : "c++") : "assembler-with-cpp"));
    }
    std::string std = getString(f, "std");
    if (!std.empty() && lang != "asm") {
        bool cxxStd = std.starts_with("c++");
        if (cxxStd != (lang == "c++")) return std::format("std = \"{}\" doesn't apply to {} source \"{}\"", std, lang, source.text);
        c.run.push_back(text("-std=" + std));
    }
    // Then optimize, debug_info, warnings, pic and visibility.
    std::string opt = getString(f, "optimize");
    if (opt == "off") c.run.push_back(text("-O0"));
    if (opt == "debug") c.run.push_back(text("-Og"));
    if (opt == "speed") c.run.push_back(text("-O2"));
    if (opt == "size") c.run.push_back(text("-Os"));
    // Line tables only: -g1 with gcc, -gline-tables-only with clang
    // (CXX-018 rule 2).
    if (getBool(f, "debug_info")) c.run.push_back(text(getString(f, "debug_level") != "lines" ? "-g" : clang ? "-gline-tables-only" : "-g1"));
    for (const auto& w : WarningFlags(ctx.toolchain, getString(f, "warnings"), lang)) c.run.push_back(text(w));
    if (getBool(f, "pic") && ctx.target_os == "linux") c.run.push_back(text("-fPIC"));
    if (getString(f, "visibility") == "hidden") c.run.push_back(text("-fvisibility=hidden"));
    for (const auto& a : SanitizerCompileFlags(ctx.toolchain, sanitizersOf(f))) c.run.push_back(text(a));
    for (const auto& a : optionCompileFlags(f, ctx, lang)) c.run.push_back(text(a));  // CXX-013
    // The defines, the incpaths, and the raw flags last, so that they can
    // override the rest.
    for (const auto& d : getList(f, "defines")) c.run.push_back(text("-D" + d.Plain()));
    for (const auto& i : getList(f, "incpaths")) c.run.push_back(withPath("-I", i));
    // The force-include and precompiled header, before the flags (CXX-016
    // rule 9).
    if (mode == Mode::compile) pchOptions(c, f, ctx);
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
    // Apple's assembler records its working directory beside what gcc maps.
    // The same for every task, as a task that another workspace includes
    // has another directory there and the same fingerprints (DSL-022).
    if (!clang && ctx.target_os == "macos") c.run.push_back(text("-Wa,-fdebug-compilation-dir=/jolt/ws"));
    // Instrumented for coverage (COVERAGE-001 rules 2 and 3): with gcc,
    // its notes file beside the object, and the data file the object names
    // at a fixed path that tells the task and the object apart, which the
    // test job's program writes below its own output directory; with a
    // fixed random seed, so that the notes file is the same on every
    // machine (CXX-001).
    if (getBool(f, "coverage")) {
        if (clang) {
            c.run.push_back(text("-fprofile-instr-generate"));
            c.run.push_back(text("-fcoverage-mapping"));
        } else if (mode == Mode::pch) {
            // A header has no object, notes file or data file of its own
            // (CXX-016 rule 4).
            c.run.push_back(text("--coverage"));
        } else {
            const std::string stem = obj.substr(0, obj.size() - 2);
            c.outputs.push_back(stem + ".gcno");
            c.run.push_back(text("--coverage"));
            c.run.push_back(text("-frandom-seed=" + obj));
            c.run.push_back(withPlaceholder("-fprofile-note=", "out", "/" + stem + ".gcno"));
            c.run.push_back(text("-dumpbase"));
            c.run.push_back(text(std::string(coverage::DataDir) + "/" + coverage::TaskKey(ctx.task_name) + "/" + stem));
        }
    }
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

// A cxx.tidy job (CXX-010): clang-tidy on its source, with the arguments
// of a clang compile of it after "--" (rule 3): the toolchain's target,
// -nostdlibinc and its system include directories, which the machine that
// runs it substitutes, its sysroot, language, std, defines, incpaths and
// flags, and a dependency file of the headers it read, which it reads as
// a compile does (IDENT-002, rule 8). Its inputs are its source, its own
// candidates and the task's candidate headers, as a compile's, and the
// .clang-tidy files that apply (rule 4); its output the empty file Jolt
// writes when it reports no diagnostic (rule 7). The files it reports are
// those of its source's workspace (rule 5), and every diagnostic fails it
// (rule 6), which the machine that runs it decides from its output.
std::variant<Command, std::string> tidy(const FieldValues& f, const Context& ctx) {
    if (ctx.toolchain != "gcc" && ctx.toolchain != "clang") {
        return std::format("the task \"{}\" uses rule.cxx.tidy, which runs clang-tidy, but the toolchain of the configuration \"{}\" is {}",
                           ctx.task_name, ctx.config_name, ctx.toolchain);
    }
    Command c;
    const Value& source = f.at("source");
    std::string lang = getString(f, "language");
    if (lang.empty()) {
        auto l = LanguageOf(source.text);
        if (!l) return std::format("\"{}\" has no C or C++ extension; set its language", source.text);
        lang = *l;
    }
    if (lang == "asm") return std::format("\"{}\" is an assembly source, which clang-tidy doesn't check", source.text);
    c.language = lang;
    c.outputs.push_back(TidyOutputName(source, ctx));
    std::vector<Value> own;
    for (const auto& v : getList(f, "candidates")) {
        if (v.kind == Value::Kind::path) own.push_back(v);
    }
    // The .clang-tidy files, after its own candidates: they count by
    // content, and are staged, as its source is.
    for (const auto& cfg : TidyConfigFiles(source.text, ctx.workspace_dir, ctx.read_file)) own.push_back(Value::Path(cfg));
    // The header it force-includes, read as a header it includes (CXX-016
    // rule 16).
    const Value* forced = pchHeader(f);
    if (forced && std::find(own.begin(), own.end(), *forced) == own.end()) own.push_back(*forced);
    c.inputs = ctx.candidate_headers.InputsOf(source, own);

    c.run.push_back(withPlaceholder("", TidyPlaceholder));
    c.run.push_back(text("--quiet"));
    c.run.push_back(withPlaceholder("", TidyHeadersPlaceholder));
    // cxx.checks after the files' Checks (rule 4).
    std::string checks;
    for (const auto& v : getList(f, "checks")) checks += (checks.empty() ? "" : ",") + v.Plain();
    if (!checks.empty()) c.run.push_back(text("--checks=" + checks));
    c.run.push_back(withPath("", source));
    c.run.push_back(text("--"));
    c.run.push_back(withPlaceholder("", TidySystemPlaceholder));
    if (ctx.sysroot) c.run.push_back(withPlaceholder("--sysroot=", "toolchain.sysroot"));
    c.run.push_back(text("-x"));
    c.run.push_back(text(lang == "c" ? "c" : "c++"));
    std::string std = getString(f, "std");
    if (!std.empty()) {
        bool cxxStd = std.starts_with("c++");
        if (cxxStd != (lang == "c++")) return std::format("std = \"{}\" doesn't apply to {} source \"{}\"", std, lang, source.text);
        c.run.push_back(text("-std=" + std));
    }
    for (const auto& d : getList(f, "defines")) c.run.push_back(text("-D" + d.Plain()));
    for (const auto& i : getList(f, "incpaths")) c.run.push_back(withPath("-I", i));
    if (forced) {
        c.run.push_back(text("-include"));
        c.run.push_back(withPath("", *forced));
    }
    for (const auto& fl : getList(f, "flags")) c.run.push_back(fl);
    // The headers it read, as a compile's (IDENT-002): clang-tidy drops
    // -MD and -MF, but not the preprocessor's own option.
    c.run.push_back(withPlaceholder("-Wp,-MD,", "tmp", "/deps.d"));
    return c;
}

// The fixed path of a job's directory (CXX-001 rule 2): under J:\ on a
// Windows machine.
std::string fixedPath(const std::string& name, const Context& ctx) {
    if (ctx.exec_os == "windows") return "J:\\" + name;
    return "/jolt/" + name;
}

// msvc's prefix maps (CXX-001 rule 3): /pathmap:, or the option the
// placeholder stands for on the machine that runs the job.
void msvcPrefixMaps(Command& c, const Context& ctx, const char* placeholder) {
    for (const char* name : {"ws", "out", "deps", "tmp", "home"}) {
        Value v = Value::String("");
        v.segments.push_back(Segment{Segment::Kind::placeholder, placeholder});
        v.segments.push_back(Segment{Segment::Kind::placeholder, name});
        v.segments.push_back(Segment{Segment::Kind::text, "=" + fixedPath(name, ctx)});
        c.run.push_back(std::move(v));
    }
}

// An msvc compile (CXX-004): cl.exe with /TC or /TP, and the toolchain's
// include directories on its command line (rule 10). With pch, a cxx.pch
// job's (CXX-016 rule 8): an otherwise empty source of its own, which it
// writes in its ${tmp}, compiled with /Yc and /FI naming its source, the
// header, into the precompiled header and its object.
std::variant<Command, std::string> msvcCompile(const FieldValues& f, const Context& ctx, bool pch = false) {
    Command c;
    const Value& source = f.at("source");
    std::string lang = getString(f, "language");
    if (lang.empty()) {
        auto l = LanguageOf(source.text);
        if (!l) return std::format("\"{}\" has no C, C++ or assembly extension; set its language", source.text);
        lang = *l;
    }
    // CXX-002 rule 3.
    if (lang == "asm") return std::format("\"{}\" is an assembly source, which the msvc toolchain doesn't compile", source.text);
    c.language = lang;
    const std::string pchFile = pch ? PchName(source.text, lang, ctx.toolchain) : std::string();
    std::string obj = pch ? pchFile + ".obj" : objectName(source, ctx);
    const std::string stub = lang == "c" ? "pch.c" : "pch.cpp";
    if (pch) c.outputs.push_back(pchFile);
    c.outputs.push_back(obj);
    c.inputs = ctx.candidate_headers.InputsOf(source, pch ? getList(f, "candidates") : ownCandidates(f));
    if (pch) c.files.emplace_back(stub, std::vector<Value>{});
    c.run.push_back(withPlaceholder("", MsvcCl));
    c.run.push_back(text("/nologo"));
    c.run.push_back(text(lang == "c" ? "/TC" : "/TP"));
    std::string std = getString(f, "std");
    if (!std.empty()) {
        bool cxxStd = std.starts_with("c++");
        if (cxxStd != (lang == "c++")) return std::format("std = \"{}\" doesn't apply to {} source \"{}\"", std, lang, source.text);
        // CXX-004 rule 5.
        if (std == "c23") return std::format("std = \"c23\" of \"{}\" isn't supported by the msvc toolchain", source.text);
        c.run.push_back(text(std == "c++23" || std == "c++26" ? "/std:c++latest" : "/std:" + std));
    }
    std::string opt = getString(f, "optimize");
    if (opt == "off" || opt == "debug") c.run.push_back(text("/Od"));
    if (opt == "speed") c.run.push_back(text("/O2"));
    if (opt == "size") c.run.push_back(text("/O1"));
    // msvc has no line-tables-only mode: debug_level = "lines" is "full"
    // (CXX-018 rule 2).
    if (getBool(f, "debug_info")) c.run.push_back(text("/Z7"));
    for (const auto& w : WarningFlags(ctx.toolchain, getString(f, "warnings"), lang)) c.run.push_back(text(w));
    for (const auto& a : SanitizerCompileFlags(ctx.toolchain, sanitizersOf(f))) c.run.push_back(text(a));
    for (const auto& a : optionCompileFlags(f, ctx, lang)) c.run.push_back(text(a));  // CXX-013
    for (const auto& d : getList(f, "defines")) c.run.push_back(text("/D" + d.Plain()));
    for (const auto& i : getList(f, "incpaths")) c.run.push_back(withPath("/I", i));
    // The msvc CRT's and the Windows SDK's include directories, never
    // INCLUDE (CXX-004 rule 10, SANDBOX-001).
    for (const auto& i : ctx.toolchain_incpaths) {
        Value v = Value::String("");
        v.segments.push_back(Segment{Segment::Kind::placeholder, MsvcSysInclude});
        v.segments.push_back(Segment{Segment::Kind::path, i.text, i.producer});
        c.run.push_back(std::move(v));
    }
    // An installed msvc's (CXX-009 rule 4).
    if (ctx.toolchain_incpaths.empty()) c.run.push_back(withPlaceholder("", MsvcInstalledIncludes));
    // The force-include and precompiled header, before the flags (CXX-016
    // rules 3, 8 and 9): /Yc or /Yu, and /FI, naming the header as the
    // cxx.pch job does, and /Fp the precompiled header.
    if (pch) {
        c.run.push_back(withPath("/Yc", source));
        c.run.push_back(withPath("/FI", source));
        c.run.push_back(withPlaceholder("/Fp", "out", "/" + pchFile));
        c.run.push_back(withPlaceholder("", MsvcPchNoTimestamp));
    } else if (const Value* h = pchHeader(f)) {
        const Value* p = precompiled(f);
        if (p) c.run.push_back(withPath("/Yu", *h));
        c.run.push_back(withPath("/FI", *h));
        if (p) c.run.push_back(withPath("/Fp", *p));
        // clang-cl checks that the source its precompiled header was made
        // from is where it was: the cxx.pch job's empty one, in ${tmp},
        // which the job sees at the same fixed path (SANDBOX-001 rule 18).
        if (p) c.files.emplace_back(stub, std::vector<Value>{});
    }
    // The headers it read, for IDENT-002, the fixed paths (CXX-001), and
    // no timestamps (CXX-004 rule 14).
    c.run.push_back(text("/showIncludes"));
    msvcPrefixMaps(c, ctx, MsvcPathmap);
    c.run.push_back(withPlaceholder("", MsvcNoCommandLine));
    {
        std::string named = fixedPath("out", ctx) + "/" + obj;
        if (ctx.exec_os == "windows") std::replace(named.begin(), named.end(), '/', '\\');
        c.run.push_back(withPlaceholder("", MsvcObjectName, named));
    }
    c.run.push_back(text("/Brepro"));
    for (const auto& fl : getList(f, "flags")) c.run.push_back(fl);
    // The source last, after the placeholder of clang-cl's "--", so that a
    // path that starts with / isn't read as an option.
    c.run.push_back(text("/c"));
    c.run.push_back(withPlaceholder("/Fo", "out", "/" + obj));
    c.run.push_back(withPlaceholder("", MsvcInputs));
    c.run.push_back(pch ? withPlaceholder("", "tmp", "/" + stub) : withPath("", source));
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

// An msvc static library: <name>.lib, with lib.exe /Brepro (CXX-002 rule 7,
// CXX-004 rule 13).
std::variant<Command, std::string> msvcArchive(const FieldValues& f, const Context& ctx) {
    Command c;
    std::string out = getString(f, "output", encoded(nameOf(f, ctx)) + ".lib");
    c.outputs.push_back(out);
    c.run.push_back(withPlaceholder("", MsvcLib));
    c.run.push_back(text("/nologo"));
    c.run.push_back(withPlaceholder("", MsvcLibRepro));
    if (getBool(f, "lto")) c.run.push_back(text("/LTCG"));  // CXX-013 rule 2
    c.run.push_back(withPlaceholder("/OUT:", "out", "/" + out));
    for (const auto& o : getList(f, "objects")) {
        c.inputs.push_back(o);
        c.run.push_back(withPath("", o));
    }
    return c;
}

// An msvc link (CXX-004 rule 14): link.exe, with the toolchain's library
// directories on its command line (rule 10), then its objects, archive
// files, import libraries, libs as <name>.lib and ldflags, with no link
// group.
std::variant<Command, std::string> msvcLink(const FieldValues& f, const Context& ctx) {
    Command c;
    bool shared = getString(f, "type", "executable") == "shared";
    std::string base = encoded(nameOf(f, ctx));
    std::string out = getString(f, "output", base + (shared ? ".dll" : ".exe"));
    c.outputs.push_back(out);
    c.run.push_back(withPlaceholder("", MsvcLink));
    c.run.push_back(text("/nologo"));
    if (shared) {
        // The DLL and its import library, in that order (CXX-002).
        std::string implib = (out.ends_with(".dll") ? out.substr(0, out.size() - 4) : out) + ".lib";
        c.outputs.push_back(implib);
        c.run.push_back(text("/DLL"));
        c.run.push_back(withPlaceholder("/IMPLIB:", "out", "/" + implib));
    }
    // The PDB recorded by its name, relative to the output directory
    // (CXX-001 rule 3).
    if (getBool(f, "debug_info")) {
        // The PDB, which the link names after its output, is an output too,
        // after the program and the import library, so that it is part of
        // the artifact (CXX-001 rule 3, S04, S05).
        auto dot = out.rfind('.');
        c.outputs.push_back((dot == std::string::npos || out.find('/', dot) != std::string::npos ? out : out.substr(0, dot)) + ".pdb");
        c.run.push_back(text("/DEBUG"));
        c.run.push_back(text("/PDBALTPATH:%_PDB%"));
        // lld-link, which has no /pathmap, records the link's directory, the
        // task's recipe directory in the workspace, by its fixed path
        // (CXX-001 rule 3).
        std::string dir = fixedPath("ws", ctx) + (ctx.task_dir.empty() ? "" : "/" + ctx.task_dir);
        if (ctx.exec_os == "windows") std::replace(dir.begin(), dir.end(), '/', '\\');
        c.run.push_back(withPlaceholder("", MsvcPdbSourcePath, dir));
    }
    c.run.push_back(text("/Brepro"));
    if (getBool(f, "manifest")) c.run.push_back(text("/MANIFEST:NO"));  // CXX-017 rule 8
    for (const auto& a : SanitizerLinkFlags(ctx.toolchain, sanitizersOf(f))) c.run.push_back(text(a));  // CXX-011
    msvcPrefixMaps(c, ctx, MsvcLinkPathmap);
    for (const auto& d : ctx.toolchain_libpaths) c.run.push_back(withPath("/LIBPATH:", d));
    if (ctx.toolchain_libpaths.empty()) c.run.push_back(withPlaceholder("", MsvcInstalledLibpaths));  // CXX-009 rule 4
    c.run.push_back(withPlaceholder("/OUT:", "out", "/" + out));
    for (const auto& p : getList(f, "objects")) {
        c.inputs.push_back(p);
        c.run.push_back(withPath("", p));
    }
    for (const auto& p : getList(f, "archives")) {
        c.inputs.push_back(p);
        c.run.push_back(withPath("", p));
    }
    // A DLL is linked through its import library.
    for (const auto& p : getList(f, "shared_libs")) {
        c.inputs.push_back(p);
        if (!p.text.ends_with(".dll")) c.run.push_back(withPath("", p));
    }
    for (const auto& l : getList(f, "libs")) {
        std::string n = l.Plain();
        c.run.push_back(text(n.ends_with(".lib") ? n : n + ".lib"));
    }
    for (const auto& p : getList(f, "runtime")) c.inputs.push_back(p);
    for (const auto& a : optionLinkFlags(f, ctx)) c.run.push_back(text(a));  // CXX-013
    for (const auto& l : getList(f, "ldflags")) c.run.push_back(l);
    return c;
}

std::variant<Command, std::string> archive(const FieldValues& f, const Context& ctx) {
    Command c;
    std::string out = getString(f, "output", "lib" + encoded(nameOf(f, ctx)) + ".a");
    c.outputs.push_back(out);
    // ar in deterministic mode: no timestamps, owners or modes (CXX-004);
    // for LTO objects the archiver that knows them, gcc-ar or llvm-ar, so
    // that the archive's symbol index lists their symbols (CXX-013 rule 3).
    c.run.push_back(withPlaceholder("", getBool(f, "lto") ? LtoArchiver : "toolchain.ar"));
    // Apple's ar has no D: Jolt settles what it writes (SettleArchive).
    c.run.push_back(text(ctx.target_os == "macos" ? "rcs" : "rcsD"));
    c.run.push_back(withPlaceholder("", "out", "/" + out));
    for (const auto& o : getList(f, "objects")) {
        c.inputs.push_back(o);
        c.run.push_back(withPath("", o));
    }
    return c;
}

// Whether a link splits its program's debug information (CXX-015 rules 1
// to 3): split_debug with debug_info.
bool splits(const FieldValues& f) { return getBool(f, "split_debug") && getBool(f, "debug_info"); }

// The steps after a gcc or clang link that split the program it wrote,
// out (CXX-015 rules 4 to 6, 8): on ELF and PE Jolt's helper, which runs
// the toolchain's objcopy, into <out>.debug and on ELF its copy below
// .build-id/; on macOS dsymutil into <out>.dSYM, then strip -S.
void splitDebug(Command& c, const FieldValues& f, const std::string& out, const Context& ctx) {
    c.steps.emplace_back("link", c.run.size());
    if (ctx.target_os == "macos") {
        const std::string dsym = out + ".dSYM";
        c.outputs.push_back(dsym + "/");
        std::size_t before = c.run.size();
        c.run.push_back(withPlaceholder("", DsymutilPlaceholder));
        c.run.push_back(withPlaceholder("", "out", "/" + out));
        c.run.push_back(text("-o"));
        c.run.push_back(withPlaceholder("", "out", "/" + dsym));
        c.steps.emplace_back("dsymutil", c.run.size() - before);
        before = c.run.size();
        c.run.push_back(withPlaceholder("", StripPlaceholder));
        c.run.push_back(text("-S"));
        c.run.push_back(withPlaceholder("", "out", "/" + out));
        c.steps.emplace_back("strip", c.run.size() - before);
        return;
    }
    const bool elf = ctx.target_os != "windows";
    const std::string debug = out + ".debug";
    c.outputs.push_back(debug);
    if (elf) c.outputs.push_back(std::string(BuildIdDir) + "/");
    const std::size_t before = c.run.size();
    c.run.push_back(withPlaceholder("", SplitHelperPlaceholder));
    c.run.push_back(withPlaceholder("--objcopy=", ObjcopyPlaceholder));
    if (getBool(f, "compress_debug")) c.run.push_back(text("--compress"));
    if (elf) c.run.push_back(withPlaceholder("--build-id-dir=", "out", "/" + std::string(BuildIdDir)));
    c.run.push_back(withPlaceholder("", "out", "/" + out));
    c.run.push_back(withPlaceholder("", "out", "/" + debug));
    c.steps.emplace_back("split", c.run.size() - before);
}

std::variant<Command, std::string> link(const FieldValues& f, const Context& ctx) {
    Command c;
    bool shared = getString(f, "type", "executable") == "shared";
    const bool windows = ctx.target_os == "windows";
    std::string ext = ctx.target_os == "macos" ? ".dylib" : windows ? ".dll" : ".so";
    std::string base = encoded(nameOf(f, ctx));
    // An executable is <name>.exe on Windows (CXX-003 rule 2).
    std::string out = getString(f, "output", shared ? (windows ? base : "lib" + base) + ext : windows ? base + ".exe" : base);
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
        // A DLL has no soname; the linker writes its import library. On
        // macOS the name is an install name (CXX-002 rule 10).
        if (windows) c.run.push_back(withPlaceholder("-Wl,--out-implib,", "out", "/" + implib));
        else if (ctx.target_os == "macos") c.run.push_back(text("-Wl,-install_name,@rpath/" + out));
        else c.run.push_back(text("-Wl,-soname," + out));
    }
    // An executable finds the shared libraries it needs in the lib
    // artifact beside its bin, ../lib, and a shared library those it needs
    // beside it (CXX-003 rule 4, CXX-002 rule 8, DSL-037 rule 11); on
    // Windows a DLL beside the .exe is found without any setting.
    if (windows) c.run.push_back(text("-Wl,-rpath,$ORIGIN"));
    else c.run.push_back(text(RunPath(ctx.target_os, !shared)));
    // A PE file's header holds no time stamp, so that the same inputs give
    // the same program on any machine (CXX-001, CXX-017 rule 11).
    if (windows) c.run.push_back(text("-Wl,--no-insert-timestamp"));
    // GCC's LTO on macOS compiles to objects that it removes, so that the
    // program can't refer to their debug information; given -g, GCC runs
    // dsymutil, which is none of its toolchain's, and for which it takes
    // -oso_prefix for the option -o.
    const bool gccLtoOnMacos = ctx.target_os == "macos" && ctx.toolchain == "gcc" && getBool(f, "lto");
    if (getBool(f, "debug_info") && !gccLtoOnMacos) c.run.push_back(text("-g"));
    // A build ID that is a hash of the output, on ELF; object paths
    // relative to the working directory on macOS, without the objects' times,
    // which the UUID would depend on (CXX-015 rules 4 and 6).
    if (splits(f) && (ctx.target_os == "linux" || ctx.target_os == "none")) c.run.push_back(text("-Wl,--build-id=sha1"));
    if (splits(f) && ctx.target_os == "macos") {
        c.run.push_back(text("-Wl,-oso_prefix,."));
        c.run.push_back(text("-Wl,-reproducible"));
    }
    // A program that isn't split records the paths and times of its objects
    // that have debug information: without the job's directory and the times,
    // so that it is the same on every machine (CXX-001 rule 5).
    if (!splits(f) && ctx.target_os == "macos") {
        if (!gccLtoOnMacos) c.run.push_back(withPlaceholder("-Wl,-oso_prefix,", "deps", "/"));
        c.run.push_back(text("-Wl,-reproducible"));
    }
    // The coverage runtime, for its own instrumented objects or those of an
    // archive or shared library it links (COVERAGE-001 rule 2).
    if (getBool(f, "coverage")) c.run.push_back(text(ctx.toolchain == "clang" ? "-fprofile-instr-generate" : "--coverage"));
    for (const auto& a : SanitizerLinkFlags(ctx.toolchain, sanitizersOf(f))) c.run.push_back(text(a));  // CXX-011
    prefixMaps(c);
    c.run.push_back(text("-o"));
    c.run.push_back(withPlaceholder("", "out", "/" + out));
    // The linker checks the libraries the shared libraries need, where they
    // are staged; Apple's doesn't, and has no such option.
    std::vector<std::string> dirs;
    for (const auto& p : ctx.target_os == "macos" ? std::vector<Value>() : getList(f, "runtime")) {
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
    for (const auto& a : optionLinkFlags(f, ctx)) c.run.push_back(text(a));  // CXX-013
    for (const auto& l : getList(f, "ldflags")) c.run.push_back(l);
    if (splits(f)) splitDebug(c, f, out, ctx);  // CXX-015
    return c;
}

}  // namespace

std::vector<std::string> WarningFlags(const std::string& toolchain, const std::string& warnings, const std::string& language) {
    std::vector<std::string> out;
    const bool error = warnings == "error" || warnings == "strict";
    if (toolchain == "msvc") {
        if (warnings == "all" || error) out.push_back("/W4");
        if (error) out.push_back("/WX");
        if (warnings == "strict") out.push_back("/permissive-");
        return out;
    }
    if (warnings == "all" || error) out.insert(out.end(), {"-Wall", "-Wextra"});
    if (error) out.push_back("-Werror");
    if (warnings == "strict") {
        out.insert(out.end(), {"-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion"});
        // For C++ sources only (CXX-011 rule 1).
        if (language == "c++") out.insert(out.end(), {"-Wnon-virtual-dtor", "-Wold-style-cast", "-Woverloaded-virtual"});
    }
    return out;
}

std::vector<std::string> SanitizerCompileFlags(const std::string& toolchain, const std::vector<std::string>& sanitizers) {
    std::vector<std::string> out;
    if (sanitizers.empty()) return out;
    if (toolchain == "msvc") {
        if (std::find(sanitizers.begin(), sanitizers.end(), "address") != sanitizers.end()) out.push_back("/fsanitize=address");
        return out;
    }
    for (const auto& s : sanitizers) out.push_back("-fsanitize=" + s);
    out.push_back("-fno-omit-frame-pointer");
    if (std::find(sanitizers.begin(), sanitizers.end(), "undefined") != sanitizers.end()) out.push_back("-fno-sanitize-recover=undefined");
    return out;
}

std::vector<std::string> SanitizerLinkFlags(const std::string& toolchain, const std::vector<std::string>& sanitizers) {
    std::vector<std::string> out;
    if (toolchain == "msvc") {
        if (std::find(sanitizers.begin(), sanitizers.end(), "address") != sanitizers.end()) out.push_back("/fsanitize=address");
        return out;
    }
    for (const auto& s : sanitizers) out.push_back("-fsanitize=" + s);
    return out;
}

std::optional<std::string> CheckSanitizers(const std::vector<std::string>& sanitizers, const Context& ctx) {
    if (sanitizers.empty()) return std::nullopt;
    std::string list;
    for (const auto& s : sanitizers) list += (list.empty() ? "" : ", ") + std::format("\"{}\"", s);
    const std::string head = std::format("the task \"{}\" sets cxx.sanitizers = [{}]", ctx.task_name, list);
    const std::string toolchain = std::format("the toolchain \"{}\" of the configuration \"{}\"", ctx.toolchain, ctx.config_name);
    auto has = [&](const char* s) { return std::find(sanitizers.begin(), sanitizers.end(), s) != sanitizers.end(); };
    for (const auto& s : sanitizers) {
        if (s != "address" && s != "undefined" && s != "thread" && s != "leak" && s != "memory") {
            return std::format("{}: \"{}\" isn't a sanitizer; cxx.sanitizers holds \"address\", \"undefined\", \"thread\", \"leak\" or \"memory\"",
                               head, s);
        }
    }
    if (has("thread") && (has("address") || has("leak"))) {
        return std::format("{}: \"thread\" can't be combined with \"{}\", with {}", head, has("address") ? "address" : "leak", toolchain);
    }
    // MemorySanitizer: clang on Linux only, and alone among the runtime
    // sanitizers (CXX-011 rule 3).
    if (has("memory")) {
        for (const char* other : {"address", "leak", "thread"}) {
            if (has(other)) return std::format("{}: \"memory\" can't be combined with \"{}\", with {}", head, other, toolchain);
        }
        if (ctx.toolchain != "clang") {
            return std::format("{}: \"memory\" (MemorySanitizer) is supported only by clang, and {} is {}", head, toolchain, ctx.toolchain);
        }
        if (ctx.target_os != "linux") {
            return std::format("{}: \"memory\" (MemorySanitizer) is supported only on linux, and the os of the configuration \"{}\" is \"{}\", with {}",
                               head, ctx.config_name, ctx.target_os, toolchain);
        }
    }
    if (ctx.toolchain == "msvc") {
        for (const auto& s : sanitizers) {
            if (s != "address") return std::format("{}: {} is msvc, which supports only the sanitizer \"address\", not \"{}\"", head, toolchain, s);
        }
    }
    if (has("leak") && ctx.target_os != "linux") {
        return std::format("{}: \"leak\" is supported only on linux, and the os of the configuration \"{}\" is \"{}\", with {}", head, ctx.config_name,
                           ctx.target_os, toolchain);
    }
    if (ctx.target_os == "windows" && ctx.toolchain == "gcc") {
        return std::format("{}: {} is gcc for windows, which supports no sanitizer", head, toolchain);
    }
    return std::nullopt;
}

// CXX-019: the command of a check job. Its source is a file of the job in
// ${tmp}, where its object or program is written too: a check publishes
// only its answer.
std::variant<Command, std::string> CheckCommand(const Check& check, const CheckSettings& s, const Context& ctx) {
    if (ctx.toolchain != "gcc" && ctx.toolchain != "clang" && ctx.toolchain != "msvc") {
        return std::format("the configuration \"{}\" has no gcc, clang or msvc toolchain, which a check compiles with", ctx.config_name);
    }
    const CheckPlan plan = PlanCheck(check, ctx.toolchain);
    const bool c = check.language == "c";
    const std::string source = c ? "check.c" : "check.cpp";
    Command cmd;
    cmd.language = c ? "c" : "c++";
    cmd.outputs.push_back(CheckResultFile);
    // The source, line by line.
    {
        std::vector<Value> lines;
        std::size_t from = 0;
        while (from < plan.source.size()) {
            std::size_t nl = plan.source.find('\n', from);
            if (nl == std::string::npos) nl = plan.source.size();
            lines.push_back(text(plan.source.substr(from, nl - from)));
            from = nl + 1;
        }
        cmd.files.emplace_back(source, std::move(lines));
    }
    auto tmp = [](std::string prefix, const std::string& file) { return withPlaceholder(std::move(prefix), "tmp", "/" + file); };
    if (ctx.toolchain == "msvc") {
        // CXX-004 rule 5.
        if (s.std == "c23") return std::string("std = \"c23\" isn't supported by the msvc toolchain");
        std::size_t first = 0;
        cmd.run.push_back(withPlaceholder("", MsvcCl));
        cmd.run.push_back(text("/nologo"));
        cmd.run.push_back(text(c ? "/TC" : "/TP"));
        cmd.run.push_back(text(s.std == "c++23" || s.std == "c++26" ? "/std:c++latest" : "/std:" + s.std));
        cmd.run.push_back(text("/Od"));
        for (const auto& d : s.defines) cmd.run.push_back(text("/D" + d));
        for (const auto& i : ctx.toolchain_incpaths) {
            Value v = Value::String("");
            v.segments.push_back(Segment{Segment::Kind::placeholder, MsvcSysInclude});
            v.segments.push_back(Segment{Segment::Kind::path, i.text, i.producer});
            cmd.run.push_back(std::move(v));
        }
        if (ctx.toolchain_incpaths.empty()) cmd.run.push_back(withPlaceholder("", MsvcInstalledIncludes));
        for (const auto& f : s.flags) cmd.run.push_back(text(f));
        if (plan.strict_compile) {
            cmd.run.push_back(text(plan.flag));
            cmd.run.push_back(text("/WX"));
        }
        if (plan.step == CheckStep::preprocess) {
            cmd.run.push_back(text("/E"));
            cmd.run.push_back(tmp("", source));
            return cmd;
        }
        cmd.run.push_back(text("/c"));
        cmd.run.push_back(tmp("", source));
        cmd.run.push_back(tmp("/Fo", CheckObjectFile));
        if (plan.step != CheckStep::link) return cmd;
        cmd.steps.emplace_back("compile", cmd.run.size() - first);
        first = cmd.run.size();
        cmd.run.push_back(withPlaceholder("", MsvcLink));
        cmd.run.push_back(text("/nologo"));
        for (const auto& d : ctx.toolchain_libpaths) cmd.run.push_back(withPath("/LIBPATH:", d));
        if (ctx.toolchain_libpaths.empty()) cmd.run.push_back(withPlaceholder("", MsvcInstalledLibpaths));
        cmd.run.push_back(tmp("/OUT:", "check.exe"));
        cmd.run.push_back(tmp("", CheckObjectFile));
        for (const auto& l : s.libs) cmd.run.push_back(text(l.ends_with(".lib") ? l : l + ".lib"));
        if (!plan.library.empty()) cmd.run.push_back(text(plan.library + ".lib"));
        for (const auto& f : s.ldflags) cmd.run.push_back(text(f));
        if (plan.strict_link) {
            cmd.run.push_back(text(plan.flag));
            cmd.run.push_back(text("/WX"));
        }
        cmd.steps.emplace_back("link", cmd.run.size() - first);
        return cmd;
    }
    const bool clang = ctx.toolchain == "clang";
    cmd.run.push_back(withPlaceholder("", c ? "toolchain.cc" : "toolchain.cxx"));
    if (ctx.sysroot) cmd.run.push_back(withPlaceholder("--sysroot=", "toolchain.sysroot"));
    cmd.run.push_back(text("-x"));
    cmd.run.push_back(text(c ? "c" : "c++"));
    cmd.run.push_back(text("-std=" + s.std));
    cmd.run.push_back(text("-O0"));
    for (const auto& d : s.defines) cmd.run.push_back(text("-D" + d));
    for (const auto& f : s.flags) cmd.run.push_back(text(f));
    if (plan.strict_compile) {
        cmd.run.push_back(text(plan.flag));
        cmd.run.push_back(text("-Werror"));
        if (clang) {
            cmd.run.push_back(text("-Werror=unknown-warning-option"));
            cmd.run.push_back(text("-Werror=unused-command-line-argument"));
        }
    }
    if (plan.step == CheckStep::preprocess) {
        cmd.run.push_back(text("-E"));
        cmd.run.push_back(tmp("", source));
        cmd.run.push_back(text("-o"));
        cmd.run.push_back(tmp("", "check.i"));
        return cmd;
    }
    if (plan.step == CheckStep::compile) {
        cmd.run.push_back(text("-c"));
        cmd.run.push_back(tmp("", source));
        cmd.run.push_back(text("-o"));
        cmd.run.push_back(tmp("", CheckObjectFile));
        return cmd;
    }
    cmd.run.push_back(tmp("", source));
    cmd.run.push_back(text("-o"));
    cmd.run.push_back(tmp("", "check"));
    const bool group = LinkGroups(ctx.toolchain, ctx.target_os) && (!s.libs.empty() || !plan.library.empty());
    if (group) cmd.run.push_back(text(StartGroup));
    for (const auto& l : s.libs) cmd.run.push_back(text("-l" + l));
    if (!plan.library.empty()) cmd.run.push_back(text("-l" + plan.library));
    if (group) cmd.run.push_back(text(EndGroup));
    for (const auto& f : s.ldflags) cmd.run.push_back(text(f));
    if (plan.strict_link) {
        cmd.run.push_back(text(plan.flag));
        cmd.run.push_back(text(ctx.target_os == "macos" ? "-Wl,-fatal_warnings" : "-Wl,--fatal-warnings"));
    }
    return cmd;
}

bool IsPrimitive(const std::string& kind) {
    return kind == "cxx.compile" || kind == "cxx.scan" || kind == "cxx.tidy" || kind == "cxx.pch" || kind == "cxx.archive" || kind == "cxx.link" || kind == "cxx.embed" || kind == "cxx.embed_header" || kind == "cxx.resource" || kind == "cmake" || kind == "http" || kind == "patch" || kind == "git" || kind == "tree" || kind == "archive" || golang::IsPrimitive(kind) || rust::IsPrimitive(kind) || cmake::native::IsPrimitive(kind) ||
           meson::IsPrimitive(kind) || autotools::IsPrimitive(kind) || googletest::IsPrimitive(kind) || oci::IsPrimitive(kind) || protobuf::IsPrimitive(kind) ||
           flatbuffers::IsPrimitive(kind) || python::IsPytest(kind) || zig::IsPrimitive(kind) || dotnet::IsPrimitive(kind) || kind == "coverage.report" || ninja::IsPrimitive(kind) || publish::IsPrimitive(kind) ||
           docs::IsPrimitive(kind) || java::IsPrimitive(kind) || sbom::IsPrimitive(kind) || k8s::IsPrimitive(kind) || cmake::testrun::IsPrimitive(kind) || node::IsPrimitive(kind) || lint::IsPrimitive(kind) ||
           kind == cmake::tmpl::Kind || kind == config::Kind;
}

bool RunsNoCommand(const std::string& kind) {
    return kind == "http" || kind == "artifact.layout" || kind == "patch" || kind == "git" || kind == "tree" || kind == "archive" || kind == "cxx.embed_header" || kind == "go.modules" || kind == "go.report" || kind == "rust.crates" || kind == "rust.report" || cmake::native::IsImport(kind) ||
           kind == "googletest.report" || kind == "pytest.report" || kind == "perl.fetch" || kind == "java.artifacts" || kind == "java.report" || kind == "npm.packages" || kind == "npm.report" || kind == "lint.report" || oci::IsPrimitive(kind) || kind == "coverage.report" || publish::IsPrimitive(kind) || sbom::IsPrimitive(kind) || k8s::RunsNoCommand(kind) || cmake::testrun::IsReport(kind) ||
           kind == cmake::tmpl::Kind || kind == config::Kind;
}

bool CreatesJobs(const std::string& kind) {
    return cmake::native::IsImport(kind) || kind == "cxx.scan" || kind == "googletest.list" || kind == "go.list" || kind == "rust.list" || kind == "pytest.list" || kind == "java.list" || cmake::testrun::IsList(kind);
}

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "cmake") return cmake::Fields();
    if (kind == "http") return download::Fields();
    if (publish::IsRelease(kind)) return publish::ReleaseFields();  // PUBLISH-001
    if (publish::IsPrimitive(kind)) return publish::Fields();  // PUBLISH-001
    if (sbom::IsPrimitive(kind)) return sbom::Fields(kind);    // SBOM-001
    if (k8s::IsPrimitive(kind)) return k8s::Fields(kind);      // K8S-001 to K8S-006
    if (kind == "patch") return patch::Fields();  // PATCH-001
    if (kind == "tree") return files::TreeFields();  // FILES-001
    if (kind == cmake::tmpl::Kind) return cmake::tmpl::Fields();  // CMAKE-004
    if (kind == config::Kind) return config::Fields();  // CXX-020
    if (kind == "archive") return files::ArchiveFields();  // FILES-002
    if (kind == "git") return git::Fields();  // DOWNLOAD-002
    if (kind == "go.modules") return golang::ModulesFields();  // GO-003
    if (golang::IsPrimitive(kind)) return golang::Fields(kind);  // GO-001, GO-002
    if (rust::IsPrimitive(kind)) return rust::Fields(kind);      // RUST-001, RUST-002, RUST-003
    if (cmake::native::IsPrimitive(kind)) return cmake::native::Fields(kind);  // CMAKE-002
    if (cmake::testrun::IsPrimitive(kind)) return cmake::testrun::Fields(kind);  // CMAKE-003, MESON-003
    if (meson::IsPrimitive(kind)) return meson::Fields(kind);                  // MESON-001, MESON-002
    if (ninja::IsPrimitive(kind)) return ninja::Fields(kind);                  // NINJA-001
    if (autotools::IsPrimitive(kind)) return autotools::Fields(kind);          // AUTOTOOLS-001
    if (googletest::IsPrimitive(kind)) return googletest::Fields(kind);        // CXX-007, CXX-008
    if (oci::IsPrimitive(kind)) return oci::Fields(kind);                // DOCKER-002, DOCKER-003
    if (protobuf::IsPrimitive(kind)) return protobuf::Fields();          // PROTO-001, PROTO-002
    if (flatbuffers::IsPrimitive(kind)) return flatbuffers::Fields();    // FLATBUF-001
    if (python::IsPytest(kind)) return python::PytestFields(kind);       // PYTHON-002
    if (zig::IsPrimitive(kind)) return zig::Fields(kind);                 // ZIG-001, ZIG-002
    if (dotnet::IsPrimitive(kind)) return dotnet::Fields(kind);           // DOTNET-003
    if (java::IsPrimitive(kind)) return java::Fields(kind);               // JAVA-003, JAVA-004
    if (node::IsPrimitive(kind)) return node::Fields(kind);               // NODE-001 to NODE-003
    if (lint::IsPrimitive(kind)) return lint::Fields(kind);               // LINT-001
    if (docs::IsPrimitive(kind)) return docs::Fields(kind);               // DOCS-001, DOCS-002
    if (kind == "cxx.compile" || kind == "cxx.scan" || kind == "cxx.pch") return compileFields;  // CXX-006, CXX-016: the settings of its compile
    if (kind == "cxx.archive") return archiveFields;
    if (kind == "cxx.link") return linkFields;
    if (kind == "cxx.tidy") return tidyFields;  // CXX-010
    if (kind == "cxx.resource") return ResourceFields();  // CXX-017
    if (kind == "cxx.embed") return embed::Fields();  // CXX-014
    if (kind == "cxx.embed_header") return embed::HeaderFields();  // CXX-014
    if (kind == "coverage.report") return coverageReportFields;  // COVERAGE-001
    return noFields;
}

std::variant<Command, std::string> ModuleCompile(const FieldValues& fields, const Context& ctx, const ModuleUse& use) {
    if (auto e = modulesSupported(fields, ctx)) return *e;
    return compile(fields, ctx, Mode::modules, &use);
}

std::string ObjectName(const Value& source, const Context& ctx) { return objectName(source, ctx); }

std::string TidyOutputName(const Value& source, const Context& ctx) {
    std::string rel = source.text;
    if (!ctx.workspace_dir.empty() && rel.starts_with(ctx.workspace_dir + "/")) rel = rel.substr(ctx.workspace_dir.size() + 1);
    return rel + ".tidy";
}

std::vector<std::string> TidyConfigFiles(const std::string& source, const std::string& workspace_dir,
                                         const std::function<std::optional<std::string>(const std::string&)>& read) {
    std::vector<std::string> out;
    if (!read) return out;
    const std::string top = workspace_dir.empty() ? std::string(".") : workspace_dir;
    // Whether a .clang-tidy file's text sets InheritParentConfig: true.
    auto inherits = [](const std::string& text) {
        for (std::size_t at = 0; at < text.size();) {
            std::size_t nl = text.find('\n', at);
            std::string_view line(text.data() + at, (nl == std::string::npos ? text.size() : nl) - at);
            at = nl == std::string::npos ? text.size() : nl + 1;
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
            if (!line.starts_with("InheritParentConfig:")) continue;
            std::string_view v = line.substr(20);
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
            if (auto hash = v.find('#'); hash != std::string_view::npos) v = v.substr(0, hash);
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r')) v.remove_suffix(1);
            return v == "true" || v == "True" || v == "TRUE" || v == "yes" || v == "Yes" || v == "on" || v == "On";
        }
        return false;
    };
    std::string dir = filepath::Dir(source).str();
    // A source outside its workspace's directory has none.
    if (top != "." && dir != top && !dir.starts_with(top + "/")) return out;
    bool looking = true;  // for the nearest file, or one the last inherits from
    for (;;) {
        const std::string file = dir == "." ? std::string(".clang-tidy") : dir + "/.clang-tidy";
        if (auto text = read(file)) {
            out.push_back(file);
            looking = inherits(*text);
        }
        if (!looking || dir == top) break;
        dir = filepath::Dir(dir).str();
        if (dir == "/" || dir.empty()) break;
    }
    return out;
}

bool IsTidySummaryLine(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
    if (line.starts_with("Suppressed ") && line.find(" warning") != std::string_view::npos) return true;
    if (line.starts_with("Use -header-filter=.*")) return true;
    // <n> warning(s) [and <m> error(s)] generated. | <n> error(s) generated.
    auto number = [&](std::string_view& s) {
        std::size_t k = 0;
        while (k < s.size() && s[k] >= '0' && s[k] <= '9') ++k;
        if (k == 0) return false;
        s.remove_prefix(k);
        return true;
    };
    auto word = [&](std::string_view& s, std::string_view w) {
        if (s.starts_with(std::string(w) + "s")) {
            s.remove_prefix(w.size() + 1);
            return true;
        }
        if (s.starts_with(w)) {
            s.remove_prefix(w.size());
            return true;
        }
        return false;
    };
    std::string_view s = line;
    if (!number(s) || !s.starts_with(" ")) return false;
    s.remove_prefix(1);
    if (word(s, "warning")) {
        if (s.starts_with(" and ")) {
            s.remove_prefix(5);
            if (!number(s) || !s.starts_with(" ")) return false;
            s.remove_prefix(1);
            if (!word(s, "error")) return false;
        }
    } else if (!word(s, "error")) {
        return false;
    }
    return s == " generated.";
}

std::size_t TidyDiagnostics(std::string_view output) {
    std::size_t n = 0;
    for (std::size_t at = 0; at < output.size();) {
        std::size_t nl = output.find('\n', at);
        std::string_view line = output.substr(at, (nl == std::string_view::npos ? output.size() : nl) - at);
        at = nl == std::string_view::npos ? output.size() : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
        // "<file>:<line>:<col>: warning: <message> [<check>]", or without
        // a location, as "error: unknown argument: '-x' [clang-diagnostic-error]".
        if (!line.ends_with("]")) continue;
        std::size_t open = line.rfind(" [");
        if (open == std::string_view::npos || line.find(' ', open + 2) != std::string_view::npos) continue;
        std::string_view head = line.substr(0, open);
        bool counted = false;
        for (std::string_view kind : {"warning: ", "error: "}) {
            std::size_t k = head.find(kind);
            if (k == std::string_view::npos) continue;
            // At the start, after "fatal ", or after a location's ": ".
            std::string_view before = head.substr(0, k);
            if (before.empty() || before == "fatal " || before.ends_with(": ") || before.ends_with(": fatal ")) counted = true;
            if (counted) break;
        }
        if (counted) ++n;
    }
    return n;
}

std::string ScanResultName(const Value& source, const Context& ctx) {
    std::string obj = objectName(source, ctx);
    return obj.substr(0, obj.rfind('.')) + ".ddi";
}

namespace {

// The extension of the file name, none for a dotfile (".c"), as
// std::filesystem's extension().
std::string extensionOf(const std::string& p) {
    std::string base = filepath::Base(p).str();
    std::size_t dot = base.rfind('.');
    return dot == std::string::npos || dot == 0 ? "" : base.substr(dot);
}

}  // namespace

bool IsHeaderSource(const std::string& p) {
    std::string ext = extensionOf(p);
    for (std::string_view h : {".h", ".hh", ".hpp", ".hxx", ".h++", ".inl", ".ipp", ".tpp"}) {
        if (ext == h) return true;
    }
    return false;
}

std::optional<std::string> LanguageOf(const std::string& p) {
    std::string ext = extensionOf(p);
    if (ext == ".c") return "c";
    if (ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".c++") return "c++";
    if (ext == ".S" || ext == ".s") return "asm";
    return std::nullopt;
}

bool CandidatesCountByContent(const std::string& language, const std::string& toolchain) { return language == "asm" || toolchain == "msvc"; }

std::optional<std::string> MsvcOption(const std::string& placeholder, const MsvcFlavor& flavor) {
    if (placeholder == MsvcPathmap) return std::string(flavor.clang_cl ? "/clang:-ffile-prefix-map=" : "/pathmap:");
    if (placeholder == MsvcSysInclude) return std::string(flavor.clang_cl ? "/imsvc" : "/I");
    if (placeholder == MsvcLibRepro) return std::string(flavor.llvm_lib ? "" : "/Brepro");
    if (placeholder == MsvcLinkPathmap) return std::string(flavor.lld_link ? "" : "/pathmap:");
    if (placeholder == MsvcNoCommandLine) return std::string(flavor.clang_cl ? "/clang:-gno-codeview-command-line" : "");
    if (placeholder == MsvcObjectName) return std::string(flavor.clang_cl ? "/clang:-object-file-name=" : "");
    if (placeholder == MsvcPdbSourcePath) return std::string(flavor.lld_link ? "/pdbsourcepath:" : "");
    if (placeholder == MsvcInputs) return std::string(flavor.clang_cl ? "--" : "");
    if (placeholder == MsvcPchNoTimestamp) return std::string(flavor.clang_cl ? "-Xclang=-fno-pch-timestamp" : "");
    return std::nullopt;
}

std::vector<std::string> TakeShowIncludes(std::string& output, std::string_view note) {
    std::vector<std::string> files;
    std::string kept;
    kept.reserve(output.size());
    for (std::size_t at = 0; at < output.size();) {
        std::size_t nl = output.find('\n', at);
        std::size_t end = nl == std::string::npos ? output.size() : nl + 1;
        std::string_view line(output.data() + at, end - at);
        if (line.starts_with(note)) {
            // Indented by its depth of inclusion.
            std::string_view file = line.substr(note.size());
            while (!file.empty() && (file.back() == '\n' || file.back() == '\r')) file.remove_suffix(1);
            while (!file.empty() && file.front() == ' ') file.remove_prefix(1);
            if (!file.empty()) files.emplace_back(file);
        } else {
            kept.append(line);
        }
        at = end;
    }
    output = std::move(kept);
    return files;
}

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
    // A cxx.tidy job's ends with its flags, then the option of its
    // dependency file (CXX-010).
    if (kind == "cxx.tidy") {
        if (run.size() < 1 + nflags) return std::nullopt;
        return run.size() - 1 - nflags;
    }
    // A cxx.pch job's run ends as a compile's (CXX-016 rule 4).
    if (kind != "cxx.compile" && kind != "cxx.scan" && kind != "cxx.pch") return std::nullopt;
    // An msvc compile's ends with its flags, then /c, /Fo, clang-cl's "--"
    // and its source.
    if (kind != "cxx.scan" && run.size() >= 4 && isText(run[run.size() - 4], "/c")) {
        if (run.size() < 4 + nflags) return std::nullopt;
        return run.size() - 4 - nflags;
    }
    if (run.size() < 4 || !isText(run[run.size() - 2], "-o")) return std::nullopt;
    const bool clangScan = kind == "cxx.scan" && !run[0].segments.empty() && run[0].segments[0].kind == Segment::Kind::placeholder &&
                           run[0].segments[0].text == "toolchain.scan_deps";
    const std::size_t tail = kind != "cxx.scan" || clangScan ? 4 : 3;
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

bool IsBundleSearch(const std::string& access, const std::string& target, const std::string& linked) {
    return access == "list" && (target == "/" || linked.starts_with(target + "/"));
}

std::vector<std::string> SplitDebugPrograms(const std::string& toolchain, const std::string& target_os, const FieldValues& link_fields) {
    if (toolchain == "msvc" || !splits(link_fields)) return {};
    if (target_os == "macos") return {"dsymutil", "strip"};
    return {"objcopy"};
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& fields, const Context& ctx) {
    if (kind == "cmake") return cmake::Translate(fields, ctx);  // CMAKE-001
    if (cmake::native::IsPrimitive(kind)) return cmake::native::Translate(kind, fields, ctx);  // CMAKE-002
    if (cmake::testrun::IsPrimitive(kind)) return cmake::testrun::Translate(kind, fields, ctx);  // CMAKE-003, MESON-003
    if (meson::IsPrimitive(kind)) return meson::Translate(kind, fields, ctx);                  // MESON-001, MESON-002
    if (ninja::IsPrimitive(kind)) return ninja::Translate(kind, fields, ctx);                  // NINJA-001
    if (autotools::IsPrimitive(kind)) return autotools::Translate(kind, fields, ctx);          // AUTOTOOLS-001
    if (googletest::IsPrimitive(kind)) return googletest::Translate(kind, fields, ctx);        // CXX-007, CXX-008
    if (oci::IsPrimitive(kind)) return oci::Translate(kind, fields, ctx);                // DOCKER-002, DOCKER-003
    if (protobuf::IsPrimitive(kind)) return protobuf::Translate(fields, ctx);            // PROTO-001, PROTO-002
    if (flatbuffers::IsPrimitive(kind)) return flatbuffers::Translate(fields, ctx);      // FLATBUF-001
    if (python::IsPytest(kind)) return python::TranslatePytest(kind, fields, ctx);       // PYTHON-002
    if (docs::IsPrimitive(kind)) return docs::Translate(kind, fields, ctx);              // DOCS-001, DOCS-002
    if (kind == "coverage.report") {
        // Executes no command: Jolt merges the data and writes the report
        // (COVERAGE-001 rules 9 to 14). It reads the data, and the
        // sources its pages show as declared inputs (rule 13).
        Command c;
        for (const auto& d : getList(fields, "data")) c.inputs.push_back(d);
        // A workspace directory among them, a Go module's or a Cargo
        // workspace's, stands for the Go and Rust sources below it
        // (COVERAGE-001 rules 5 and 6).
        std::set<std::string> seen;
        auto add = [&](const Value& v) {
            if (seen.insert(v.text).second) c.inputs.push_back(v);
        };
        for (const auto& src : getList(fields, "sources")) {
            if (src.kind != Value::Kind::path || !src.producer.empty()) continue;
            std::vector<std::string> below = ctx.files_below ? ctx.files_below(src.text.empty() ? std::string(".") : src.text) : std::vector<std::string>{};
            if (below.empty()) {
                add(src);
                continue;
            }
            for (const auto& f : below) {
                if (f.ends_with(".go") || f.ends_with(".rs")) add(Value::Path(f));
            }
        }
        c.outputs = {"data/", "html/"};
        return c;
    }
    if (kind == "http") {
        // Executes no command: Jolt sends the request (DOWNLOAD-001).
        auto j = download::Check(fields, ctx.task_name);
        if (auto* e = std::get_if<download::FieldError>(&j)) return e->message;
        Command c;
        c.outputs = download::Outputs(std::get<download::Job>(j));
        return c;
    }
    if (publish::IsRelease(kind)) {
        // Executes no command: Jolt uses GitHub's API, after the jobs that
        // produce its assets, and keeps nothing (PUBLISH-001).
        auto j = publish::CheckRelease(fields, ctx.task_name);
        if (auto* e = std::get_if<publish::FieldError>(&j)) return e->message;
        Command c;
        for (const auto& a : std::get<publish::ReleaseJob>(j).assets) c.inputs.push_back(a);
        return c;
    }
    if (publish::IsPrimitive(kind)) {
        // Executes no command: Jolt sends the request, after the job that
        // produces its file, and keeps nothing (PUBLISH-001).
        auto j = publish::Check(fields, ctx.task_name);
        if (auto* e = std::get_if<publish::FieldError>(&j)) return e->message;
        Command c;
        c.inputs.push_back(std::get<publish::PutJob>(j).file);
        return c;
    }
    if (k8s::IsPrimitive(kind)) return k8s::Translate(kind, fields, ctx);  // K8S-001 to K8S-006
    if (kind == "sbom.license") {
        // Executes no command: Jolt hashes and copies the license files
        // (SBOM-001 rule 15), which are its inputs.
        auto j = sbom::CheckLicense(fields, ctx.task_name);
        if (auto* e = std::get_if<sbom::FieldError>(&j)) return e->message;
        Command c;
        for (const auto& [name, v] : std::get<sbom::LicenseJob>(j).files) c.inputs.push_back(v);
        c.outputs = sbom::LicenseOutputs();
        return c;
    }
    if (kind == "sbom") {
        // Executes no command: Jolt writes the document (SBOM-001 rule 2);
        // what it reads the session gives it.
        auto f = sbom::CheckFormat(fields, ctx.task_name);
        if (auto* e = std::get_if<sbom::FieldError>(&f)) return e->message;
        Command c;
        c.outputs = sbom::Outputs(ctx.task_name, std::get<std::string>(f));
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
    if (kind == "cxx.embed_header") {
        // Executes no command and reads no file: Jolt writes the header
        // from the identifiers and header alone (CXX-014 rule 2).
        std::vector<std::string> ids;
        for (const auto& v : getList(fields, "ids")) ids.push_back(v.Plain());
        if (ids.empty()) return std::string("a cxx.embed_header job's identifiers are set when its task is evaluated");
        const std::string header = getString(fields, "header", "embed");
        if (auto e = embed::HeaderError(header)) return std::format("the header \"{}\" of the task \"{}\" {}", header, ctx.task_name, *e);
        Command c;
        c.outputs = embed::HeaderOutputs(header);
        return c;
    }
    if (kind == "cxx.embed") {
        // Executes no command: Jolt writes the header and the source of the
        // files (CXX-014). Its inputs are the files, of the workspace or of
        // a job's output, which it waits for; its copies of them for #embed
        // only with gcc and clang.
        const std::vector<Value> files = getList(fields, "files");
        std::vector<std::string> ids;
        for (const auto& v : getList(fields, "ids")) ids.push_back(v.Plain());
        if (ids.size() != files.size()) return std::string("a cxx.embed job's identifiers are set when its task is evaluated");
        const std::string header = getString(fields, "header", "embed");
        if (auto e = embed::HeaderError(header)) return std::format("the header \"{}\" of the task \"{}\" {}", header, ctx.task_name, *e);
        Command c;
        for (const auto& f : files) c.inputs.push_back(f);
        c.outputs = embed::Outputs(header, ids, embed::WritesCopies(ctx.toolchain));
        return c;
    }
    if (kind == cmake::tmpl::Kind) return cmake::tmpl::Translate(fields);  // CMAKE-004: Jolt expands the template itself
    if (kind == config::Kind) return config::Translate(fields);  // CXX-020: Jolt writes the header itself
    if (kind == "tree") {
        // Executes no command: Jolt lays out the tree (FILES-001). Its
        // inputs are its sources: a path of another job's output, which it
        // waits for, a workspace file, or the files and links below a
        // workspace directory.
        auto j = files::CheckTree(fields, ctx.task_name);
        if (auto* e = std::get_if<files::FieldError>(&j)) return e->message;
        Command c;
        const auto& below = ctx.entries_below ? ctx.entries_below : ctx.files_below;
        for (const auto& source : files::TreeSources(std::get<files::TreeJob>(j))) {
            std::vector<std::string> inside;
            if (source.producer.empty() && below) inside = below(source.text.empty() ? std::string(".") : source.text);
            if (inside.empty() && std::find(c.inputs.begin(), c.inputs.end(), source) == c.inputs.end()) c.inputs.push_back(source);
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
    if (dotnet::IsPrimitive(kind)) return dotnet::Translate(kind, fields, ctx);  // DOTNET-003
    if (java::IsPrimitive(kind)) return java::Translate(kind, fields, ctx);  // JAVA-003, JAVA-004
    if (node::IsPrimitive(kind)) return node::Translate(kind, fields, ctx);  // NODE-001 to NODE-003
    if (lint::IsPrimitive(kind)) return lint::Translate(kind, fields, ctx);  // LINT-001
    if (kind == "cxx.compile" || kind == "cxx.scan" || kind == "cxx.pch" || kind == "cxx.link") {
        if (auto e = CheckSanitizers(sanitizersOf(fields), ctx)) return *e;  // CXX-011
        // CXX-013 rule 6.
        if (getBool(fields, "hardening") && ctx.target_os == "none") {
            return std::format("the task \"{}\" sets cxx.hardening = true, but the os of the configuration \"{}\" is \"none\": a bare-metal program "
                               "provides its own stack-protector and fortify runtime, which hardening needs",
                               ctx.task_name, ctx.config_name);
        }
    }
    if (kind == "cxx.scan") {
        if (auto e = modulesSupported(fields, ctx)) return *e;  // CXX-006
        return compile(fields, ctx, Mode::scan);
    }
    if (kind == "cxx.tidy") return tidy(fields, ctx);  // CXX-010
    if (kind == "cxx.resource") return ResourceCommand(fields, ctx);  // CXX-017
    if (ctx.toolchain == "msvc") {
        // COVERAGE-001 rule 2.
        if ((kind == "cxx.compile" || kind == "cxx.pch" || kind == "cxx.link") && getBool(fields, "coverage")) {
            return std::format("the task \"{}\" sets cxx.coverage = true, but its toolchain \"{}\" of the configuration \"{}\" is msvc, and msvc has no "
                               "coverage support in Jolt",
                               ctx.task_name, ctx.toolchain, ctx.config_name);
        }
        if (kind == "cxx.compile") return msvcCompile(fields, ctx);
        if (kind == "cxx.pch") return msvcCompile(fields, ctx, true);  // CXX-016
        if (kind == "cxx.archive") return msvcArchive(fields, ctx);
        if (kind == "cxx.link") return msvcLink(fields, ctx);
    }
    if (ctx.toolchain != "gcc" && ctx.toolchain != "clang") {
        return std::format("{} with the {} toolchain isn't implemented yet", kind, ctx.toolchain);
    }
    if (kind == "cxx.compile") return compile(fields, ctx);
    if (kind == "cxx.pch") return compile(fields, ctx, Mode::pch);  // CXX-016
    if (kind == "cxx.archive") return archive(fields, ctx);
    if (kind == "cxx.link") return link(fields, ctx);
    return std::format("there is no primitive named \"{}\"", kind);
}

std::string PchName(const std::string& header, const std::string& language, const std::string& toolchain) {
    const std::string name = filepath::Base(header).str();
    if (toolchain == "msvc") return name + (language == "c" ? ".c" : ".cxx") + ".pch";
    return name + (toolchain == "clang" ? ".pch" : ".gch");
}

std::optional<std::vector<Value>> WithoutPrecompiledHeader(const FieldValues& fields, std::span<const Value> run) {
    const Value* h = pchHeader(fields);
    const Value* p = precompiled(fields);
    if (!h || !p) return std::nullopt;
    auto names = [&](const Value& a) {
        return std::any_of(a.segments.begin(), a.segments.end(),
                           [&](const Segment& s) { return s.kind == Segment::Kind::path && s.producer == p->producer && s.text == p->text; });
    };
    auto at = std::find_if(run.begin(), run.end(), names);
    if (at == run.end()) return std::nullopt;
    const std::size_t k = static_cast<std::size_t>(at - run.begin());
    // Where its options start and end (pchOptions, msvcCompile).
    std::size_t from = k, to = k + 1;
    std::vector<Value> forced;
    if (k >= 2 && run[k].segments.front().kind == Segment::Kind::text && run[k].segments.front().text == "/Fp") {
        from = k - 2;  // /Yu, /FI, /Fp
        forced.push_back(withPath("/FI", *h));
    } else if (k >= 1 && (isText(run[k - 1], "-include") || isText(run[k - 1], "-include-pch"))) {
        from = k - 1;
        if (k + 1 < run.size() && isText(run[k + 1], "-Winvalid-pch")) to = k + 2;
        forced.push_back(text("-include"));
        forced.push_back(withPath("", *h));
    } else {
        return std::nullopt;
    }
    std::vector<Value> out(run.begin(), run.begin() + static_cast<std::ptrdiff_t>(from));
    out.insert(out.end(), forced.begin(), forced.end());
    out.insert(out.end(), run.begin() + static_cast<std::ptrdiff_t>(to), run.end());
    return out;
}

}  // namespace jolt::cxx
