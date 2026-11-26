#include "engine/session.hpp"

#include "dsl/config.hpp"
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/task.hpp"
#include "dsl/workspace.hpp"
#include "engine/discover.hpp"

#include <gopp/sync.hpp>

#include <algorithm>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>

namespace jolt::engine {

namespace fs = std::filesystem;

namespace {

// The longest chain of task instances allowed (ENGINE-002).
constexpr std::size_t maxChain = 1000;

std::optional<std::string> readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Parses one recipe file and checks its format (DSL-001, DSL-017).
std::variant<dsl::File, std::string> parseRecipe(const fs::path& root, const std::string& rel) {
    auto text = readFile(root / rel);
    if (!text) return rel + ": can't read the file";
    dsl::SourceFile src{rel, *text, dsl::KindOf(rel)};
    dsl::ParseResult r = dsl::Parse(src);
    if (r.error) return r.error->String();
    auto formatted = dsl::Format(*r.file);
    if (auto* e = std::get_if<dsl::Error>(&formatted)) return e->String();
    if (std::get<std::string>(formatted) != src.text) {
        if (auto e = dsl::CheckFormat(src)) return e->String();
    }
    return std::move(*r.file);
}

// A build request from the command line (DSL-004):
// <task>[:<param>=<value>...][@<config>].
struct Request {
    std::string text;
    std::string task;
    std::vector<dsl::Binding> bindings;
    std::optional<std::string> config;
};

std::variant<Request, std::string> parseRequest(const std::string& s) {
    Request r;
    r.text = s;
    std::string rest = s;
    if (auto at = rest.rfind('@'); at != std::string::npos) {
        r.config = rest.substr(at + 1);
        rest = rest.substr(0, at);
        if (r.config->empty()) return std::format("\"{}\": a configuration's name is missing after \"@\"", s);
    }
    std::size_t colon = rest.find(':');
    r.task = rest.substr(0, colon);
    if (r.task.empty()) return std::format("\"{}\": the task's name is missing", s);
    while (colon != std::string::npos) {
        std::size_t next = rest.find(':', colon + 1);
        std::string kv = rest.substr(colon + 1, next == std::string::npos ? std::string::npos : next - colon - 1);
        auto eq = kv.find('=');
        if (eq == std::string::npos || eq == 0) return std::format("\"{}\": parameters are bound as :<param>=<value>", s);
        r.bindings.push_back(dsl::Binding{kv.substr(0, eq), kv.substr(eq + 1), "", {}});
        colon = next;
    }
    return r;
}

class Session {
public:
    explicit Session(const SessionOptions& opts) : opts_(opts), build_(Options{opts.keep_going}) {}

    SessionResult Run() {
        SessionResult res;
        auto found = FindWorkspace(opts_.cwd, opts_.cwd.string());
        if (auto* e = std::get_if<std::string>(&found)) return early(2, *e);
        root_ = std::get<fs::path>(found);

        std::vector<Request> requests;
        for (const auto& s : opts_.requests) {
            auto r = parseRequest(s);
            if (auto* e = std::get_if<std::string>(&r)) return early(2, *e);
            requests.push_back(std::get<Request>(r));
        }

        // jolt.workspace (DSL-011, DSL-005).
        auto ws = parseRecipe(root_, "jolt.workspace");
        if (auto* e = std::get_if<std::string>(&ws)) return early(1, *e);
        const dsl::File& wsFile = std::get<dsl::File>(ws);
        auto settings = dsl::LoadWorkspaceSettings(wsFile);
        if (auto* e = std::get_if<dsl::Error>(&settings)) return early(1, e->String());
        settings_ = std::get<dsl::WorkspaceSettings>(settings);
        auto configs = dsl::LoadConfigs(wsFile);
        if (auto* e = std::get_if<dsl::Error>(&configs)) return early(1, e->String());
        configs_ = std::get<std::map<std::string, dsl::Config>>(configs);

        startDiscovery();
        if (requests.empty()) {
            Request def;
            def.text = "default";
            def.task = "default";
            addRequest(def, /*is_default=*/true);
        }
        for (const auto& r : requests) addRequest(r, false);

        res.report = build_.Run();
        res.jobs = build_.Jobs();
        for (const auto& j : res.report.failed) res.errors.push_back(j.error);
        {
            std::lock_guard lock(mu_);
            for (const auto& [name, inst] : instances_) res.instances.push_back(inst.info);
            res.notes = notes_;
        }
        res.exit_code = res.report.succeeded ? 0 : 1;
        return res;
    }

private:
    struct Instance {
        InstanceInfo info;
        JobId job = 0;
        std::size_t depth = 0;
        std::string root;  // the request it was first reached from
    };

    const SessionOptions& opts_;
    Build build_;
    fs::path root_;
    dsl::WorkspaceSettings settings_;
    std::map<std::string, dsl::Config> configs_;

    gopp::sync::Mutex mu_;
    gopp::sync::Cond changed_{&mu_};
    std::size_t parsing_ = 0;  // discover and parse jobs not yet finished
    std::map<std::string, dsl::TaskDef> tasks_;
    std::map<std::string, dsl::RuleDef> rules_;
    std::map<std::string, dsl::HostDef> hosts_;
    std::map<std::string, Instance> instances_;
    std::map<std::string, std::set<std::string>> edges_;  // instance -> instances it requires
    std::map<std::string, dsl::Config> derived_;          // configurations made for [config = exec]
    std::optional<dsl::Config> host_;
    std::vector<std::string> notes_;

    SessionResult early(int code, std::string err) {
        SessionResult r;
        r.exit_code = code;
        r.errors.push_back(std::move(err));
        return r;
    }

    void parsingStarted() {
        std::lock_guard lock(mu_);
        ++parsing_;
    }
    void parsingDone() {
        std::lock_guard lock(mu_);
        if (--parsing_ == 0) changed_.Broadcast();
    }

    // ---- discovery and parsing (ENGINE-001, DSL-001)

    void addParse(JobContext& ctx, const std::string& rel) {
        parsingStarted();
        ctx.build().Add(JobSpec{"parse", rel, {}, [this, rel](JobContext&) -> JobError {
            struct Done {
                Session* s;
                ~Done() { s->parsingDone(); }
            } done{this};
            if (opts_.before_parse) opts_.before_parse(rel);
            auto r = parseRecipe(root_, rel);
            if (auto* e = std::get_if<std::string>(&r)) return *e;
            auto file = std::make_shared<const dsl::File>(std::move(std::get<dsl::File>(r)));
            if (file->kind == dsl::FileKind::rules) return registerRules(file);
            if (file->kind != dsl::FileKind::build) return std::nullopt;  // classes come with DSL-010
            auto tasks = dsl::CollectTasks(file);
            if (auto* e = std::get_if<dsl::Error>(&tasks)) return e->String();
            std::lock_guard lock(mu_);
            for (auto& t : std::get<std::vector<dsl::TaskDef>>(tasks)) {
                if (auto it = tasks_.find(t.name); it != tasks_.end()) {
                    // Task names are unique across the workspace (DSL-004).
                    const auto& a = it->second.file < t.file || (it->second.file == t.file && it->second.pos.line < t.pos.line) ? it->second : t;
                    const auto& b = &a == &it->second ? t : it->second;
                    return std::format("{}:{}:{}: the task \"{}\" is defined twice: at {} line {} and {} line {}", b.file, b.pos.line,
                                       b.pos.col, t.name, a.file, a.pos.line, b.file, b.pos.line);
                }
                tasks_.emplace(t.name, std::move(t));
            }
            changed_.Broadcast();
            return std::nullopt;
        }, /*runs_after_stop=*/true});
    }

    void startDiscovery() {
        DiscoverOptions o;
        o.root = root_;
        o.exclude = std::set<std::string>(settings_.exclude.begin(), settings_.exclude.end());
        o.on_recipe = [this](JobContext& ctx, const std::string& rel) { addParse(ctx, rel); };
        o.job_added = [this] { parsingStarted(); };
        o.job_done = [this] { parsingDone(); };
        AddDiscovery(build_, std::move(o));
        if (settings_.rules) {
            std::string rules = *settings_.rules;
            parsingStarted();
            build_.Add(JobSpec{"discover", rules, {}, [this, rules](JobContext& ctx) -> JobError {
                struct Done {
                    Session* s;
                    ~Done() { s->parsingDone(); }
                } done{this};
                std::error_code ec;
                fs::directory_iterator it(root_ / rules, ec);
                if (ec) return std::format("{}: can't read the rules directory: {}", rules, ec.message());
                for (fs::directory_iterator end; it != end; it.increment(ec)) {
                    if (ec) return std::format("{}: can't read the rules directory: {}", rules, ec.message());
                    std::string name = it->path().filename().string();
                    if (it->symlink_status(ec).type() != fs::file_type::regular) continue;
                    if (name.ends_with(".rules") || name.ends_with(".classes")) addParse(ctx, rules + "/" + name);
                }
                return std::nullopt;
            }, /*runs_after_stop=*/true});
        }
    }

    // Registers the rules and host programs of a *.rules file (DSL-008, DSL-015).
    JobError registerRules(std::shared_ptr<const dsl::File> file) {
        auto rf = dsl::CollectRules(file);
        if (auto* e = std::get_if<dsl::Error>(&rf)) return e->String();
        std::lock_guard lock(mu_);
        for (auto& r : std::get<dsl::RuleFile>(rf).rules) {
            if (auto it = rules_.find(r.name); it != rules_.end()) {
                return std::format("{}:{}:{}: the rule \"{}\" is defined twice: at {} line {} and {} line {}", r.file, r.pos.line, r.pos.col,
                                   r.name, it->second.file, it->second.pos.line, r.file, r.pos.line);
            }
            rules_.emplace(r.name, std::move(r));
        }
        for (auto& h : std::get<dsl::RuleFile>(rf).hosts) {
            if (auto it = hosts_.find(h.name); it != hosts_.end()) {
                return std::format("{}:{}:{}: the host program \"{}\" is defined twice: at {} line {} and {} line {}", h.file, h.pos.line,
                                   h.pos.col, h.name, it->second.file, it->second.pos.line, h.file, h.pos.line);
            }
            hosts_.emplace(h.name, std::move(h));
        }
        changed_.Broadcast();
        return std::nullopt;
    }

    template <typename Map>
    std::optional<typename Map::mapped_type> waitFor(Map& m, const std::string& name) {
        std::lock_guard lock(mu_);
        for (;;) {
            if (auto it = m.find(name); it != m.end()) return it->second;
            if (parsing_ == 0) return std::nullopt;
            changed_.Wait();
        }
    }

    // Waits until the task is defined, or every recipe has been parsed.
    std::optional<dsl::TaskDef> waitForTask(const std::string& name) {
        std::lock_guard lock(mu_);
        for (;;) {
            if (auto it = tasks_.find(name); it != tasks_.end()) return it->second;
            if (parsing_ == 0) return std::nullopt;
            changed_.Wait();
        }
    }

    // ---- configurations (DSL-005)

    std::variant<const dsl::Config*, std::string> config(const std::optional<std::string>& name) {
        std::lock_guard lock(mu_);
        std::string n = name ? *name : settings_.default_config.value_or("host");
        if (auto it = configs_.find(n); it != configs_.end()) return &it->second;
        if (auto it = derived_.find(n); it != derived_.end()) return &it->second;
        if (n == "host") {
            if (!host_) {
                auto h = dsl::HostConfig();
                if (auto* e = std::get_if<std::string>(&h)) return *e;
                host_ = std::get<dsl::Config>(h);
                notes_.push_back(std::format("the builtin configuration host uses {} for {}/{}", host_->attrs["toolchain"].Plain(),
                                             host_->attrs["os"].Plain(), host_->attrs["arch"].Plain()));
            }
            return &*host_;
        }
        return std::format("there is no configuration named \"{}\" in jolt.workspace", n);
    }

    // The configuration of a [config = exec] dependency of a task instance
    // in c: c's execution platform as the target, with c's toolchain.
    const dsl::Config* execConfig(const dsl::Config& c) {
        if (c.exec_os == c.attrs.at("os").Plain() && c.exec_arch == c.attrs.at("arch").Plain()) return &c;
        std::lock_guard lock(mu_);
        std::string name = c.name + ".exec";
        auto it = derived_.find(name);
        if (it == derived_.end()) {
            dsl::Config e;
            e.name = name;
            e.attrs["os"] = dsl::Value::String(c.exec_os);
            e.attrs["arch"] = dsl::Value::String(c.exec_arch);
            e.attrs["toolchain"] = c.attrs.at("toolchain");
            e.exec_os = c.exec_os;
            e.exec_arch = c.exec_arch;
            it = derived_.emplace(name, std::move(e)).first;
        }
        return &it->second;
    }

    // ---- instantiation (ENGINE-002)

    void addRequest(const Request& r, bool is_default) {
        build_.Add(JobSpec{"request", r.text, {}, [this, r, is_default](JobContext& ctx) -> JobError {
            auto cfg = config(r.config);
            if (auto* e = std::get_if<std::string>(&cfg)) return *e;
            auto def = waitForTask(r.task);
            if (!def) {
                if (is_default) return std::string("no task given, and the workspace has no task named default");
                return std::format("there is no task named \"{}\" in the workspace (requested as \"{}\")", r.task, r.text);
            }
            auto res = resolve(ctx, *def, r.bindings, *std::get<const dsl::Config*>(cfg), nullptr, r.text);
            if (!res.error.empty()) return res.error;
            return std::nullopt;
        }});
    }

    struct Resolved {
        std::string name;   // the task instance, when error is empty
        std::string error;
    };

    // Binds the task's parameters, names the task instance, and adds the job
    // that instantiates it unless it exists. parent is the requiring
    // instance, if any.
    Resolved resolve(JobContext& ctx, const dsl::TaskDef& def, const std::vector<dsl::Binding>& bindings,
                                                   const dsl::Config& cfg, const Instance* parent, const std::string& root) {
        dsl::EvalContext ectx{def.file, root_, nullptr};
        auto bound = dsl::BindParams(def, bindings, cfg, ectx);
        if (auto* e = std::get_if<dsl::Error>(&bound)) return Resolved{{}, e->String()};
        dsl::BoundParams params = std::get<dsl::BoundParams>(bound);
        std::string name = dsl::InstanceName(def.name, params, cfg.name);

        std::lock_guard lock(mu_);
        if (parent) {
            edges_[parent->info.name].insert(name);
            if (auto cycle = findCycle(name, parent->info.name)) {
                return Resolved{{}, *cycle};
            }
        }
        if (instances_.contains(name)) return Resolved{name, {}};
        std::size_t depth = parent ? parent->depth + 1 : 1;
        if (depth > maxChain) {
            return Resolved{{}, std::format("the chain of dependencies from \"{}\" is longer than {} task instances; it reached \"{}\"",
                                            root, maxChain, name)};
        }
        Instance inst;
        inst.info.name = name;
        inst.info.task = def.name;
        inst.info.config = cfg.name;
        inst.depth = depth;
        inst.root = root;
        const dsl::Config* cp = &cfg;
        inst.job = ctx.build().Add(JobSpec{"instantiate", name, {}, [this, def, params, cp, name](JobContext& c) -> JobError {
            return instantiate(c, def, params, *cp, name);
        }});
        instances_.emplace(name, std::move(inst));
        return Resolved{name, {}};
    }

    // A cycle through the new edge from -> to: a path from to back to from.
    std::optional<std::string> findCycle(const std::string& to, const std::string& from) {
        std::vector<std::string> path{to};
        std::set<std::string> seen;
        std::function<bool(const std::string&)> dfs = [&](const std::string& n) {
            if (n == from) return true;
            if (!seen.insert(n).second) return false;
            auto it = edges_.find(n);
            if (it == edges_.end()) return false;
            for (const auto& m : it->second) {
                path.push_back(m);
                if (dfs(m)) return true;
                path.pop_back();
            }
            return false;
        };
        if (!dfs(to)) return std::nullopt;
        std::string s;
        path.push_back(to);
        for (const auto& n : path) s += (s.empty() ? "" : " -> ") + std::format("\"{}\"", n);
        return "a dependency cycle: " + s;
    }

    JobError instantiate(JobContext& ctx, const dsl::TaskDef& def, const dsl::BoundParams& params, const dsl::Config& cfg,
                         const std::string& name) {
        dsl::EvalContext ectx{def.file, root_, nullptr};
        auto deps = dsl::EvaluateRequires(def, params, cfg, ectx);
        if (auto* e = std::get_if<dsl::Error>(&deps)) return e->String();
        const Instance* self;
        {
            std::lock_guard lock(mu_);
            self = &instances_.at(name);
        }
        // The task's body through its rules (DSL-008).
        auto eval = dsl::EvaluateTask(
            def, params, cfg, [this](const std::string& n) { return waitFor(rules_, n); },
            [this](const std::string& n) { return waitFor(hosts_, n); }, ectx);
        if (auto* e = std::get_if<dsl::Error>(&eval)) return e->String();
        auto& te = std::get<dsl::TaskEvaluation>(eval);
        std::vector<dsl::DepRef> all = std::get<std::vector<dsl::DepRef>>(deps);
        for (const auto& t : te.tools) all.push_back(t.dep);  // a tool is a dependency (DSL-008)
        {
            std::lock_guard lock(mu_);
            auto& info = instances_.at(name).info;
            info.jobs = te.jobs;
            info.env = te.env;
        }
        for (const auto& d : all) {
            auto depDef = waitForTask(d.task);
            if (!depDef) {
                return std::format("{}:{}:{}: there is no task named \"{}\" in the workspace", d.file, d.pos.line, d.pos.col, d.task);
            }
            const dsl::Config* dc = &cfg;
            if (d.exec) {
                dc = execConfig(cfg);
            } else if (d.config) {
                auto c = config(d.config);
                if (auto* e = std::get_if<std::string>(&c)) return std::format("{}:{}:{}: {}", d.file, d.pos.line, d.pos.col, *e);
                dc = std::get<const dsl::Config*>(c);
            }
            std::string root;
            {
                std::lock_guard lock(mu_);
                root = self->root;
            }
            auto r = resolve(ctx, *depDef, d.bindings, *dc, self, root);
            if (!r.error.empty()) return r.error;
            std::lock_guard lock(mu_);
            instances_.at(name).info.deps.push_back(r.name);
        }
        return std::nullopt;
    }
};

}  // namespace

SessionResult RunSession(const SessionOptions& opts) {
    Session s(opts);
    SessionResult r = s.Run();
    std::sort(r.instances.begin(), r.instances.end(), [](const InstanceInfo& a, const InstanceInfo& b) { return a.name < b.name; });
    return r;
}

}  // namespace jolt::engine
