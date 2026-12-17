#include "dsl/python.hpp"

#include <algorithm>
#include <format>

namespace jolt::dsl {

namespace {

// The bootstrap that runs a Python job (DSL-025). It reads the values file,
// which MakePythonJob writes one record per line:
//   G<name>               a global, followed by its value
//   S<n>, P<n>            a str or a pathlib.Path of the n lines that follow:
//                         t<text>, escaped (\\, \n, \r), or r<value>, a
//                         placeholder's or a path's value on the machine
//                         that runs the job, as it is
//   B0, B1, I<n>, D<n>    a bool, an int, a float (seconds)
//   L<n>                  a list of the n values that follow
//   M<n>, N<n>            a dict of n entries, each K<key> (escaped) and its
//                         value; N's keys are also its attributes
constexpr std::string_view bootstrap = R"py(# Jolt runs a job written in Python with this bootstrap (DSL-025): the
# rule's values become the globals of the script or code and the module
# jolt, and it runs as the main module.
#   jolt-python.py <values> <cpus> script <script> [<arg>...]
#   jolt-python.py <values> <cpus> code <code> <name>
import linecache
import os
import pathlib
import sys
import traceback
import types


class Values(dict):
    """A dict whose keys are also its attributes: deps.headers.incpaths."""

    __slots__ = ()

    def __getattr__(self, name):
        try:
            return self[name]
        except KeyError:
            raise AttributeError(name) from None


def _unescape(s):
    out = []
    k = 0
    while k < len(s):
        c = s[k]
        if c == "\\" and k + 1 < len(s):
            n = s[k + 1]
            out.append("\n" if n == "n" else "\r" if n == "r" else n)
            k += 2
        else:
            out.append(c)
            k += 1
    return "".join(out)


def _load(file, cpus):
    with open(file, "rb") as f:
        lines = [l.decode("utf-8", "surrogateescape") for l in f.read().split(b"\n")]
    at = [0]

    def line():
        l = lines[at[0]]
        at[0] += 1
        return l

    def text(n):
        parts = []
        for _ in range(n):
            l = line()
            if l[0] == "r":
                parts.append(l[1:].replace("\x01cpus\x01", str(cpus)))
            else:
                parts.append(_unescape(l[1:]))
        return "".join(parts)

    def value():
        l = line()
        tag, rest = l[0], l[1:]
        if tag == "S":
            return text(int(rest))
        if tag == "P":
            return pathlib.Path(text(int(rest)))
        if tag == "B":
            return rest == "1"
        if tag == "I":
            return int(rest)
        if tag == "D":
            return float(rest)
        if tag == "L":
            return [value() for _ in range(int(rest))]
        if tag == "M" or tag == "N":
            d = Values() if tag == "N" else {}
            for _ in range(int(rest)):
                key = _unescape(line()[1:])
                d[key] = value()
            return d
        raise ValueError("%s: unexpected line %r" % (file, l))

    out = Values()
    while at[0] < len(lines) and lines[at[0]]:
        name = _unescape(line()[1:])
        out[name] = value()
    return out


def _fail(e, tb):
    sys.stdout.flush()
    traceback.print_exception(type(e), e, tb)
    sys.stderr.flush()
    sys.exit(1)


def _main():
    values_file, cpus, mode, main_file = sys.argv[1:5]
    rest = sys.argv[5:]
    cpus = int(cpus)
    v = _load(values_file, cpus)
    params = v.get("params", Values())
    names = Values(
        inputs=v.get("inputs", []),
        outputs=v.get("outputs", []),
        out=v.get("out"),
        cpus=cpus,
        deps=v.get("deps", Values()),
        config=v.get("config", Values()),
        task=v.get("task", ""),
    )
    jolt = types.ModuleType("jolt", "The values of the job's rule (DSL-025).")
    jolt.params = params
    for name, value in names.items():
        setattr(jolt, name, value)
    sys.modules["jolt"] = jolt
    module = types.ModuleType("__main__")
    module.__dict__.update(params)
    module.__dict__.update(names)
    path = []
    with open(main_file, "rb") as f:
        source = f.read()
    if mode == "script":
        filename = main_file
        module.__file__ = main_file
        sys.argv = [main_file] + rest
        path.append(os.path.dirname(os.path.abspath(main_file)))
    else:
        filename = rest[0]
        sys.argv = ["-c"]
        text = source.decode("utf-8", "replace")
        linecache.cache[filename] = (len(text), None, text.splitlines(True), filename)
    for p in names.inputs:
        if isinstance(p, pathlib.PurePath) and p.suffix == ".py":
            path.append(str(p.parent))
    seen = set()
    sys.path[0:0] = [p for p in path if not (p in seen or seen.add(p))]
    try:
        code = compile(source, filename, "exec")
    except SyntaxError as e:
        _fail(e, None)
    sys.modules["__main__"] = module
    try:
        exec(code, module.__dict__)
    except SystemExit:
        raise
    except BaseException as e:
        _fail(e, e.__traceback__.tb_next if e.__traceback__ else None)


_main()
)py";

std::string escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}

Value text(std::string s) { return Value::String(std::move(s)); }

// A string of a placeholder, or of text before and after it.
Value placeholder(const std::string& name, const std::string& after = {}) {
    Value v = Value::String("");
    v.segments.push_back(Segment{Segment::Kind::placeholder, name});
    if (!after.empty()) v.segments.push_back(Segment{Segment::Kind::text, after});
    return v;
}

class Encoder {
public:
    std::vector<Value> lines;

    void Global(const std::string& name, const Value& v, int namespaces = 0) {
        lines.push_back(text("G" + escape(name)));
        value(v, namespaces);
    }

    // A str or a path of these segments.
    void segments(char tag, const std::vector<Segment>& segs) {
        std::vector<Value> parts;
        for (const auto& s : segs) {
            if (s.kind == Segment::Kind::text) {
                if (s.text.empty()) continue;
                if (!parts.empty() && parts.back().IsPlainString() && parts.back().Plain().starts_with("t")) {
                    parts.back() = text(parts.back().Plain() + escape(s.text));
                } else {
                    parts.push_back(text("t" + escape(s.text)));
                }
            } else {
                Value r = text("r");
                r.segments.push_back(s);
                parts.push_back(std::move(r));
            }
        }
        lines.push_back(text(std::format("{}{}", tag, parts.size())));
        for (auto& p : parts) lines.push_back(std::move(p));
    }

    // namespaces: how many levels of maps below this one are namespaces,
    // whose keys are also attributes (deps.headers.incpaths).
    void value(const Value& v, int namespaces) {
        switch (v.kind) {
        case Value::Kind::string: segments('S', v.segments); return;
        case Value::Kind::path: segments('P', {Segment{Segment::Kind::path, v.text, v.producer}}); return;
        case Value::Kind::placeholder:
            // ${out} is a directory; a tool param's program a string (DSL-008).
            segments(v.text == "out" ? 'P' : 'S', {Segment{Segment::Kind::placeholder, v.text}});
            return;
        case Value::Kind::boolean: lines.push_back(text(v.b ? "B1" : "B0")); return;
        case Value::Kind::integer:
        case Value::Kind::size: lines.push_back(text(std::format("I{}", v.i))); return;
        case Value::Kind::duration: lines.push_back(text(std::format("D{}", v.i))); return;
        case Value::Kind::tool: segments('S', {Segment{Segment::Kind::text, v.text}}); return;
        case Value::Kind::list:
            lines.push_back(text(std::format("L{}", v.items.size())));
            for (const auto& item : v.items) value(item, 0);
            return;
        case Value::Kind::map: {
            // A param that is none (DSL-033) is left out: the bootstrap,
            // which every Python job's fingerprint holds, has no value for
            // it, and a script tests for it with "name" in params.
            const auto n = std::count_if(v.entries.begin(), v.entries.end(), [](const auto& en) { return !en.second.IsNone(); });
            lines.push_back(text(std::format("{}{}", namespaces > 0 ? 'N' : 'M', n)));
            for (const auto& [k, e] : v.entries) {
                if (e.IsNone()) continue;
                lines.push_back(text("K" + escape(k)));
                value(e, namespaces - 1);
            }
            return;
        }
        case Value::Kind::none: segments('S', {}); return;  // not in a map: none can't be an element of a list (DSL-033)
        }
    }
};

std::vector<Value> linesOf(std::string_view s) {
    std::vector<Value> out;
    for (std::size_t at = 0; at < s.size();) {
        std::size_t nl = s.find('\n', at);
        if (nl == std::string_view::npos) nl = s.size();
        out.push_back(text(std::string(s.substr(at, nl - at))));
        at = nl + 1;
    }
    return out;
}

}  // namespace

std::string_view PythonBootstrap() { return bootstrap; }

void MakePythonJob(DeclaredJob& j, const PythonRun& p) {
    Encoder e;
    e.Global("task", Value::String(p.task));
    e.Global("params", Value::Map(p.params), 1);
    e.Global("inputs", Value::List(j.inputs));
    // Each output as a path below ${out}.
    e.lines.push_back(text("Goutputs"));
    e.lines.push_back(text(std::format("L{}", j.outputs.size())));
    for (const auto& o : j.outputs) e.segments('P', {Segment{Segment::Kind::placeholder, "out"}, Segment{Segment::Kind::text, "/" + o}});
    e.Global("out", Value::Placeholder("out"));
    e.Global("deps", p.deps, 2);

    std::vector<Value> run;
    for (auto& a : {placeholder("host.python3"), text("-I"), text("-S"), text("-B"), placeholder("tmp", std::string("/") + PythonBootstrapFile),
                    placeholder("tmp", std::string("/") + PythonValuesFile), placeholder("cpus")}) {
        run.push_back(a);
    }
    j.run = std::move(run);
    j.files.emplace_back(PythonBootstrapFile, linesOf(bootstrap));
    j.files.emplace_back(PythonValuesFile, std::move(e.lines));
    if (p.script) {
        j.run.push_back(text("script"));
        Value s = Value::String("");
        s.segments.push_back(Segment{Segment::Kind::path, p.script->text, p.script->producer});
        j.run.push_back(std::move(s));
        for (const auto& a : p.args) j.run.push_back(a);
        // The script is an input of the job (DSL-025).
        if (std::find(j.inputs.begin(), j.inputs.end(), *p.script) == j.inputs.end()) j.inputs.push_back(*p.script);
    } else {
        j.run.push_back(text("code"));
        j.run.push_back(placeholder("tmp", std::string("/") + PythonCodeFile));
        j.run.push_back(text(p.label));
        std::vector<Value> code;
        for (const auto& l : p.code) code.push_back(text(l));
        j.files.emplace_back(PythonCodeFile, std::move(code));
    }
    if (std::find(j.hosts.begin(), j.hosts.end(), "python3") == j.hosts.end()) j.hosts.push_back("python3");
}

bool RunsPython(const DeclaredJob& j) {
    return std::any_of(j.files.begin(), j.files.end(), [](const auto& f) { return f.first == PythonValuesFile; });
}

void AddPythonConfig(DeclaredJob& j, const std::vector<std::pair<std::string, Value>>& reads) {
    for (auto& [name, lines] : j.files) {
        if (name != PythonValuesFile) continue;
        Encoder e;
        e.Global("config", Value::Map(reads), 1);
        for (auto& l : e.lines) lines.push_back(std::move(l));
    }
}

std::optional<HostDef> DefaultHost(const std::string& name) {
    if (name != "python3") return std::nullopt;
    HostDef h;
    h.name = name;
    h.file = "<python>";
    h.evaluated_dirs = std::vector<std::string>{"../lib/python3*"};
    return h;
}

}  // namespace jolt::dsl
