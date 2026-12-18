#include "engine/maven_lock.hpp"
#include "files/paths.hpp"

#include "dsl/config.hpp"
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "dsl/workspace.hpp"
#include "engine/client_config.hpp"
#include "engine/discover.hpp"
#include "engine/machine.hpp"
#include "java/maven.hpp"
#include "java/resolve.hpp"

#include <gopp/os.hpp>

#include <format>
#include <set>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

std::optional<std::string> readText(const std::string& path) {
    auto [data, err] = os::ReadFile(path);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

// The toolchains of the workspace root's rules (DSL-023, DSL-011), as the
// build reads them; an error is printed as jolt build prints it.
std::variant<dsl::Toolchains, std::string> toolchainsOf(const std::string& root) {
    auto wsText = readText(filepath::Join(root, "jolt.workspace").str());
    if (!wsText) return std::string("jolt.workspace: can't read the file");
    auto parsed = dsl::Parse(dsl::SourceFile{"jolt.workspace", *wsText, dsl::FileKind::workspace});
    if (parsed.error) return parsed.error->String();
    auto settings = dsl::LoadWorkspaceSettings(*parsed.file);
    if (auto* e = std::get_if<dsl::Error>(&settings)) return e->String();
    std::set<std::string> files;
    for (const auto& r : std::get<dsl::WorkspaceSettings>(settings).rules) {
        auto [entries, rerr] = os::ReadDir(filepath::Join(root, r.dir).str());
        for (const auto& e : entries) {
            std::string name = e->Name().str();
            if (name.ends_with(".rules") && e->Type().IsRegular()) files.insert(r.dir.empty() ? name : r.dir + "/" + name);
        }
    }
    std::vector<dsl::ToolchainDef> defs;
    for (const auto& rel : files) {
        auto text = readText(filepath::Join(root, rel).str());
        if (!text) return rel + ": can't read the file";
        auto r = dsl::Parse(dsl::SourceFile{rel, *text, dsl::FileKind::rules});
        if (r.error) return r.error->String();
        auto rf = dsl::CollectRules(std::make_shared<const dsl::File>(std::move(*r.file)));
        if (auto* e = std::get_if<dsl::Error>(&rf)) return e->String();
        for (auto& d : std::get<dsl::RuleFile>(rf).toolchains) defs.push_back(std::move(d));
    }
    auto resolved = dsl::ResolveToolchains(defs);
    if (auto* e = std::get_if<dsl::Error>(&resolved)) return e->String();
    return std::get<dsl::Toolchains>(resolved);
}

}  // namespace

MavenLockResult MavenLock(const MavenLockOptions& opts) {
    MavenLockResult res;
    auto print = [&](const std::string& s) {
        if (opts.print) opts.print(s);
    };
    auto stop = [&](int code, const std::string& e) {
        res.exit_code = code;
        res.errors.push_back(e);
        return res;
    };
    auto found = FindWorkspace(opts.cwd, opts.cwd);
    if (auto* e = std::get_if<1>(&found)) return stop(2, *e);
    const std::string root = std::get<0>(found);
    auto loaded = toolchainsOf(root);
    if (auto* e = std::get_if<std::string>(&loaded)) return stop(2, *e);
    const dsl::Toolchains& all = std::get<dsl::Toolchains>(loaded);
    // The repository client.conf names, for every toolchain (JAVA-001 rule 8).
    std::optional<std::string> repository;
    download::Options http = opts.http;
    std::vector<download::Credential> credentials;
    if (opts.client_config) {
        auto cc = LoadClientConfig(*opts.client_config);
        if (auto* e = std::get_if<std::string>(&cc)) return stop(2, *e);
        if (const auto& r = std::get<ClientConfig>(cc).maven_repository) repository = java::RepositoryOf(*r);
        credentials = std::get<ClientConfig>(cc).credentials;
    }
    // The repository's credential, from client.conf's credentials and the
    // machine's secrets (DOWNLOAD-003 rule 2); its value is in no message.
    if (!http.credentials) {
        auto mf = LoadMachineFile(opts.machine_file.value_or(DefaultMachineFile()));
        if (auto* e = std::get_if<std::string>(&mf)) return stop(2, *e);
        Machine m;
        m.name = "this machine";
        m.secrets_dir = std::get<MachineFile>(mf).secrets_dir;
        m.environment = opts.environment;
        m.credentials = std::move(credentials);
        http.credentials = MachineCredentials(m);
    }
    auto redact = [&](std::string s) { return http.credentials ? http.credentials->Redact(std::move(s)) : s; };
    // The toolchains to lock: those named, each a java toolchain with
    // artifacts, or every one (rule 1).
    std::vector<const dsl::Toolchain*> chosen;
    if (opts.toolchains.empty()) {
        for (const auto& [name, t] : all) {
            if (t.kind == "java" && !t.artifacts.list.empty()) chosen.push_back(&t);
        }
        if (chosen.empty()) return stop(1, "the workspace's rules define no java toolchain that sets artifacts");
    } else {
        for (const auto& n : opts.toolchains) {
            auto it = all.find(n);
            if (it == all.end()) return stop(1, std::format("\"{}\" isn't a toolchain of the workspace's rules", n));
            if (it->second.kind != "java") return stop(1, std::format("the toolchain \"{}\" isn't a java toolchain: it is of kind {}", n, it->second.kind));
            if (it->second.artifacts.list.empty()) return stop(1, std::format("the java toolchain \"{}\" sets no artifacts", n));
            chosen.push_back(&it->second);
        }
    }
    const std::string tmpBase = opts.tmp.empty() ? os::TempDir().str() : opts.tmp;
    for (const dsl::Toolchain* t : chosen) {
        const std::string repo = repository.value_or(t->repository.empty() ? std::string(java::DefaultRepository) : java::RepositoryOf(t->repository));
        const std::string tmp = filepath::Join(tmpBase, std::format("jolt-maven-lock-{}-{}", os::Getpid(), t->name)).str();
        java::LockRequest req{t->name, t->artifacts.list, t->boms.list, t->exclusions.list};
        auto lock = java::Resolve(req, java::HttpFetch(repo, http, tmp));
        (void)os::RemoveAll(tmp);
        if (auto* e = std::get_if<std::string>(&lock)) {
            res.exit_code = 1;
            res.errors.push_back(redact(*e));
            continue;
        }
        const std::string path = filepath::Join(root, t->lock).str();
        const std::string text = java::WriteLock(std::get<java::Lock>(lock));
        auto oldText = readText(path);
        std::optional<java::Lock> old;
        if (oldText) {
            if (auto parsed = java::ParseLock(*oldText); std::holds_alternative<java::Lock>(parsed)) old = std::get<java::Lock>(parsed);
        }
        print(std::format("{}:\n", t->name));
        if (oldText && *oldText == text) {
            print(std::format("{} is unchanged\n", t->lock));
            continue;
        }
        for (const auto& l : java::LockChanges(old, std::get<java::Lock>(lock))) print(l + "\n");
        // Replaced in one step: a failed write leaves the old file (rule 5).
        const std::string partial = path + ".partial";
        if (auto err = os::WriteFile(partial, text, 0644)) {
            res.exit_code = 1;
            res.errors.push_back(std::format("the java toolchain \"{}\": can't write {}: {}", t->name, t->lock, err.Error().str()));
            continue;
        }
        if (auto err = os::Rename(partial, path)) {
            (void)os::Remove(partial);
            res.exit_code = 1;
            res.errors.push_back(std::format("the java toolchain \"{}\": can't write {}: {}", t->name, t->lock, err.Error().str()));
            continue;
        }
        print(std::format("wrote {}: {} artifacts\n", t->lock, std::get<java::Lock>(lock).entries.size()));
    }
    return res;
}

}  // namespace jolt::engine
