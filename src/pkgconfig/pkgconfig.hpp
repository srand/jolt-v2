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

#include <filesystem>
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
    std::string name;  // the file's name without .pc
    std::filesystem::path file;
    std::vector<std::pair<std::string, std::string>> variables;  // in order
    std::map<std::string, std::string> fields;                   // Name, Version, Requires, Cflags, Libs, ...
    std::string Field(const std::string& key) const;
    std::optional<std::string> Variable(const std::string& name) const;
};

// Parses the text of file, the module name. With relocate, as pkg-config's
// --define-prefix: if the file is in a directory named pkgconfig, prefix is
// the directory two levels above it, whatever the file says, and the value
// of each later variable that starts with the prefix the file gave starts
// with that directory instead (PKGCONFIG-001).
std::variant<Module, std::string> Parse(const std::string& text, const std::string& name, const std::filesystem::path& file, bool relocate);

// A directory of .pc files, and whether the prefix of the files in it is
// relocated (Parse).
struct SearchDir {
    std::filesystem::path dir;
    bool relocate = false;
};

// Finds modules in its directories, in order, and nowhere else.
class Resolver {
public:
    explicit Resolver(std::vector<SearchDir> dirs) : dirs_(std::move(dirs)) {}
    // The module; nothing if no directory has it; an error if its file
    // can't be read or parsed.
    std::variant<const Module*, std::monostate, std::string> Find(const std::string& name);

private:
    std::vector<SearchDir> dirs_;
    std::map<std::string, std::unique_ptr<Module>> found_;
};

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

// pkg-config's command line: args without the program name. Writes what
// pkg-config prints to out and err, and returns its exit status.
int Main(const std::vector<std::string>& args, const std::vector<SearchDir>& dirs, std::string& out, std::string& err);

// The directories a job's pkg-config searches: those JobDir/path lists,
// then JobDir/syslib.
std::vector<SearchDir> JobSearch();

// Runs Main if the program was started under the name pkg-config, as a
// job runs it; every main() of a program that may run jobs calls this
// first, and returns its exit code if it gives one.
std::optional<int> ProgramMain(int argc, char** argv);

}  // namespace jolt::pkgconfig
