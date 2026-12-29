// A job's run written in Python: python [<script>, <arg>, ...] or
// python { <code> } in a rule's job block (DSL-025).
#pragma once

#include "dsl/rules.hpp"
#include "dsl/value.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace jolt::dsl {

// The files Jolt writes into a Python job's ${tmp} before it runs (the
// job's files, DeclaredJob::files): the bootstrap that runs the script or
// code, the values it makes the globals and the module jolt, and the code
// of a python { ... } block.
inline constexpr const char* PythonBootstrapFile = "jolt-python.py";
inline constexpr const char* PythonValuesFile = "jolt-python-values";
inline constexpr const char* PythonCodeFile = "jolt-python-code.py";

// What a Python job runs and the values it gets (DSL-025).
struct PythonRun {
    // python [...]: the script, a path, and its arguments, each a string
    // that may hold placeholders and paths, as run's arguments do.
    std::optional<Value> script;
    std::vector<Value> args;
    // python { ... }: the lines of its code, dedented (DedentPython), and
    // the name its traceback gives it, as <python block of rule.gen>.
    std::vector<std::string> code;
    std::string label;
    // The rule's params by short name, with their values for this job.
    std::vector<std::pair<std::string, Value>> params;
    Value deps = Value::Map({});  // the rule's view of the dependencies' artifacts (DSL-009)
    std::string task;             // the task instance's name
};

// Makes j a job that runs p with the host program python3 (DSL-015), which
// it adds to j's hosts: j's run, and its files, which hold the bootstrap,
// the values of its globals as of j's inputs and outputs, and the code;
// a script is added to j's inputs. Values stay symbolic, as arguments do,
// so that they count in j's fingerprint and are substituted on the machine
// that runs it (DSL-008).
void MakePythonJob(DeclaredJob& j, const PythonRun& p);

// Whether j runs Python (MakePythonJob).
bool RunsPython(const DeclaredJob& j);

// Adds the configuration attributes its task instance reads (DSL-006), by
// name, to a Python job's values as the global config. Does nothing to a
// job that doesn't run Python.
void AddPythonConfig(DeclaredJob& j, const std::vector<std::pair<std::string, Value>>& reads);

// The host program python3 as a Python job runs it when the workspace
// doesn't define it (DSL-025, DSL-015): found on PATH, with the standard
// library beside it readable (dirs = ["../lib/python3*"]). Nothing for any
// other name.
std::optional<HostDef> DefaultHost(const std::string& name);

// The bootstrap's source, for tests.
std::string_view PythonBootstrap();
// Python code that has os.mkdir, on Windows, make a directory with mode 0700
// as any other: Python makes it one that only its user may open, which a
// process in a job's AppContainer isn't, so that a job couldn't use the
// temporary directories that it makes with tempfile.
inline constexpr std::string_view PythonMkdir = R"py(import os

if os.name == "nt":

    def _mkdir(path, mode=0o777, *, dir_fd=None, _make=os.mkdir):
        _make(path, 0o777 if mode == 0o700 else mode)

    os.mkdir = _mkdir
)py";

}  // namespace jolt::dsl
