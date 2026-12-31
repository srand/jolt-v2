// Jolt's own pkg-config (PKGCONFIG-001, PKGCONFIG-002): a reader of .pc
// files with pkg-config's semantics for variables, Requires, version
// comparison and --static, and the program that rule.cmake's and
// rule.meson's jobs find first on their PATH. That program is the running
// jolt executable itself, shown in the job's sandbox as
// JobDir/bin/pkg-config: started under the name pkg-config, it answers as
// pkg-config (ProgramMain), searching only the directories Jolt lists in
// JobDir/path and the system library modules in JobDir/syslib. The
// machine's pkg-config or pkgconf is never run.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::pkgconfig {

// Where a job sees Jolt's pkg-config: bin/pkg-config, the program; path,
// the directories of its dependencies' .pc files, one per line, in
// dependency order; and syslib/, the modules of its system libraries
// (PKGCONFIG-002), searched after them. The same on every machine.
inline constexpr const char* JobDir = "/jolt/pkgconfig";
// The name, among a job's files (dsl::DeclaredJob::files), of the list of
// directories its pkg-config searches: Jolt writes it as JobDir/path.
inline constexpr const char* PathFile = "jolt-pkgconfig-path";

// Changed whenever pkg-config answers something else for the same .pc files:
// the fingerprints of the jobs that ask it cover it (PKGCONFIG-001 rule 7).
inline constexpr int AnswersVersion = 2;
// The name, among the files of the job of rule.cmake or rule.meson that
// installs a task's tree, of the list of the modules that name its
// libraries, which Jolt resolves after the install step (TaskLibraries,
// CMAKE-001, MESON-001).
inline constexpr const char* ModulesFile = "jolt-pkgconfig-modules";
// The pkg-config version it reports to --version and
// --atleast-pkgconfig-version.
inline constexpr const char* Version = "0.29.2";

// pkg-config's version comparison (rpmvercmp): <0, 0 or >0.
int CompareVersions(std::string_view a, std::string_view b);

// A module, optionally with a version constraint: "glib-2.0 >= 2.70".
struct Constraint {
    std::string name;
    std::string op;  // "", "=", "!=", "<", "<=", ">" or ">="
    std::string version;
    std::string String() const { return op.empty() ? name : name + " " + op + " " + version; }
};
// A list of modules as Requires and the command line give them, separated
// by commas or spaces.
std::variant<std::vector<Constraint>, std::string> ParseConstraints(std::string_view text);
bool Satisfies(const std::string& version, const Constraint& c);

// Flags as a .pc file writes them, split as a shell splits words.
std::vector<std::string> SplitFlags(std::string_view text);
// A flag as pkg-config prints it, with the characters a shell would split
// or expand escaped.
std::string QuoteFlag(const std::string& flag);

// A parsed .pc file, its variables and fields expanded.
struct Module {
    // The staged install tree of a dependency's module (Parse with relocate),
    // which the paths it installed to are below; empty for others.
    std::string tree;
    std::string name;  // the file's name without .pc
    std::string file;
    std::vector<std::pair<std::string, std::string>> variables;  // in order
    std::map<std::string, std::string> fields;                   // Name, Version, Requires, Cflags, Libs, ...
    std::string Field(const std::string& key) const;
    std::optional<std::string> Variable(const std::string& name) const;
};

// Parses the text of file, the module name. With relocate, as pkg-config's
// --define-prefix: if the file is in a directory named pkgconfig, prefix is
// the directory two levels above it, whatever the file says, and the value
// of each later variable that is the prefix the file gave, or /install, where
// the rules install to, or a path below one of them starts with that
// directory instead (PKGCONFIG-001 rule 5).
std::variant<Module, std::string> Parse(const std::string& text, const std::string& name, const std::string& file, bool relocate);

// A directory of .pc files, and whether the prefix of the files in it is
// relocated (Parse).
struct SearchDir {
    std::string dir;
    bool relocate = false;
};

// Finds modules in its directories, in order, and nowhere else. With a
// root, the directories are paths inside that directory, an image's root
// file system (SANDBOX-008): their files are read below it, and a module's
// file and ${pcfiledir} are its path inside the root, as a job that runs
// with the root as / sees it.
class Resolver {
public:
    explicit Resolver(std::vector<SearchDir> dirs, std::string root = {}) : dirs_(std::move(dirs)), root_(std::move(root)) {}
    // The module; nothing if no directory has it; an error if its file
    // can't be read or parsed.
    std::variant<const Module*, std::monostate, std::string> Find(const std::string& name);

private:
    std::vector<SearchDir> dirs_;
    std::string root_;
    std::map<std::string, std::unique_ptr<Module>> found_;
};

// The directories a system library's module is searched in, in order
// (PKGCONFIG-002): those of pkg_config_path (colon-separated), then the
// pkgconfig/ subdirectory of each of the toolchain's default library
// directories, then <prefix>/share/pkgconfig for the prefix of each, the
// directory above its last lib* part. Inside an image (SANDBOX-008), where
// pkg_config_path is the image's and the directories are paths inside its
// root, then also pkg-config's default directories that aren't listed yet:
// /usr/local/lib/<target>/pkgconfig, /usr/local/lib/pkgconfig,
// /usr/local/share/pkgconfig, /usr/lib/<target>/pkgconfig,
// /usr/lib64/pkgconfig, /usr/lib/pkgconfig and /usr/share/pkgconfig, for
// the toolchain's target, as x86_64-linux-gnu (the <target> ones only with
// a target). Each directory once, cleaned.
std::vector<std::string> SyslibSearchDirs(const std::string& pkg_config_path, const std::vector<std::string>& library_dirs, bool image = false,
                                          const std::string& target = {});

// The message pkg-config gives for a module it doesn't find.
std::string NotFound(const std::string& name);

// The modules given and those they require, transitively: Requires, and
// with static, Requires.private too, in pkg-config's order (each module
// before those it requires); and their flags, with pkg-config's system
// directories (-I/usr/include, -L/usr/lib, -L/lib) left out and
// consecutive duplicates removed. With static, libs also hold Libs.private.
struct Flags {
    std::vector<const Module*> modules;
    std::vector<std::string> cflags;
    std::vector<std::string> libs;
};
std::variant<Flags, std::string> Collect(Resolver& r, const std::vector<Constraint>& wanted, bool static_);

// A module resolved on the machine for a system library (PKGCONFIG-002):
// its version and variables, and the flags --cflags, --libs and
// --static --libs give for it, its requires resolved.
struct Resolved {
    std::string module;
    std::string version;
    std::vector<std::pair<std::string, std::string>> variables;
    std::vector<std::string> cflags, libs, static_libs;
};
std::variant<Resolved, std::string> Resolve(Resolver& r, const std::string& module);
// A .pc file that gives the resolved module's flags without requiring
// other modules, for the syslib directory of a job's pkg-config.
std::string Flattened(const Resolved& m);

// The directories of the -I and -L flags of flags, as -I<dir> or -I <dir>,
// each replaced with what to gives for it. A directory that to gives
// nothing for stays as it is, and the first one is returned. Other flags
// stay as they are (DSL-040 rules 6 and 7).
std::optional<std::string> RelocateDirs(std::vector<std::string>& flags, const std::function<std::optional<std::string>(const std::string&)>& to);
// A directory as pkg-config's PKG_CONFIG_SYSROOT_DIR makes it: an absolute
// one below sysroot, any other as it is; cleaned (DSL-040 rule 6).
std::string InSysroot(const std::string& dir, const std::string& sysroot);

// The libraries of a rule.cmake or rule.meson task that sets pkgconfig
// (CMAKE-001, MESON-001), from its installed modules: the job that installs
// its tree writes them to LibsFile at the top of its ${out}, which its
// archive artifact names; a job that links reads that file where the
// artifact is staged, in place of the archives (ExpandLibraries in the
// executor).
inline constexpr const char* LibsFile = "jolt-pkgconfig.libs";
struct Libraries {
    // Its own libraries, relative to the job's ${out}
    // (install/lib/lib<name>.a), in pkg-config's order.
    std::vector<std::string> files;
    // The -L directories of its own install, relative to ${out}.
    std::vector<std::string> libdirs;
    // The other -l names, such as pthread, in order.
    std::vector<std::string> libs;
    // Its other link flags, in order.
    std::vector<std::string> flags;
};
// Resolves modules, as pkg-config --static --libs gives them together,
// after the install step: searching out/install/lib/pkgconfig and
// out/install/share/pkgconfig, relocated, then dirs, so that Requires and
// Requires.private are followed across dependencies too. out is the job's
// ${out} on this machine, and installs the directories where its
// dependencies' install trees are, there. Each -l name is found in the -L
// directories given, in order, then in out/install/lib, as lib<name><ext>:
// one in out is one of the task's files; one in an install of installs is
// left to that dependency's artifact; any other goes to libs. -L
// directories in out go to libdirs, those of installs are left out, and
// every other flag goes to flags. Of a file or name given twice, the last
// is kept, the order static libraries link in. An error names the module
// that isn't found.
std::variant<Libraries, std::string> TaskLibraries(const std::vector<std::string>& modules, const std::string& out, const std::vector<SearchDir>& dirs,
                                                   const std::vector<std::string>& installs, const std::string& ext);
// LibsFile's text, and back.
std::string EncodeLibraries(const Libraries& l);
std::variant<Libraries, std::string> DecodeLibraries(std::string_view text);

// pkg-config's command line: args without the program name. Writes what
// pkg-config prints to out and err, and returns its exit status.
int Main(const std::vector<std::string>& args, const std::vector<SearchDir>& dirs, std::string& out, std::string& err);

// The directories a job's pkg-config searches: those dir/path lists, dir
// being JobDir or, off Linux, where the job has it (SANDBOX-001 rule 18),
// then dir/syslib.
std::vector<SearchDir> JobSearch(const std::string& dir);

// Runs Main if the program was started under the name pkg-config, as a
// job runs it; every main() of a program that may run jobs calls this
// first, and returns its exit code if it gives one.
std::optional<int> ProgramMain(int argc, char** argv);

}  // namespace jolt::pkgconfig
