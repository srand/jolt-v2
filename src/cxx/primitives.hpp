// The primitives cxx.compile, cxx.archive and cxx.link (CXX-004), cxx.scan
// (CXX-006), cxx.tidy (CXX-010), cxx.pch (CXX-016), cmake
// (CMAKE-001, src/cmake/cmake.hpp), cmake.configure, cmake.import and
// cmake.install (CMAKE-002, src/cmake/native.hpp), meson, meson.configure,
// meson.import and meson.install (MESON-001, MESON-002, src/meson/meson.hpp),
// ninja.import (NINJA-001, src/ninja/ninja.hpp),
// autotools.configure and autotools.build (AUTOTOOLS-001,
// src/autotools/autotools.hpp),
// http (DOWNLOAD-001,
// src/download/download.hpp, which runs no command), patch (PATCH-001,
// src/patch/patch.hpp, which runs no command), git (DOWNLOAD-002,
// src/download/git.hpp, which runs no command of the recipe) and googletest.run,
// googletest.list, googletest.suite and googletest.report (CXX-007, CXX-008,
// src/cxx/googletest.hpp), and oci.pull and oci.push (DOCKER-002,
// DOCKER-003, src/oci/oci.hpp, which run no command), go.modules
// (GO-003, src/golang/modules.hpp, which runs no command), the Go rules'
// primitives (GO-001, GO-002, src/golang/primitives.hpp), protobuf.generate
// (PROTO-001, PROTO-002, src/protobuf/primitives.hpp), and the Rust
// rules' (RUST-001, RUST-002, src/rust/primitives.hpp; rust.crates, which
// runs no command, RUST-003, src/rust/crates.hpp): their fields,
// and the
// commands they run,
// which own the differences between toolchains. A primitive job becomes an
// ordinary job whose command is symbolic: the toolchain's programs and the
// job's directories are placeholders, and its sources are paths (DSL-008).
#pragma once

#include "dsl/value.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::cxx {

// Whether kind is a primitive job kind.
bool IsPrimitive(const std::string& kind);

// Whether Jolt runs a job of this primitive kind itself, without a command,
// a sandbox or the configuration's toolchain: http (DOWNLOAD-001), patch
// (PATCH-001), git (DOWNLOAD-002, which runs the machine's git but no command
// of the recipe), cmake.import (CMAKE-002), meson.import (MESON-002), googletest.report
// (CXX-008), oci.pull (DOCKER-002), oci.push (DOCKER-003), http.put
// (PUBLISH-001, src/publish/put.hpp), go.modules
// and go.report (GO-003, GO-002), rust.crates and rust.report
// (RUST-003, RUST-002), and cxx.embed_header (CXX-014). cxx.embed isn't
// one: it runs no command either, but reads the toolchain's kind and
// version, which choose #embed or a byte array.
bool RunsNoCommand(const std::string& kind);

// Whether a job of this primitive kind creates jobs when it runs, which the
// jobs that read its outputs read instead (ADR-0004): cmake.import, whose
// jobs are the edges of a CMake project's Ninja graph (CMAKE-002),
// meson.import, likewise for a Meson project (MESON-002), ninja.import,
// likewise for a Ninja build file (NINJA-001), and
// cxx.scan, whose source's compile is created once the scans of its task
// and the modules artifacts it sees are known (CXX-006), and
// googletest.list, whose jobs are a googletest program's test suites
// (CXX-008), and go.list and rust.list, whose jobs test one package each
// (GO-002, RUST-002).
bool CreatesJobs(const std::string& kind);

// A field of a primitive, typed like a param.
struct FieldDecl {
    std::string name;
    dsl::ValueType type;
    std::vector<std::string> allowed;  // for a string: its allowed values, if limited
    bool required = false;
    // A path field that names a directory, as rule.cmake's srcdir: a path
    // into a job's output without a trailing "/", as src.dir / "c" gives
    // (DSL-002), names the directory below it (a directory output ends
    // with "/", DSL-008).
    bool directory = false;
};

// The fields of a primitive job kind, in the order the requirement lists them.
const std::vector<FieldDecl>& Fields(const std::string& kind);

using FieldValues = std::map<std::string, dsl::Value>;

// The headers a task's compiles may read (IDENT-002): the task's headers and
// those of the headers artifacts of its dependencies, each once, in the
// order first listed. Every compile of the task shares the one list: its
// inputs are its source followed by it (InputsOf), not a copy of it.
//
// The list may be one in runs of other lists' values (dsl::KeepLastOf),
// as that of a task with many dependencies is: it stays that, and the
// headers are then held once, by the tasks they are of, however many task
// instances have them as candidates.
class CandidateHeaders {
public:
    CandidateHeaders() = default;
    // The headers as listed; a header listed again is dropped.
    CandidateHeaders(std::vector<dsl::Value> headers) : CandidateHeaders(dsl::CowVector<dsl::Value>(std::move(headers))) {}
    // The same, of a list that others hold too: it is the list of List()
    // itself, not a copy and not made, unless it lists a header again.
    explicit CandidateHeaders(dsl::CowVector<dsl::Value> headers);
    explicit CandidateHeaders(std::shared_ptr<const std::vector<dsl::Value>> headers) : CandidateHeaders(dsl::CowVector<dsl::Value>(std::move(headers))) {}
    CandidateHeaders(std::initializer_list<dsl::Value> headers) : CandidateHeaders(std::vector<dsl::Value>(headers)) {}

    std::size_t size() const { return data_ ? data_->list.size() : 0; }
    bool empty() const { return size() == 0; }
    // Each header once, in the order first listed: a list in runs is made
    // for it.
    const std::vector<dsl::Value>& Values() const;
    bool Contains(const dsl::Value& v) const;
    // The inputs of a compile of source: source, then every candidate
    // header but source, in order; the headers are shared. With own, the
    // compile's own candidates (its candidates field, CXX-004), those that
    // are neither source nor a candidate header, once each, after source.
    dsl::ValueList InputsOf(const dsl::Value& source, const std::vector<dsl::Value>& own = {}) const;
    // The list, to share read-only, as a list value's items can
    // (dsl::CowVector): not made if it is in runs.
    const dsl::CowVector<dsl::Value>& List() const;
    // The same as a vector, which a list in runs is made for.
    std::shared_ptr<const std::vector<dsl::Value>> Shared() const;

private:
    struct Data {
        dsl::CowVector<dsl::Value> list;
        // The upper half of each header's hash, sorted: a header whose
        // isn't among them isn't in the list.
        std::vector<std::uint32_t> hashes;
    };
    std::shared_ptr<const Data> data_;
};

struct Context {
    std::string toolchain;  // gcc, clang or msvc
    std::string target_os;
    std::string target_arch;
    // The configuration's execution platform (DSL-005), for the rules that
    // can't cross-compile, as rule.meson (MESON-001).
    std::string exec_os;
    std::string exec_arch;
    std::string task_name;  // for the names of archives, libraries and executables
    bool sysroot = false;   // the toolchain has a sysroot (DSL-016, DSL-005)
    // An msvc toolchain's include and library directories, from its task's
    // export (DSL-016): passed on the command line (CXX-004 rule 10).
    std::vector<dsl::Value> toolchain_incpaths, toolchain_libpaths;
    std::string task_dir;   // the workspace path of the task's recipe directory
    // The directory of the task's workspace, relative to the workspace
    // root: an included workspace's (DSL-022), empty for the root's. A
    // cxx.tidy job's .clang-tidy files and its output's name are of its
    // source's workspace (CXX-010 rules 4 and 7).
    std::string workspace_dir;
    // The headers a compile may read: the task's headers and those of the
    // headers artifacts of its dependencies (IDENT-002).
    CandidateHeaders candidate_headers;
    // The language of the compile job that produces a generated object, if
    // it is one of the task's own compiles.
    std::function<std::optional<std::string>(const dsl::Value& object)> object_language;
    std::string config_name;  // for errors
    // The files below a directory of the workspace, sorted, as glob("<dir>/**")
    // finds them without the output directory .jolt (CMAKE-001).
    std::function<std::vector<std::string>(const std::string& dir)> files_below;
    // As files_below, with the symbolic links below the directory too, by
    // their own paths and never followed: a build context (DOCKER-001,
    // CACHE-004).
    std::function<std::vector<std::string>(const std::string& dir)> entries_below;
    // The task whose bin artifact's program a path is, among the tasks the
    // task requires; nothing if it is none's (CXX-007).
    std::function<std::optional<std::string>(const dsl::Value& program)> program_task;
    // The text of a workspace file, if it can be read: a Dockerfile
    // (DOCKER-001).
    std::function<std::optional<std::string>(const std::string& path)> read_file;
    // The target its rust toolchain's definition sets, empty for the
    // configuration's default (RUST-001).
    std::string rust_target;
    // The target its zig toolchain's definition sets, empty for the
    // configuration's default (ZIG-001 rule 5), and whether it names a
    // C/C++ toolchain, whose target's abi a zig job with cc builds for.
    std::string zig_target;
    bool has_cxx_toolchain = false;
    // The name of that C/C++ toolchain if a task provides it (DSL-016),
    // whose target isn't known when the task is evaluated (ZIG-001 rule 5).
    std::string cxx_task_toolchain;
};

// The command of a primitive job: its run arguments, inputs and outputs.
struct Command {
    std::vector<dsl::Value> run;
    dsl::ValueList inputs;  // a compile's ends with its candidate headers, shared
    std::vector<std::string> outputs;  // relative to ${out}
    // Files it may read that count in its base fingerprint by path only,
    // and the depfile, relative to ${out}, that names those it read
    // (IDENT-002): a go.build job's (GO-001). Both or neither.
    std::vector<dsl::Value> candidates;
    std::string depfile;
    std::string language;              // for a compile: c, c++ or asm
    // A command of several steps: each step's name and number of arguments
    // of run (DSL-008's DeclaredJob::steps).
    std::vector<std::pair<std::string, std::size_t>> steps;
    std::vector<std::string> hosts;            // host programs it runs (DSL-015)
    std::vector<std::string> system_programs;  // as /bin/sh
    // Files written into ${tmp} before it runs, as DSL-008's
    // DeclaredJob::files: a module mapper (CXX-006).
    std::vector<std::pair<std::string, std::vector<dsl::Value>>> files;
};

// The arguments of cxx.warnings for a compile of a source of language
// (c, c++ or asm) with the toolchain kind gcc, clang or msvc (CXX-004 rule
// 8, CXX-011 rule 1).
std::vector<std::string> WarningFlags(const std::string& toolchain, const std::string& warnings, const std::string& language);

// The arguments of cxx.sanitizers for a compile, and for a link, with the
// toolchain kind (CXX-011 rule 2).
std::vector<std::string> SanitizerCompileFlags(const std::string& toolchain, const std::vector<std::string>& sanitizers);
std::vector<std::string> SanitizerLinkFlags(const std::string& toolchain, const std::vector<std::string>& sanitizers);

// The error of CXX-011 rule 3 for the sanitizers of ctx's task, naming the
// task, the values and the configuration's toolchain, or nothing.
std::optional<std::string> CheckSanitizers(const std::vector<std::string>& sanitizers, const Context& ctx);

// The command for a primitive job with these fields, or an error message.
std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& fields, const Context& ctx);

// The linker's run path argument of a program or shared library for an os
// that isn't windows (DSL-037 rules 11 and 12): an executable finds its
// shared libraries in ../lib, the lib artifact beside its bin, and a shared
// library those it needs beside it: -Wl,-rpath,$ORIGIN/../lib or
// -Wl,-rpath,$ORIGIN, with @loader_path for macos.
std::string RunPath(const std::string& os, bool executable);

// The module a compile of a source provides, and those it imports (CXX-006).
struct ModuleUse {
    std::optional<std::string> provides;  // with the BMI it writes
    struct Import {
        std::string name;
        dsl::Value bmi;  // the providing compile's output
    };
    std::vector<Import> imports;  // directly or through the modules those import
};

// The command of the compile that a cxx.scan job with these fields creates
// for its source, which provides and imports modules as use says (CXX-006).
std::variant<Command, std::string> ModuleCompile(const FieldValues& fields, const Context& ctx, const ModuleUse& use);

// The file a cxx.scan job writes, its scan result: the source's object name
// with .ddi instead of .o (CXX-006).
std::string ScanResultName(const dsl::Value& source, const Context& ctx);

// The object a compile of source writes (CXX-004).
std::string ObjectName(const dsl::Value& source, const Context& ctx);

// The language a source's extension implies (CXX-002): c, c++ or asm;
// nothing for any other extension.
std::optional<std::string> LanguageOf(const std::string& path);

// Whether a file of cxx.sources with this path is a header source when its
// cxx.language isn't set (CXX-012 rule 1): its extension is .h, .hh, .hpp,
// .hxx, .h++, .inl, .ipp or .tpp. rule.cxx.library and rule.cxx.executable
// give it no compile, scan or object, and rule.cxx.tidy no job; it is a
// candidate of the task's compiles.
bool IsHeaderSource(const std::string& path);

// Whether a compile of this language with this toolchain counts the files
// of its candidates field by content as well as by path, whether or not
// its compiler reports reading them: an assembly source's (gcc's and
// clang's dependency file doesn't name what .incbin reads), and every
// compile with msvc (IDENT-002 rule 15).
bool CandidatesCountByContent(const std::string& language, const std::string& toolchain);

// Whether a link with this toolchain for this target encloses its archive
// files, shared libraries and libs in -Wl,--start-group ...
// -Wl,--end-group: gcc and clang on every target but macOS (CXX-004
// rule 14).
bool LinkGroups(const std::string& toolchain, const std::string& target_os);

// The placeholders of an msvc toolchain's programs (CXX-004 rules 3, 13
// and 14), and of the options that depend on which programs it has, which
// the machine that runs the job substitutes once it knows them (DSL-008):
// clang-cl, which reports itself as clang, maps paths with
// /clang:-ffile-prefix-map= instead of /pathmap: (CXX-001 rule 3) and gets
// the toolchain's include directories with /imsvc instead of /I; llvm-lib
// gets no /Brepro (CXX-004 rule 13), and lld-link no /pathmap. clang-cl
// also gets /clang:-gno-codeview-command-line, as its CodeView debug
// information records its command line, with the job's real paths, which
// the prefix maps don't cover (CXX-004 rule 15), its object's name at the
// fixed output directory, which its debug information records and the
// prefix maps don't map either (CXX-001 rule 3), and "--" before the
// source, so that a path that starts with / isn't read as an option, and,
// in a cxx.pch job, -Xclang=-fno-pch-timestamp, so that the precompiled
// header records no file times, which a compile on another machine, or
// with its stub source written again, would not match (CXX-016 rule 8). An
// argument whose placeholder substitutes nothing is left out.
inline constexpr const char* MsvcCl = "toolchain.cl";
inline constexpr const char* MsvcLink = "toolchain.link";
inline constexpr const char* MsvcLib = "toolchain.lib";
inline constexpr const char* MsvcPathmap = "toolchain.pathmap";
inline constexpr const char* MsvcSysInclude = "toolchain.sysinclude";
inline constexpr const char* MsvcLibRepro = "toolchain.lib_brepro";
inline constexpr const char* MsvcLinkPathmap = "toolchain.link_pathmap";
inline constexpr const char* MsvcNoCommandLine = "toolchain.no_command_line";
inline constexpr const char* MsvcInputs = "toolchain.inputs";
inline constexpr const char* MsvcObjectName = "toolchain.object_name";
inline constexpr const char* MsvcPchNoTimestamp = "toolchain.pch_no_timestamp";
// lld-link's /pdbsourcepath: with the fixed path of the link's directory,
// which it records in the PDB in place of the real one (CXX-001 rule 3);
// Microsoft's link maps it with /pathmap instead.
inline constexpr const char* MsvcPdbSourcePath = "toolchain.pdbsourcepath";
// An argument that stands for an installed msvc's include directories,
// each with /I, or its library directories, each with /LIBPATH: (CXX-009
// rule 4, CXX-004 rule 10), as the machine that runs the job finds them:
// those of an msvc compile or link whose toolchain names none (no task
// provides it). For an msvc toolchain from a task they stand for nothing.
inline constexpr const char* MsvcInstalledIncludes = "toolchain.msvc_includes";
inline constexpr const char* MsvcInstalledLibpaths = "toolchain.msvc_libpaths";

// What an msvc toolchain's programs report themselves as.
struct MsvcFlavor {
    bool clang_cl = false;  // its cl is clang-cl
    bool llvm_lib = false;  // its lib is llvm-lib
    bool lld_link = false;  // its link is lld-link
};

// The substitution of an msvc option placeholder for a toolchain of this
// flavor: empty for an argument that is left out; nothing for a name that
// isn't one.
std::optional<std::string> MsvcOption(const std::string& placeholder, const MsvcFlavor& flavor);

// The lines of msvc's /showIncludes output ("Note: including file:"),
// which are taken out of output; returns the files they name (CXX-004 rule
// 12, IDENT-002 rule 5).
std::vector<std::string> TakeShowIncludes(std::string& output, std::string_view note = "Note: including file:");

// A cxx.tidy job's placeholders (CXX-010), which the machine that runs it
// substitutes: the toolchain's clang-tidy (rule 9); the options that limit
// the files it reports to those of the source's workspace, as the job sees
// them there (rule 5); and the target and system include directories of
// the toolchain's driver of the source's language, which give clang-tidy
// the toolchain's headers (rule 3, IDE-002 rule 7). The last two stand for
// several arguments, or none.
inline constexpr const char* TidyPlaceholder = "toolchain.clang_tidy";
inline constexpr const char* TidyHeadersPlaceholder = "toolchain.clang_tidy_headers";
inline constexpr const char* TidySystemPlaceholder = "toolchain.clang_tidy_system";

// The name of the empty file a successful cxx.tidy job of source writes:
// its path relative to its workspace's root, with .tidy appended (CXX-010
// rule 7).
std::string TidyOutputName(const dsl::Value& source, const Context& ctx);

// The .clang-tidy files that clang-tidy reads for a source of the
// workspace, by their workspace paths: the nearest one in its directory or
// a parent directory up to the root of its workspace, and those it
// inherits from (InheritParentConfig), never one outside the workspace
// (CXX-010 rule 4). read gives a workspace file's text, nothing if there
// is none.
std::vector<std::string> TidyConfigFiles(const std::string& source, const std::string& workspace_dir,
                                         const std::function<std::optional<std::string>(const std::string&)>& read);

// The diagnostics clang-tidy's output reports: its warnings and errors,
// each a line that names its check in brackets, compiler diagnostics
// (clang-diagnostic-*) among them; notes don't count (CXX-010 rule 6).
std::size_t TidyDiagnostics(std::string_view output);

// Whether line, without its newline, is one of clang-tidy's summary lines,
// which the output of a cxx.tidy job doesn't show (CXX-010 rule 6):
// "<n> warning(s)[ and <m> error(s)] generated.", "<n> error(s) generated.",
// "Suppressed <n> warnings (...)." and its "Use -header-filter=.*" hint.
bool IsTidySummaryLine(std::string_view line);

// The archiver of a gcc or clang toolchain that knows its LTO objects,
// gcc-ar or llvm-ar, which cxx.archive runs with cxx.lto (CXX-013 rule 3,
// CXX-004 rule 13); the machine that runs the job substitutes it.
inline constexpr const char* LtoArchiver = "toolchain.lto_ar";

// Precompiled headers (CXX-016). A cxx.pch job compiles the header of
// cxx.pch (or cxx.c_pch) with the task-scope settings of a compile of
// its language: its fields are a compile's, with the header as source and
// language c++ or c. A compile's field pch names the header it
// force-includes, and pch_use says whether its per-file values are the
// task-scope values, so that it uses the precompiled header; the rule's
// cxx.pch job of its language then gives it the field precompiled, the
// precompiled header to read (PrecompiledField), which no recipe sets.
inline constexpr const char* PrecompiledField = "precompiled";
// After a path to gcc's .gch in an argument: that path without its .gch,
// which -include names so that gcc finds the .gch in its place (rule 6).
inline constexpr const char* GchStemPlaceholder = "cxx.gch_stem";

// The precompiled header a cxx.pch job of header writes for a language (c
// or c++) with the toolchain kind: <header file name>.gch with gcc,
// <header file name>.pch with clang, and with msvc <header file
// name>.<cxx or c>.pch, whose object is the same name with .obj appended
// (rules 6 to 8).
std::string PchName(const std::string& header, const std::string& language, const std::string& toolchain);

// A compile's arguments as jolt compdb gives them (IDE-002, CXX-016 rule
// 15): run with the options that use its precompiled header replaced by
// the force-include of the header; nothing for a compile that uses none.
std::optional<std::vector<dsl::Value>> WithoutPrecompiledHeader(const FieldValues& fields, std::span<const dsl::Value> run);

// The placeholders of a link that splits its program's debug information
// (CXX-015), which the machine that runs the job substitutes: the
// toolchain's objcopy (llvm-objcopy for clang), and on macOS its dsymutil
// and strip; and Jolt's helper that runs objcopy (src/cxx/splitdebug.hpp).
// The directory of the debug artifact that holds the debug files by build
// ID, as gdb and debuginfod look them up (rule 4).
inline constexpr const char* ObjcopyPlaceholder = "toolchain.objcopy";
inline constexpr const char* DsymutilPlaceholder = "toolchain.dsymutil";

// Whether what the dsymutil step of a link was denied is its search for the
// application bundle that the file it reads, linked, might be part of: to
// list a directory above it (SANDBOX-001 rule 14). access is a
// sandbox::Violation's.
bool IsBundleSearch(const std::string& access, const std::string& target, const std::string& linked);
inline constexpr const char* StripPlaceholder = "toolchain.strip";
inline constexpr const char* SplitHelperPlaceholder = "cxx.split_helper";
inline constexpr const char* BuildIdDir = ".build-id";

// The link group's arguments (CXX-004 rule 14).
inline constexpr const char* StartGroup = "-Wl,--start-group";
inline constexpr const char* EndGroup = "-Wl,--end-group";

// Where the cflags of a compile's (or scan's) system libraries described
// by pkgconfig go in its run: the index of its first flag, so that they
// come after its other arguments and before its flags (CXX-002 rule 5,
// PKGCONFIG-002 rule 3). nflags is the number of its flags field's values.
// Nothing for a run that doesn't end as Translate makes it.
std::optional<std::size_t> FlagsAt(const std::string& kind, std::span<const dsl::Value> run, std::size_t nflags);

// Where the libs of a link's system libraries described by pkgconfig go in
// its run: after its own libs, inside its link group if it has one, and
// before its ldflags (CXX-003 rule 3, CXX-004 rule 14). nldflags is the
// number of its ldflags field's values; grouped says whether the run has a
// link group there.
struct LibsAt {
    std::size_t at = 0;
    bool grouped = false;
};
std::optional<LibsAt> LinkLibsAt(std::span<const dsl::Value> run, std::size_t nldflags);

// The program a link that splits its debug information (CXX-015) needs of
// the toolchain of a target os, besides its drivers: objcopy, or on macOS
// dsymutil and strip; none for a link that doesn't split, or with msvc.
std::vector<std::string> SplitDebugPrograms(const std::string& toolchain, const std::string& target_os, const FieldValues& link_fields);

}  // namespace jolt::cxx
