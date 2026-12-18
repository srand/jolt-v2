// End-to-end tests of the dotnet toolchain (DOTNET-001), jolt generate nuget.lock
// (DOTNET-002) and the .NET rules (DOTNET-003), through the build session
// on real workspaces with the dotnet on PATH. The NuGet feed is
// implemented in the test program (HTTPS with a test certificate, through
// a transport that trusts it), never the internet: it serves packages the
// tests make, whose assemblies the SDK's csc compiles once per test
// program.
#include "dotnet/nuget.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;
namespace dotnet = jolt::dotnet;

namespace {

// The SDK of the dotnet on PATH: its program, its root, csc.dll and the
// reference assemblies of net8.0.
struct Sdk {
    std::string dotnet, root, csc;
    std::vector<std::string> refs;
};

std::vector<std::string> dirsIn(const std::string& dir) {
    std::vector<std::string> out;
    auto [entries, err] = gopp::os::ReadDir(dir);
    for (const auto& e : entries) {
        if (e->IsDir()) out.push_back(e->Name().str());
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<Sdk> findSdk() {
    auto exe = OnPath("dotnet");
    if (!exe) return std::nullopt;
    auto [real, err] = gopp::filepath::EvalSymlinks(*exe);
    if (err) return std::nullopt;
    Sdk s;
    s.dotnet = real.str();
    s.root = gopp::filepath::Dir(s.dotnet).str();
    for (const auto& v : dirsIn(Join(s.root, "sdk"))) {
        if (v.starts_with("8.") && IsRegular(Join(s.root, "sdk", v, "Roslyn/bincore/csc.dll"))) s.csc = Join(s.root, "sdk", v, "Roslyn/bincore/csc.dll");
    }
    for (const auto& v : dirsIn(Join(s.root, "packs/Microsoft.NETCore.App.Ref"))) {
        if (!v.starts_with("8.0.")) continue;
        s.refs.clear();
        const std::string dir = Join(s.root, "packs/Microsoft.NETCore.App.Ref", v, "ref/net8.0");
        auto [entries, rerr] = gopp::os::ReadDir(dir);
        for (const auto& e : entries) {
            if (e->Name().str().ends_with(".dll")) s.refs.push_back(Join(dir, e->Name().str()));
        }
    }
    if (s.csc.empty() || s.refs.empty()) return std::nullopt;
    return s;
}

// The assembly csc compiles from source, against net8.0 and the
// assemblies of refs; empty if it fails.
std::string compile(const Sdk& sdk, const std::string& dir, const std::string& name, const std::string& source, const std::vector<std::string>& refs = {}) {
    MkdirAll(dir);
    WriteFile(Join(dir, name + ".cs"), source);
    std::vector<gopp::string> args = {gopp::string(sdk.csc), "-noconfig", "-nologo", "-nostdlib", "-target:library", "-deterministic",
                                      gopp::string("-out:" + Join(dir, name + ".dll"))};
    for (const auto& r : sdk.refs) args.push_back(gopp::string("-reference:" + r));
    for (const auto& r : refs) args.push_back(gopp::string("-reference:" + r));
    args.push_back(gopp::string(Join(dir, name + ".cs")));
    auto cmd = gopp::os::exec::Command(sdk.dotnet, std::span<const gopp::string>(args));
    auto [out, err] = cmd->CombinedOutput();
    if (err) {
        ADD_FAILURE() << "csc " << name << ": " << gopp::asStringView(out);
        return {};
    }
    return ReadFile(Join(dir, name + ".dll"));
}

// A .nupkg: a zip of files, by path.
std::string nupkg(const std::vector<std::pair<std::string, std::string>>& files) {
    namespace zip = gopp::zip;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = zip::NewWriter(buf);
    for (const auto& [name, content] : files) {
        zip::FileHeader fh;
        fh.Name = gopp::string(name);
        fh.Method = zip::Deflate;
        auto [w, err] = zw->CreateHeader(fh);
        EXPECT_FALSE(err);
        EXPECT_FALSE(gopp::io::WriteString(*w, content).second);
    }
    EXPECT_FALSE(zw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

// A .nuspec with dependency groups: framework -> {id, range}.
std::string nuspec(const std::string& id, const std::string& version, const std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>>& groups) {
    std::string deps;
    for (const auto& [fw, list] : groups) {
        deps += fw.empty() ? "      <group>\n" : std::format("      <group targetFramework=\"{}\">\n", fw);
        for (const auto& [d, range] : list) deps += std::format("        <dependency id=\"{}\" version=\"{}\" />\n", d, range);
        deps += "      </group>\n";
    }
    return std::format(R"(<?xml version="1.0" encoding="utf-8"?>
<package xmlns="http://schemas.microsoft.com/packaging/2013/05/nuspec.xsd">
  <metadata>
    <id>{}</id>
    <version>{}</version>
    <authors>test</authors>
    <description>A test package.</description>
    <dependencies>
{}    </dependencies>
  </metadata>
</package>
)",
                       id, version, deps);
}

// The assemblies of the packages the tests serve, compiled once.
struct Assemblies {
    std::string serilog, sinks, humanizer;
};

class DotnetTest : public ::testing::Test {
protected:
    static inline std::optional<Sdk> sdk;
    static inline std::optional<Assemblies> assemblies;
    static inline std::string skip;

    std::string base, ws, cache;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<std::string> requested;
    std::map<std::string, std::string> served;  // by path; others are 404
    std::map<std::string, std::vector<std::string>> versions;  // by lower-case ID
    std::optional<std::string> clientConf;

    static void SetUpTestSuite() {
        if (auto why = jolt::sandbox::Unavailable()) {
            skip = *why;
            return;
        }
        sdk = findSdk();
        if (!sdk) {
            skip = "no .NET 8 SDK on PATH";
            return;
        }
        std::string home(gopp::os::Getenv("HOME").view());
        const std::string dir = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "dotnet-" + std::to_string(gopp::os::Getpid()));
        RemoveAll(dir);
        Assemblies a;
        a.serilog = compile(*sdk, Join(dir, "serilog"), "Serilog", "namespace Serilog { public static class Log { public static string Name => \"serilog\"; } }\n");
        a.sinks = compile(*sdk, Join(dir, "sinks"), "Serilog.Sinks.Console",
                          "namespace Serilog.Sinks { public static class ConsoleSink { public static string Name => \"console+\" + Serilog.Log.Name; } }\n",
                          {Join(dir, "serilog", "Serilog.dll")});
        a.humanizer = compile(*sdk, Join(dir, "humanizer"), "Humanizer",
                              "namespace Humanizer {\n  public static class StringHumanizeExtensions {\n"
                              "    public static string Humanize(this string s) => char.ToUpperInvariant(s[0]) + s.Substring(1).Replace('_', ' ');\n  }\n}\n");
        RemoveAll(dir);
        if (a.serilog.empty() || a.sinks.empty() || a.humanizer.empty()) {
            skip = "csc couldn't compile the test packages";
            return;
        }
        assemblies = a;
    }

    void SetUp() override {
        if (!skip.empty()) GTEST_SKIP() << skip;
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            std::string body;
            bool found = false;
            {
                std::lock_guard lock(mu);
                requested.push_back(r.URL.Path.str());
                if (auto it = served.find(r.URL.Path.str()); it != served.end()) {
                    body = it->second;
                    found = true;
                }
            }
            if (!found) {
                w.WriteHeader(404);
                gopp::io::WriteString(w, "not found");
                return;
            }
            gopp::io::WriteString(w, body);
        }));
        index("/v3/index.json", "/flat/");
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "dotnet-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64
  rules          = "rules"
}
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "net8"]
}
config linux-amd64-plain {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        toolchain("[\"Serilog.Sinks.Console/6.0.0\", \"Humanizer.Core/2.14.1\"]");
        write("rules/hosts.rules", "host sh\n");
        package("Serilog", "4.0.0", {}, {{"lib/net8.0/Serilog.dll", assemblies->serilog}});
        package("Serilog.Sinks.Console", "6.0.0", {{"net8.0", {{"Serilog", "4.0.0"}}}}, {{"lib/net8.0/Serilog.Sinks.Console.dll", assemblies->sinks}});
        package("Humanizer.Core", "2.14.1", {{".NETStandard2.0", {}}}, {{"lib/netstandard2.0/Humanizer.dll", assemblies->humanizer}});
        // The task app of DOTNET-001's scenarios.
        write("app/jolt.build", "task app {\n  use rule.dotnet.library {\n    sources = [\"src/App.cs\"]\n    nuget   = [\"Serilog.Sinks.Console\"]\n  }\n}\n");
        write("app/src/App.cs", "namespace App { public static class Names { public static string Sink => Serilog.Sinks.ConsoleSink.Name; } }\n");
        // The tasks text and greeter of DOTNET-003's scenarios.
        write("text/jolt.build", "task text {\n  use rule.dotnet.library {\n    sources = [\"src/Words.cs\"]\n    nuget   = [\"Humanizer.Core\"]\n  }\n}\n");
        words("");
        write("greeter/jolt.build", "task greeter {\n  requires = [text]\n  use rule.dotnet.executable {\n    sources = [\"src/Program.cs\"]\n  }\n}\n");
        write("greeter/src/Program.cs", R"(using System;
using System.IO;

public static class Program {
    public static int Main(string[] args) {
        string greeting = "Hello, " + Text.Words.Name(args.Length > 0 ? args[0] : "world") + "!";
        if (args.Length > 1) File.WriteAllText(args[1], greeting + "\n");
        else Console.WriteLine(greeting);
        return 0;
    }
}
)");
    }
    void TearDown() override {
        if (server) server->Close();
        if (!base.empty()) {
            MakeTreeWritable(base);
            RemoveAll(base);
        }
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void toolchain(const std::string& packages, const std::string& more = {}) {
        write("rules/dotnet.rules", std::format("toolchain net8 : dotnet {{\n  version          = \"8\"\n  target_framework = \"net8.0\"\n"
                                                "  packages         = {}\n  lock             = \"nuget.lock\"\n  source           = \"{}/v3/index.json\"\n{}}}\n",
                                                packages, server->URL.str(), more));
    }
    // text/src/Words.cs, with more members if given.
    void words(const std::string& more) {
        write("text/src/Words.cs", "using Humanizer;\n\nnamespace Text {\n    public static class Words {\n"
                                   "        public static string Name(string s) => s.Humanize();\n" +
                                       more + "    }\n}\n");
    }
    // A service index naming base as the package base address.
    void index(const std::string& path, const std::string& baseAddress) {
        std::lock_guard lock(mu);
        served[path] = std::format(R"({{"version": "3.0.0", "resources": [{{"@id": "{}{}", "@type": "PackageBaseAddress/3.0.0"}}]}})", server->URL.str(),
                                   baseAddress);
    }
    // A package of the feed below /flat/, with its .nuspec and its .nupkg,
    // and its version in the version list.
    void package(const std::string& id, const std::string& version,
                 const std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>>& groups,
                 std::vector<std::pair<std::string, std::string>> files, const std::string& flat = "/flat/") {
        const std::string lid = dotnet::Lower(id), lv = dotnet::Lower(version);
        const std::string spec = nuspec(id, version, groups);
        files.emplace_back(id + ".nuspec", spec);
        std::lock_guard lock(mu);
        served[std::format("{}{}/{}/{}.nuspec", flat, lid, lv, lid)] = spec;
        served[std::format("{}{}/{}/{}.{}.nupkg", flat, lid, lv, lid, lv)] = nupkg(files);
        auto& vs = versions[flat + lid];
        if (std::find(vs.begin(), vs.end(), lv) == vs.end()) vs.push_back(lv);
        std::string list;
        for (const auto& v : vs) list += (list.empty() ? "\"" : ", \"") + v + "\"";
        served[std::format("{}{}/index.json", flat, lid)] = "{\"versions\": [" + list + "]}";
    }
    std::string nupkgOf(const std::string& id, const std::string& version, const std::string& flat = "/flat/") {
        std::lock_guard lock(mu);
        const std::string lid = dotnet::Lower(id), lv = dotnet::Lower(version);
        return served.at(std::format("{}{}/{}/{}.{}.nupkg", flat, lid, lv, lid, lv));
    }
    SessionOptions options() {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        if (clientConf) {
            WriteFile(Join(base, "client.conf"), *clientConf);
            o.client_config = Join(base, "client.conf");
        }
        return o;
    }
    SessionResult run(std::vector<std::string> requests, bool force = false) {
        printed.clear();
        clearRequests();
        SessionOptions o = options();
        o.requests = std::move(requests);
        o.force = force;
        return RunSession(o);
    }
    // jolt generate nuget.lock: the exit code, what it printed and its errors.
    struct Locked {
        int code = 0;
        std::string out, errors;
    };
    Locked lock(const std::vector<std::string>& names = {"net8"}) {
        clearRequests();
        Locked l;
        auto r = NugetLock(options(), names, [&](const std::string& line) { l.out += line + "\n"; });
        l.code = r.exit_code;
        for (const auto& e : r.errors) l.errors += e + "\n";
        return l;
    }
    void clearRequests() {
        std::lock_guard lock(mu);
        requested.clear();
    }
    std::vector<std::string> requests() {
        std::lock_guard lock(mu);
        return requested;
    }
    bool requestedAny(const std::string& suffix) {
        auto r = requests();
        return std::any_of(r.begin(), r.end(), [&](const std::string& p) { return p.ends_with(suffix); });
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static void expectAll(const std::string& text, const std::vector<std::string>& parts) {
        for (const auto& p : parts) EXPECT_NE(text.find(p), std::string::npos) << p << "\n" << text;
    }
    // The fingerprint of the first job of a kind, by its instance.
    static std::string fingerprint(const SessionResult& r, const std::string& kind, const std::string& task = {}) {
        for (const auto& i : r.instances) {
            if (!task.empty() && i.task != task) continue;
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
                if (i.jobs[k].kind == kind) return i.fingerprints[k];
            }
        }
        return {};
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64", rel); }
};

}  // namespace

// ---- DOTNET-001

TEST_F(DotnetTest, DOTNET001_S01_TheLockedPackagesAreFetchedAndCheckedAgainstTheirHashes) {
    auto l = lock();
    ASSERT_EQ(l.code, 0) << l.errors;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(requestedAny("/flat/serilog.sinks.console/6.0.0/serilog.sinks.console.6.0.0.nupkg"));
    EXPECT_TRUE(requestedAny("/flat/serilog/4.0.0/serilog.4.0.0.nupkg"));
    EXPECT_NE(printed.find("net8@linux-amd64 dotnet.packages"), std::string::npos) << printed;
    EXPECT_TRUE(IsRegular(out("app/dotnet/app.dll")));
    EXPECT_TRUE(IsRegular(out("app/dotnet/app.pdb")));
}

TEST_F(DotnetTest, DOTNET001_S02_AnUnchangedLockFileIsFoundInTheCache) {
    ASSERT_EQ(lock().code, 0);
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    write("app/src/App.cs", "namespace App { public static class Names { public static string Sink => \"x\" + Serilog.Sinks.ConsoleSink.Name; } }\n");
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_FALSE(requestedAny(".nupkg"));
    EXPECT_EQ(fingerprint(first, "dotnet.packages"), fingerprint(again, "dotnet.packages"));
    EXPECT_NE(fingerprint(first, "dotnet.compile"), fingerprint(again, "dotnet.compile"));
}

TEST_F(DotnetTest, DOTNET001_S03_ATamperedPackageFailsTheFetch) {
    ASSERT_EQ(lock().code, 0);
    const std::string good = nupkgOf("Serilog", "4.0.0");
    package("Serilog", "4.0.0", {}, {{"lib/net8.0/Serilog.dll", "tampered"}});
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    expectAll(e, {"Serilog", "4.0.0", dotnet::Sha512Base64(good), dotnet::Sha512Base64(nupkgOf("Serilog", "4.0.0"))});
    EXPECT_FALSE(IsRegular(out("app/dotnet/app.dll")));
}

TEST_F(DotnetTest, DOTNET001_S04_AStaleLockIsAnErrorThatSaysToLockAgain) {
    ASSERT_EQ(lock().code, 0);
    toolchain("[\"Serilog.Sinks.Console/6.1.0\", \"Humanizer.Core/2.14.1\"]");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 2) << printed;
    expectAll(errors(r), {"\"net8\"", "rules/nuget.lock", "stale", "run jolt generate nuget.lock net8"});
    EXPECT_TRUE(requests().empty());
}

TEST_F(DotnetTest, DOTNET001_S05_ClientConfReplacesTheSourceWithoutChangingFingerprints) {
    ASSERT_EQ(lock().code, 0);
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    // Another feed with the same packages.
    index("/mirror/index.json", "/mirror-flat/");
    package("Serilog", "4.0.0", {}, {{"lib/net8.0/Serilog.dll", assemblies->serilog}}, "/mirror-flat/");
    {
        std::lock_guard l(mu);
        served["/mirror-flat/serilog/4.0.0/serilog.4.0.0.nupkg"] = served.at("/flat/serilog/4.0.0/serilog.4.0.0.nupkg");
        served["/mirror-flat/serilog.sinks.console/6.0.0/serilog.sinks.console.6.0.0.nupkg"] =
            served.at("/flat/serilog.sinks.console/6.0.0/serilog.sinks.console.6.0.0.nupkg");
        served["/mirror-flat/humanizer.core/2.14.1/humanizer.core.2.14.1.nupkg"] = served.at("/flat/humanizer.core/2.14.1/humanizer.core.2.14.1.nupkg");
    }
    clientConf = std::format("nuget {{\n  source = \"{}/mirror/index.json\"\n}}\n", server->URL.str());
    RemoveAll(cache);
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(fingerprint(first, "dotnet.packages"), fingerprint(again, "dotnet.packages"));
    auto r = requests();
    EXPECT_NE(std::find(r.begin(), r.end(), "/mirror/index.json"), r.end());
    EXPECT_TRUE(requestedAny("/mirror-flat/serilog/4.0.0/serilog.4.0.0.nupkg"));
    EXPECT_FALSE(requestedAny("/v3/index.json"));
}

TEST_F(DotnetTest, DOTNET001_S06_ASourceWithoutHttpsIsRefused) {
    ASSERT_EQ(lock().code, 0);
    clientConf = "\nnuget {\n  source = \"http://nuget.example.com/v3/index.json\"\n}\n";
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 2) << printed;
    expectAll(errors(r), {"client.conf:3:", "http://nuget.example.com/v3/index.json"});
    EXPECT_TRUE(requests().empty());
}

TEST_F(DotnetTest, DOTNET001_S08_AFloatingVersionIsAnEvaluationError) {
    toolchain("[\"Serilog/4.*\"]");
    auto r = run({"app"});
    ASSERT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"rules/dotnet.rules:4:", "\"net8\"", "Serilog/4.*"});
}

TEST_F(DotnetTest, DOTNET001_S09_AMachineWithoutAMatchingSdkFailsBeforeTheBuildStarts) {
    ASSERT_EQ(lock().code, 0);
    write("rules/dotnet.rules", ReadFile(Join(ws, "rules/dotnet.rules")).replace(ReadFile(Join(ws, "rules/dotnet.rules")).find("\"8\""), 3, "\"6\""));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 2) << printed;
    expectAll(errors(r), {"\"net8\"", "version 6", "8.0."});
    EXPECT_TRUE(requests().empty());
}

TEST_F(DotnetTest, DOTNET001_S10_APackageWithAPathThatEscapesItsDirectoryIsRefused) {
    ASSERT_EQ(lock().code, 0);
    // The lock pins the package with the hash of the file that escapes.
    package("Serilog", "4.0.0", {}, {{"lib/net8.0/Serilog.dll", assemblies->serilog}, {"../../evil.dll", "evil"}});
    const std::string evil = nupkgOf("Serilog", "4.0.0");
    std::string text = ReadFile(Join(ws, "rules/nuget.lock"));
    auto parsed = dotnet::ParseLock(text);
    ASSERT_TRUE(std::holds_alternative<dotnet::Lock>(parsed));
    auto l = std::get<dotnet::Lock>(parsed);
    l.entries.at("Serilog/4.0.0").sha512 = dotnet::Sha512Base64(evil);
    write("rules/nuget.lock", dotnet::WriteLock(l));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"Serilog", "4.0.0", "../../evil.dll"});
    EXPECT_FALSE(IsRegular(Join(ws, ".jolt/out/evil.dll")));
}

// ---- DOTNET-002

class NugetLockTest : public DotnetTest {
protected:
    void SetUp() override {
        DotnetTest::SetUp();
        if (IsSkipped()) return;
        toolchain("[\"Example.App/1.0.0\"]");
        app({{"Example.Util", "[1.2.0, )"}, {"Example.Json", "[2.0.0, )"}});
        json({{"Example.Util", "[1.5.0, )"}});
        for (const char* v : {"1.2.0", "1.5.0", "1.9.0"}) package("Example.Util", v, {}, {{"lib/net8.0/Example.Util.dll", "util"}});
        package("Example.Legacy", "1.0.0", {}, {{"lib/net462/Example.Legacy.dll", "legacy"}});
    }
    void app(const std::vector<std::pair<std::string, std::string>>& net8) {
        package("Example.App", "1.0.0", {{"net8.0", net8}, {"net462", {{"Example.Legacy", "[1.0.0, )"}}}}, {{"lib/net8.0/Example.App.dll", "app"}});
    }
    void json(const std::vector<std::pair<std::string, std::string>>& deps, const std::string& lib = "lib/netstandard2.0/Example.Json.dll") {
        package("Example.Json", "2.0.0", {{"netstandard2.0", deps}}, {{lib, "json"}});
    }
    std::optional<dotnet::Lock> written() {
        const std::string p = Join(ws, "rules/nuget.lock");
        if (!IsRegular(p)) return std::nullopt;
        auto l = dotnet::ParseLock(ReadFile(p));
        if (!std::holds_alternative<dotnet::Lock>(l)) return std::nullopt;
        return std::get<dotnet::Lock>(l);
    }
};

TEST_F(NugetLockTest, DOTNET002_S01_TheClosureIsResolvedForTheTargetFramework) {
    auto l = lock();
    ASSERT_EQ(l.code, 0) << l.errors << l.out;
    auto w = written();
    ASSERT_TRUE(w);
    std::vector<std::string> keys;
    for (const auto& [k, e] : w->entries) keys.push_back(k);
    EXPECT_EQ(keys, (std::vector<std::string>{"Example.App/1.0.0", "Example.Json/2.0.0", "Example.Util/1.5.0"}));
    EXPECT_EQ(w->entries.at("Example.App/1.0.0").deps, (std::vector<std::string>{"Example.Json/2.0.0", "Example.Util/1.5.0"}));
    EXPECT_EQ(w->entries.at("Example.Json/2.0.0").deps, (std::vector<std::string>{"Example.Util/1.5.0"}));
    EXPECT_EQ(w->entries.at("Example.Util/1.5.0").sha512, dotnet::Sha512Base64(nupkgOf("Example.Util", "1.5.0")));
    EXPECT_EQ(w->target_framework, "net8.0");
    EXPECT_EQ(w->input_hash, dotnet::InputHash({"Example.App/1.0.0"}, "net8.0"));
    expectAll(l.out, {"added Example.App 1.0.0", "added Example.Json 2.0.0", "added Example.Util 1.5.0", "rules/nuget.lock: 3 packages"});
    EXPECT_FALSE(requestedAny("example.legacy.1.0.0.nupkg"));
}

TEST_F(NugetLockTest, DOTNET002_S02_AVersionWrittenInTheDefinitionWins) {
    toolchain("[\"Example.App/1.0.0\", \"Example.Util/1.9.0\"]");
    auto l = lock();
    ASSERT_EQ(l.code, 0) << l.errors;
    auto w = written();
    ASSERT_TRUE(w);
    EXPECT_TRUE(w->entries.contains("Example.Util/1.9.0"));
    EXPECT_FALSE(w->entries.contains("Example.Util/1.5.0"));
    EXPECT_EQ(w->entries.at("Example.Json/2.0.0").deps, (std::vector<std::string>{"Example.Util/1.9.0"}));
}

TEST_F(NugetLockTest, DOTNET002_S03_AVersionAboveARequestedRangeIsAWarning) {
    json({{"Example.Util", "[1.5.0, 1.8.0)"}});
    toolchain("[\"Example.App/1.0.0\", \"Example.Util/1.9.0\"]");
    auto l = lock();
    ASSERT_EQ(l.code, 0) << l.errors;
    expectAll(l.out, {"warning:", "Example.Util", "[1.5.0, 1.8.0)", "Example.Json/2.0.0"});
    auto w = written();
    ASSERT_TRUE(w);
    EXPECT_TRUE(w->entries.contains("Example.Util/1.9.0"));
}

TEST_F(NugetLockTest, DOTNET002_S04_RangesThatNoVersionSatisfiesTogetherAreAnError) {
    app({{"Example.Util", "[1.2.0, 1.3.0)"}, {"Example.Json", "[2.0.0, )"}});
    auto l = lock();
    ASSERT_EQ(l.code, 1) << l.out;
    expectAll(l.errors, {"\"net8\"", "Example.Util", "[1.2.0, 1.3.0)", "[1.5.0, )", "Example.App/1.0.0", "Example.Json/2.0.0"});
    EXPECT_FALSE(IsRegular(Join(ws, "rules/nuget.lock")));
}

TEST_F(NugetLockTest, DOTNET002_S05_LockingTheSameInputsAgainGivesTheSameFile) {
    ASSERT_EQ(lock().code, 0);
    const std::string first = ReadFile(Join(ws, "rules/nuget.lock"));
    auto l = lock();
    ASSERT_EQ(l.code, 0) << l.errors;
    EXPECT_EQ(ReadFile(Join(ws, "rules/nuget.lock")), first);
    EXPECT_NE(l.out.find("rules/nuget.lock is unchanged"), std::string::npos) << l.out;
}

TEST_F(NugetLockTest, DOTNET002_S06_AMissingPackageNamesTheChainAndLeavesTheLockUnchanged) {
    ASSERT_EQ(lock().code, 0);
    const std::string before = ReadFile(Join(ws, "rules/nuget.lock"));
    {
        std::lock_guard l(mu);
        served.erase("/flat/example.util/1.5.0/example.util.nuspec");
    }
    auto l = lock();
    ASSERT_EQ(l.code, 1) << l.out;
    expectAll(l.errors, {"\"net8\"", "Example.Util/1.5.0", "Example.App/1.0.0 > Example.Json/2.0.0 > Example.Util/1.5.0"});
    EXPECT_EQ(ReadFile(Join(ws, "rules/nuget.lock")), before);
}

TEST_F(NugetLockTest, DOTNET002_S07_APackageWithoutAssetsForTheTargetFrameworkIsAnError) {
    json({{"Example.Util", "[1.5.0, )"}}, "lib/net462/Example.Json.dll");
    auto l = lock();
    ASSERT_EQ(l.code, 1) << l.out;
    expectAll(l.errors, {"Example.Json/2.0.0", "net8.0", "net462"});
}

TEST_F(NugetLockTest, DOTNET002_S08_PackageIdsAreMatchedWithoutRegardToCase) {
    json({{"example.util", "[1.5.0, )"}});
    auto l = lock();
    ASSERT_EQ(l.code, 0) << l.errors;
    auto w = written();
    ASSERT_TRUE(w);
    std::size_t utils = 0;
    for (const auto& [k, e] : w->entries) utils += dotnet::Lower(e.id) == "example.util";
    EXPECT_EQ(utils, 1u);
    EXPECT_TRUE(w->entries.contains("Example.Util/1.5.0"));
}

TEST_F(NugetLockTest, DOTNET002_S09_AToolchainThatIsntADotnetToolchainWithPackagesIsAnError) {
    auto l = lock({"gcc"});
    EXPECT_NE(l.code, 0);
    EXPECT_NE(l.errors.find("\"gcc\""), std::string::npos) << l.errors;
    EXPECT_FALSE(IsRegular(Join(ws, "rules/nuget.lock")));
    l = lock({"nosuch"});
    EXPECT_NE(l.code, 0);
    EXPECT_NE(l.errors.find("\"nosuch\""), std::string::npos) << l.errors;
}

// ---- DOTNET-003

TEST_F(DotnetTest, DOTNET003_S01_ALibraryIsCompiledAgainstItsNuGetPackages) {
    ASSERT_EQ(lock().code, 0);
    auto r = run({"text"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(out("text/dotnet/text.dll")));
    EXPECT_TRUE(IsRegular(out("text/dotnet/text.pdb")));
    EXPECT_TRUE(requestedAny("humanizer.core.2.14.1.nupkg"));
}

TEST_F(DotnetTest, DOTNET003_S02_AnExecutableRunsWithItsDependenciesAssemblies) {
    ASSERT_EQ(lock().code, 0);
    auto r = run({"greeter"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string launcher = out("greeter/bin/greeter");
    ASSERT_TRUE(IsRegular(launcher)) << printed;
    for (const char* f : {"greeter.dll", "greeter.pdb", "greeter.runtimeconfig.json", "text.dll", "Humanizer.dll"}) {
        EXPECT_TRUE(IsRegular(out(std::string("greeter/bin/lib/") + f))) << f;
    }
    auto cmd = gopp::os::exec::Command(launcher, "ada_lovelace");
    // Its own HOME, so that dotnet leaves nothing in the user's.
    cmd->Env = gopp::slice<gopp::string>{gopp::string("DOTNET_ROOT=" + sdk->root), gopp::string("PATH=/nonexistent"),
                                         gopp::string("HOME=" + base), gopp::string("DOTNET_CLI_TELEMETRY_OPTOUT=1"),
                                         gopp::string("DOTNET_NOLOGO=1"), gopp::string("DOTNET_SKIP_FIRST_TIME_EXPERIENCE=1"),
                                         gopp::string("DOTNET_GENERATE_ASPNET_CERTIFICATE=false")};
    auto [o, err] = cmd->CombinedOutput();
    ASSERT_FALSE(err) << gopp::asStringView(o);
    EXPECT_EQ(std::string(gopp::asStringView(o)), "Hello, Ada lovelace!\n");
}

TEST_F(DotnetTest, DOTNET003_S03_TheSameInputsGiveAByteIdenticalAssembly) {
    ASSERT_EQ(lock().code, 0);
    ASSERT_EQ(run({"text"}).exit_code, 0) << printed;
    const std::string dll = ReadFile(out("text/dotnet/text.dll")), pdb = ReadFile(out("text/dotnet/text.pdb"));
    auto r = run({"text"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ReadFile(out("text/dotnet/text.dll")) == dll);
    EXPECT_TRUE(ReadFile(out("text/dotnet/text.pdb")) == pdb);
}

TEST_F(DotnetTest, DOTNET003_S04_ChangingALibrarysSourceCompilesItsDependentsAgain) {
    ASSERT_EQ(lock().code, 0);
    auto first = run({"greeter"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    words("        public static int Count => 2;\n");
    auto again = run({"greeter"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_NE(fingerprint(first, "dotnet.compile", "text"), fingerprint(again, "dotnet.compile", "text"));
    EXPECT_NE(fingerprint(first, "dotnet.compile", "greeter"), fingerprint(again, "dotnet.compile", "greeter"));
    EXPECT_EQ(fingerprint(first, "dotnet.packages"), fingerprint(again, "dotnet.packages"));
    EXPECT_FALSE(requestedAny(".nupkg"));
}

TEST_F(DotnetTest, DOTNET003_S05_ACompileErrorFailsTheJobWithCscsOutput) {
    ASSERT_EQ(lock().code, 0);
    write("text/src/Words.cs", "using Humanizer;\n\nnamespace Text {\n    public static class Words {\n        public static string Name(string s) => s.Humanize();\n\n"
                               "        public static int Broken( => 1;\n    }\n}\n");
    auto r = run({"text"});
    ASSERT_EQ(r.exit_code, 1) << printed;
    expectAll(errors(r), {"csc exited", "Words.cs(7,"});
}

TEST_F(DotnetTest, DOTNET003_S06_ANuGetPackageThatIsntInTheLockIsAnEvaluationError) {
    ASSERT_EQ(lock().code, 0);
    write("text/jolt.build", "task text {\n  use rule.dotnet.library {\n    sources = [\"src/Words.cs\"]\n    nuget   = [\"Serilog.Extensions\"]\n  }\n}\n");
    auto r = run({"text"});
    ASSERT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"text/jolt.build:", "\"text\"", "Serilog.Extensions", "\"net8\"", "add it to the toolchain's packages and run jolt generate nuget.lock"});
}

TEST_F(DotnetTest, DOTNET003_S07_TheTargetingPacksSourceGeneratorsRun) {
    ASSERT_EQ(lock().code, 0);
    write("text/src/Context.cs", R"(using System.Text.Json.Serialization;

namespace Text {
    public class Word { public string Value { get; set; } = ""; }

    [JsonSerializable(typeof(Word))]
    public partial class WordContext : JsonSerializerContext { }
}
)");
    write("text/jolt.build", "task text {\n  use rule.dotnet.library {\n    sources = [\"src/Words.cs\", \"src/Context.cs\"]\n    nuget   = [\"Humanizer.Core\"]\n  }\n}\n");
    auto r = run({"text"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
}

TEST_F(DotnetTest, DOTNET003_S08_AnotherTaskRunsTheProgramAsAToolWithTheDotnetRuntime) {
    ASSERT_EQ(lock().code, 0);
    write("rules/banner.rules", R"(rule banner {
  tool greeter = task greeter
  job {
    outputs = ["banner.txt"]
    run     = ["${greeter}", "grace", "${out}/banner.txt"]
  }
  export banner { files = outputs(".txt") }
}
)");
    write("banner/jolt.build", "task banner {\n  use rule.banner\n}\n");
    auto r = run({"banner"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(out("banner/banner/banner.txt")), "Hello, Grace!\n");
}

TEST_F(DotnetTest, DOTNET003_S09_AConfigurationWithoutADotnetToolchainIsAnError) {
    ASSERT_EQ(lock().code, 0);
    auto r = run({"text@linux-amd64-plain"});
    ASSERT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"\"text\"", "rule.dotnet.library", "\"linux-amd64-plain\"", "names no dotnet toolchain"});
}

TEST_F(DotnetTest, DOTNET003_S10_TwoTaskAssembliesWithOneFileNameAreAnError) {
    ASSERT_EQ(lock().code, 0);
    // Task names are dotted (DSL-001): util.text stands for the
    // scenario's util/text.
    write("util/text/jolt.build", "task util.text {\n  use rule.dotnet.library {\n    sources = [\"Other.cs\"]\n    name    = \"text\"\n  }\n}\n");
    write("util/text/Other.cs", "namespace Other { public static class O { } }\n");
    write("greeter/jolt.build", "task greeter {\n  requires = [text, util.text]\n  use rule.dotnet.executable {\n    sources = [\"src/Program.cs\"]\n  }\n}\n");
    auto r = run({"greeter"});
    ASSERT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"\"greeter\"", "\"text\"", "\"util.text\""});
}
