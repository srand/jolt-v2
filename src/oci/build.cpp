#include "oci/build.hpp"

#include "cache/links.hpp"
#include "dsl/eval.hpp"
#include "oci/layout.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace jolt::oci {

namespace fs = std::filesystem;
namespace json = gopp::json;
using cxx::FieldDecl;
using dsl::Value;
using dsl::ValueType;

namespace {

FieldDecl field(std::string name, ValueType type, std::vector<std::string> allowed = {}, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.allowed = std::move(allowed);
    d.required = required;
    return d;
}

ValueType str() { return ValueType::Of(ValueType::Kind::string); }

const std::vector<FieldDecl> buildFields = {
    field("source", str()),
    field("context", ValueType::Of(ValueType::Kind::path), {}, true),
    field("buildargs", ValueType::MapOf(str())),
    field("labels", ValueType::MapOf(str())),
    field("annotations", ValueType::MapOf(str())),
    field("target", str()),
    field("platform", str()),
    field("tags", ValueType::ListOf(str())),
    field("compression", str(), {"none", "gz", "bz2", "xz"}),
    field("extract", ValueType::Of(ValueType::Kind::boolean)),
};

std::string upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    std::size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    std::size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// An image reference as Dockerfiles and tags write it: [<registry>/]<repository>[:<tag>].
bool isImageName(const std::string& s) {
    if (s.empty() || s.find('@') != std::string::npos) return false;
    if (ParseReference(s)) return true;
    return ParseReference("localhost/" + s).has_value();
}

// ---- words: quotes and variables, as a Dockerfile's lexer reads them

using Vars = std::map<std::string, std::string>;

// Expands $NAME, ${NAME}, ${NAME:-word} and ${NAME:+word} in s, outside
// single quotes; \$ is a dollar.
std::string expand(const std::string& s, const Vars& vars, bool inSingle = false) {
    std::string out;
    for (std::size_t k = 0; k < s.size(); ++k) {
        char c = s[k];
        if (c == '\\' && k + 1 < s.size() && s[k + 1] == '$') {
            out += '$';
            ++k;
            continue;
        }
        if (c != '$' || inSingle || k + 1 >= s.size()) {
            out += c;
            continue;
        }
        auto value = [&](const std::string& name) {
            auto it = vars.find(name);
            return it == vars.end() ? std::string() : it->second;
        };
        if (s[k + 1] == '{') {
            std::size_t close = s.find('}', k + 2);
            if (close == std::string::npos) {
                out += c;
                continue;
            }
            std::string inner = s.substr(k + 2, close - k - 2);
            std::size_t op = inner.find(':');
            if (op != std::string::npos && op + 1 < inner.size() && (inner[op + 1] == '-' || inner[op + 1] == '+')) {
                std::string name = inner.substr(0, op), word = expand(inner.substr(op + 2), vars);
                bool set = vars.contains(name) && !value(name).empty();
                out += inner[op + 1] == '-' ? (set ? value(name) : word) : (set ? word : std::string());
            } else {
                out += value(inner);
            }
            k = close;
            continue;
        }
        std::size_t e = k + 1;
        while (e < s.size() && (std::isalnum(static_cast<unsigned char>(s[e])) || s[e] == '_')) ++e;
        if (e == k + 1) {
            out += c;
            continue;
        }
        out += value(s.substr(k + 1, e - k - 1));
        k = e - 1;
    }
    return out;
}

// The words of s, split at unquoted white space, with quotes removed and
// variables expanded.
std::vector<std::string> words(const std::string& s, const Vars& vars) {
    std::vector<std::string> out;
    std::string cur;
    bool have = false;
    for (std::size_t k = 0; k < s.size();) {
        char c = s[k];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (have) out.push_back(cur);
            cur.clear();
            have = false;
            ++k;
            continue;
        }
        have = true;
        if (c == '\'') {
            std::size_t close = s.find('\'', k + 1);
            if (close == std::string::npos) close = s.size();
            cur += s.substr(k + 1, close - k - 1);
            k = close + 1;
            continue;
        }
        if (c == '"') {
            std::string inner;
            std::size_t j = k + 1;
            for (; j < s.size() && s[j] != '"'; ++j) {
                if (s[j] == '\\' && j + 1 < s.size() && (s[j + 1] == '"' || s[j + 1] == '\\')) ++j;
                inner += s[j];
            }
            cur += expand(inner, vars);
            k = j + 1;
            continue;
        }
        // An unquoted run up to white space or a quote.
        std::size_t j = k;
        while (j < s.size() && s[j] != ' ' && s[j] != '\t' && s[j] != '\n' && s[j] != '\r' && s[j] != '"' && s[j] != '\'') {
            if (s[j] == '\\' && j + 1 < s.size()) ++j;
            ++j;
        }
        std::string run = s.substr(k, j - k);
        std::string unescaped;
        for (std::size_t i = 0; i < run.size(); ++i) {
            if (run[i] == '\\' && i + 1 < run.size() && run[i + 1] != '$') ++i;
            unescaped += run[i];
        }
        cur += expand(unescaped, vars);
        k = j;
    }
    if (have) out.push_back(cur);
    return out;
}

// A JSON array of strings, if s is one.
std::optional<std::vector<std::string>> jsonArray(const std::string& s) {
    std::string t = trim(s);
    if (!t.starts_with("[")) return std::nullopt;
    json::Value v;
    if (json::Unmarshal(std::string_view(t), &v) || !v.IsArray()) return std::nullopt;
    std::vector<std::string> out;
    for (std::size_t k = 0; k < v.size(); ++k) {
        if (!v[k].IsString()) return std::nullopt;
        out.push_back(v[k].AsString().str());
    }
    return out;
}

// key=value words, as ENV and LABEL write them; ENV's legacy "KEY value".
std::optional<std::vector<std::pair<std::string, std::string>>> keyValues(const std::string& args, const Vars& vars, bool legacy) {
    std::vector<std::pair<std::string, std::string>> out;
    auto ws = words(args, vars);
    if (ws.empty()) return std::nullopt;
    if (legacy && ws[0].find('=') == std::string::npos) {
        std::string t = trim(args);
        std::size_t sp = t.find_first_of(" \t");
        if (sp == std::string::npos) return std::nullopt;
        std::string rest = trim(t.substr(sp));
        auto vs = words(rest, vars);
        std::string value;
        for (const auto& v : vs) value += (value.empty() ? "" : " ") + v;
        out.emplace_back(ws[0], value);
        return out;
    }
    for (const auto& w : ws) {
        auto eq = w.find('=');
        if (eq == std::string::npos || eq == 0) return std::nullopt;
        out.emplace_back(w.substr(0, eq), w.substr(eq + 1));
    }
    return out;
}

// ---- COPY and ADD

struct Copy {
    std::string from;  // a stage, or "" for the context
    std::optional<std::pair<int, int>> chown;
    std::optional<int> chmod;
    std::vector<std::string> sources;
    std::string dest;
};

std::optional<int> number(const std::string& s) {
    if (s.empty() || s.size() > 9 || !std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) return std::nullopt;
    return std::stoi(s);
}

std::variant<Copy, std::string> parseCopy(const std::string& keyword, const std::string& args, const Vars& vars) {
    Copy c;
    std::string rest = trim(args);
    while (rest.starts_with("--")) {
        std::size_t sp = rest.find_first_of(" \t");
        std::string flag = rest.substr(0, sp);
        rest = sp == std::string::npos ? std::string() : trim(rest.substr(sp));
        std::size_t eq = flag.find('=');
        std::string name = flag.substr(2, eq == std::string::npos ? std::string::npos : eq - 2);
        std::string value = eq == std::string::npos ? std::string() : expand(flag.substr(eq + 1), vars);
        if (name == "from" && keyword == "COPY") {
            c.from = lower(value);
        } else if (name == "chown") {
            auto colon = value.find(':');
            auto uid = number(value.substr(0, colon));
            auto gid = colon == std::string::npos ? uid : number(value.substr(colon + 1));
            if (!uid || !gid) return std::format("{} --chown={} names a user or group by name; Jolt takes numbers, as --chown=1000:1000", keyword, value);
            c.chown = std::pair{*uid, *gid};
        } else if (name == "chmod") {
            bool octal = !value.empty() && value.size() <= 4 && std::all_of(value.begin(), value.end(), [](char x) { return x >= '0' && x <= '7'; });
            if (!octal) return std::format("{} --chmod={} isn't an octal mode, as --chmod=755", keyword, value);
            c.chmod = std::stoi(value, nullptr, 8);
        } else {
            return std::format("{} {} isn't supported", keyword, flag.substr(0, eq));
        }
    }
    std::vector<std::string> ws;
    if (auto a = jsonArray(rest)) {
        for (auto& w : *a) ws.push_back(expand(w, vars));
    } else {
        ws = words(rest, vars);
    }
    if (ws.size() < 2) return std::format("{} needs a source and a destination", keyword);
    c.dest = ws.back();
    ws.pop_back();
    c.sources = ws;
    for (const auto& s : c.sources) {
        if (s.find("://") != std::string::npos || s.starts_with("git@")) {
            return std::format("{} {}: Jolt fetches nothing while it builds an image; download it with rule.http.get and copy it from the context", keyword, s);
        }
    }
    return c;
}

std::vector<std::string> components(const std::string& p) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t next = p.find('/', k);
        if (next == std::string::npos) next = p.size();
        std::string part = p.substr(k, next - k);
        if (part == "..") {
            if (!out.empty()) out.pop_back();
        } else if (!part.empty() && part != ".") {
            out.push_back(part);
        }
        k = next + 1;
    }
    return out;
}

std::string join(const std::vector<std::string>& parts, std::size_t n) {
    std::string out;
    for (std::size_t k = 0; k < n && k < parts.size(); ++k) out += (out.empty() ? "" : "/") + parts[k];
    return out;
}

bool glob(const char* p, const char* s) {
    for (; *p; ++p, ++s) {
        if (*p == '*') {
            for (const char* t = s;; ++t) {
                if (glob(p + 1, t)) return true;
                if (!*t) return false;
            }
        }
        if (!*s || (*p != '?' && *p != *s)) return false;
    }
    return !*s;
}

// A file a source matched, and the path it matched as: the file itself,
// or a directory above it whose contents are copied.
struct Match {
    std::string file;
    std::string root;
};

std::vector<Match> match(const std::string& pattern, const std::vector<std::string>& listing) {
    std::vector<std::string> pc = components(pattern);
    std::vector<Match> out;
    for (const auto& f : listing) {
        std::vector<std::string> fc = components(f);
        if (fc.size() < pc.size()) continue;
        bool ok = true;
        for (std::size_t k = 0; k < pc.size() && ok; ++k) ok = glob(pc[k].c_str(), fc[k].c_str());
        if (ok) out.push_back(Match{f, join(fc, pc.size())});
    }
    return out;
}

bool hasWildcard(const std::string& s) { return s.find_first_of("*?") != std::string::npos; }

// ---- the walk through a Dockerfile's stages

const std::set<std::string> configKeywords = {"ENV", "ARG", "LABEL", "WORKDIR", "USER", "ENTRYPOINT", "CMD", "EXPOSE", "VOLUME", "STOPSIGNAL"};

std::variant<std::vector<Instruction>, DockerfileError> parse(const std::string& text) {
    std::vector<Instruction> out;
    std::istringstream in(text);
    std::string line;
    int n = 0;
    Instruction cur;
    bool open = false;
    while (std::getline(in, line)) {
        ++n;
        std::string t = trim(line);
        if (t.starts_with("#") || (t.empty() && !open)) continue;
        if (t.empty()) continue;
        bool more = t.ends_with("\\");
        if (more) t = trim(t.substr(0, t.size() - 1));
        if (!open) {
            cur = Instruction{};
            cur.line = n;
            std::size_t sp = t.find_first_of(" \t");
            cur.keyword = upper(t.substr(0, sp));
            cur.args = sp == std::string::npos ? std::string() : trim(t.substr(sp));
        } else {
            cur.args += " " + t;
        }
        open = more;
        if (!open) out.push_back(cur);
    }
    if (open) out.push_back(cur);
    return out;
}

// The stage a --from or FROM names: by name, or by its index.
std::optional<std::size_t> stageNamed(const std::vector<Stage>& stages, std::size_t before, const std::string& name) {
    for (std::size_t k = 0; k < before; ++k) {
        if (!stages[k].name.empty() && stages[k].name == lower(name)) return k;
    }
    if (auto i = number(name); i && static_cast<std::size_t>(*i) < before) return static_cast<std::size_t>(*i);
    return std::nullopt;
}

// The global ARGs' values.
Vars globalArgs(const std::vector<Instruction>& args, const BuildJob& job) {
    Vars vars;
    for (const auto& a : args) {
        std::string t = trim(a.args);
        auto eq = t.find('=');
        std::string name = trim(t.substr(0, eq));
        if (auto it = job.buildargs.find(name); it != job.buildargs.end()) {
            vars[name] = it->second;
        } else if (eq != std::string::npos) {
            auto ws = words(t.substr(eq + 1), vars);
            vars[name] = ws.empty() ? std::string() : ws[0];
        } else {
            vars[name];
        }
    }
    return vars;
}

// An ARG inside a stage: the build argument, its default, or the global's.
void stageArg(const std::string& args, const BuildJob& job, const Vars& globals, Vars& vars) {
    std::string t = trim(args);
    auto eq = t.find('=');
    std::string name = trim(t.substr(0, eq));
    if (auto it = job.buildargs.find(name); it != job.buildargs.end()) {
        vars[name] = it->second;
    } else if (eq != std::string::npos) {
        auto ws = words(t.substr(eq + 1), vars);
        vars[name] = ws.empty() ? std::string() : ws[0];
    } else if (auto g = globals.find(name); g != globals.end()) {
        vars[name] = g->second;
    } else {
        vars[name];
    }
}

}  // namespace

const std::vector<FieldDecl>& BuildFields() { return buildFields; }

std::variant<BuildJob, FieldError> CheckBuild(const cxx::FieldValues& f, const std::string& task, const std::string& taskDir, const std::string& platform,
                                              bool tagsGiven, const WorkspaceFiles& files,
                                              const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& fieldName) { return names ? names(fieldName) : fieldName; };
    auto in = [&](std::string what) { return std::format("the task \"{}\": {}", task, what); };
    auto get = [&](const char* name) -> const Value* {
        auto it = f.find(name);
        return it == f.end() ? nullptr : &it->second;
    };
    auto map = [&](const char* name) {
        std::map<std::string, std::string> out;
        if (const Value* v = get(name)) {
            for (const auto& [k, x] : v->entries) out[k] = x.Plain();
        }
        return out;
    };
    BuildJob j;
    std::string source = get("source") ? get("source")->Plain() : std::string("Dockerfile");
    if (source.empty()) source = "Dockerfile";
    if (source.find('\n') != std::string::npos) {
        j.text = true;
        j.source = source;
    } else {
        auto p = dsl::ResolvePath(taskDir, source);
        if (!p) return FieldError{"source", in(std::format("{} \"{}\" leaves the workspace", n("source"), source))};
        j.source = *p;
        if (files.is_file && !files.is_file(j.source)) return FieldError{"source", in(std::format("{} \"{}\" doesn't exist", n("source"), j.source))};
    }
    // The rule's default "." is the task's directory (DSL-002).
    j.context = taskDir;
    if (const Value* c = get("context")) j.context = c->text;
    if (j.context == ".") j.context.clear();
    while (j.context.ends_with("/")) j.context.pop_back();
    if (files.is_dir && !files.is_dir(j.context.empty() ? std::string(".") : j.context)) {
        return FieldError{"context", in(std::format("{} \"{}\" isn't a directory of the workspace", n("context"), j.context.empty() ? "." : j.context))};
    }
    j.buildargs = map("buildargs");
    j.labels = map("labels");
    j.annotations = map("annotations");
    j.target = get("target") ? get("target")->Plain() : std::string();
    j.platform = get("platform") ? get("platform")->Plain() : std::string();
    if (j.platform.empty()) j.platform = platform;
    if (!IsPlatform(j.platform)) return FieldError{"platform", in(std::format("{} \"{}\" isn't of the form <os>/<arch>[/<variant>]", n("platform"), j.platform))};
    if (const Value* t = get("tags")) {
        for (const auto& x : t->items) j.tags.push_back(x.Plain());
    }
    if (j.tags.empty() && tagsGiven) return FieldError{"tags", in(std::format("{} is empty; an image needs a tag", n("tags")))};
    if (j.tags.empty()) j.tags.push_back(task);
    for (const auto& t : j.tags) {
        if (!isImageName(t)) return FieldError{"tags", in(std::format("{} has \"{}\", which isn't a valid image reference", n("tags"), t))};
    }
    j.compression = get("compression") ? get("compression")->Plain() : std::string("none");
    if (j.compression == "bz2" || j.compression == "xz") {
        return FieldError{"compression", in(std::format("{} = \"{}\" isn't supported yet: Jolt writes archives uncompressed or with gz", n("compression"), j.compression))};
    }
    if (const Value* e = get("extract")) j.extract = e->b;
    if (const Value* fr = get("froms")) {
        for (const auto& [k, v] : fr->entries) j.froms[k] = v;
    }
    if (const Value* st = get("stage")) j.stage = static_cast<std::size_t>(st->i);
    if (const Value* si = get("stage_inputs")) {
        for (const auto& [k, v] : si->entries) j.stage_inputs[static_cast<std::size_t>(std::stoul(k))] = v;
    }
    return j;
}

std::variant<Plan, DockerfileError> PlanBuild(const std::string& text, const BuildJob& job, const std::set<std::string>& images) {
    auto parsed = parse(text);
    if (auto* e = std::get_if<DockerfileError>(&parsed)) return *e;
    Plan plan;
    for (const auto& ins : std::get<std::vector<Instruction>>(parsed)) {
        if (ins.keyword == "FROM") {
            Stage s;
            s.line = ins.line;
            std::string a = ins.args;
            if (trim(a).starts_with("--")) return DockerfileError{ins.line, std::format("FROM {} isn't supported", trim(a).substr(0, trim(a).find(' ')))};
            std::vector<std::string> ws;
            std::istringstream ss(a);
            for (std::string w; ss >> w;) ws.push_back(w);
            if (ws.size() == 3 && lower(ws[1]) == "as") {
                s.name = lower(ws[2]);
            } else if (ws.size() != 1) {
                return DockerfileError{ins.line, "FROM takes an image, and optionally AS and a stage name"};
            }
            s.from = ws[0];
            plan.stages.push_back(s);
            continue;
        }
        if (plan.stages.empty()) {
            if (ins.keyword != "ARG") return DockerfileError{ins.line, std::format("{} comes before the first FROM; only ARG may", ins.keyword)};
            plan.global_args.push_back(ins);
            continue;
        }
        plan.stages.back().instructions.push_back(ins);
    }
    if (plan.stages.empty()) return DockerfileError{0, "the Dockerfile has no FROM"};
    const Vars globals = globalArgs(plan.global_args, job);

    // The target and the stages it needs.
    std::size_t target = plan.stages.size() - 1;
    if (!job.target.empty()) {
        auto t = stageNamed(plan.stages, plan.stages.size(), job.target);
        if (!t) return DockerfileError{0, std::format("the Dockerfile has no stage named \"{}\"", job.target)};
        target = *t;
    }
    std::set<std::size_t> needed;
    std::vector<std::size_t> todo{target};
    while (!todo.empty()) {
        std::size_t k = todo.back();
        todo.pop_back();
        if (!needed.insert(k).second) continue;
        const Stage& s = plan.stages[k];
        if (auto from = stageNamed(plan.stages, k, expand(s.from, globals))) todo.push_back(*from);
        for (const auto& ins : s.instructions) {
            if (ins.keyword != "COPY") continue;
            auto c = parseCopy(ins.keyword, ins.args, globals);
            if (auto* cp = std::get_if<Copy>(&c); cp && !cp->from.empty()) {
                auto st = stageNamed(plan.stages, k, cp->from);
                if (!st) return DockerfileError{ins.line, std::format("COPY --from={} names no earlier stage", cp->from)};
                todo.push_back(*st);
            }
        }
    }
    plan.built.assign(needed.begin(), needed.end());
    plan.target = target;

    // Each built stage: its FROM, and its instructions with the variables
    // they see.
    for (std::size_t k : plan.built) {
        const Stage& s = plan.stages[k];
        std::string from = expand(s.from, globals);
        auto& deps = plan.stage_deps[k];
        if (auto st = stageNamed(plan.stages, k, from)) deps.push_back(*st);
        if (lower(from) != "scratch" && !stageNamed(plan.stages, k, from)) {
            if (!images.contains(from)) {
                return DockerfileError{s.line, std::format("FROM {}: no dependency provides the image \"{}\"; require a task that pulls or builds it",
                                                           from, from)};
            }
            if (std::find(plan.images.begin(), plan.images.end(), from) == plan.images.end()) plan.images.push_back(from);
            plan.stage_images[k].push_back(from);
        }
        Vars vars;
        for (const auto& ins : s.instructions) {
            if (ins.keyword == "RUN") {
                return DockerfileError{ins.line, "RUN isn't supported: Jolt assembles images without running commands in them (ADR-0018); take "
                                                 "what the image needs from its base image or from files other tasks build"};
            }
            if (ins.keyword == "ARG") {
                stageArg(ins.args, job, globals, vars);
                continue;
            }
            if (ins.keyword == "ENV") {
                auto kv = keyValues(ins.args, vars, true);
                if (!kv) return DockerfileError{ins.line, "ENV takes KEY=VALUE pairs"};
                for (const auto& [key, v] : *kv) vars[key] = v;
                continue;
            }
            if (ins.keyword == "LABEL" && !keyValues(ins.args, vars, false)) return DockerfileError{ins.line, "LABEL takes KEY=VALUE pairs"};
            if (ins.keyword == "COPY" || ins.keyword == "ADD") {
                auto c = parseCopy(ins.keyword, ins.args, vars);
                if (auto* e = std::get_if<std::string>(&c)) return DockerfileError{ins.line, *e};
                const Copy& cp = std::get<Copy>(c);
                if (cp.from.empty()) {
                    for (const auto& src : cp.sources) plan.sources.push_back(Plan::Source{ins.line, src, k});
                } else if (auto st = stageNamed(plan.stages, k, cp.from);
                           st && std::find(deps.begin(), deps.end(), *st) == deps.end()) {
                    deps.push_back(*st);
                }
                continue;
            }
            if (!configKeywords.contains(ins.keyword)) {
                return DockerfileError{ins.line, std::format("{} isn't supported: Jolt supports FROM, COPY, ADD, ENV, ARG, LABEL, WORKDIR, USER, "
                                                             "ENTRYPOINT, CMD, EXPOSE, VOLUME and STOPSIGNAL",
                                                             ins.keyword)};
            }
        }
    }
    return plan;
}

std::string StageLabel(const Plan& plan, std::size_t stage) {
    const std::string& name = plan.stages.at(stage).name;
    return name.empty() ? std::to_string(stage) : name;
}

std::variant<std::vector<std::string>, DockerfileError> ContextFiles(const Plan& plan, const std::vector<std::string>& listing,
                                                                     std::optional<std::size_t> stage) {
    std::set<std::string> out;
    for (const auto& s : plan.sources) {
        if (stage && s.stage != *stage) continue;
        auto ms = match(s.pattern, listing);
        if (ms.empty()) return DockerfileError{s.line, std::format("the source \"{}\" matches no file of the context", s.pattern)};
        for (const auto& m : ms) out.insert(m.file);
    }
    return std::vector<std::string>(out.begin(), out.end());
}

std::vector<std::string> BuildOutputs(const std::string& task, const BuildJob& job, const Plan& plan) {
    if (job.stage && *job.stage != plan.target) return {"stage-" + StageLabel(plan, *job.stage) + ".oci.stage"};
    if (job.extract) return {"rootfs/", task + ".digest"};
    return {task + (job.compression == "gz" ? ".oci.tar.gz" : ".oci.tar"), task + ".digest"};
}

std::variant<cxx::Command, std::string> TranslateBuild(const cxx::FieldValues& fields, const cxx::Context& ctx) {
    auto checked = CheckBuild(fields, ctx.task_name, ctx.task_dir, ctx.target_os + "/" + ctx.target_arch, false, {});
    if (auto* e = std::get_if<FieldError>(&checked)) return e->message;
    const BuildJob& j = std::get<BuildJob>(checked);
    cxx::Command c;
    std::string text = j.source;
    if (!j.text) {
        auto t = ctx.read_file ? ctx.read_file(j.source) : std::nullopt;
        if (!t) return std::format("the task \"{}\": the Dockerfile {} can't be read", ctx.task_name, j.source);
        text = *t;
        c.inputs.push_back(Value::Path(j.source));
    }
    std::set<std::string> images;
    for (const auto& [k, v] : j.froms) images.insert(k);
    auto plan = PlanBuild(text, j, images);
    if (auto* e = std::get_if<DockerfileError>(&plan)) return e->line > 0 ? std::format("{}:{}: {}", j.text ? "the Dockerfile" : j.source, e->line, e->message) : e->message;
    std::vector<std::string> listing;
    // The files and symbolic links of the context, links never followed.
    const auto& below = ctx.entries_below ? ctx.entries_below : ctx.files_below;
    if (below) {
        std::string prefix = j.context.empty() ? std::string() : j.context + "/";
        for (const auto& f : below(j.context.empty() ? std::string(".") : j.context)) {
            if (f.starts_with(prefix)) listing.push_back(f.substr(prefix.size()));
        }
    }
    const Plan& pl = std::get<Plan>(plan);
    auto files = ContextFiles(pl, listing, j.stage);
    if (auto* e = std::get_if<DockerfileError>(&files)) return std::format("{}:{}: {}", j.text ? "the Dockerfile" : j.source, e->line, e->message);
    for (const auto& f : std::get<std::vector<std::string>>(files)) c.inputs.push_back(Value::Path(j.context.empty() ? f : j.context + "/" + f));
    if (j.stage) {
        if (auto it = pl.stage_images.find(*j.stage); it != pl.stage_images.end()) {
            for (const auto& name : it->second) c.inputs.push_back(j.froms.at(name));
        }
        if (auto it = pl.stage_deps.find(*j.stage); it != pl.stage_deps.end()) {
            for (std::size_t d : it->second) {
                auto si = j.stage_inputs.find(d);
                if (si == j.stage_inputs.end()) return std::format("the stage {} reads the stage {}, whose job isn't declared", StageLabel(pl, *j.stage), StageLabel(pl, d));
                c.inputs.push_back(si->second);
            }
        }
    } else {
        for (const auto& name : pl.images) c.inputs.push_back(j.froms.at(name));
    }
    c.outputs = BuildOutputs(ctx.task_name, j, pl);
    return c;
}

// ---- assembling the image

namespace {

constexpr const char* epoch = "1970-01-01T00:00:00Z";

// An entry of a layer.
struct Entry {
    char type = 'f';  // f file, d directory, l symbolic link
    int mode = 0644;
    int uid = 0, gid = 0;
    fs::path file;     // a file's content
    std::string link;  // a link's target
};

// A layer of the image: its blob and diff id.
struct Layer {
    std::string digest, diffId, mediaType;
    std::int64_t size = 0;
    fs::path file;
};

struct State {
    json::Value config = json::Value(json::Value::object{});  // the configuration's "config"
    std::vector<Layer> layers;
    json::Value::array history;
    Vars vars;  // ARG and ENV values its instructions see
    fs::path rootfs;  // once materialized, for COPY --from
};

std::string sha256File(const fs::path& p) {
    auto h = gopp::sha256::New();
    std::ifstream in(p, std::ios::binary);
    std::array<char, 65536> buf;
    while (in) {
        in.read(buf.data(), buf.size());
        if (in.gcount() <= 0) break;
        (void)h->Write(std::span<const gopp::byte>(reinterpret_cast<const gopp::byte*>(buf.data()), static_cast<std::size_t>(in.gcount())));
    }
    auto sum = h->Sum(gopp::slice<gopp::byte>());
    static const char digits[] = "0123456789abcdef";
    std::string out = "sha256:";
    for (auto c : std::span<const gopp::byte>(sum)) {
        out += digits[static_cast<unsigned char>(c) >> 4];
        out += digits[static_cast<unsigned char>(c) & 15];
    }
    return out;
}

// Writes the entries, sorted by path, as an uncompressed tar with every
// time 0, and returns its layer.
std::variant<Layer, std::string> writeLayer(const std::map<std::string, Entry>& entries, const fs::path& file) {
    namespace tar = gopp::tar;
    auto [f, err] = gopp::os::Create(file.string());
    if (err) return std::format("{}: {}", file.string(), err.Error().str());
    auto tw = tar::NewWriter(f);
    for (const auto& [path, e] : entries) {
        tar::Header h;
        h.Name = gopp::string(e.type == 'd' ? path + "/" : path);
        h.Mode = e.mode;
        h.Uid = e.uid;
        h.Gid = e.gid;
        h.ModTime = gopp::time::Unix(0, 0);
        h.Format = tar::FormatPAX;
        std::error_code ec;
        if (e.type == 'd') {
            h.Typeflag = tar::TypeDir;
        } else if (e.type == 'l') {
            h.Typeflag = tar::TypeSymlink;
            h.Linkname = gopp::string(e.link);
        } else {
            h.Typeflag = tar::TypeReg;
            h.Size = static_cast<gopp::int64>(fs::file_size(e.file, ec));
            if (ec) return std::format("{}: {}", e.file.string(), ec.message());
        }
        if (auto we = tw->WriteHeader(h)) return std::format("can't write {} in a layer: {}", path, we.Error().str());
        if (e.type != 'f') continue;
        std::ifstream in(e.file, std::ios::binary);
        std::array<char, 65536> buf;
        while (in) {
            in.read(buf.data(), buf.size());
            if (in.gcount() <= 0) break;
            auto [w, we] = tw->Write(std::span<const gopp::byte>(reinterpret_cast<const gopp::byte*>(buf.data()), static_cast<std::size_t>(in.gcount())));
            if (we) return std::format("can't write {} in a layer: {}", path, we.Error().str());
        }
    }
    if (auto ce = tw->Close()) return std::format("can't write {}: {}", file.string(), ce.Error().str());
    if (auto ce = f->Close()) return std::format("can't write {}: {}", file.string(), ce.Error().str());
    Layer l;
    l.file = file;
    l.digest = l.diffId = sha256File(file);
    l.mediaType = OciLayer;
    std::error_code ec;
    l.size = static_cast<std::int64_t>(fs::file_size(file, ec));
    return l;
}

// Whether a file starts with gzip's magic.
bool gzipped(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    char m[2] = {0, 0};
    in.read(m, 2);
    return in.gcount() == 2 && static_cast<unsigned char>(m[0]) == 0x1f && static_cast<unsigned char>(m[1]) == 0x8b;
}

// Reads the tar archive in file (gzip-compressed or not), calling each for
// every entry with a reader of its content; false if it isn't a tar.
using EntryFn = std::function<std::optional<std::string>(const gopp::tar::Header&, gopp::io::Reader&)>;
std::variant<bool, std::string> readTar(const fs::path& file, const EntryFn& each) {
    auto [f, oerr] = gopp::os::Open(file.string());
    if (oerr) return std::format("{}: {}", file.string(), oerr.Error().str());
    struct Close {
        gopp::ptr<gopp::os::File> f;
        ~Close() { f->Close(); }
    } close{f};
    gopp::ptr<gopp::io::Reader> r = f;
    if (gzipped(file)) {
        auto [zr, zerr] = gopp::gzip::NewReader(f);
        if (zerr) return false;
        r = zr;
    }
    auto tr = gopp::tar::NewReader(r);
    bool first = true;
    for (;;) {
        auto [h, err] = tr->Next();
        if (err == gopp::io::EOF_) break;
        if (err) {
            if (first) return false;
            return std::format("{}: {}", file.string(), err.Error().str());
        }
        first = false;
        if (auto e = each(h, *tr)) return *e;
    }
    return !first;
}

std::optional<std::string> writeStream(gopp::io::Reader& r, const fs::path& to) {
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    if (!out) return std::format("can't write {}", to.string());
    std::array<gopp::byte, 65536> buf;
    for (;;) {
        auto [n, e] = r.Read(std::span<gopp::byte>(buf.data(), buf.size()));
        if (n > 0) out.write(reinterpret_cast<const char*>(buf.data()), n);
        if (e == gopp::io::EOF_) break;
        if (e) return e.Error().str();
    }
    return std::nullopt;
}

// How many symbolic links one walk below a root follows at most, as Linux
// limits a path's resolution; more names nothing (a cycle never ends).
constexpr int MaxLinkHops = 40;

// A walk below a root: the path it names, relative to the root, as real
// directories followed by parts that don't exist yet; or the link on the
// way that it can't go through, with why.
struct Walk {
    std::vector<std::string> parts;
    std::string link;  // set on failure: the link, as a prefix of the walked path
    std::string why;
    bool failed() const { return !why.empty(); }
};

// Walks the leading n parts below root as a container runtime applies a
// layer (DOCKER-001): a symbolic link on the way is gone through when it
// names a directory inside root, its target counted from root when
// absolute and from the link's directory otherwise, chains followed. The
// walk never leaves root: a ".." above root, a link that names nothing or
// no directory, or a chain longer than MaxLinkHops fails it, naming the
// link of parts it was going through. Every part it returns was a real
// directory when it looked (symlink_status, never following), or doesn't
// exist; only this job writes below root, one entry at a time, so what it
// returns is what the entry's write or removal then uses.
Walk walkBelow(const fs::path& root, const std::vector<std::string>& parts, std::size_t n) {
    struct Step {
        std::string name;
        bool own;  // a part of the walked path, not of a link's target
    };
    std::deque<Step> todo;
    for (std::size_t k = 0; k < n && k < parts.size(); ++k) todo.push_back(Step{parts[k], true});
    Walk w;
    std::size_t own = 0;  // the walked path's parts taken so far
    std::string via;      // the link of the walked path being gone through
    int hops = 0;
    bool missing = false;  // a part doesn't exist: the rest goes below it
    auto fail = [&](std::string why) {
        w.link = via;
        w.why = std::move(why);
        return w;
    };
    while (!todo.empty()) {
        Step s = std::move(todo.front());
        todo.pop_front();
        if (s.own) ++own;
        if (s.name.empty() || s.name == ".") continue;
        if (s.name == "..") {
            // Only a link's target has "..": the walked path is normalized.
            if (w.parts.empty()) return fail("which leads outside rootfs/");
            w.parts.pop_back();
            continue;
        }
        if (missing) {
            w.parts.push_back(s.name);
            continue;
        }
        std::error_code ec;
        fs::path p = root / join(w.parts, w.parts.size()) / s.name;
        auto st = fs::symlink_status(p, ec);
        if (st.type() == fs::file_type::symlink) {
            if (s.own) via = join(parts, own);
            if (++hops > MaxLinkHops) return fail("which names nothing: its links nest too deep or form a cycle");
            std::string target = fs::read_symlink(p, ec).generic_string();
            if (ec || target.empty()) return fail("which names nothing");
            if (target.starts_with("/")) w.parts.clear();
            std::vector<Step> expanded;
            for (std::size_t k = 0; k <= target.size();) {
                std::size_t slash = target.find('/', k);
                if (slash == std::string::npos) slash = target.size();
                expanded.push_back(Step{target.substr(k, slash - k), false});
                k = slash + 1;
            }
            todo.insert(todo.begin(), expanded.begin(), expanded.end());
            continue;
        }
        if (st.type() == fs::file_type::directory) {
            w.parts.push_back(s.name);
            continue;
        }
        if (!s.own) return fail(st.type() == fs::file_type::not_found ? "which names nothing" : "which names no directory");
        // A part of the entry's own path that doesn't exist yet, or that
        // isn't a directory: created below, or failing to be, as before.
        missing = true;
        w.parts.push_back(s.name);
    }
    return w;
}

// Applies a layer to dir: its entries, and its whiteouts (DOCKER-001). An
// entry, a whiteout or a hard link's target below a symbolic link that an
// earlier entry or layer made goes through the link when it names a
// directory inside dir (walkBelow); a link that leads outside dir or names
// nothing fails the layer, naming it, the entry and the link, and nothing
// is written, removed or read outside dir. With relative, a link's
// absolute target is written as the relative target that names the same
// path counted from dir (CACHE-004: rule.oci.build's extract).
std::optional<std::string> applyLayer(const Layer& layer, const fs::path& dir, bool relative) {
    namespace tar = gopp::tar;
    std::error_code ec;
    auto blocked = [&](const std::string& entry, const Walk& w) {
        return std::format("the layer {}: the entry \"{}\" is below the symbolic link \"{}\", {}", layer.digest, entry, w.link, w.why);
    };
    auto r = readTar(layer.file, [&](const tar::Header& h, gopp::io::Reader& body) -> std::optional<std::string> {
        auto parts = components(h.Name.str());
        if (parts.empty()) return std::nullopt;
        auto w = walkBelow(dir, parts, parts.size() - 1);
        if (w.failed()) return blocked(h.Name.str(), w);
        std::string base = parts.back();
        fs::path parent = dir / join(w.parts, w.parts.size());
        if (base == ".wh..wh..opq") {
            // remove_all removes a link itself, never what it names.
            for (auto it = fs::directory_iterator(parent, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) fs::remove_all(it->path(), ec);
            ec.clear();
            return std::nullopt;
        }
        if (base.starts_with(".wh.")) {
            fs::remove_all(parent / base.substr(4), ec);  // a link itself, never what it names
            ec.clear();
            return std::nullopt;
        }
        fs::path to = parent / base;
        fs::create_directories(parent, ec);
        if (h.Typeflag == tar::TypeDir) {
            // A directory replaces anything else at its path, a link included.
            if (fs::symlink_status(to, ec).type() != fs::file_type::directory) fs::remove_all(to, ec);
            fs::create_directories(to, ec);
            ec.clear();
            return std::nullopt;
        }
        fs::remove_all(to, ec);
        ec.clear();
        if (h.Typeflag == tar::TypeSymlink) {
            std::string target = h.Linkname.str();
            // Counted from where the link lands, which a link on its way
            // may have moved.
            if (relative && target.starts_with("/")) {
                auto at = w.parts;
                at.push_back(base);
                target = cache::RelativeLinkTarget(join(at, at.size()), target);
            }
            fs::create_symlink(target, to, ec);
            ec.clear();
            return std::nullopt;
        }
        if (h.Typeflag == tar::TypeLink) {
            auto target = components(h.Linkname.str());
            if (target.empty()) return std::nullopt;
            auto tw = walkBelow(dir, target, target.size() - 1);
            if (tw.failed()) return blocked(h.Name.str(), tw);
            fs::path from = dir / join(tw.parts, tw.parts.size()) / target.back();
            // A hard link to a symbolic link is that link, never what it names.
            if (fs::symlink_status(from, ec).type() == fs::file_type::symlink) fs::copy_symlink(from, to, ec);
            else if (fs::symlink_status(from, ec).type() == fs::file_type::regular) fs::copy_file(from, to, ec);
            ec.clear();
            return std::nullopt;
        }
        if (h.Typeflag != tar::TypeReg && h.Typeflag != '\0') return std::nullopt;  // devices, fifos
        if (auto e = writeStream(body, to)) return std::format("{}: {}", h.Name.str(), *e);
        fs::permissions(to, static_cast<fs::perms>(h.Mode & 07777), ec);
        if (ec) fs::permissions(to, static_cast<fs::perms>(h.Mode & 0777), ec);
        ec.clear();
        return std::nullopt;
    });
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    return std::nullopt;
}

// The files and links below dir, relative to it, sorted; with emptyDirs
// also its empty directories, as an extracted rootfs/ keeps them
// (CACHE-005).
std::vector<std::string> listing(const fs::path& dir, bool emptyDirs = false) {
    std::vector<std::string> out;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        auto st = it->symlink_status(ec);
        if (st.type() == fs::file_type::regular || st.type() == fs::file_type::symlink || (emptyDirs && cache::IsEmptyDirectory(it->path()))) {
            out.push_back(it->path().lexically_relative(dir).generic_string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The stage's root file system, its layers applied in order; with
// relative, its links' absolute targets rewritten as relative (CACHE-004),
// which only the published rootfs/ is, never a stage root that COPY --from
// reads.
std::optional<std::string> materialize(State& s, const fs::path& dir, bool relative = false) {
    if (!s.rootfs.empty()) return std::nullopt;
    std::error_code ec;
    fs::create_directories(dir, ec);
    for (const auto& l : s.layers) {
        if (auto e = applyLayer(l, dir, relative)) return e;
    }
    s.rootfs = dir;
    return std::nullopt;
}

void addParents(std::map<std::string, Entry>& entries, const std::string& path) {
    auto parts = components(path);
    for (std::size_t k = 1; k < parts.size(); ++k) {
        std::string p = join(parts, k);
        if (!entries.contains(p)) entries[p] = Entry{'d', 0755, 0, 0, {}, {}};
    }
}

// A path in the image: absolute, or relative to the working directory.
std::string imagePath(const std::string& p, const std::string& workdir) {
    std::string full = p.starts_with("/") ? p : (workdir.empty() ? "/" : workdir) + "/" + p;
    return join(components(full), components(full).size());
}

// The entry of a file of the context or of a stage.
std::optional<Entry> entryOf(const fs::path& file, const Copy& c) {
    std::error_code ec;
    auto st = fs::symlink_status(file, ec);
    if (ec) return std::nullopt;
    Entry e;
    if (st.type() == fs::file_type::symlink) {
        e.type = 'l';
        e.mode = 0777;
        e.link = fs::read_symlink(file, ec).string();
    } else {
        e.type = 'f';
        auto perms = static_cast<int>(st.permissions());
        // The mode the fingerprint covers: executable or not.
        e.mode = (perms & 0111) ? 0755 : 0644;
        e.file = file;
    }
    if (c.chmod) e.mode = *c.chmod;
    if (c.chown) {
        e.uid = c.chown->first;
        e.gid = c.chown->second;
    }
    return e;
}

// The layer of a COPY or ADD.
std::variant<std::map<std::string, Entry>, std::string> copyEntries(const std::string& keyword, const Copy& c, const fs::path& srcDir,
                                                                     const std::vector<std::string>& files, const std::string& workdir, const fs::path& tmp) {
    std::map<std::string, Entry> entries;
    bool destDir = c.dest.ends_with("/") || c.sources.size() > 1 || std::any_of(c.sources.begin(), c.sources.end(), hasWildcard) || c.dest == ".";
    std::string dest = imagePath(c.dest, workdir);
    int tarCount = 0;
    for (const auto& src : c.sources) {
        auto ms = match(src, files);
        if (ms.empty()) return std::format("{} {}: the source matches no file", keyword, src);
        for (const auto& m : ms) {
            fs::path file = srcDir / m.file;
            std::string to;
            if (m.root == m.file) {
                std::string name = fs::path(m.file).filename().string();
                // ADD unpacks a local tar archive into the destination.
                if (keyword == "ADD") {
                    std::error_code ec;
                    if (fs::is_regular_file(file, ec)) {
                        std::map<std::string, Entry> unpacked;
                        fs::path dir = tmp / std::format("add-{}", tarCount++);
                        auto r = readTar(file, [&](const gopp::tar::Header& h, gopp::io::Reader& body) -> std::optional<std::string> {
                            auto parts = components(h.Name.str());
                            if (parts.empty()) return std::nullopt;
                            std::string rel = join(parts, parts.size());
                            std::string at = dest.empty() ? rel : dest + "/" + rel;
                            Entry e;
                            e.mode = static_cast<int>(h.Mode & 07777);
                            if (c.chmod) e.mode = *c.chmod;
                            if (c.chown) {
                                e.uid = c.chown->first;
                                e.gid = c.chown->second;
                            }
                            if (h.Typeflag == gopp::tar::TypeDir) {
                                e.type = 'd';
                            } else if (h.Typeflag == gopp::tar::TypeSymlink) {
                                e.type = 'l';
                                e.link = h.Linkname.str();
                            } else if (h.Typeflag == gopp::tar::TypeReg || h.Typeflag == '\0') {
                                e.type = 'f';
                                e.file = dir / rel;
                                if (auto we = writeStream(body, e.file)) return *we;
                            } else {
                                return std::nullopt;
                            }
                            unpacked[at] = e;
                            return std::nullopt;
                        });
                        if (auto* e = std::get_if<std::string>(&r)) return *e;
                        if (std::get<bool>(r)) {
                            for (auto& [p, e] : unpacked) {
                                addParents(entries, p);
                                entries[p] = e;
                            }
                            continue;
                        }
                    }
                }
                to = destDir ? (dest.empty() ? name : dest + "/" + name) : dest;
            } else {
                std::string rel = m.root.empty() ? m.file : m.file.substr(m.root.size() + 1);
                to = dest.empty() ? rel : dest + "/" + rel;
            }
            auto e = entryOf(file, c);
            if (!e) return std::format("{} {}: {} can't be read", keyword, src, m.file);
            addParents(entries, to);
            entries[to] = *e;
        }
    }
    // The directories the instruction creates take its owner and mode.
    for (auto& [p, e] : entries) {
        if (e.type != 'd') continue;
        if (c.chown) {
            e.uid = c.chown->first;
            e.gid = c.chown->second;
        }
    }
    return entries;
}

json::Value::array stringsValue(const std::vector<std::string>& v) {
    json::Value::array out;
    for (const auto& s : v) out.push_back(json::Value(gopp::string(s)));
    return out;
}

json::Value& member(json::Value& o, const char* key) { return o[key]; }

void setEnv(json::Value& config, const std::string& key, const std::string& value) {
    json::Value& env = member(config, "Env");
    if (!env.IsArray()) env = json::Value(json::Value::array{});
    std::string entry = key + "=" + value;
    for (auto& e : env.AsArray()) {
        if (e.IsString() && e.AsString().str().starts_with(key + "=")) {
            e = json::Value(gopp::string(entry));
            return;
        }
    }
    env.AsArray().push_back(json::Value(gopp::string(entry)));
}

std::string mediaTypeOf(const std::string& t) {
    if (t == "application/vnd.docker.image.rootfs.diff.tar.gzip") return OciLayerGzip;
    if (t == "application/vnd.docker.image.rootfs.diff.tar") return OciLayer;
    return t.empty() ? std::string(OciLayerGzip) : t;
}

std::string marshal(const json::Value& v) {
    auto [b, err] = json::Marshal(v);
    return std::string(gopp::asStringView(b));
}

// The state of a base image from its archive.
std::variant<State, std::string> baseState(const fs::path& archive, const fs::path& dir) {
    auto img = UnpackImage(archive, dir);
    if (auto* e = std::get_if<std::string>(&img)) return *e;
    const Image& im = std::get<Image>(img);
    State s;
    std::ifstream in(fs::path(im.blobs) / HexPart(im.parts[0].digest), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    json::Value cfg;
    if (json::Unmarshal(std::string_view(ss.str()), &cfg) || !cfg.IsObject()) return std::format("{}: its image config isn't JSON", archive.string());
    if (cfg["config"].IsObject()) s.config = cfg["config"];
    const json::Value& diffIds = cfg["rootfs"]["diff_ids"];
    for (std::size_t k = 1; k < im.parts.size(); ++k) {
        Layer l;
        l.digest = im.parts[k].digest;
        l.size = im.parts[k].size;
        l.mediaType = mediaTypeOf(im.parts[k].mediaType);
        l.file = fs::path(im.blobs) / HexPart(l.digest);
        l.diffId = diffIds.IsArray() && k - 1 < diffIds.size() && diffIds[k - 1].IsString() ? diffIds[k - 1].AsString().str() : l.digest;
        s.layers.push_back(l);
    }
    if (cfg["history"].IsArray()) s.history = cfg["history"].AsArray();
    // The base image's environment is the variables its instructions see.
    const json::Value& config = s.config;
    if (config["Env"].IsArray()) {
        for (const auto& e : config["Env"].AsArray()) {
            if (!e.IsString()) continue;
            std::string kv = e.AsString().str();
            auto eq = kv.find('=');
            if (eq != std::string::npos) s.vars[kv.substr(0, eq)] = kv.substr(eq + 1);
        }
    }
    return s;
}

}  // namespace

std::variant<std::vector<std::string>, DockerfileError> Build(const BuildJob& job, const Plan& plan, const BuildInput& in) {
    std::error_code ec;
    std::map<std::size_t, State> states;
    const Vars globals = globalArgs(plan.global_args, job);
    const std::vector<std::string> contextFiles = listing(in.context);
    int layerCount = 0;
    // The stages the job builds: its one stage, reading the results of the
    // stages it depends on; or every stage the target needs.
    std::vector<std::size_t> todo = plan.built;
    if (job.stage) {
        todo = {*job.stage};
        for (const auto& [d, archive] : in.stages) {
            auto b = baseState(archive, fs::path(in.tmp) / std::format("stage-in-{}", d));
            if (auto* e = std::get_if<std::string>(&b)) return DockerfileError{plan.stages.at(d).line, *e};
            states[d] = std::get<State>(std::move(b));
            states[d].vars.clear();
        }
    }
    for (std::size_t k : todo) {
        const Stage& stage = plan.stages[k];
        std::string from = expand(stage.from, globals);
        State s;
        if (auto st = stageNamed(plan.stages, k, from)) {
            if (!states.contains(*st)) return DockerfileError{stage.line, std::format("FROM {}: the stage's result isn't there", from)};
            s = states.at(*st);
            s.rootfs.clear();
            // A stage sees the environment of the stage it starts from, not its ARGs.
            s.vars.clear();
            const json::Value& sc = s.config;
            if (sc["Env"].IsArray()) {
                for (const auto& e : sc["Env"].AsArray()) {
                    if (!e.IsString()) continue;
                    std::string kv = e.AsString().str();
                    auto eq = kv.find('=');
                    if (eq != std::string::npos) s.vars[kv.substr(0, eq)] = kv.substr(eq + 1);
                }
            }
        } else if (lower(from) != "scratch") {
            auto base = in.bases.find(from);
            if (base == in.bases.end()) return DockerfileError{stage.line, std::format("FROM {}: no dependency provides the image \"{}\"", from, from)};
            auto b = baseState(base->second, fs::path(in.tmp) / std::format("base-{}", k));
            if (auto* e = std::get_if<std::string>(&b)) return DockerfileError{stage.line, *e};
            s = std::get<State>(std::move(b));
        }
        auto history = [&](const Instruction& ins, bool empty) {
            json::Value h(json::Value::object{});
            h["created"] = json::Value(epoch);
            h["created_by"] = json::Value(gopp::string(ins.keyword + " " + ins.args));
            if (empty) h["empty_layer"] = json::Value(true);
            s.history.push_back(h);
        };
        for (const auto& ins : stage.instructions) {
            const std::string& kw = ins.keyword;
            const json::Value& current = s.config;
            std::string workdir = current["WorkingDir"].IsString() ? current["WorkingDir"].AsString().str() : std::string();
            if (kw == "ARG") {
                stageArg(ins.args, job, globals, s.vars);
                history(ins, true);
            } else if (kw == "ENV") {
                auto kv = keyValues(ins.args, s.vars, true);
                if (!kv) return DockerfileError{ins.line, "ENV takes KEY=VALUE pairs"};
                for (const auto& [key, v] : *kv) {
                    setEnv(s.config, key, v);
                    s.vars[key] = v;
                }
                history(ins, true);
            } else if (kw == "LABEL") {
                auto kv = keyValues(ins.args, s.vars, false);
                if (!kv) return DockerfileError{ins.line, "LABEL takes KEY=VALUE pairs"};
                json::Value& labels = member(s.config, "Labels");
                if (!labels.IsObject()) labels = json::Value(json::Value::object{});
                for (const auto& [key, v] : *kv) labels[key] = json::Value(gopp::string(v));
                history(ins, true);
            } else if (kw == "WORKDIR") {
                auto ws = words(ins.args, s.vars);
                std::string p = ws.empty() ? std::string() : ws[0];
                s.config["WorkingDir"] = json::Value(gopp::string("/" + imagePath(p, workdir)));
                history(ins, true);
            } else if (kw == "USER") {
                auto ws = words(ins.args, s.vars);
                s.config["User"] = json::Value(gopp::string(ws.empty() ? std::string() : ws[0]));
                history(ins, true);
            } else if (kw == "ENTRYPOINT" || kw == "CMD") {
                auto a = jsonArray(ins.args);
                std::vector<std::string> cmd = a ? *a : std::vector<std::string>{"/bin/sh", "-c", ins.args};
                s.config[kw == "CMD" ? "Cmd" : "Entrypoint"] = json::Value(stringsValue(cmd));
                // A new entrypoint drops the command the base image had.
                if (kw == "ENTRYPOINT") s.config.AsObject().erase(gopp::string("Cmd"));
                history(ins, true);
            } else if (kw == "EXPOSE") {
                json::Value& ports = member(s.config, "ExposedPorts");
                if (!ports.IsObject()) ports = json::Value(json::Value::object{});
                for (auto p : words(ins.args, s.vars)) {
                    if (p.find('/') == std::string::npos) p += "/tcp";
                    ports[p] = json::Value(json::Value::object{});
                }
                history(ins, true);
            } else if (kw == "VOLUME") {
                json::Value& vols = member(s.config, "Volumes");
                if (!vols.IsObject()) vols = json::Value(json::Value::object{});
                auto a = jsonArray(ins.args);
                for (const auto& v : a ? *a : words(ins.args, s.vars)) vols[v] = json::Value(json::Value::object{});
                history(ins, true);
            } else if (kw == "STOPSIGNAL") {
                auto ws = words(ins.args, s.vars);
                s.config["StopSignal"] = json::Value(gopp::string(ws.empty() ? std::string() : ws[0]));
                history(ins, true);
            } else if (kw == "COPY" || kw == "ADD") {
                auto c = parseCopy(kw, ins.args, s.vars);
                if (auto* e = std::get_if<std::string>(&c)) return DockerfileError{ins.line, *e};
                const Copy& cp = std::get<Copy>(c);
                fs::path srcDir = in.context;
                std::vector<std::string> files = contextFiles;
                if (!cp.from.empty()) {
                    auto st = stageNamed(plan.stages, k, cp.from);
                    if (!st || !states.contains(*st)) return DockerfileError{ins.line, std::format("COPY --from={} names no earlier stage", cp.from)};
                    State& other = states.at(*st);
                    if (auto e = materialize(other, fs::path(in.tmp) / std::format("stage-{}", *st))) return DockerfileError{ins.line, *e};
                    srcDir = other.rootfs;
                    files = listing(srcDir);
                }
                auto entries = copyEntries(kw, cp, srcDir, files, workdir, fs::path(in.tmp) / std::format("layer-{}", layerCount));
                if (auto* e = std::get_if<std::string>(&entries)) return DockerfileError{ins.line, *e};
                auto layer = writeLayer(std::get<std::map<std::string, Entry>>(entries), fs::path(in.tmp) / std::format("layer-{}.tar", layerCount++));
                if (auto* e = std::get_if<std::string>(&layer)) return DockerfileError{ins.line, *e};
                s.layers.push_back(std::get<Layer>(layer));
                history(ins, false);
            } else {
                return DockerfileError{ins.line, std::format("{} isn't supported", kw)};
            }
        }
        states[k] = std::move(s);
    }
    const std::size_t built = todo.back();
    const bool target = built == plan.target;
    State& image = states.at(built);

    // Its configuration: the platform, the labels the task sets, zero times.
    for (const auto& [key, v] : target ? job.labels : std::map<std::string, std::string>{}) {
        json::Value& labels = member(image.config, "Labels");
        if (!labels.IsObject()) labels = json::Value(json::Value::object{});
        labels[key] = json::Value(gopp::string(v));
    }
    std::string os = job.platform.substr(0, job.platform.find('/'));
    std::string rest = job.platform.substr(job.platform.find('/') + 1);
    std::string arch = rest.substr(0, rest.find('/'));
    std::string variant = rest.find('/') == std::string::npos ? std::string() : rest.substr(rest.find('/') + 1);
    json::Value cfg(json::Value::object{});
    cfg["created"] = json::Value(epoch);
    cfg["architecture"] = json::Value(gopp::string(arch));
    cfg["os"] = json::Value(gopp::string(os));
    if (!variant.empty()) cfg["variant"] = json::Value(gopp::string(variant));
    cfg["config"] = image.config;
    json::Value rootfs(json::Value::object{});
    rootfs["type"] = json::Value("layers");
    json::Value::array diffIds;
    for (const auto& l : image.layers) diffIds.push_back(json::Value(gopp::string(l.diffId)));
    rootfs["diff_ids"] = json::Value(std::move(diffIds));
    cfg["rootfs"] = rootfs;
    cfg["history"] = json::Value(image.history);
    std::string configBytes = marshal(cfg);
    std::string configDigest = DigestOf(configBytes);

    json::Value manifest(json::Value::object{});
    manifest["schemaVersion"] = json::Value(2);
    manifest["mediaType"] = json::Value(OciManifest);
    json::Value cd(json::Value::object{});
    cd["mediaType"] = json::Value(OciConfig);
    cd["digest"] = json::Value(gopp::string(configDigest));
    cd["size"] = json::Value(static_cast<double>(configBytes.size()));
    manifest["config"] = cd;
    json::Value::array layers;
    std::vector<ArchiveBlob> blobs{ArchiveBlob{configDigest, {}, configBytes}};
    for (const auto& l : image.layers) {
        json::Value d(json::Value::object{});
        d["mediaType"] = json::Value(gopp::string(l.mediaType));
        d["digest"] = json::Value(gopp::string(l.digest));
        d["size"] = json::Value(static_cast<double>(l.size));
        layers.push_back(d);
        blobs.push_back(ArchiveBlob{l.digest, l.file, std::nullopt});
    }
    manifest["layers"] = json::Value(std::move(layers));
    if (target && !job.annotations.empty()) {
        json::Value a(json::Value::object{});
        for (const auto& [key, v] : job.annotations) a[key] = json::Value(gopp::string(v));
        manifest["annotations"] = a;
    }
    Document doc;
    doc.bytes = marshal(manifest);
    doc.mediaType = OciManifest;
    std::string digest = DigestOf(doc.bytes);

    auto outputs = BuildOutputs(in.task, job, plan);
    std::vector<std::string> written;
    if (!target) {
        // A stage the target reads: its result, for the stages that read it.
        if (auto e = WriteArchive(fs::path(in.out) / outputs[0], doc, digest, job.platform, {}, blobs)) return DockerfileError{0, *e};
        return std::vector<std::string>{outputs[0]};
    }
    if (job.extract) {
        // The layers applied in order, with whiteouts; symbolic links stay
        // links, an absolute target rewritten as relative, which the local
        // cache checks against CACHE-004's target rule when it stores the
        // artifact; empty directories stay (CACHE-005).
        fs::path dir = fs::path(in.out) / "rootfs";
        image.rootfs.clear();
        if (auto e = materialize(image, dir, true)) return DockerfileError{0, *e};
        for (const auto& f : listing(dir, true)) written.push_back("rootfs/" + f);
    } else {
        if (auto e = WriteArchive(fs::path(in.out) / outputs[0], doc, digest, job.platform, job.tags, blobs, job.compression == "gz")) return DockerfileError{0, *e};
        written.push_back(outputs[0]);
    }
    std::ofstream(fs::path(in.out) / outputs[1], std::ios::binary) << digest << "\n";
    written.push_back(outputs[1]);
    return written;
}

}  // namespace jolt::oci
