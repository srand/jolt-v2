// The local store paths of a build's Nix environment (DIST-005 rules
// 18-22): the client finds those that neither the shared cache nor a
// substituter has, uploads them with a ci token or exports their
// derivations with a developer token, and a worker imports them from the
// shared cache or builds them.
//
// The client's side runs against the real shared cache server in process
// and this machine's store, which it only reads (nix-store --dump and
// --query). The integration tests at the end also write to the store: they
// add a store path, or build a derivation, delete it, and have a worker's
// real SystemNixStore import or build it again. They need a Nix daemon
// that trusts the user, and are skipped without one.
#include "cache/client.hpp"
#include "files/paths.hpp"
#include "cache/testserver.hpp"
#include "dist/nix_paths.hpp"
#include "dist/nix_store.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sec/testcert.hpp"
#include "sec/token.hpp"

#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <set>
#include <sstream>

using namespace jolt::dist;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace certs = jolt::testing::certs;
using jolt::sec::Role;

namespace {

std::string path() { return os::Getenv("PATH").str(); }

bool exists(std::string_view p) { return !os::Stat(p).second; }
void mkdirAll(std::string_view p) { os::MkdirAll(p, 0777); }
void writeFile(std::string_view p, std::string_view text) { os::WriteFile(p, text, 0666); }
std::string readFile(std::string_view p) { return std::string(gopp::asStringView(os::ReadFile(p).first)); }
// The file's first line, without its newline.
std::string firstLine(std::string_view p) {
    std::string text = readFile(p);
    return text.substr(0, text.find('\n'));
}
bool isDir(std::string_view p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir();
}
bool isRegular(std::string_view p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->Mode().IsRegular();
}
// The absolute path p resolves to, without symbolic links; "" if it can't
// be resolved.
std::string realPath(const std::string& p) {
    auto [abs, aerr] = filepath::Abs(p);
    if (aerr) return "";
    auto [resolved, rerr] = filepath::EvalSymlinks(abs);
    return rerr ? "" : resolved.str();
}

std::optional<std::string> nixStore(const std::vector<std::string>& args, std::string* failed = nullptr) {
    std::vector<std::string> argv = {"nix-store"};
    argv.insert(argv.end(), args.begin(), args.end());
    jolt::ident::OutputOptions o;
    o.with_stderr = failed != nullptr;
    o.failed_output = failed;
    return jolt::ident::Output(argv, o);
}

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    std::stringstream ss(text);
    for (std::string l; std::getline(ss, l);) {
        if (!l.empty()) out.push_back(l);
    }
    return out;
}

class NixPathsTest : public ::testing::Test {
protected:
    std::string base;
    std::unique_ptr<jolt::testing::TestCacheServer> server;

    void SetUp() override {
        auto [home, set] = os::LookupEnv("HOME");
        base = filepath::Join(set ? home.view() : std::string_view("."), ".cache", "jolt-tests",
                              "nix-paths-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name())
                   .str();
        os::RemoveAll(base);
        mkdirAll(base);
        JOLT_SKIP_WITHOUT_SHARED_CACHE();
        server = std::make_unique<jolt::testing::TestCacheServer>(filepath::Join(base, "server").str());
        server->Start();
    }
    void TearDown() override {
        server.reset();
        os::RemoveAll(base);
    }

    std::unique_ptr<jolt::cache::Client> client(Role role) {
        auto c = jolt::cache::Client::Dial({server->Url(), std::string(certs::Ca1), server->Token(role)});
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::Client>>(c));
        return std::move(std::get<std::unique_ptr<jolt::cache::Client>>(c));
    }
    // Options whose substituters offer every store path but those of local.
    NixExportOptions options(jolt::cache::Client* c, bool may_write, std::set<std::string> local) {
        NixExportOptions o;
        o.cache = c;
        o.build.fill(3);
        o.may_write = may_write;
        o.client = {{"PATH", path()}};
        o.tmp = filepath::Join(base, "tmp").str();
        o.substituted = [local](const std::vector<std::string>& names) {
            std::set<std::string> out;
            for (const auto& n : names) {
                if (!local.contains(n)) out.insert(n);
            }
            return out;
        };
        o.warn = [this](const std::string& w) { warnings += w + "\n"; };
        return o;
    }
    std::string warnings;

    // The environment of variables, with its closure from this machine's
    // store; nothing without Nix.
    static std::optional<jolt::ident::NixEnvironment> environment(const jolt::ident::EnvVars& vars) {
        if (!isDir("/nix/store") || !nixStore({"--version"})) return std::nullopt;
        auto e = jolt::ident::NixEnvironmentOf(vars, {{"PATH", path()}}, "linux", "amd64");
        if (!std::holds_alternative<jolt::ident::NixEnvironment>(e)) return std::nullopt;
        return std::get<jolt::ident::NixEnvironment>(e);
    }
    // The environment of the Nix shell the tests run in: the closure of
    // what its PATH names.
    static std::optional<jolt::ident::NixEnvironment> shellEnvironment() { return environment({{"PATH", path()}}); }
    static std::vector<std::string> names(const jolt::ident::NixEnvironment& e) {
        std::vector<std::string> out;
        for (const auto& p : e.closure) out.push_back(p.name);
        return out;
    }
    // Its smallest store paths, by NAR size.
    static std::vector<std::string> smallest(const jolt::ident::NixEnvironment& e, std::size_t n) {
        auto c = e.closure;
        std::sort(c.begin(), c.end(), [](const auto& a, const auto& b) { return a.nar_size < b.nar_size; });
        std::vector<std::string> out;
        for (std::size_t k = 0; k < n && k < c.size(); ++k) out.push_back(c[k].name);
        return out;
    }
    std::vector<jolt::cache::NixPathRecord> held(const std::vector<std::string>& names) {
        auto r = client(Role::developer)->GetNixPaths(names);
        EXPECT_TRUE(std::holds_alternative<std::vector<jolt::cache::NixPathRecord>>(r));
        if (auto* v = std::get_if<std::vector<jolt::cache::NixPathRecord>>(&r)) return *v;
        return {};
    }
};

#define REQUIRE_SHELL_ENVIRONMENT(e)                                                                    \
    auto e##_ = shellEnvironment();                                                                     \
    if (!e##_ || e##_->closure.size() < 2) GTEST_SKIP() << "the tests don't run in a Nix shell with Nix"; \
    const auto& e = *e##_

}  // namespace

// ---- the substituters of the client's Nix configuration

TEST_F(NixPathsTest, DIST005_S18_SubstitutersAreAskedForTheNarinfoOfEachStorePath) {
    const std::string a = std::string(32, 'a') + "-joltpkgs-host-tools", b = std::string(32, 'b') + "-zlib-1.3",
                      c = std::string(32, 'c') + "-cmake-3.30.5";
    // Binary caches as Nix writes them: nix-cache-info and a narinfo per
    // store path. A file:// one with b, and an http one with c. Whether Nix
    // asks them (nix path-info) or the client does (without nix), the
    // answer is the same.
    auto narinfo = [](const std::string& name) {
        return std::format("StorePath: /nix/store/{}\nURL: nar/{}.nar\nCompression: none\nNarHash: sha256:{}\nNarSize: 8\nReferences: \n", name,
                           name.substr(0, 32), std::string(52, '1'));
    };
    std::string dir = filepath::Join(base, "file-cache").str();
    mkdirAll(dir);
    writeFile(filepath::Join(dir, "nix-cache-info").str(), "StoreDir: /nix/store\n");
    writeFile(filepath::Join(dir, (std::string(32, 'b') + ".narinfo")).str(), narinfo(b));
    auto http = gopp::httptest::NewServer(gopp::make_ptr<gopp::http::HandlerFunc>([&](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        std::string p(r.URL.Path.view());
        std::string body;
        if (p == "/nix-cache-info") body = "StoreDir: /nix/store\n";
        else if (p == "/" + std::string(32, 'c') + ".narinfo") body = narinfo(c);
        if (body.empty()) {
            w.WriteHeader(404);
            return;
        }
        w.WriteHeader(200);
        gopp::io::WriteString(w, body);
    }));
    std::string url = std::string(http->URL.view());
    auto got = OfferedBySubstituters({"file://" + dir, url + "/?priority=40"}, {a, b, c}, {{"PATH", path()}});
    EXPECT_EQ(got, (std::set<std::string>{b, c}));
    // Without nix on PATH, the client asks for the narinfos itself.
    EXPECT_EQ(OfferedBySubstituters({"file://" + dir, url}, {a, b, c}, {{"PATH", filepath::Join(base, "no-nix").str()}}), (std::set<std::string>{b, c}));
    // A substituter that can't be asked offers nothing; the local store isn't asked.
    EXPECT_TRUE(OfferedBySubstituters({"http://127.0.0.1:1"}, {a}, {{"PATH", path()}}).empty());
    EXPECT_TRUE(OfferedBySubstituters({"daemon", "auto"}, {a}, {{"PATH", path()}}).empty());
    http->Close();
}

TEST(DIST005, S18_NixPathInfosJsonSaysWhichStorePathsASubstituterHas) {
    const std::string a = std::string(32, 'a') + "-host-tools", b = std::string(32, 'b') + "-zlib";
    // Nix 2.19 and later: an object by store path, null for one it lacks; a
    // store path named only among another's references isn't one it has.
    std::string object = "{\"/nix/store/" + a + "\":null,\"/nix/store/" + b + "\":{\"narSize\":8,\"references\":[\"/nix/store/" + a + "\"]}}";
    EXPECT_EQ(PathInfoOffers(object, {a, b}), (std::set<std::string>{b}));
    // Before: a list of entries, "valid": false for one it lacks.
    std::string list = "[{\"path\":\"/nix/store/" + a + "\",\"valid\":false},{\"path\":\"/nix/store/" + b + "\",\"narSize\":8}]";
    EXPECT_EQ(PathInfoOffers(list, {a, b}), (std::set<std::string>{b}));
    EXPECT_FALSE(PathInfoOffers("error: something", {a}));
}

// ---- the client: uploads with a ci token, derivations with a developer token

TEST_F(NixPathsTest, DIST005_S18_ACiBuildUploadsTheLocalStorePathsToTheSharedCache) {
    REQUIRE_SHELL_ENVIRONMENT(env);
    auto local = smallest(env, 1).front();
    auto ci = client(Role::ci);
    auto r = ExportNixEnvironment(env, options(ci.get(), true, {local}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(r)) << std::get<std::string>(r);
    const auto& x = std::get<NixExport>(r);
    EXPECT_EQ(x.local, std::vector<std::string>{local});
    EXPECT_EQ(x.uploaded, std::vector<std::string>{local}) << warnings;
    // Marked local in the exported closure, with no derivation: the workers
    // get it from the shared cache.
    for (const auto& p : x.environment.closure) {
        EXPECT_EQ(p.local, p.name == local) << p.name;
        EXPECT_TRUE(p.deriver.empty());
    }
    EXPECT_TRUE(x.environment.derivations.empty());
    EXPECT_EQ(x.environment.identity, env.identity);  // not part of its identity
    // The shared cache holds it, with the NAR hash, size and references Nix
    // gives it.
    auto recs = held({local});
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].nar_hash, lines(nixStore({"--query", "--hash", "/nix/store/" + local}).value_or("")).at(0));
    EXPECT_EQ(std::to_string(recs[0].nar_size), lines(nixStore({"--query", "--size", "/nix/store/" + local}).value_or("")).at(0));
    std::vector<std::string> refs;
    for (const auto& l : lines(nixStore({"--query", "--references", "/nix/store/" + local}).value_or(""))) refs.push_back(l.substr(11));
    std::sort(refs.begin(), refs.end());
    EXPECT_EQ(recs[0].references, refs);
    // Its NAR is what nix-store --dump writes.
    std::string nar;
    ASSERT_FALSE(ci->ReadObject(recs[0].nar_object, [&](std::string_view c) { nar += c; }));
    EXPECT_EQ(nar, nixStore({"--dump", "/nix/store/" + local}).value_or(""));
}

TEST_F(NixPathsTest, DIST005_S19_AChangedShellUploadsOnlyWhatChanged) {
    REQUIRE_SHELL_ENVIRONMENT(env);
    auto two = smallest(env, 2);
    ASSERT_EQ(two.size(), 2u);
    auto ci = client(Role::ci);
    auto first = ExportNixEnvironment(env, options(ci.get(), true, {two[0]}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(first));
    ASSERT_EQ(std::get<NixExport>(first).uploaded, std::vector<std::string>{two[0]}) << warnings;
    // The same shell again: the shared cache holds it, so nothing is local
    // and nothing is uploaded.
    auto again = ExportNixEnvironment(env, options(ci.get(), true, {two[0]}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(again));
    EXPECT_TRUE(std::get<NixExport>(again).local.empty());
    EXPECT_TRUE(std::get<NixExport>(again).uploaded.empty());
    // A shell with one more local store path uploads only that one.
    auto changed = ExportNixEnvironment(env, options(ci.get(), true, {two[0], two[1]}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(changed));
    EXPECT_EQ(std::get<NixExport>(changed).uploaded, std::vector<std::string>{two[1]}) << warnings;
    EXPECT_EQ(held({two[0], two[1]}).size(), 2u);
}

TEST_F(NixPathsTest, DIST005_S20_ADevelopersBuildExportsTheDerivationsOfItsLocalStorePaths) {
    REQUIRE_SHELL_ENVIRONMENT(env);
    // A store path of the shell whose derivation this machine's store has,
    // as for one the shell built from source; the smallest such.
    auto c = env.closure;
    std::sort(c.begin(), c.end(), [](const auto& a, const auto& b) { return a.nar_size < b.nar_size; });
    std::string local, drv;
    for (const auto& p : c) {
        auto d = nixStore({"--query", "--deriver", "/nix/store/" + p.name});
        std::string path = d ? lines(*d).at(0) : "";
        if (path.ends_with(".drv") && isRegular(path)) {
            local = p.name;
            drv = path.substr(11);
            break;
        }
    }
    if (local.empty()) GTEST_SKIP() << "no store path of the shell has its derivation in this machine's store";
    auto dev = client(Role::developer);
    auto r = ExportNixEnvironment(env, options(dev.get(), false, {local}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(r)) << std::get<std::string>(r);
    const auto& x = std::get<NixExport>(r);
    EXPECT_EQ(x.local, std::vector<std::string>{local});
    EXPECT_TRUE(x.uploaded.empty());  // a developer token can't write
    EXPECT_TRUE(held({local}).empty());
    for (const auto& p : x.environment.closure) {
        if (p.name == local) EXPECT_EQ(p.deriver, drv);
        else EXPECT_TRUE(p.deriver.empty());
    }
    // The derivation, with the closure of derivations it needs, and their
    // contents.
    std::set<std::string> want;
    for (const auto& l : lines(nixStore({"--query", "--requisites", "/nix/store/" + drv}).value_or(""))) {
        if (l.ends_with(".drv")) want.insert(l.substr(11));
    }
    std::set<std::string> got;
    for (const auto& d : x.environment.derivations) {
        got.insert(d.name);
        EXPECT_EQ(d.content, readFile("/nix/store/" + d.name)) << d.name;
    }
    EXPECT_EQ(got, want);
    EXPECT_TRUE(got.contains(drv));
    EXPECT_LT(ExportedSize(x.environment), std::size_t(16) << 20);  // below DIST-004's limit
}

// ---- integration: a worker's real store imports and builds

namespace {

// Whether this machine's Nix daemon lets the user add, import and build:
// the tests below write to its store.
std::optional<std::string> storeNotWritable() {
    if (!isDir("/nix/store") || !nixStore({"--version"})) return "there is no Nix on this machine";
    auto store = jolt::testing::OnPath("nix-store");
    std::string nix = filepath::Join(filepath::Dir(realPath(*store)), "nix").str();
    jolt::ident::OutputOptions o;
    std::string failed;
    o.failed_output = &failed;
    auto info = jolt::ident::Output({nix, "--extra-experimental-features", "nix-command", "store", "info"}, o);
    if (!info || TrustedIn(*info) != std::optional<bool>(true)) {
        return std::format("the Nix daemon doesn't trust this user (trusted-users), or can't be asked: {} store info: {}", nix,
                           info ? *info : failed);
    }
    return std::nullopt;
}

// Removes the worker's roots of a store path and has Nix delete it.
struct DeleteAfter {
    std::string roots;
    std::vector<std::string> paths;
    ~DeleteAfter() {
        auto [entries, err] = os::ReadDir(roots);
        for (const auto& e : entries) os::Remove(filepath::Join(roots, e->Name()));
        for (const auto& p : paths) nixStore({"--delete", p});
    }
};

}  // namespace

TEST_F(NixPathsTest, DIST005_S18_IntegrationAWorkerImportsAStorePathFromTheSharedCacheIntoItsStore) {
    if (auto why = storeNotWritable()) GTEST_SKIP() << *why;
    // A store path only this test has: added, uploaded by a ci client, and
    // deleted from the store again.
    std::string file = filepath::Join(base, std::format("jolt-dist005-import-{}-{}.txt", os::Getpid(), std::chrono::system_clock::now().time_since_epoch().count())).str();
    writeFile(file, "imported from the shared cache\n");
    std::string failed;
    auto added = nixStore({"--add", file}, &failed);
    ASSERT_TRUE(added) << failed;
    std::string payload = lines(*added).at(0);
    DeleteAfter cleanup{filepath::Join(base, "roots").str(), {payload}};
    auto env = environment({{"JOLT_PAYLOAD", payload}});
    ASSERT_TRUE(env);
    ASSERT_EQ(env->closure.size(), 1u);
    auto ci = client(Role::ci);
    auto r = ExportNixEnvironment(*env, options(ci.get(), true, {payload.substr(11)}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(r)) << std::get<std::string>(r);
    ASSERT_EQ(std::get<NixExport>(r).uploaded.size(), 1u) << warnings;
    ASSERT_TRUE(nixStore({"--delete", payload}, &failed)) << failed;
    ASSERT_FALSE(exists(payload));

    // A worker's store, with no binary cache that has it.
    auto worker = client(Role::worker);
    auto source = SharedCacheNixPaths(*worker);
    NixRoots roots(SystemNixStore(filepath::Join(base, "roots").str(), {"file://" + filepath::Join(base, "no-cache").str()}), filepath::Join(base, "state").str(), 1ULL << 30);
    auto p = roots.Prepare(std::get<NixExport>(r).environment, source.get());
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(p)) << std::get<NixStore::Failure>(p).error;
    EXPECT_EQ(std::get<NixRoots::Realised>(p).imported, 1u);
    EXPECT_TRUE(nixStore({"--check-validity", payload}));
    EXPECT_EQ(firstLine(payload), "imported from the shared cache");
}

TEST_F(NixPathsTest, DIST005_S20_IntegrationAWorkerBuildsALocalStorePathFromItsExportedDerivation) {
    if (auto why = storeNotWritable()) GTEST_SKIP() << *why;
    auto sh = jolt::testing::OnPath("sh");
    std::string real = sh ? realPath(*sh) : "";
    if (!real.starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't from the Nix store";
    std::string shStorePath = real.substr(0, real.find('/', 11));
    std::string shInPath = real.substr(shStorePath.size());
    auto store = jolt::testing::OnPath("nix-store");
    std::string instantiate = filepath::Join(filepath::Dir(realPath(*store)), "nix-instantiate").str();
    // A derivation only this test has, built here: a developer's local
    // store path.
    std::string name = std::format("jolt-dist005-build-{}-{}", os::Getpid(), std::chrono::system_clock::now().time_since_epoch().count());
    std::string expr = std::format(
        "derivation {{ name = \"{}\"; system = builtins.currentSystem; builder = \"${{builtins.storePath {}}}{}\"; args = [ \"-c\" \"echo built > $out\" ]; }}",
        name, shStorePath, shInPath);
    jolt::ident::OutputOptions o;
    std::string failed;
    o.failed_output = &failed;
    o.with_stderr = false;
    auto inst = jolt::ident::Output({instantiate, "--expr", expr}, o);
    ASSERT_TRUE(inst) << failed;
    std::string drv = lines(*inst).back();
    auto built = nixStore({"--realise", drv}, &failed);
    ASSERT_TRUE(built) << failed;
    std::string out = lines(*built).back();
    DeleteAfter cleanup{filepath::Join(base, "roots").str(), {out, drv}};
    auto env = environment({{"JOLT_TOOL", out}});
    ASSERT_TRUE(env);
    auto dev = client(Role::developer);
    auto r = ExportNixEnvironment(*env, options(dev.get(), false, {out.substr(11)}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(r)) << std::get<std::string>(r);
    const auto& x = std::get<NixExport>(r);
    ASSERT_EQ(x.environment.derivations.size(), 1u);
    EXPECT_EQ("/nix/store/" + x.environment.derivations[0].name, drv);
    // Gone from the store, derivation and all.
    ASSERT_TRUE(nixStore({"--delete", out}, &failed)) << failed;
    ASSERT_TRUE(nixStore({"--delete", drv}, &failed)) << failed;
    ASSERT_FALSE(exists(out));
    ASSERT_FALSE(exists(drv));

    // The worker adds the derivation and builds it.
    auto worker = client(Role::worker);
    auto source = SharedCacheNixPaths(*worker);
    NixRoots roots(SystemNixStore(filepath::Join(base, "roots").str(), {}), filepath::Join(base, "state").str(), 1ULL << 30);
    auto p = roots.Prepare(x.environment, source.get());
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(p)) << std::get<NixStore::Failure>(p).error;
    EXPECT_EQ(std::get<NixRoots::Realised>(p).built, 1u);
    EXPECT_EQ(firstLine(out), "built");
}

// ---- input sources that no cache has (DIST-005 rule 24)
//
// shell.nix's src = ./tools, as the test makes it: a file added to the
// store ("7f2kq-tools"), and a derivation built here whose builder reads it
// ("abc123-joltpkgs-host-tools"). Neither a substituter nor the shared
// cache has either. The client only reads the store; the test adds to it
// and builds, which any user the Nix daemon allows may do.

namespace {

struct HostTools {
    std::string src, drv, out;  // full store paths
};

// Adds tools and builds a derivation that copies it, named after tag; a
// reason to skip if this machine's Nix can't.
std::variant<HostTools, std::string> hostTools(const std::string& dir, const std::string& tag, const std::string& content) {
    if (!isDir("/nix/store") || !nixStore({"--version"})) return std::string("there is no Nix on this machine");
    auto sh = jolt::testing::OnPath("sh");
    std::string real = sh ? realPath(*sh) : "";
    if (!real.starts_with("/nix/store/")) return std::string("sh isn't from the Nix store");
    std::string shStorePath = real.substr(0, real.find('/', 11));
    std::string shInPath = real.substr(shStorePath.size());
    mkdirAll(filepath::Join(dir, tag).str());
    std::string file = filepath::Join(dir, tag, "tools").str();
    writeFile(file, content);
    std::string failed;
    auto added = nixStore({"--add", file}, &failed);
    if (!added) return "nix-store --add failed: " + failed;
    HostTools h;
    h.src = lines(*added).at(0);
    auto store = jolt::testing::OnPath("nix-store");
    std::string instantiate = filepath::Join(filepath::Dir(realPath(*store)), "nix-instantiate").str();
    std::string expr = std::format(
        "derivation {{ name = \"jolt-dist005-host-tools-{}\"; system = builtins.currentSystem; builder = \"${{builtins.storePath {}}}{}\"; "
        "args = [ \"-c\" \"while read l; do echo $l; done < ${{builtins.storePath {}}} > $out\" ]; }}",
        tag, shStorePath, shInPath, h.src);
    jolt::ident::OutputOptions o;
    o.failed_output = &failed;
    o.with_stderr = false;
    auto inst = jolt::ident::Output({instantiate, "--expr", expr}, o);
    if (!inst) return "nix-instantiate failed: " + failed;
    h.drv = lines(*inst).back();
    auto built = nixStore({"--realise", h.drv}, &failed);
    if (!built) return "nix-store --realise failed: " + failed;
    h.out = lines(*built).back();
    return h;
}

std::string uniqueTag() { return std::format("{}-{}", os::Getpid(), std::chrono::system_clock::now().time_since_epoch().count()); }

}  // namespace

TEST_F(NixPathsTest, DIST005_S24_ADeveloperBuildPushesAnInputSourceNoCacheHasAndSendsItsRecord) {
    auto made = hostTools(base, uniqueTag(), "tools\n");
    if (auto* why = std::get_if<std::string>(&made)) GTEST_SKIP() << *why;
    const auto& h = std::get<HostTools>(made);
    auto env = environment({{"JOLT_TOOL", h.out}});
    ASSERT_TRUE(env);
    const std::string src = h.src.substr(11), out = h.out.substr(11);
    auto dev = client(Role::developer);
    auto r = ExportNixEnvironment(*env, options(dev.get(), false, {out, src}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(r)) << std::get<std::string>(r);
    const auto& x = std::get<NixExport>(r);
    EXPECT_EQ(x.local, std::vector<std::string>{out});
    ASSERT_EQ(x.environment.derivations.size(), 1u);
    EXPECT_EQ("/nix/store/" + x.environment.derivations[0].name, h.drv);
    // The input source isn't in the closure, but it is local: its NAR is
    // pushed to the object store under the build id, and its record goes
    // with the build.
    EXPECT_EQ(x.local_sources, std::vector<std::string>{src});
    EXPECT_EQ(x.pushed, std::vector<std::string>{src});
    EXPECT_TRUE(x.sources_uploaded.empty());
    ASSERT_EQ(x.environment.sources.size(), 1u);
    const auto& rec = x.environment.sources[0];
    EXPECT_EQ(rec.name, src);
    EXPECT_EQ(rec.nar_hash, lines(nixStore({"--query", "--hash", h.src}).value_or("")).at(0));
    EXPECT_EQ(std::to_string(rec.nar_size), lines(nixStore({"--query", "--size", h.src}).value_or("")).at(0));
    EXPECT_TRUE(rec.references.empty());
    std::string nar;
    ASSERT_FALSE(dev->ReadObject(rec.nar_object, [&](std::string_view c) { nar += c; }));
    EXPECT_EQ(nar, nixStore({"--dump", h.src}).value_or("?"));
    // Not uploaded: a developer token may not write to the shared cache.
    EXPECT_TRUE(held({src}).empty());
    // An input source a substituter has is neither local nor pushed.
    auto offered = ExportNixEnvironment(*env, options(dev.get(), false, {out}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(offered));
    EXPECT_TRUE(std::get<NixExport>(offered).local_sources.empty());
    EXPECT_TRUE(std::get<NixExport>(offered).environment.sources.empty());
}

TEST_F(NixPathsTest, DIST005_S25_ACiBuildUploadsInputSourcesToTheSharedCacheForLaterBuilds) {
    const std::string tag = uniqueTag();
    auto made = hostTools(base, tag, "tools\n");
    if (auto* why = std::get_if<std::string>(&made)) GTEST_SKIP() << *why;
    const auto& h = std::get<HostTools>(made);
    auto env = environment({{"JOLT_TOOL", h.out}});
    ASSERT_TRUE(env);
    const std::string src = h.src.substr(11), out = h.out.substr(11);
    auto ci = client(Role::ci);
    auto r = ExportNixEnvironment(*env, options(ci.get(), true, {out, src}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(r)) << std::get<std::string>(r);
    const auto& x = std::get<NixExport>(r);
    EXPECT_EQ(x.uploaded, std::vector<std::string>{out}) << warnings;
    // Its input source too, with PutNixPaths, though the store path it
    // builds is uploaded and no derivation is exported.
    EXPECT_EQ(x.sources_uploaded, std::vector<std::string>{src}) << warnings;
    EXPECT_TRUE(x.environment.derivations.empty());
    EXPECT_TRUE(x.environment.sources.empty());
    auto recs = held({src});
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].nar_hash, lines(nixStore({"--query", "--hash", h.src}).value_or("")).at(0));

    // A later developer build of a shell whose other store path is built
    // from the same source: the shared cache has the source, so it isn't
    // local and isn't pushed; only the derivation goes with the build.
    auto other = hostTools(base, tag + "-other", "tools\n");
    ASSERT_TRUE(std::holds_alternative<HostTools>(other)) << std::get<std::string>(other);
    const auto& h2 = std::get<HostTools>(other);
    ASSERT_EQ(h2.src, h.src);  // the same content: the same store path
    auto env2 = environment({{"JOLT_TOOL", h2.out}});
    ASSERT_TRUE(env2);
    auto dev = client(Role::developer);
    auto later = ExportNixEnvironment(*env2, options(dev.get(), false, {h2.out.substr(11), src}));
    ASSERT_TRUE(std::holds_alternative<NixExport>(later)) << std::get<std::string>(later);
    const auto& y = std::get<NixExport>(later);
    EXPECT_EQ(y.local, std::vector<std::string>{h2.out.substr(11)});
    EXPECT_EQ(y.environment.derivations.size(), 1u);
    EXPECT_TRUE(y.local_sources.empty());
    EXPECT_TRUE(y.pushed.empty());
    EXPECT_TRUE(y.environment.sources.empty());
}
