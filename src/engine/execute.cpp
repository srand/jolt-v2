#include "engine/execute.hpp"

#include "sandbox/sandbox.hpp"

#include <gopp/time.hpp>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <random>
#include <set>

#include <unistd.h>

namespace jolt::engine {

namespace fs = std::filesystem;

namespace {

std::optional<fs::path> onPath(const std::string& name) {
    const char* path = std::getenv("PATH");
    if (!path) return std::nullopt;
    std::string p = path;
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t colon = p.find(':', k);
        if (colon == std::string::npos) colon = p.size();
        fs::path cand = fs::path(p.substr(k, colon - k)) / name;
        std::error_code ec;
        if (colon > k && fs::is_regular_file(cand, ec)) return cand;
        k = colon + 1;
    }
    return std::nullopt;
}

// Stands for ${cpus} in a command until the job's CPUs are granted; text in
// recipes can't contain these control characters.
constexpr const char* cpusMarker = "\x01cpus\x01";

std::string randomSuffix() {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return std::format("{:016x}", rng());
}

// ENGINE-006: the job's line, then its output if there is any.
std::string report(const char* state, const std::string& name, const std::string& took, const std::string& output) {
    std::string s = std::format("{} {} ({})\n", state, name, took);
    if (!output.empty()) s += output.ends_with('\n') ? output : output + "\n";
    return s;
}

std::string seconds(std::chrono::steady_clock::duration d) {
    double s = std::chrono::duration<double>(d).count();
    return s < 10 ? std::format("{:.1f} s", s) : std::format("{:.0f} s", s);
}

}  // namespace

std::variant<Executor::Toolchain, std::string> Executor::toolchain(const dsl::Config& c) {
    {
        std::lock_guard lock(mu_);
        if (auto it = toolchains_.find(c.name); it != toolchains_.end()) return it->second;
    }
    // One discovery at a time: the jobs that start together wait for it.
    std::lock_guard discovering(discoverMu_);
    {
        std::lock_guard lock(mu_);
        if (auto it = toolchains_.find(c.name); it != toolchains_.end()) return it->second;
    }
    std::variant<Toolchain, std::string> result;
    std::string kind = c.attrs.at("toolchain").Plain();
    if (kind == "msvc") {
        result = std::string("msvc toolchains aren't supported on this machine yet");
    } else {
        std::string driver = kind == "gcc" ? "g++" : "clang++";
        if (auto v = c.attrs.find("toolchain.version"); v != c.attrs.end() && v->second.IsPlainString()) {
            driver += "-" + v->second.Plain();
        }
        auto spec = ident::DiscoverGnuToolchain(kind, driver);
        if (auto* e = std::get_if<std::string>(&spec)) {
            result = std::format("the configuration \"{}\" needs {}: {}", c.name, driver, *e);
        } else {
            Toolchain t;
            t.spec = std::get<ident::ToolchainSpec>(spec);
            auto id = ident::CachedToolchainIdentity(t.spec, cache_.Dir());
            if (auto* e = std::get_if<std::string>(&id)) {
                result = *e;
            } else {
                t.identity = std::get<ident::Digest>(id);
                std::set<fs::path> bins;
                for (const auto& p : t.spec.programs) bins.insert(p.parent_path());
                t.bin_dirs.assign(bins.begin(), bins.end());
                result = std::move(t);
            }
        }
    }
    std::lock_guard lock(mu_);
    return toolchains_.emplace(c.name, std::move(result)).first->second;
}

std::variant<Executor::Host, std::string> Executor::host(const std::string& name, const dsl::Config& c) {
    auto def = hosts_(name);
    if (!def) return std::format("there is no host program named \"host.{}\"", name);
    Host h;
    auto exe = onPath(name);
    if (!exe) return std::format("the host program \"{}\" isn't on the PATH of this machine", name);
    std::error_code ec;
    h.exe = fs::canonical(*exe, ec);
    auto hash = ident::HashFile(h.exe);
    if (!hash) return std::format("{}: can't read the host program", h.exe.string());
    h.hash = *hash;
    // Its dirs, which may depend on the configuration (DSL-015).
    if (def->stmt->body) {
        dsl::EvalContext ctx(def->file);
        ctx.config = &c;
        std::function<std::optional<std::string>(const std::vector<dsl::Stmt>&)> walk = [&](const std::vector<dsl::Stmt>& stmts) -> std::optional<std::string> {
            for (const auto& s : stmts) {
                if (s.kind == dsl::Stmt::Kind::assign && s.target == std::vector<std::string>{"dirs"}) {
                    auto v = dsl::Evaluate(*s.value, dsl::Scope(), ctx, dsl::ValueType::ListOf(dsl::ValueType::Of(dsl::ValueType::Kind::string)));
                    if (auto* e = std::get_if<dsl::EvalError>(&v)) return e->String();
                    for (const auto& d : std::get<dsl::Value>(v).items) {
                        fs::path dir = d.Plain();
                        if (!dir.is_absolute()) return std::format("{}:{}:{}: \"{}\" isn't an absolute directory", def->file, s.value->pos.line, s.value->pos.col, d.Plain());
                        if (!fs::is_directory(dir, ec)) return std::format("the directory \"{}\" of host.{} doesn't exist on this machine", dir.string(), name);
                        h.dirs.push_back(dir);
                    }
                } else if (s.kind == dsl::Stmt::Kind::switch_) {
                    auto subject = dsl::Evaluate(*s.value, dsl::Scope(), ctx);
                    if (auto* e = std::get_if<dsl::EvalError>(&subject)) return e->String();
                    for (const auto& cs : s.cases) {
                        bool match = cs.is_default;
                        for (const auto& v : cs.values) {
                            auto cv = dsl::Evaluate(*v, dsl::Scope(), ctx);
                            if (std::holds_alternative<dsl::Value>(cv) && std::get<dsl::Value>(cv) == std::get<dsl::Value>(subject)) match = true;
                        }
                        if (match) {
                            if (auto e = walk(cs.body.stmts)) return e;
                            break;
                        }
                    }
                }
            }
            return std::nullopt;
        };
        if (auto e = walk(def->stmt->body->stmts)) return *e;
    }
    return h;
}

// The dynamic loader and the shared libraries an executable loads, as ldd
// reports them (SANDBOX-001).
std::vector<fs::path> Executor::sharedLibraries(const fs::path& exe) {
    {
        std::lock_guard lock(mu_);
        if (auto it = libs_.find(exe.string()); it != libs_.end()) return it->second;
    }
    std::vector<fs::path> out;
    std::string cmd = "ldd '" + exe.string() + "' 2>/dev/null";
    if (FILE* f = ::popen(cmd.c_str(), "r")) {
        std::array<char, 4096> buf;
        std::string text;
        while (std::size_t n = std::fread(buf.data(), 1, buf.size(), f)) text.append(buf.data(), n);
        ::pclose(f);
        std::size_t k = 0;
        while (k < text.size()) {
            std::size_t nl = text.find('\n', k);
            std::string line = text.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
            k = nl == std::string::npos ? text.size() : nl + 1;
            std::size_t slash = line.find('/');
            if (slash == std::string::npos) continue;
            std::string path = line.substr(slash, line.find(' ', slash) - slash);
            std::error_code ec;
            if (fs::is_regular_file(path, ec)) out.push_back(path);
        }
    }
    std::lock_guard lock(mu_);
    libs_[exe.string()] = out;
    return out;
}

// The file the toolchain's linker uses for -l<name>: lib<name>.so, or
// lib<name>.a if there is no shared library (DSL-018).
std::optional<fs::path> Executor::syslibFile(const Toolchain& t, const std::string& name) {
    std::string key = t.spec.cxx.string() + "\n" + name;
    {
        std::lock_guard lock(mu_);
        if (auto it = syslibFiles_.find(key); it != syslibFiles_.end()) return it->second;
    }
    std::optional<fs::path> found;
    for (const char* ext : {".so", ".a"}) {
        std::string cmd = "'" + t.spec.cxx.string() + "' -print-file-name=lib" + name + ext + " 2>/dev/null";
        std::string out;
        if (FILE* f = ::popen(cmd.c_str(), "r")) {
            std::array<char, 4096> buf;
            while (std::size_t n = std::fread(buf.data(), 1, buf.size(), f)) out.append(buf.data(), n);
            ::pclose(f);
        }
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        fs::path p = fs::path(out).lexically_normal();
        std::error_code ec;
        if (p.is_absolute() && fs::is_regular_file(p, ec)) {
            found = p;
            break;
        }
    }
    std::lock_guard lock(mu_);
    syslibFiles_[key] = found;
    return found;
}

RunResult Executor::Run(const RunRequest& req) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto tc = toolchain(*req.config);
    if (auto* e = std::get_if<std::string>(&tc)) {
        res.error = *e;
        return res;
    }
    const Toolchain& t = std::get<Toolchain>(tc);

    // ---- the fingerprint (IDENT-001)
    ident::JobInfluences inf;
    inf.kind = job.kind;
    inf.task = req.task;
    inf.params = req.params;
    inf.config_reads = req.config_reads;
    inf.target_os = req.config->attrs.at("os").Plain();
    inf.target_arch = req.config->attrs.at("arch").Plain();
    inf.toolchain = t.identity;
    for (const auto& in : job.inputs) {
        if (in.producer.empty()) {
            auto id = ident::IdentifyFile(root_, in.text);
            if (auto* e = std::get_if<std::string>(&id)) {
                res.error = std::format("{}:{}:{}: the input {}", job.file, job.pos.line, job.pos.col, *e);
                return res;
            }
            inf.inputs.push_back(std::get<ident::FileId>(id));
        } else {
            inf.generated.push_back(ident::GeneratedInput{req.producers.at(in.producer), in.text});
        }
    }
    std::map<std::string, Host> hosts;
    for (const auto& name : job.hosts) {
        auto h = host(name, *req.config);
        if (auto* e = std::get_if<std::string>(&h)) {
            res.error = *e;
            return res;
        }
        hosts.emplace(name, std::get<Host>(h));
        inf.hosts.emplace_back(name, hosts.at(name).hash);
    }
    for (const auto& name : req.env) {
        if (const char* v = std::getenv(name.c_str())) inf.env.emplace_back(name, v);
    }
    // The system libraries it links, by the hash of the files they resolve
    // to (DSL-018).
    std::vector<fs::path> syslibPaths;
    for (const auto& [name, libs] : req.syslibs) {
        for (const auto& lib : libs) {
            auto file = syslibFile(t, lib);
            if (!file) {
                char host[256] = "this machine";
                ::gethostname(host, sizeof(host) - 1);
                res.error = std::format("{}: the system library \"{}\" needs lib{}, which isn't installed on {}", req.name, name, lib, host);
                return res;
            }
            auto hash = ident::HashFile(*file);
            if (!hash) {
                res.error = std::format("{}: can't read {}", req.name, file->string());
                return res;
            }
            inf.hosts.emplace_back("syslib." + name + "/" + lib, *hash);
            syslibPaths.push_back(*file);
        }
    }
    for (const auto& [name, tf] : req.tools) {
        ident::ToolInfluence ti;
        ti.name = name;
        if (tf.program) ti.program = tf.program->text;
        for (const auto& [prog, v] : tf.programs) ti.programs.emplace_back(prog, v.text);
        for (const auto& f : tf.files) {
            if (!f.producer.empty()) {
                ti.generated.push_back(ident::GeneratedInput{req.producers.at(f.producer), f.text});
                continue;
            }
            auto id = ident::IdentifyFile(root_, f.text);
            if (auto* e = std::get_if<std::string>(&id)) {
                res.error = std::format("{}: the tool {}: {}", req.name, name, *e);
                return res;
            }
            ti.files.push_back(std::get<ident::FileId>(id));
        }
        inf.tools.push_back(std::move(ti));
    }
    for (const auto& a : job.run) {
        ident::Arg arg;
        for (const auto& s : a.segments) {
            switch (s.kind) {
            case dsl::Segment::Kind::text: arg.push_back({ident::ArgPart::Kind::text, s.text, {}}); break;
            case dsl::Segment::Kind::placeholder: arg.push_back({ident::ArgPart::Kind::placeholder, s.text, {}}); break;
            case dsl::Segment::Kind::path:
                if (s.producer.empty()) arg.push_back({ident::ArgPart::Kind::path, s.text, {}});
                else arg.push_back({ident::ArgPart::Kind::generated, s.text, req.producers.at(s.producer)});
                break;
            }
        }
        inf.run.push_back(std::move(arg));
    }
    inf.outputs = job.outputs;
    res.fingerprint = ident::Fingerprint(inf);
    const std::string fp = ident::Hex(res.fingerprint);

    // ---- the lookup (ENGINE-004)
    if (cache_.Has(fp)) {
        res.hit = true;
        return res;
    }
    if (req.lookup_only) return res;

    // ---- staging and execution (ENGINE-005, SANDBOX-001)
    fs::path stage = cache_.Dir() / "jobs" / std::format("{}-{}", fp.substr(0, 16), randomSuffix());
    std::error_code ec;
    for (const char* d : {"out", "tmp", "home", "deps", "tools", "scratch"}) fs::create_directories(stage / d, ec);
    if (ec) {
        res.error = std::format("{}: can't stage the job: {}", stage.string(), ec.message());
        return res;
    }
    struct Cleanup {
        fs::path p;
        ~Cleanup() {
            std::error_code e;
            fs::remove_all(p, e);
        }
    } cleanup{stage};

    sandbox::Spec spec;
    std::set<fs::path> mounts;
    for (const auto& in : inf.inputs) mounts.insert(root_ / in.path);
    std::set<std::string> staged;
    for (const auto& [id, pfp] : req.producers) {
        std::string hex = ident::Hex(pfp);
        if (!staged.insert(hex).second) continue;
        if (auto e = cache_.Extract(hex, stage / "deps" / hex)) {
            res.error = *e;
            return res;
        }
    }
    // Its dependencies' artifacts, by name: deps/<config>/<task>/<artifact>/
    // (CXX-001).
    auto stageDep = [&](const std::string& producer, const std::string& text) -> std::optional<std::string> {
        auto it = req.staged.find(StagedKey(producer, text));
        if (it == req.staged.end()) return std::nullopt;
        fs::path to = stage / "deps" / it->second;
        std::error_code sec;
        if (fs::exists(to, sec)) return std::nullopt;
        if (!producer.empty()) return cache_.ExtractFile(ident::Hex(req.producers.at(producer)), text, to);
        if (fs::is_directory(root_ / text, sec)) {
            fs::create_directories(to, sec);
            return std::nullopt;
        }
        fs::create_directories(to.parent_path(), sec);
        fs::copy_file(root_ / text, to, sec);
        if (sec) return std::format("{}: {}", to.string(), sec.message());
        return std::nullopt;
    };
    for (const auto& in : job.inputs) {
        if (auto e = stageDep(in.producer, in.text)) {
            res.error = *e;
            return res;
        }
    }
    for (const auto& a : job.run) {
        for (const auto& seg : a.segments) {
            if (seg.kind != dsl::Segment::Kind::path) continue;
            if (auto e = stageDep(seg.producer, seg.text)) {
                res.error = *e;
                return res;
            }
        }
    }
    mounts.insert(stage / "deps");
    std::vector<fs::path> exes;
    // Each tool's bin artifact, together in one directory, so that the
    // files beside its executable, such as shared libraries, are found
    // (DSL-008).
    std::map<std::string, fs::path> toolExes;
    for (const auto& [name, tf] : req.tools) {
        fs::path dir = stage / "tools" / name;
        std::map<std::string, std::string> from;  // path in dir -> where it comes from
        for (const auto& f : tf.files) {
            fs::path src = f.producer.empty() ? root_ / f.text : stage / "deps" / ident::Hex(req.producers.at(f.producer)) / f.text;
            auto [it, added] = from.emplace(f.text, src.string());
            if (!added) {
                if (it->second == src.string()) continue;
                res.error = std::format("{}: the bin artifact of the tool {} has two files at \"{}\"", req.name, name, f.text);
                return res;
            }
            fs::create_directories((dir / f.text).parent_path(), ec);
            fs::copy_file(src, dir / f.text, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                res.error = std::format("{}: can't stage the tool {}: {}: {}", req.name, name, src.string(), ec.message());
                return res;
            }
        }
        mounts.insert(dir);
        if (tf.program) toolExes[name] = dir / tf.program->text;
        for (const auto& [prog, v] : tf.programs) toolExes[name + "." + prog] = dir / v.text;
    }
    for (const auto& [name, exe] : toolExes) exes.push_back(exe);
    for (const auto& [name, h] : hosts) {
        mounts.insert(h.exe);
        exes.push_back(h.exe);
        for (const auto& d : h.dirs) mounts.insert(d);
    }
    for (const auto& p : t.spec.programs) {
        mounts.insert(p);
        exes.push_back(p);
    }
    // Each system library under the name it resolves to and the file that
    // name links to (DSL-018, SANDBOX-001).
    for (const auto& p : syslibPaths) {
        mounts.insert(p);
        mounts.insert(fs::canonical(p, ec));
    }
    for (const auto& d : t.spec.include_dirs) {
        if (fs::exists(d, ec)) mounts.insert(d);
    }
    for (const auto& p : t.spec.runtime_files) mounts.insert(p);
    for (const auto& exe : exes) {
        for (const auto& lib : sharedLibraries(exe)) mounts.insert(lib);
    }
    if (fs::exists("/etc/ld.so.cache", ec)) mounts.insert("/etc/ld.so.cache");
    for (const auto& m : mounts) spec.mounts.push_back(sandbox::Mount{m, false});
    spec.mounts.push_back(sandbox::Mount{stage / "out", true});

    // The command, with its placeholders substituted on this machine (DSL-008).
    std::string path;
    for (const auto& b : t.bin_dirs) path += (path.empty() ? "" : ":") + b.string();
    for (const auto& [name, h] : hosts) path += (path.empty() ? "" : ":") + h.exe.parent_path().string();
    for (const auto& a : job.run) {
        std::string arg;
        for (const auto& s : a.segments) {
            switch (s.kind) {
            case dsl::Segment::Kind::text: arg += s.text; break;
            case dsl::Segment::Kind::path:
                if (auto it = req.staged.find(StagedKey(s.producer, s.text)); it != req.staged.end()) {
                    arg += (stage / "deps" / it->second).string();
                } else {
                    arg += s.producer.empty() ? (root_ / s.text).string() : (stage / "deps" / ident::Hex(req.producers.at(s.producer)) / s.text).string();
                }
                break;
            case dsl::Segment::Kind::placeholder:
                if (s.text == "out") {
                    arg += (stage / "out").string();
                } else if (s.text == "ws") {
                    arg += root_.string();
                } else if (s.text == "deps") {
                    arg += (stage / "deps").string();
                } else if (s.text == "home") {
                    arg += (stage / "home").string();
                } else if (s.text == "tmp") {
                    arg += (stage / "tmp").string();
                } else if (s.text == "toolchain.cc") {
                    arg += t.spec.cc.string();
                } else if (s.text == "toolchain.cxx") {
                    arg += t.spec.cxx.string();
                } else if (s.text == "toolchain.ar") {
                    arg += t.spec.ar.string();
                } else if (s.text == "cpus") {
                    arg += cpusMarker;  // substituted below, once the CPUs are granted
                } else if (s.text.starts_with("tool:") && toolExes.contains(s.text.substr(5))) {
                    arg += toolExes.at(s.text.substr(5)).string();
                } else if (s.text.starts_with("host.") && hosts.contains(s.text.substr(5))) {
                    arg += hosts.at(s.text.substr(5)).exe.string();
                } else {
                    res.error = std::format("{}:{}:{}: the placeholder ${{{}}} isn't supported yet", job.file, job.pos.line, job.pos.col, s.text);
                    return res;
                }
                break;
            }
        }
        spec.argv.push_back(std::move(arg));
    }
    spec.env = {{"PATH", path},
                {"HOME", (stage / "home").string()},
                {"TMPDIR", (stage / "tmp").string()},
                {"TEMP", (stage / "tmp").string()},
                {"TMP", (stage / "tmp").string()},
                {"LANG", "C.UTF-8"},
                {"TZ", "UTC"},
                {"USER", "jolt"},
                {"LOGNAME", "jolt"}};
    for (const auto& [k, v] : inf.env) spec.env.emplace_back(k, v);
    // Commands don't create the directories of their outputs.
    for (const auto& o : job.outputs) fs::create_directories((stage / "out" / o).parent_path(), ec);
    // The directory of the recipe that defines its task (CXX-001).
    spec.cwd = (root_ / req.task_dir).lexically_normal();
    spec.tmp = stage / "tmp";
    spec.home = stage / "home";
    spec.scratch = stage / "scratch";

    // The CPUs it runs on, machine-wide (ENGINE-005). Jobs declare one until
    // DSL-014's resources block.
    CpuGrant grant = cpus_.Acquire(1);
    spec.cpus = grant.Cpus();
    for (auto& a : spec.argv) {
        for (std::size_t at; (at = a.find(cpusMarker)) != std::string::npos;) {
            a.replace(at, std::strlen(cpusMarker), std::to_string(grant.Cpus().size()));
        }
    }

    auto start = std::chrono::steady_clock::now();
    sandbox::Result r = sandbox::Run(spec);
    std::string took = seconds(std::chrono::steady_clock::now() - start);
    if (r.error) {
        res.error = std::format("{}: {}", req.name, *r.error);
        print_(report("failed", req.name, took, r.output));
        return res;
    }
    if (r.exit_code != 0) {
        res.error = std::format("{}: the command exited with code {}", req.name, r.exit_code);
        print_(report("failed", req.name, took, r.output));
        return res;
    }
    for (const auto& o : job.outputs) {
        if (!fs::is_regular_file(stage / "out" / o, ec)) {
            res.error = std::format("{}: the declared output \"{}\" is missing", req.name, o);
            print_(report("failed", req.name, took, r.output));
            return res;
        }
    }
    if (auto e = cache_.Store(fp, stage / "out", job.outputs, r.output)) {
        res.error = std::format("{}: {}", req.name, *e);
        return res;
    }
    print_(report("succeeded", req.name, took, r.output));
    return res;
}

}  // namespace jolt::engine
