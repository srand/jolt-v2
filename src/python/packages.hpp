// The packages of a python toolchain (PYTHON-001): its requirements file in
// pip's hash-checking format, the wheels the python.wheels job fetches for
// it from a package index (the simple repository API), and the virtual
// environment the python.venv job installs them into.
//
// The python.wheels job runs the toolchain's interpreter in its sandbox,
// without network, with ProbeScript, which reports the tags it supports and
// the values of the environment markers; Jolt then evaluates the entries'
// markers, fetches the one wheel of each entry that the interpreter would
// install, checks its sha256 and the packages it requires, outside the
// sandbox (FetchWheels). The python.venv job runs the interpreter with
// VenvScript, which lays out the environment; Jolt then installs the
// wheels into it as pip installs a wheel, without running any code of the
// packages (InstallWheels).
#pragma once

#include "download/download.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::python {

// ---- the requirements file (PYTHON-001 rule 3)

// One entry: <name>[<extras>]==<version> [; <marker>] --hash=sha256:<hex>...
struct Requirement {
    std::string name;        // as written
    std::string normalized;  // Normalize(name)
    std::vector<std::string> extras;  // normalized
    std::string version;
    std::string marker;      // after ;, empty if none
    std::vector<std::string> hashes;  // sha256, lower-case hexadecimal
    int line = 0;            // where it starts
    std::string entry;       // its text, its continuation lines joined, without its options
};

// An entry the file can't have, as an evaluation error names it: its line,
// the entry and why.
struct RequirementError {
    int line = 0;
    std::string entry;
    std::string message;
};

// The entries of a requirements file, or the first that isn't allowed: one
// not pinned with ==, without a sha256 hash, a URL, path or editable
// requirement, an option line (-r, -c, -e, --index-url, --find-links...),
// or a second entry of one package.
std::variant<std::vector<Requirement>, RequirementError> ParseRequirements(std::string_view text);

// A package name normalized as the simple repository API compares them
// (PEP 503): lower case, each run of -, _ and . one -.
std::string Normalize(std::string_view name);

// ---- environment markers (PEP 508)

using MarkerEnv = std::map<std::string, std::string>;

// Whether the marker holds in env, with extra equal to one of extras, or
// to "" if there are none; an error says why it can't be read.
std::variant<bool, std::string> EvaluateMarker(std::string_view marker, const MarkerEnv& env, const std::vector<std::string>& extras = {});

// -1, 0 or 1 as version a is before, equal to or after b (PEP 440's
// release segments, then pre-, post- and dev-releases).
int CompareVersions(std::string_view a, std::string_view b);

// ---- wheels and the index

// A wheel's file name: <name>-<version>(-<build>)?-<python>-<abi>-<platform>.whl,
// its compressed tag sets expanded (py2.py3-none-any is py2-none-any and
// py3-none-any).
struct WheelName {
    std::string name;  // normalized
    std::string version;
    std::vector<std::string> tags;
};
std::optional<WheelName> ParseWheelName(std::string_view filename);

// A file of a project page of the simple repository API.
struct IndexFile {
    std::string filename;
    std::string url;     // absolute
    std::string sha256;  // from the URL's #sha256= fragment, if it has one
};

// The files a project page (HTML, PEP 503) links to, their URLs resolved
// against page_url.
std::vector<IndexFile> ParseSimpleIndex(std::string_view html, const std::string& page_url);

// The Requires-Dist values of a wheel's METADATA, as written.
std::vector<std::string> RequiresDist(std::string_view metadata);

// A Requires-Dist value: the name it requires (normalized) and its marker.
struct Dependency {
    std::string name;
    std::string marker;
};
std::optional<Dependency> ParseDependency(std::string_view requires_dist);

// The index the client gives python.wheels jobs (PYTHON-001 rule 5):
// https://pypi.org/simple when PIP_INDEX_URL is unset or empty, otherwise
// its value, without a trailing slash.
std::string IndexOf(const std::string& pip_index_url);
inline constexpr const char* DefaultIndex = "https://pypi.org/simple";

// An error naming PIP_INDEX_URL and its value if the index isn't an https
// URL.
std::optional<std::string> CheckIndex(const std::string& index);

// ---- what the interpreter reports

// The interpreter's view: the tags it supports, most preferred first, and
// the values of the environment markers.
struct Probe {
    std::vector<std::string> tags;
    MarkerEnv env;
};

// What ProbeScript writes, read back; an error says why it can't be.
std::variant<Probe, std::string> ParseProbe(std::string_view text);

// The scripts the jobs' interpreter runs, with only its standard library
// and without the site module: python -I -S -B <script> <file>.
std::string_view ProbeScript();
// <script> <venv> <file>: lays out the environment and writes its layout.
std::string_view VenvScript();

// The files of a job that Jolt writes into its ${tmp} (DSL-008 job files):
// the scripts, and the python.wheels job's requirements and index, which
// its fingerprint covers through them.
inline constexpr const char* ProbeFile = "jolt-python-probe.py";
inline constexpr const char* VenvFile = "jolt-python-venv.py";
inline constexpr const char* RequirementsFile = "jolt-python-requirements.txt";
inline constexpr const char* IndexFileName = "jolt-python-index";
// What the scripts write, in ${tmp}.
inline constexpr const char* ProbeOutput = "jolt-python-probe.out";
inline constexpr const char* LayoutOutput = "jolt-python-layout.out";

// The placeholder of the toolchain's interpreter in a command, and the
// field of a job that uses the environment of a toolchain with packages:
// the path of the environment's interpreter, which the placeholder then
// stands for (PYTHON-001 rule 9).
inline constexpr const char* InterpreterPlaceholder = "toolchain.python";
inline constexpr const char* EnvField = "python.env";
// The field of a job whose interpreter a task provides (PYTHON-001 rule
// 10): the path of the interpreter, an output of the task's job.
inline constexpr const char* TaskInterpreterField = "python.interpreter";

// ---- the python.wheels job, after its probe ran

// Fetches into dir, from the index, the one wheel of each entry whose
// marker holds that the interpreter would install, checking its sha256
// and the packages it requires against the file; tmp is a directory of its
// own. lock names the requirements file in errors. fetched, if given, gets
// the URLs fetched. An error names the package, its version and the reason.
std::optional<std::string> FetchWheels(const std::vector<Requirement>& reqs, const Probe& probe, const std::string& index, const std::string& lock,
                                       const std::string& dir, const std::string& tmp, const download::Options& o,
                                       std::vector<std::string>* fetched = nullptr);

// ---- the python.venv job, after VenvScript ran

// Where an environment's files go, relative to its directory, as
// VenvScript reports them (sysconfig's venv scheme).
struct Layout {
    std::string purelib, platlib, scripts, include, data;
    std::string version;  // X.Y
};
std::variant<Layout, std::string> ParseLayout(std::string_view text);

// Installs every wheel of wheels_dir into the environment venv as pip
// installs a wheel: its files, its .data directories and its console
// scripts, whose #! lines name the environment's interpreter at prefix,
// where jobs see the environment. No code of the packages runs.
std::optional<std::string> InstallWheels(const std::string& wheels_dir, const std::string& venv, const Layout& layout, const std::string& prefix);

}  // namespace jolt::python
