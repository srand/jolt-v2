#include "dist/wire.hpp"

#include "cmake/native.hpp"
#include "dsl/rules.hpp"

#include <gopp/proto.hpp>

#include <algorithm>
#include <concepts>
#include <cstring>
#include <format>
#include <functional>

namespace jolt::dist {

namespace {

using gopp::make_ptr;
using gopp::ptr;
using gopp::slice;

// System programs and system libraries are host programs to fingerprints,
// named with these prefixes (src/engine/execute.cpp); the contract lists
// them apart (JobInfluences.system_programs, syslibs).
constexpr std::string_view systemPrefix = "system:";
constexpr std::string_view syslibPrefix = "syslib.";

gopp::string str(std::string_view s) { return gopp::string(s); }
template <class T>
    requires std::same_as<T, gopp::string>
std::string str(const T& s) {
    return std::string(std::string_view(s));
}

slice<gopp::byte> bytes(std::string_view s) {
    slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}
slice<gopp::byte> bytes(const ident::Digest& d) {
    slice<gopp::byte> out;
    for (auto b : d) out = gopp::append(std::move(out), static_cast<gopp::byte>(b));
    return out;
}
std::string text(const slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }

// A digest: 32 bytes, or none (all zero) when empty.
ident::Digest digest(const slice<gopp::byte>& b, const std::string& field) {
    ident::Digest d{};
    if (b.size() == 0) return d;
    if (b.size() != d.size()) throw std::string(std::format("{}: a digest is 32 bytes, not {}", field, b.size()));
    std::memcpy(d.data(), b.data(), d.size());
    return d;
}

template <class T, class F>
auto each(const slice<ptr<T>>& s, F f) {
    std::vector<decltype(f(*s[0]))> out;
    for (std::size_t k = 0; k < s.size(); ++k) {
        if (!s[k]) throw std::string("a repeated field has an empty element");
        out.push_back(f(*s[k]));
    }
    return out;
}

template <class T>
void push(slice<ptr<T>>& s, T v) {
    s = gopp::append(std::move(s), make_ptr<T>(std::move(v)));
}

std::vector<std::string> strings(const slice<gopp::string>& s) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k < s.size(); ++k) out.push_back(str(s[k]));
    return out;
}
slice<gopp::string> strings(const std::vector<std::string>& v) {
    slice<gopp::string> out;
    for (const auto& s : v) out = gopp::append(std::move(out), str(s));
    return out;
}

dsl::Value value(const pb::Value& v);

dsl::Value value(const ptr<pb::Value>& v, const std::string& field) {
    if (!v) throw std::string(field + ": no value");
    return value(*v);
}

dsl::Value value(const pb::Value& v) {
    auto r = FromWire(v);
    if (auto* err = std::get_if<std::string>(&r)) throw *err;
    return std::get<dsl::Value>(std::move(r));
}

pb::NamedValue named(const std::string& name, const dsl::Value& v) {
    pb::NamedValue n;
    n.Name = str(name);
    n.Value = make_ptr<pb::Value>(ToWire(v));
    return n;
}

pb::FileId fileId(const ident::FileId& f) {
    pb::FileId p;
    p.Path = str(f.path);
    p.Content = bytes(f.content);
    p.Executable = f.executable;
    if (f.link_target) p.LinkTarget = str(*f.link_target);
    return p;
}
ident::FileId fileId(const pb::FileId& p) {
    ident::FileId f;
    f.path = str(p.Path);
    f.content = digest(p.Content, "input " + f.path);
    f.executable = p.Executable;
    if (p.LinkTarget) f.link_target = str(*p.LinkTarget);
    return f;
}

pb::GeneratedInput generated(const ident::GeneratedInput& g) {
    pb::GeneratedInput p;
    p.Producer = bytes(g.producer);
    p.Path = str(g.path);
    return p;
}
ident::GeneratedInput generated(const pb::GeneratedInput& p) {
    return ident::GeneratedInput{digest(p.Producer, "generated " + str(p.Path)), str(p.Path)};
}

pb::ExportedEnv exportedEnv(const engine::ExportedEnv& e) {
    pb::ExportedEnv p;
    p.Name = str(e.name);
    p.Op = str(e.op);
    for (const auto& v : e.values) push(p.Values, ToWire(v));
    p.Instance = str(e.instance);
    p.Root = str(e.root);
    for (const auto& v : e.root_files) push(p.RootFiles, ToWire(v));
    return p;
}
engine::ExportedEnv exportedEnv(const pb::ExportedEnv& p) {
    engine::ExportedEnv e;
    e.name = str(p.Name);
    e.op = str(p.Op);
    e.values = each(p.Values, [](const pb::Value& v) { return value(v); });
    e.instance = str(p.Instance);
    e.root = str(p.Root);
    e.root_files = each(p.RootFiles, [](const pb::Value& v) { return value(v); });
    return e;
}

}  // namespace

// ---- values

pb::Value ToWire(const dsl::Value& v) {
    using K = dsl::Value::Kind;
    pb::Value p;
    switch (v.kind) {
    case K::string: p.Kind = pb::Value_Kind::STRING; break;
    case K::boolean: p.Kind = pb::Value_Kind::BOOLEAN; break;
    case K::integer: p.Kind = pb::Value_Kind::INTEGER; break;
    case K::size: p.Kind = pb::Value_Kind::SIZE; break;
    case K::duration: p.Kind = pb::Value_Kind::DURATION; break;
    case K::path: p.Kind = pb::Value_Kind::PATH; break;
    case K::list: p.Kind = pb::Value_Kind::LIST; break;
    case K::map: p.Kind = pb::Value_Kind::MAP; break;
    case K::placeholder: p.Kind = pb::Value_Kind::PLACEHOLDER; break;
    // A tool param's value (DSL-008) isn't part of a job, whose command
    // gets its program as a placeholder; it is sent as that placeholder.
    case K::tool: return ToWire(dsl::Value::Placeholder(v.b ? "host." + v.text : "tool:" + v.text));
    // none (DSL-033), as a task instance's param in a job's influences.
    case K::none: p.Kind = pb::Value_Kind::NONE; return p;
    // A task reference (DSL-038) isn't part of a job; sent as its text.
    case K::task: return ToWire(dsl::Value::String(v.String()));
    }
    for (const auto& s : v.segments) {
        pb::Value_Segment seg;
        switch (s.kind) {
        case dsl::Segment::Kind::text: seg.Kind = pb::Value_Segment_Kind::TEXT; break;
        case dsl::Segment::Kind::placeholder: seg.Kind = pb::Value_Segment_Kind::PLACEHOLDER; break;
        case dsl::Segment::Kind::path: seg.Kind = pb::Value_Segment_Kind::PATH; break;
        }
        seg.Text = str(s.text);
        seg.Producer = str(s.producer);
        push(p.Segments, std::move(seg));
    }
    p.Text = str(v.text);
    p.Producer = str(v.producer);
    p.B = v.b;
    p.I = v.i;
    for (const auto& item : v.items) push(p.Items, ToWire(item));
    for (const auto& [k, item] : v.entries) push(p.Entries, named(k, item));
    return p;
}

std::variant<dsl::Value, std::string> FromWire(const pb::Value& p) {
    try {
        using K = dsl::Value::Kind;
        dsl::Value v;
        switch (p.Kind) {
        case pb::Value_Kind::STRING: v.kind = K::string; break;
        case pb::Value_Kind::BOOLEAN: v.kind = K::boolean; break;
        case pb::Value_Kind::INTEGER: v.kind = K::integer; break;
        case pb::Value_Kind::SIZE: v.kind = K::size; break;
        case pb::Value_Kind::DURATION: v.kind = K::duration; break;
        case pb::Value_Kind::PATH: v.kind = K::path; break;
        case pb::Value_Kind::LIST: v.kind = K::list; break;
        case pb::Value_Kind::MAP: v.kind = K::map; break;
        case pb::Value_Kind::PLACEHOLDER: v.kind = K::placeholder; break;
        case pb::Value_Kind::NONE: return dsl::Value::None();  // DSL-033
        default:
            return std::format("a value of unknown kind {}", static_cast<int>(p.Kind));
        }
        for (std::size_t k = 0; k < p.Segments.size(); ++k) {
            const auto& s = p.Segments[k];
            if (!s) return std::string("a string has an empty segment");
            dsl::Segment seg;
            switch (s->Kind) {
            case pb::Value_Segment_Kind::TEXT: seg.kind = dsl::Segment::Kind::text; break;
            case pb::Value_Segment_Kind::PLACEHOLDER: seg.kind = dsl::Segment::Kind::placeholder; break;
            case pb::Value_Segment_Kind::PATH: seg.kind = dsl::Segment::Kind::path; break;
            default: return std::format("a string segment of unknown kind {}", static_cast<int>(s->Kind));
            }
            seg.text = str(s->Text);
            seg.producer = str(s->Producer);
            v.segments.push_back(std::move(seg));
        }
        v.text = str(p.Text);
        v.producer = str(p.Producer);
        v.b = p.B;
        v.i = p.I;
        v.items = each(p.Items, [](const pb::Value& item) { return value(item); });
        for (std::size_t k = 0; k < p.Entries.size(); ++k) {
            const auto& e = p.Entries[k];
            if (!e) return std::string("a map has an empty entry");
            v.entries.emplace_back(str(e->Name), value(e->Value, "map entry " + str(e->Name)));
        }
        return v;
    } catch (const std::string& err) {
        return err;
    }
}

// ---- influences

pb::JobInfluences ToWire(const ident::JobInfluences& j) {
    pb::JobInfluences p;
    p.FormatVersion = static_cast<gopp::uint32>(j.format_version);
    p.Kind = str(j.kind);
    p.Task = str(j.task);
    for (const auto& [k, v] : j.params) push(p.Params, named(k, v));
    for (const auto& [k, v] : j.config_reads) push(p.ConfigReads, named(k, v));
    p.Target = make_ptr<pb::Platform>();
    p.Target->Os = str(j.target_os);
    p.Target->Arch = str(j.target_arch);
    p.Toolchain = bytes(j.toolchain);
    for (const auto& f : j.inputs) push(p.Inputs, fileId(f));
    for (const auto& g : j.generated) push(p.Generated, generated(g));
    for (const auto& arg : j.run) {
        pb::Arg a;
        for (const auto& part : arg) {
            pb::ArgPart ap;
            switch (part.kind) {
            case ident::ArgPart::Kind::text: ap.Kind = pb::ArgPart_Kind::TEXT; break;
            case ident::ArgPart::Kind::placeholder: ap.Kind = pb::ArgPart_Kind::PLACEHOLDER; break;
            case ident::ArgPart::Kind::path: ap.Kind = pb::ArgPart_Kind::PATH; break;
            case ident::ArgPart::Kind::generated: ap.Kind = pb::ArgPart_Kind::GENERATED; break;
            }
            ap.Text = str(part.text);
            if (part.kind == ident::ArgPart::Kind::generated) ap.Producer = bytes(part.producer);
            push(a.Parts, std::move(ap));
        }
        push(p.Run, std::move(a));
    }
    p.Outputs = strings(j.outputs);
    for (const auto& [k, v] : j.env) {
        pb::EnvVar e;
        e.Name = str(k);
        e.Value = str(v);
        push(p.Env, std::move(e));
    }
    auto host = [&](const std::string& name, pb::ResolvedIdentity n) {
        if (name.starts_with(systemPrefix)) {
            n.Name = str(std::string_view(name).substr(systemPrefix.size()));
            push(p.SystemPrograms, std::move(n));
        } else if (name.starts_with(syslibPrefix)) {
            n.Name = str(std::string_view(name).substr(syslibPrefix.size()));
            push(p.Syslibs, std::move(n));
        } else {
            n.Name = str(name);
            push(p.Hosts, std::move(n));
        }
    };
    // By content digest, or inside the build's Nix environment by store
    // path (DIST-005).
    for (const auto& [name, d] : j.hosts) {
        pb::ResolvedIdentity n;
        n.Digest = bytes(d);
        host(name, std::move(n));
    }
    for (const auto& [name, f] : j.store_hosts) {
        pb::ResolvedIdentity n;
        n.StorePath = make_ptr<pb::StorePathFile>();
        n.StorePath->StorePath = str(f.store_path);
        n.StorePath->Path = str(f.path);
        host(name, std::move(n));
    }
    for (const auto& t : j.tools) {
        pb::ToolInfluence ti;
        ti.Name = str(t.name);
        ti.Program = str(t.program);
        for (const auto& [k, v] : t.programs) {
            pb::NamedString n;
            n.Name = str(k);
            n.Value = str(v);
            push(ti.Programs, std::move(n));
        }
        for (const auto& g : t.generated) push(ti.Generated, generated(g));
        for (const auto& f : t.files) push(ti.Files, fileId(f));
        push(p.Tools, std::move(ti));
    }
    p.CandidateHeaders = strings(j.candidate_headers);
    p.Caps = strings(j.caps);  // SANDBOX-004
    p.Salt = str(j.salt);
    p.Taint = bytes(j.taint);
    return p;
}

std::variant<ident::JobInfluences, std::string> FromWire(const pb::JobInfluences& p) {
    try {
        ident::JobInfluences j;
        j.format_version = static_cast<int>(p.FormatVersion);
        j.kind = str(p.Kind);
        j.task = str(p.Task);
        auto pairs = [](const slice<ptr<pb::NamedValue>>& s, const std::string& what) {
            return each(s, [&](const pb::NamedValue& n) { return std::pair(str(n.Name), value(n.Value, what + " " + str(n.Name))); });
        };
        j.params = pairs(p.Params, "param");
        j.config_reads = pairs(p.ConfigReads, "config");
        if (p.Target) {
            j.target_os = str(p.Target->Os);
            j.target_arch = str(p.Target->Arch);
        }
        j.toolchain = digest(p.Toolchain, "toolchain");
        j.inputs = each(p.Inputs, [](const pb::FileId& f) { return fileId(f); });
        j.generated = each(p.Generated, [](const pb::GeneratedInput& g) { return generated(g); });
        j.run = each(p.Run, [](const pb::Arg& a) {
            return each(a.Parts, [](const pb::ArgPart& ap) {
                ident::ArgPart part;
                switch (ap.Kind) {
                case pb::ArgPart_Kind::TEXT: part.kind = ident::ArgPart::Kind::text; break;
                case pb::ArgPart_Kind::PLACEHOLDER: part.kind = ident::ArgPart::Kind::placeholder; break;
                case pb::ArgPart_Kind::PATH: part.kind = ident::ArgPart::Kind::path; break;
                case pb::ArgPart_Kind::GENERATED: part.kind = ident::ArgPart::Kind::generated; break;
                default: throw std::string(std::format("an argument part of unknown kind {}", static_cast<int>(ap.Kind)));
                }
                part.text = str(ap.Text);
                if (part.kind == ident::ArgPart::Kind::generated) part.producer = digest(ap.Producer, "argument " + part.text);
                return part;
            });
        });
        j.outputs = strings(p.Outputs);
        j.env = each(p.Env, [](const pb::EnvVar& e) { return std::pair(str(e.Name), str(e.Value)); });
        auto hosts = [&](const slice<ptr<pb::ResolvedIdentity>>& s, std::string_view prefix) {
            for (std::size_t k = 0; k < s.size(); ++k) {
                if (!s[k]) throw std::string("an empty host identity");
                const pb::ResolvedIdentity& n = *s[k];
                std::string name = std::string(prefix) + str(n.Name);
                if (n.StorePath) {
                    // Inside the build's Nix environment (DIST-005).
                    j.store_hosts.emplace_back(name, ident::StorePathFile{str(n.StorePath->StorePath), str(n.StorePath->Path)});
                } else if (n.Digest) {
                    j.hosts.emplace_back(name, digest(*n.Digest, "host " + name));
                } else {
                    throw std::string(std::format("host {}: neither a digest nor a store path", name));
                }
            }
        };
        hosts(p.Hosts, "");
        hosts(p.SystemPrograms, systemPrefix);
        hosts(p.Syslibs, syslibPrefix);
        j.tools = each(p.Tools, [](const pb::ToolInfluence& ti) {
            ident::ToolInfluence t;
            t.name = str(ti.Name);
            t.program = str(ti.Program);
            t.programs = each(ti.Programs, [](const pb::NamedString& n) { return std::pair(str(n.Name), str(n.Value)); });
            t.generated = each(ti.Generated, [](const pb::GeneratedInput& g) { return generated(g); });
            t.files = each(ti.Files, [](const pb::FileId& f) { return fileId(f); });
            return t;
        });
        j.candidate_headers = strings(p.CandidateHeaders);
        j.caps = strings(p.Caps);  // SANDBOX-004
        j.salt = str(p.Salt);
        j.taint = text(p.Taint);
        return j;
    } catch (const std::string& err) {
        return err;
    }
}

// ---- execution

Execution ExecutionOf(const engine::RunRequest& in) {
    // A job of an included workspace runs with its paths relative to that
    // workspace (DSL-022), as its influences and input tree name them.
    std::unique_ptr<engine::RelocatedRequest> rel = in.workspace.empty() ? nullptr : engine::Relocate(in);
    const engine::RunRequest& req = rel ? rel->req : in;
    Execution e;
    const dsl::DeclaredJob& job = *req.job;
    e.task_dir = req.task_dir;
    e.steps = job.steps;
    for (const auto& h : job.hosts) e.host_programs.push_back(HostProgram{h, {}, {}});
    e.tools = job.tools;
    e.tool_files = req.tools;
    e.fields = job.fields;
    e.language = job.language;
    e.resources = job.resources;
    e.task_toolchain = req.task_toolchain;
    e.run_toolchains = req.run_toolchains;
    e.exported_env = req.exported_env;
    e.syslibs = req.syslibs;
    e.syslib_modules = req.syslib_modules;
    // The workspace files of dependency artifacts staged by name (CXX-001).
    for (const auto& [key, at] : req.staged.Each()) {
        if (key.starts_with(engine::StagedKey("", ""))) e.staged_by_name.push_back(StagedByName{key.substr(1), at});
    }

    // The description names a producing job by its fingerprint, as
    // GeneratedInput, ArgPart and DependencyArtifact do: the client's job
    // ids mean nothing to a worker. In a Value it is the fingerprint's hex.
    std::function<void(dsl::Value&)> rename = [&](dsl::Value& v) {
        auto byFingerprint = [&](std::string& producer) {
            if (auto it = req.producers.find(producer); it != req.producers.end()) producer = ident::Hex(it->second);
        };
        if (!v.producer.empty()) byFingerprint(v.producer);
        if (!v.segments.empty()) {
            for (auto& seg : v.segments.Mut()) {
                if (!seg.producer.empty()) byFingerprint(seg.producer);
            }
        }
        for (auto& i : v.items.Mut()) rename(i);
        for (auto& [_, x] : v.entries.Mut()) rename(x);
    };
    auto renameEnv = [&](std::vector<engine::ExportedEnv>& env) {
        for (auto& x : env) {
            for (auto& v : x.values) rename(v);
            for (auto& v : x.root_files) rename(v);
        }
    };
    for (auto& [_, tf] : e.tool_files) {
        if (tf.program) rename(*tf.program);
        for (auto& [__, v] : tf.programs) rename(v);
        for (auto& v : tf.files) rename(v);
    }
    for (auto& [_, v] : e.fields) rename(v);
    if (e.task_toolchain) {
        rename(e.task_toolchain->cc);
        rename(e.task_toolchain->cxx);
        rename(e.task_toolchain->ar);
        if (e.task_toolchain->sysroot) rename(*e.task_toolchain->sysroot);
        if (e.task_toolchain->clang_tidy) rename(*e.task_toolchain->clang_tidy);
        for (auto* v : {&e.task_toolchain->objcopy, &e.task_toolchain->dsymutil, &e.task_toolchain->strip}) {
            if (*v) rename(**v);  // CXX-015
        }
        if (e.task_toolchain->link) rename(*e.task_toolchain->link);
        if (e.task_toolchain->rc) rename(*e.task_toolchain->rc);  // CXX-017
        for (auto& v : e.task_toolchain->incpaths) rename(v);
        for (auto& v : e.task_toolchain->libpaths) rename(v);
        for (auto& v : e.task_toolchain->runtime_libpaths) rename(v);
        renameEnv(e.task_toolchain->env);
    }
    // The toolchains of the executables it starts, by the executable's
    // producer (DSL-034).
    {
        std::map<std::string, engine::RunToolchain> renamed;
        for (auto& [exe, rt] : e.run_toolchains) {
            rename(rt.cxx);
            if (rt.sysroot) rename(*rt.sysroot);
            for (auto& v : rt.runtime_libpaths) rename(v);
            auto it = req.producers.find(exe);
            renamed.insert_or_assign(it == req.producers.end() ? exe : ident::Hex(it->second), std::move(rt));
        }
        e.run_toolchains = std::move(renamed);
    }
    renameEnv(e.exported_env);
    return e;
}

std::map<std::string, ident::Digest> ProducersNamed(const engine::RunRequest& req, const ident::JobInfluences& inf) {
    std::map<std::string, ident::Digest> out;
    auto named = [&](const std::string& id) {
        if (auto it = req.producers.find(id); it != req.producers.end()) out.emplace(id, it->second);
    };
    // "<job id>:<path>": a candidate header's key, or a cmake.edge job's
    // input from the configure job's artifact.
    auto keyed = [&](const std::string& key) {
        for (auto colon = key.find(':'); colon != std::string::npos; colon = key.find(':', colon + 1)) named(key.substr(0, colon));
    };
    for (const auto& k : inf.candidate_headers) keyed(k);
    for (const auto& f : inf.inputs) keyed(f.path);
    // A depfile edge's candidate summary hashes the keys of the files of
    // srcdir and the configure job's artifact (CMAKE-002).
    if (req.job && cmake::native::IsNative(req.job->kind)) {
        for (const char* field : {"srcdir", "configured", "tree"}) {
            auto it = req.job->fields.find(field);
            if (it == req.job->fields.end()) continue;
            const dsl::Value& v = it->second.kind == dsl::Value::Kind::list && !it->second.items.empty() ? it->second.items.front() : it->second;
            if (!v.producer.empty()) named(v.producer);
        }
    }
    // A job that a for each over outputs("<dir>/<pattern>") created counts
    // the files of its creating job by content (DSL-031 rule 5).
    if (req.job) {
        for (const auto& [name, lines] : req.job->files) {
            if (name != dsl::CreatedJobFile) continue;
            for (const auto& l : lines) {
                if (l.IsPlainString() && l.Plain().starts_with("by ")) named(l.Plain().substr(3));
            }
        }
    }
    return out;
}

void ApplyExecution(const Execution& e, dsl::DeclaredJob& job, engine::RunRequest& req) {
    req.task_dir = e.task_dir;
    job.steps = e.steps;
    job.hosts.clear();
    for (const auto& h : e.host_programs) job.hosts.push_back(h.name);
    job.tools = e.tools;
    req.tools = e.tool_files;
    job.fields = e.fields;
    job.language = e.language;
    job.resources = e.resources;
    req.task_toolchain = e.task_toolchain;
    req.run_toolchains = e.run_toolchains;
    req.exported_env = e.exported_env;
    req.syslibs = e.syslibs;
    req.syslib_modules = e.syslib_modules;
    for (const auto& s : e.staged_by_name) req.staged[engine::StagedKey("", s.workspace_path)] = s.staged_at;
}

pb::JobExecution ToWire(const Execution& e) {
    pb::JobExecution p;
    p.InputTree = bytes(e.input_tree);
    for (const auto& d : e.dependencies) {
        pb::DependencyArtifact a;
        a.Producer = bytes(d.producer);
        a.Tree = bytes(d.tree);
        a.StagedAt = str(d.staged_at);
        if (d.job_id) a.JobId = *d.job_id;
        push(p.Dependencies, std::move(a));
    }
    p.TaskDir = str(e.task_dir);
    for (const auto& [name, n] : e.steps) {
        pb::Step s;
        s.Name = str(name);
        s.Args = static_cast<gopp::uint32>(n);
        push(p.Steps, std::move(s));
    }
    for (const auto& h : e.host_programs) {
        pb::HostProgram hp;
        hp.Name = str(h.name);
        hp.Dirs = strings(h.dirs);
        hp.Path = str(h.path);
        push(p.HostPrograms, std::move(hp));
    }
    p.Tools = strings(e.tools);
    for (const auto& [name, t] : e.tool_files) {
        pb::ToolFiles tf;
        tf.Name = str(name);
        if (t.program) tf.Program = make_ptr<pb::Value>(ToWire(*t.program));
        for (const auto& [k, v] : t.programs) push(tf.Programs, named(k, v));
        for (const auto& v : t.files) push(tf.Files, ToWire(v));
        push(p.ToolFiles, std::move(tf));
    }
    for (const auto& [k, v] : e.fields) push(p.Fields, named(k, v));
    p.Language = str(e.language);
    p.Resources = make_ptr<pb::Resources>();
    p.Resources->Cpus = static_cast<gopp::uint32>(e.resources.cpus);
    if (e.resources.memory) p.Resources->Memory = static_cast<gopp::uint64>(*e.resources.memory);
    p.Resources->TimeoutS = static_cast<gopp::uint64>(e.resources.timeout);
    if (e.task_toolchain) {
        const auto& t = *e.task_toolchain;
        p.TaskToolchain = make_ptr<pb::TaskToolchain>();
        p.TaskToolchain->Kind = str(t.kind);
        p.TaskToolchain->Task = str(t.task);
        if (t.kind == "msvc") {
            // An msvc toolchain's cl, link and lib, and the directories of
            // the msvc CRT and the Windows SDK (DSL-016 rule 12); cl is the
            // engine's cc and cxx, lib its ar.
            p.TaskToolchain->Cl = make_ptr<pb::Value>(ToWire(t.cc));
            if (t.link) p.TaskToolchain->Link = make_ptr<pb::Value>(ToWire(*t.link));
            p.TaskToolchain->Lib = make_ptr<pb::Value>(ToWire(t.ar));
            for (const auto& v : t.incpaths) push(p.TaskToolchain->Incpaths, ToWire(v));
            for (const auto& v : t.libpaths) push(p.TaskToolchain->Libpaths, ToWire(v));
        } else {
            p.TaskToolchain->Cc = make_ptr<pb::Value>(ToWire(t.cc));
            p.TaskToolchain->Cxx = make_ptr<pb::Value>(ToWire(t.cxx));
            p.TaskToolchain->Ar = make_ptr<pb::Value>(ToWire(t.ar));
        }
        if (t.sysroot) p.TaskToolchain->Sysroot = make_ptr<pb::Value>(ToWire(*t.sysroot));
        // The clang-tidy of rule.cxx.tidy (CXX-010, DSL-016 rule 12).
        if (t.clang_tidy && t.kind != "msvc") p.TaskToolchain->ClangTidy = make_ptr<pb::Value>(ToWire(*t.clang_tidy));
        // The programs that split debug information (CXX-015, DSL-016 rule 12).
        if (t.kind != "msvc") {
            if (t.objcopy) p.TaskToolchain->Objcopy = make_ptr<pb::Value>(ToWire(*t.objcopy));
            if (t.dsymutil) p.TaskToolchain->Dsymutil = make_ptr<pb::Value>(ToWire(*t.dsymutil));
            if (t.strip) p.TaskToolchain->Strip = make_ptr<pb::Value>(ToWire(*t.strip));
        }
        for (const auto& v : t.runtime_libpaths) push(p.TaskToolchain->RuntimeLibpaths, ToWire(v));  // DSL-034
        // Its resource compiler, if the export names one (CXX-017).
        if (t.rc) p.TaskToolchain->Rc = make_ptr<pb::Value>(ToWire(*t.rc));
        for (const auto& env : t.env) push(p.TaskToolchain->Env, exportedEnv(env));
    }
    for (const auto& [exe, rt] : e.run_toolchains) {  // DSL-034
        pb::RunToolchain r;
        r.Executable = str(exe);
        r.Task = str(rt.task);
        r.Cxx = make_ptr<pb::Value>(ToWire(rt.cxx));
        if (rt.sysroot) r.Sysroot = make_ptr<pb::Value>(ToWire(*rt.sysroot));
        for (const auto& v : rt.runtime_libpaths) push(r.RuntimeLibpaths, ToWire(v));
        push(p.RunToolchains, std::move(r));
    }
    for (const auto& env : e.exported_env) push(p.ExportedEnv, exportedEnv(env));
    for (const auto& [name, libs] : e.syslibs) {
        pb::SyslibLibs s;
        s.Name = str(name);
        s.Libs = strings(libs);
        push(p.Syslibs, std::move(s));
    }
    for (const auto& [name, module] : e.syslib_modules) {
        pb::SyslibLibs s;
        s.Name = str(name);
        s.Pkgconfig = str(module);
        push(p.Syslibs, std::move(s));
    }
    for (const auto& sb : e.staged_by_name) {
        pb::StagedByName s;
        s.WorkspacePath = str(sb.workspace_path);
        s.StagedAt = str(sb.staged_at);
        push(p.StagedByName, std::move(s));
    }
    return p;
}

std::variant<Execution, std::string> FromWire(const pb::JobExecution& p) {
    try {
        Execution e;
        e.input_tree = digest(p.InputTree, "input_tree");
        e.dependencies = each(p.Dependencies, [](const pb::DependencyArtifact& a) {
            DependencyArtifact d;
            d.staged_at = str(a.StagedAt);
            d.producer = digest(a.Producer, "dependency " + d.staged_at);
            d.tree = digest(a.Tree, "dependency " + d.staged_at);
            d.job_id = a.JobId;
            return d;
        });
        e.task_dir = str(p.TaskDir);
        e.steps = each(p.Steps, [](const pb::Step& s) { return std::pair(str(s.Name), static_cast<std::size_t>(s.Args)); });
        e.host_programs = each(p.HostPrograms, [](const pb::HostProgram& h) { return HostProgram{str(h.Name), strings(h.Dirs), str(h.Path)}; });
        e.tools = strings(p.Tools);
        for (auto& [name, t] : each(p.ToolFiles, [](const pb::ToolFiles& tf) {
                 engine::ToolFiles t;
                 if (tf.Program) t.program = value(*tf.Program);
                 for (auto& [k, v] : each(tf.Programs, [](const pb::NamedValue& n) { return std::pair(str(n.Name), value(n.Value, "program " + str(n.Name))); })) {
                     t.programs.emplace(std::move(k), std::move(v));
                 }
                 t.files = each(tf.Files, [](const pb::Value& v) { return value(v); });
                 return std::pair(str(tf.Name), std::move(t));
             })) {
            e.tool_files.emplace(std::move(name), std::move(t));
        }
        for (auto& [k, v] : each(p.Fields, [](const pb::NamedValue& n) { return std::pair(str(n.Name), value(n.Value, "field " + str(n.Name))); })) {
            e.fields.emplace(std::move(k), std::move(v));
        }
        e.language = str(p.Language);
        if (p.Resources) {
            e.resources.cpus = p.Resources->Cpus;
            if (p.Resources->Memory) e.resources.memory = static_cast<std::int64_t>(*p.Resources->Memory);
            e.resources.timeout = static_cast<std::int64_t>(p.Resources->TimeoutS);
        }
        if (p.TaskToolchain) {
            const auto& tp = *p.TaskToolchain;
            engine::TaskToolchain t;
            t.kind = str(tp.Kind);
            t.task = str(tp.Task);
            if (t.kind == "msvc") {
                // cl, link and lib, and its directories (DSL-016 rule 12).
                t.cc = value(tp.Cl, "task toolchain cl");
                t.cxx = t.cc;
                t.ar = value(tp.Lib, "task toolchain lib");
                t.link = value(tp.Link, "task toolchain link");
                t.incpaths = each(tp.Incpaths, [](const pb::Value& v) { return value(v); });
                t.libpaths = each(tp.Libpaths, [](const pb::Value& v) { return value(v); });
            } else {
                t.cc = value(tp.Cc, "task toolchain cc");
                t.cxx = value(tp.Cxx, "task toolchain cxx");
                t.ar = value(tp.Ar, "task toolchain ar");
            }
            if (tp.Sysroot) t.sysroot = value(*tp.Sysroot);
            if (tp.ClangTidy && t.kind != "msvc") t.clang_tidy = value(*tp.ClangTidy);  // CXX-010
            if (t.kind != "msvc") {  // CXX-015
                if (tp.Objcopy) t.objcopy = value(*tp.Objcopy);
                if (tp.Dsymutil) t.dsymutil = value(*tp.Dsymutil);
                if (tp.Strip) t.strip = value(*tp.Strip);
            }
            t.runtime_libpaths = each(tp.RuntimeLibpaths, [](const pb::Value& v) { return value(v); });  // DSL-034
            if (tp.Rc) t.rc = value(*tp.Rc);  // CXX-017
            t.env = each(tp.Env, [](const pb::ExportedEnv& env) { return exportedEnv(env); });
            e.task_toolchain = std::move(t);
        }
        for (auto& [exe, rt] : each(p.RunToolchains, [](const pb::RunToolchain& r) {  // DSL-034
                 engine::RunToolchain rt;
                 rt.task = str(r.Task);
                 rt.cxx = value(r.Cxx, "run toolchain cxx");
                 if (r.Sysroot) rt.sysroot = value(*r.Sysroot);
                 rt.runtime_libpaths = each(r.RuntimeLibpaths, [](const pb::Value& v) { return value(v); });
                 return std::pair(str(r.Executable), std::move(rt));
             })) {
            e.run_toolchains.insert_or_assign(std::move(exe), std::move(rt));
        }
        e.exported_env = each(p.ExportedEnv, [](const pb::ExportedEnv& env) { return exportedEnv(env); });
        for (std::size_t k = 0; k < p.Syslibs.size(); ++k) {
            if (!p.Syslibs[k]) throw std::string("a repeated field has an empty element");
            const pb::SyslibLibs& s = *p.Syslibs[k];
            if (s.Pkgconfig) {
                if (s.Libs.size() != 0) throw std::string(std::format("syslib {}: libs and pkgconfig are both set", str(s.Name)));
                engine::AddSyslibModule(e.syslib_modules, str(s.Name), str(*s.Pkgconfig));
            } else {
                e.syslibs.emplace(str(s.Name), strings(s.Libs));
            }
        }
        e.staged_by_name = each(p.StagedByName, [](const pb::StagedByName& s) { return StagedByName{str(s.WorkspacePath), str(s.StagedAt)}; });
        return e;
    } catch (const std::string& err) {
        return err;
    }
}

// ---- descriptions

pb::JobDescription ToWire(const Description& d) {
    pb::JobDescription p;
    p.Name = str(d.name);
    p.TaskInstance = str(d.task_instance);
    p.Configuration = str(d.configuration);
    p.Platform = make_ptr<pb::Platform>();
    p.Platform->Os = str(d.os);
    p.Platform->Arch = str(d.arch);
    p.Fingerprint = bytes(d.fingerprint);
    p.IsCompile = d.is_compile;
    p.Influences = make_ptr<pb::JobInfluences>(ToWire(d.influences));
    p.Execution = make_ptr<pb::JobExecution>(ToWire(d.execution));
    for (const auto& [id, fp] : d.producers) p.Producers[str(id)] = bytes(fp);
    if (d.nix_environment) p.NixEnvironment = bytes(*d.nix_environment);
    p.NixToolchain = d.nix_toolchain;
    for (const auto& t : d.toolchains) p.Toolchains = gopp::append(std::move(p.Toolchains), bytes(t));  // DIST-001
    if (d.clang_tidy) p.ClangTidy = bytes(*d.clang_tidy);  // CXX-010 rule 12
    for (const auto& sp : d.session_artifacts) {  // ENGINE-016 rule 5
        auto w = make_ptr<pb::SessionPart>();
        w->Artifact = str(sp.artifact);
        for (const auto& path : sp.paths) w->Paths = gopp::append(std::move(w->Paths), str(path));
        p.SessionArtifacts = gopp::append(std::move(p.SessionArtifacts), w);
    }
    for (const auto& h : d.credential_hosts) p.CredentialHosts = gopp::append(std::move(p.CredentialHosts), str(h));  // DOWNLOAD-003 rule 7
    p.KeepGoing = d.keep_going;  // ENGINE-018 rule 11
    p.AfterFailure = d.after_failure;
    p.FailureFailsNothing = d.failure_fails_nothing;  // DSL-044 rule 7
    p.Audit = d.audit;                                // SANDBOX-011 rule 6
    // The image it runs in, and its manifest's digest as the 32 bytes of
    // its sha256 (SANDBOX-008).
    if (d.root) {
        p.Root = make_ptr<pb::DependencyArtifact>();
        p.Root->Producer = bytes(d.root->producer);
        p.Root->Tree = bytes(d.root->tree);
        p.Root->StagedAt = str(d.root->staged_at);
        if (d.root->job_id) p.Root->JobId = *d.root->job_id;
        ident::Digest sum{};
        const std::string hex = d.root_digest.starts_with("sha256:") ? d.root_digest.substr(7) : std::string();
        for (std::size_t k = 0; k < sum.size() && 2 * k + 1 < hex.size(); ++k) {
            sum[k] = static_cast<std::uint8_t>(std::stoi(hex.substr(2 * k, 2), nullptr, 16));
        }
        p.RootDigest = bytes(sum);
        if (d.root_toolchain) {
            p.RootToolchain = make_ptr<pb::RootToolchain>();
            p.RootToolchain->Kind = str(d.root_toolchain->kind);
            p.RootToolchain->Cc = str(d.root_toolchain->cc);
            p.RootToolchain->Cxx = str(d.root_toolchain->cxx);
            p.RootToolchain->Ar = str(d.root_toolchain->ar);
        }
    }
    return p;
}

std::variant<Description, std::string> FromWire(const pb::JobDescription& p) {
    try {
        Description d;
        d.name = str(p.Name);
        d.task_instance = str(p.TaskInstance);
        d.configuration = str(p.Configuration);
        if (p.Platform) {
            d.os = str(p.Platform->Os);
            d.arch = str(p.Platform->Arch);
        }
        d.fingerprint = digest(p.Fingerprint, "fingerprint");
        d.is_compile = p.IsCompile;
        if (!p.Influences) return std::format("{}: the description has no influences", d.name);
        if (!p.Execution) return std::format("{}: the description has no execution", d.name);
        auto inf = FromWire(*p.Influences);
        if (auto* err = std::get_if<std::string>(&inf)) return std::format("{}: {}", d.name, *err);
        d.influences = std::get<ident::JobInfluences>(std::move(inf));
        auto exe = FromWire(*p.Execution);
        if (auto* err = std::get_if<std::string>(&exe)) return std::format("{}: {}", d.name, *err);
        d.execution = std::get<Execution>(std::move(exe));
        for (const auto& [id, fp] : p.Producers) d.producers.emplace(str(id), digest(fp, "producer " + str(id)));
        if (p.NixEnvironment.size() > 0) d.nix_environment = digest(p.NixEnvironment, "nix_environment");
        d.nix_toolchain = p.NixToolchain;
        for (const auto& t : p.Toolchains) d.toolchains.push_back(digest(t, "toolchains"));  // DIST-001
        if (p.ClangTidy) d.clang_tidy = digest(*p.ClangTidy, "clang_tidy");  // CXX-010 rule 12
        for (const auto& sp : p.SessionArtifacts) {  // ENGINE-016 rule 5
            if (!sp) return std::format("{}: the description has an empty session_artifacts entry", d.name);
            Description::SessionPart part{str(sp->Artifact), {}};
            if (part.artifact.empty()) return std::format("{}: a session_artifacts entry names no artifact", d.name);
            for (const auto& path : sp->Paths) {
                std::string x = str(path);
                // A path of the job's outputs, below ${out}.
                if (x.empty() || x.front() == '/' || x == ".." || x.starts_with("../") || x.find("/../") != std::string::npos || x.ends_with("/..")) {
                    return std::format("{}: the session artifact {} has the path \"{}\", which isn't below ${{out}}", d.name, part.artifact, x);
                }
                part.paths.push_back(std::move(x));
            }
            d.session_artifacts.push_back(std::move(part));
        }
        for (const auto& h : p.CredentialHosts) d.credential_hosts.push_back(str(h));  // DOWNLOAD-003 rule 7
        d.keep_going = p.KeepGoing;  // ENGINE-018 rule 11
        d.after_failure = p.AfterFailure;
        d.failure_fails_nothing = p.FailureFailsNothing;  // DSL-044 rule 7
        d.audit = p.Audit;                                // SANDBOX-011 rule 6
        // SANDBOX-008: an image needs its digest, which identifies it.
        if (p.Root) {
            DependencyArtifact a;
            a.staged_at = str(p.Root->StagedAt);
            a.producer = digest(p.Root->Producer, "root");
            a.tree = digest(p.Root->Tree, "root");
            a.job_id = p.Root->JobId;
            d.root = a;
            d.root_digest = "sha256:" + ident::Hex(digest(p.RootDigest, "root_digest"));
            // As the client's fingerprint covers it (IDENT-INV-001).
            d.influences.root = d.root_digest;
            if (p.RootToolchain) {
                d.root_toolchain = engine::RootDrivers{str(p.RootToolchain->Kind), str(p.RootToolchain->Cc), str(p.RootToolchain->Cxx),
                                                       str(p.RootToolchain->Ar)};
            }
        } else if (p.RootDigest.size() > 0) {
            return std::format("{}: the description has a root_digest but no root", d.name);
        } else if (p.RootToolchain) {
            return std::format("{}: the description has a root_toolchain but no root", d.name);
        }
        return d;
    } catch (const std::string& err) {
        return err;
    }
}

gopp::slice<gopp::ptr<pb::InfluenceDiff>> Mismatch(const ident::JobInfluences& client, const ident::JobInfluences& worker) {
    slice<ptr<pb::InfluenceDiff>> out;
    for (const auto& d : ident::DiffInfluences(client, worker)) {
        pb::InfluenceDiff p;
        p.Name = str(d.name);
        p.Client = str(d.a);
        p.Worker = str(d.b);
        push(out, std::move(p));
    }
    return out;
}

}  // namespace jolt::dist

namespace jolt::dist {

pb::NixEnvironment ToWire(const ident::NixEnvironment& e) {
    pb::NixEnvironment p;
    p.Identity = bytes(e.identity);
    for (const auto& [k, v] : e.variables) {
        pb::EnvVar x;
        x.Name = str(k);
        x.Value = str(v);
        push(p.Variables, std::move(x));
    }
    for (const auto& sp : e.closure) {
        pb::StorePath x;
        x.Name = str(sp.name);
        x.NarSize = sp.nar_size;
        x.Local = sp.local;
        x.Deriver = str(sp.deriver);
        push(p.Closure, std::move(x));
    }
    for (const auto& d : e.derivations) {
        pb::NixDerivation x;
        x.Name = str(d.name);
        x.Content = gopp::slice<gopp::byte>::make(d.content.size());
        if (!d.content.empty()) std::memcpy(x.Content.data(), d.content.data(), d.content.size());
        push(p.Derivations, std::move(x));
    }
    for (const auto& src : e.sources) {
        pb::NixSource x;
        x.Name = str(src.name);
        x.NarObject = bytes(src.nar_object);
        x.NarHash = str(src.nar_hash);
        x.NarSize = src.nar_size;
        for (const auto& r : src.references) x.References = gopp::append(std::move(x.References), str(r));
        push(p.Sources, std::move(x));
    }
    p.Platform = make_ptr<pb::Platform>();
    p.Platform->Os = str(e.os);
    p.Platform->Arch = str(e.arch);
    return p;
}

std::variant<ident::NixEnvironment, std::string> FromWire(const pb::NixEnvironment& p) {
    try {
        ident::NixEnvironment e;
        e.identity = digest(p.Identity, "the Nix environment's identity");
        for (std::size_t k = 0; k < p.Variables.size(); ++k) {
            if (p.Variables[k]) e.variables.emplace_back(str(p.Variables[k]->Name), str(p.Variables[k]->Value));
        }
        for (std::size_t k = 0; k < p.Closure.size(); ++k) {
            if (p.Closure[k]) {
                e.closure.push_back(
                    ident::NixEnvironment::StorePath{str(p.Closure[k]->Name), p.Closure[k]->NarSize, p.Closure[k]->Local, str(p.Closure[k]->Deriver)});
            }
        }
        for (std::size_t k = 0; k < p.Derivations.size(); ++k) {
            if (p.Derivations[k]) e.derivations.push_back(ident::NixDerivation{str(p.Derivations[k]->Name), text(p.Derivations[k]->Content)});
        }
        std::sort(e.derivations.begin(), e.derivations.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        for (std::size_t k = 0; k < p.Sources.size(); ++k) {
            const auto& x = p.Sources[k];
            if (!x) continue;
            ident::NixSource src;
            src.name = str(x->Name);
            src.nar_object = digest(x->NarObject, "the NAR object of the Nix source " + src.name);
            src.nar_hash = str(x->NarHash);
            src.nar_size = x->NarSize;
            for (std::size_t r = 0; r < x->References.size(); ++r) src.references.push_back(str(x->References[r]));
            std::sort(src.references.begin(), src.references.end());
            e.sources.push_back(std::move(src));
        }
        std::sort(e.sources.begin(), e.sources.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        std::sort(e.variables.begin(), e.variables.end());
        std::sort(e.closure.begin(), e.closure.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        if (p.Platform) {
            e.os = str(p.Platform->Os);
            e.arch = str(p.Platform->Arch);
        }
        return e;
    } catch (const std::string& err) {
        return err;
    }
}

std::variant<std::vector<pb::NixDerivations>, std::string> SplitNixDerivations(const pb::NixEnvironment& e, std::size_t limit) {
    std::vector<pb::NixDerivations> out;
    pb::NixDerivations cur;
    std::size_t size = 0;
    auto flush = [&] {
        if (size == 0) return;
        out.push_back(std::move(cur));
        cur = pb::NixDerivations{};
        size = 0;
    };
    auto add = [&](auto field, const auto& item, const std::string& what) -> std::optional<std::string> {
        std::size_t n = FieldSize(static_cast<std::size_t>(gopp::proto::Size(*item)));
        if (n > limit) return std::format("{} is {} bytes, more than a message below the limit of {} bytes can carry", what, n, MaxMessageBytes);
        if (size + n > limit) flush();
        cur.*field = gopp::append(std::move(cur.*field), item);
        size += n;
        return std::nullopt;
    };
    for (std::size_t k = 0; k < e.Derivations.size(); ++k) {
        if (!e.Derivations[k]) continue;
        if (auto err = add(&pb::NixDerivations::Derivations, e.Derivations[k], "the derivation " + str(e.Derivations[k]->Name))) return *err;
    }
    for (std::size_t k = 0; k < e.Sources.size(); ++k) {
        if (!e.Sources[k]) continue;
        if (auto err = add(&pb::NixDerivations::Sources, e.Sources[k], "the record of the input source " + str(e.Sources[k]->Name))) return *err;
    }
    flush();
    return out;
}

void AddNixDerivations(pb::NixEnvironment& e, const pb::NixDerivations& batch) {
    for (std::size_t k = 0; k < batch.Derivations.size(); ++k) {
        if (batch.Derivations[k]) e.Derivations = gopp::append(std::move(e.Derivations), batch.Derivations[k]);
    }
    for (std::size_t k = 0; k < batch.Sources.size(); ++k) {
        if (batch.Sources[k]) e.Sources = gopp::append(std::move(e.Sources), batch.Sources[k]);
    }
}

gopp::ptr<pb::NixEnvironment> WithoutNixDerivations(const pb::NixEnvironment& e) {
    auto out = make_ptr<pb::NixEnvironment>(e);
    out->Derivations = {};
    out->Sources = {};
    return out;
}

std::size_t FieldSize(std::size_t len) {
    std::size_t n = 1;
    for (std::size_t v = len; v >= 0x80; v >>= 7) ++n;
    return 1 + n + len;
}

std::vector<pb::WorkerEvent> SplitHeartbeat(const pb::Heartbeat& h, std::size_t limit) {
    auto fresh = [&] {
        auto n = gopp::make_ptr<pb::Heartbeat>();
        n->FreeCpus = h.FreeCpus;
        n->FreeMemory = h.FreeMemory;
        return n;
    };
    std::vector<pb::WorkerEvent> out;
    auto cur = fresh();
    const std::size_t empty = static_cast<std::size_t>(gopp::proto::Size(*cur));
    std::size_t size = empty;
    auto push = [&] {
        pb::WorkerEvent e;
        e.Heartbeat = cur;
        out.push_back(std::move(e));
        cur = fresh();
        size = empty;
    };
    auto addAll = [&](auto field, const auto& items) {
        for (const auto& v : items) {
            std::size_t n = FieldSize(v.size());
            // The WorkerEvent adds the heartbeat's tag and length.
            if (size > empty && FieldSize(size + n) > limit) push();
            (*cur).*field = gopp::append(std::move((*cur).*field), v);
            size += n;
        }
    };
    addAll(&pb::Heartbeat::Added, h.Added);
    addAll(&pb::Heartbeat::Removed, h.Removed);
    addAll(&pb::Heartbeat::StorePathsAdded, h.StorePathsAdded);
    addAll(&pb::Heartbeat::StorePathsRemoved, h.StorePathsRemoved);
    push();
    return out;
}

}  // namespace jolt::dist
