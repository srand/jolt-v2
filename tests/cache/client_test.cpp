// The shared cache's client (src/cache/client, src/cache/remote) against a
// real server in process (CACHE-002, SEC-001, contracts/cache.proto): what
// a build and a worker do with it, and what happens when the cache is
// unreachable, refuses the token or can't store an upload.
#include "cache/client.hpp"
#include "files/paths.hpp"
#include "cache/local.hpp"
#include "cache/remote.hpp"
#include "cache/testserver.hpp"
#include "ident/hash.hpp"
#include "sec/client.hpp"
#include "sec/testcert.hpp"
#include "util/clock.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>

namespace certs = jolt::testing::certs;
namespace codes = gopp::grpc::codes;
using jolt::cache::CallError;
using jolt::cache::Client;
using jolt::cache::ClientOptions;
using jolt::cache::Failure;
using jolt::cache::FailureOf;
using jolt::cache::SharedCache;
using jolt::cache::SharedCacheOptions;
using jolt::ident::Digest;
using jolt::ident::HashBytes;
using jolt::sec::Role;
using jolt::testing::TestCacheServer;

namespace {

// Paths are strings (ADR-0021): b below a, as filepath::Join joins them.
template <typename... S>
std::string join(const S&... parts) {
    return jolt::paths::Join(std::string_view(parts)...).str();
}

[[maybe_unused]] std::string readFile(const std::string& p) {
    auto [data, err] = gopp::os::ReadFile(p);
    return err ? std::string() : std::string(gopp::asStringView(data));
}

[[maybe_unused]] void writeFile(const std::string& p, std::string_view content) {
    (void)gopp::os::MkdirAll(jolt::paths::Dir(p), 0777);
    (void)gopp::os::WriteFile(p, content, 0666);
}

[[maybe_unused]] void mkdirs(const std::string& p) { (void)gopp::os::MkdirAll(p, 0777); }
[[maybe_unused]] void removeAll(const std::string& p) { (void)gopp::os::RemoveAll(p); }
[[maybe_unused]] void createLink(const std::string& target, const std::string& link) { ASSERT_FALSE(gopp::os::Symlink(target, link)) << link; }
[[maybe_unused]] bool exists(const std::string& p) { return !gopp::os::Stat(p).second; }
[[maybe_unused]] bool isDir(const std::string& p) {
    auto [fi, err] = gopp::os::Stat(p);
    return !err && fi->IsDir();
}
[[maybe_unused]] bool isRegular(const std::string& p) {
    auto [fi, err] = gopp::os::Stat(p);
    return !err && fi->Mode().IsRegular();
}
[[maybe_unused]] bool isSymlink(const std::string& p) {
    auto [fi, err] = gopp::os::Lstat(p);
    return !err && (fi->Mode() & gopp::os::ModeSymlink);
}
[[maybe_unused]] std::string readLink(const std::string& p) { return jolt::paths::Readlink(p).first.str(); }
// A directory with no entries.
[[maybe_unused]] bool isEmptyDir(const std::string& p) {
    auto [entries, err] = gopp::os::ReadDir(p);
    return !err && entries.empty();
}
// The permission bits of the file, following links.
[[maybe_unused]] gopp::uint32 permOf(const std::string& p) {
    auto [fi, err] = gopp::os::Stat(p);
    return err ? 0 : static_cast<gopp::uint32>(fi->Mode().Perm());
}

Digest fp(std::uint8_t n) {
    Digest d{};
    d.fill(n);
    return d;
}

std::unique_ptr<Client> dial(const std::string& url, const std::string& token, std::string_view ca = certs::Ca1,
                             std::chrono::milliseconds timeout = std::chrono::milliseconds(10000)) {
    auto c = Client::Dial(ClientOptions{url, std::string(ca), token, timeout});
    EXPECT_TRUE(std::holds_alternative<std::unique_ptr<Client>>(c)) << std::get<std::string>(c);
    return std::move(std::get<std::unique_ptr<Client>>(c));
}

// Lines printed by a SharedCache, collected safely.
struct Printed {
    gopp::sync::Mutex mu;
    std::vector<std::string> lines;
    std::function<void(const std::string&)> fn() {
        return [this](const std::string& l) {
            std::lock_guard g(mu);
            lines.push_back(l);
        };
    }
    std::vector<std::string> containing(std::string_view part) {
        std::lock_guard g(mu);
        std::vector<std::string> out;
        for (const auto& l : lines) {
            if (l.find(part) != std::string::npos) out.push_back(l);
        }
        return out;
    }
    std::string all() {
        std::lock_guard g(mu);
        std::string out;
        for (const auto& l : lines) out += l;
        return out;
    }
};

class ClientTest : public ::testing::Test {
protected:
    std::string dir;
    std::unique_ptr<TestCacheServer> server;

    void SetUp() override {
        dir = join(gopp::os::TempDir(),
                   "jolt-client-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        removeAll(dir);
        mkdirs(dir);
        JOLT_SKIP_WITHOUT_SHARED_CACHE();
        server = std::make_unique<TestCacheServer>(join(dir, "server"));
    }
    void TearDown() override {
        server.reset();
        removeAll(dir);
    }

    // A local cache with the artifact of fingerprint f: files and output.
    std::unique_ptr<jolt::cache::LocalCache> local(const std::string& name) {
        auto lc = jolt::cache::LocalCache::Open(join(dir, name));
        return std::move(std::get<std::unique_ptr<jolt::cache::LocalCache>>(lc));
    }
    void store(jolt::cache::LocalCache& lc, const Digest& f, const std::map<std::string, std::string>& files, const std::string& output) {
        std::string src = join(dir, ("src-" + jolt::ident::Hex(f).substr(0, 8)));
        std::vector<std::string> names;
        for (const auto& [p, c] : files) {
            writeFile(join(src, p), c);
            names.push_back(p);
        }
        ASSERT_FALSE(lc.Store(jolt::ident::Hex(f), src, names, output));
    }
    SharedCacheOptions options(jolt::cache::LocalCache& lc, const std::string& token, Printed& printed, std::string url = {}) {
        SharedCacheOptions o;
        o.url = url.empty() ? server->Url() : url;
        o.ca_pem = std::string(certs::Ca1);
        o.token = token;
        o.local = &lc;
        o.print = printed.fn();
        o.timeout = std::chrono::milliseconds(500);
        o.retry = std::chrono::milliseconds(800);
        return o;
    }
};

}  // namespace

// ------------------------------------------------------------- the client

TEST_F(ClientTest, CACHE002_AnArtifactUploadedIsAHitAndDownloadsWithItsFilesFlagsAndOutput) {
    server->Start();
    auto ci = dial(server->Url(), server->Token(Role::ci));
    // A small file, a large one streamed in chunks, and two files with the
    // same content.
    std::string big;
    for (int i = 0; i < (3 << 20) + 17; ++i) big.push_back(static_cast<char>(i * 31 + i / 7));
    std::string src = join(dir, "src");
    writeFile(join(src, "a.txt"), "alpha\n");
    writeFile(join(src, "bin/tool"), big);
    writeFile(join(src, "copy/a.txt"), "alpha\n");
    std::vector<jolt::cache::FileEntry> files = {
        {"a.txt", 6, HashBytes("alpha\n"), false},
        {"bin/tool", big.size(), HashBytes(big), true},
        {"copy/a.txt", 6, HashBytes("alpha\n"), false},
    };
    auto build = jolt::cache::NewBuildId();
    CallError up = ci->UploadArtifact(build, fp(1), src, files, "compiled\n");
    ASSERT_FALSE(up) << up.String();

    auto dev = dial(server->Url(), server->Token(Role::developer));
    auto hits = dev->Lookup(jolt::cache::NewBuildId(), {{fp(1), std::nullopt}, {fp(2), std::nullopt}});
    ASSERT_TRUE(std::holds_alternative<std::vector<bool>>(hits)) << std::get<CallError>(hits).String();
    EXPECT_EQ(std::get<std::vector<bool>>(hits), (std::vector<bool>{true, false}));

    auto got = dev->DownloadArtifact(fp(1), join(dir, "down"));
    ASSERT_TRUE(std::holds_alternative<Client::Downloaded>(got)) << std::get<CallError>(got).String();
    EXPECT_EQ(std::get<Client::Downloaded>(got).output, "compiled\n");
    EXPECT_EQ(readFile(join(dir, "down", "a.txt")), "alpha\n");
    EXPECT_EQ(readFile(join(dir, "down", "copy", "a.txt")), "alpha\n");
    EXPECT_EQ(readFile(join(dir, "down", "bin", "tool")), big);
    EXPECT_NE(permOf(join(dir, "down", "bin", "tool")) & 0100, 0u);
    EXPECT_EQ(permOf(join(dir, "down", "a.txt")) & 0100, 0u);

    // A fingerprint it doesn't hold: NOT_FOUND, which leaves it reachable.
    auto none = dev->DownloadArtifact(fp(2), join(dir, "none"));
    ASSERT_TRUE(std::holds_alternative<CallError>(none));
    EXPECT_EQ(std::get<CallError>(none).code, codes::NotFound);
    EXPECT_EQ(FailureOf(std::get<CallError>(none), false), Failure::failed);
}

TEST_F(ClientTest, CACHE002_S07_SecondUploadOfTheSameFingerprintSucceedsAndChangesNothing) {
    server->Start();
    auto ci = dial(server->Url(), server->Token(Role::ci));
    writeFile(join(dir, "one", "f"), "first");
    writeFile(join(dir, "two", "f"), "second");
    auto build = jolt::cache::NewBuildId();
    ASSERT_FALSE(ci->UploadArtifact(build, fp(3), join(dir, "one"), {{"f", 5, HashBytes("first"), false}}, ""));
    EXPECT_FALSE(ci->UploadArtifact(build, fp(3), join(dir, "two"), {{"f", 6, HashBytes("second"), false}}, ""));
    auto got = ci->DownloadArtifact(fp(3), join(dir, "down"));
    ASSERT_TRUE(std::holds_alternative<Client::Downloaded>(got));
    EXPECT_EQ(readFile(join(dir, "down", "f")), "first");
}

TEST_F(ClientTest, SEC001_S06_AnUploadWithADeveloperTokenIsRefusedAsPermissionDeniedNamingTheRole) {
    server->Start();
    auto dev = dial(server->Url(), server->Token(Role::developer));
    writeFile(join(dir, "src", "f"), "x");
    CallError e = dev->UploadArtifact(jolt::cache::NewBuildId(), fp(4), join(dir, "src"), {{"f", 1, HashBytes("x"), false}}, "");
    EXPECT_EQ(e.code, codes::PermissionDenied) << e.String();
    EXPECT_NE(e.message.find("developer"), std::string::npos) << e.message;
    EXPECT_EQ(FailureOf(e, true), Failure::failed);
    EXPECT_EQ(FailureOf(e, false), Failure::token_refused);
}

TEST_F(ClientTest, CACHE002_FailureOfFollowsTheContract) {
    for (auto c : {codes::Unavailable, codes::Internal, codes::Unknown, codes::DataLoss, codes::DeadlineExceeded}) {
        EXPECT_EQ(FailureOf(CallError{c, ""}, false), Failure::unreachable) << static_cast<int>(c);
        EXPECT_EQ(FailureOf(CallError{c, ""}, true), Failure::unreachable) << static_cast<int>(c);
    }
    EXPECT_EQ(FailureOf(CallError{codes::Unauthenticated, ""}, true), Failure::token_refused);
    EXPECT_EQ(FailureOf(CallError{codes::ResourceExhausted, ""}, true), Failure::failed);
    EXPECT_EQ(FailureOf(CallError{codes::NotFound, ""}, false), Failure::failed);
    EXPECT_EQ(FailureOf(CallError{}, false), Failure::none);
}

TEST_F(ClientTest, CACHE002_S10_ACacheThatDoesntAnswerFailsTheCallWithinTheTimeout) {
    jolt::testing::SilentServer silent;
    auto c = dial(silent.Url(), "jolt_x", certs::Ca1, std::chrono::milliseconds(300));
    auto start = jolt::util::SteadyClock::now();
    auto r = c->Lookup(jolt::cache::NewBuildId(), {{fp(5), std::nullopt}});
    auto took = jolt::util::SteadyClock::now() - start;
    ASSERT_TRUE(std::holds_alternative<CallError>(r));
    EXPECT_EQ(FailureOf(std::get<CallError>(r), false), Failure::unreachable) << std::get<CallError>(r).String();
    EXPECT_LT(took, std::chrono::seconds(5));

    // No listener at all: refused at once, unreachable too.
    auto gone = dial("https://" + jolt::testing::FreeAddr(), "jolt_x");
    auto r2 = gone->Lookup(jolt::cache::NewBuildId(), {{fp(5), std::nullopt}});
    ASSERT_TRUE(std::holds_alternative<CallError>(r2));
    EXPECT_EQ(FailureOf(std::get<CallError>(r2), false), Failure::unreachable) << std::get<CallError>(r2).String();
}

TEST_F(ClientTest, SEC001_S04_ACertificateThatDoesntVerifyEndsTheConnectionBeforeTheToken) {
    server->Start();
    std::string token = server->Token(Role::ci);
    // Trusting only the OS's roots, or another CA: the test CA's
    // certificate doesn't verify.
    for (std::string_view ca : {std::string_view(), certs::Ca2}) {
        auto c = dial(server->Url(), token, ca);
        auto r = c->Lookup(jolt::cache::NewBuildId(), {{fp(6), std::nullopt}});
        ASSERT_TRUE(std::holds_alternative<CallError>(r));
        EXPECT_EQ(FailureOf(std::get<CallError>(r), false), Failure::unreachable) << std::get<CallError>(r).String();
    }
    // No request reached the server, so no token did either.
    EXPECT_FALSE(server->Logged("refused")) << server->Log();
    EXPECT_FALSE(server->Logged(token));
}

TEST_F(ClientTest, SEC001_S04_TLS12IsNeverOffered) {
    auto cfg = jolt::sec::ClientTLS(certs::Ca1);
    ASSERT_TRUE(std::holds_alternative<gopp::tls::Config>(cfg));
    EXPECT_EQ(std::get<gopp::tls::Config>(cfg).MinVersion, gopp::tls::VersionTLS13);
    EXPECT_FALSE(std::get<gopp::tls::Config>(cfg).InsecureSkipVerify);
    auto c = Client::Dial(ClientOptions{"http://127.0.0.1:1", "", "jolt_x"});
    EXPECT_TRUE(std::holds_alternative<std::string>(c));
}

// ------------------------------------------------------ the build's side

TEST_F(ClientTest, CACHE002_S04_FinishWaitsForUploadsAndTheArtifactIsAHitForAnotherMachine) {
    server->Start();
    auto lc = local("local");
    store(*lc, fp(7), {{"lib.a", "archive"}}, "out\n");
    Printed printed;
    auto shared = SharedCache::Open(options(*lc, server->Token(Role::ci), printed));
    shared->Upload("lib cxx.archive lib.a", fp(7));
    shared->Finish();
    EXPECT_EQ(printed.all(), "");
    auto other = local("other");
    Printed p2;
    auto dev = SharedCache::Open(options(*other, server->Token(Role::developer), p2));
    EXPECT_TRUE(dev->Fetch(fp(7), "j"));
    auto a = other->Read(jolt::ident::Hex(fp(7)));
    ASSERT_TRUE(std::holds_alternative<jolt::cache::Artifact>(a));
    EXPECT_EQ(std::get<jolt::cache::Artifact>(a).output, "out\n");
    dev->Finish();
    EXPECT_EQ(p2.all(), "");
}

TEST_F(ClientTest, CACHE004_S02_ALinkSurvivesTheSharedCache) {
    server->Start();
    // CI's local cache holds rootfs's artifact: a file, a link to it and a
    // link to a directory.
    auto lc = local("ci");
    std::string src = join(dir, "src");
    writeFile(join(src, "bin/busybox"), "busybox");
    writeFile(join(src, "usr/lib/libc.so"), "libc");
    createLink("busybox", join(src, "bin/sh"));
    createLink("usr/lib", join(src, "lib"));
    ASSERT_FALSE(lc->Store(jolt::ident::Hex(fp(8)), src, {"bin/busybox", "bin/sh", "usr/lib/libc.so", "lib"}, ""));
    Printed printed;
    auto ci = SharedCache::Open(options(*lc, server->Token(Role::ci), printed));
    ci->Upload("rootfs job bin/", fp(8));
    ci->Finish();
    EXPECT_EQ(printed.all(), "");

    // The manifest lists the links with their targets, and no object for them.
    auto c = dial(server->Url(), server->Token(Role::developer));
    auto m = c->GetArtifact(fp(8));
    ASSERT_TRUE(std::holds_alternative<jolt::cache::SharedArtifact>(m)) << std::get<CallError>(m).String();
    std::map<std::string, std::string> links;
    for (const auto& f : std::get<jolt::cache::SharedArtifact>(m).files) {
        if (f.IsLink()) links[f.path] = f.link_target;
    }
    EXPECT_EQ(links, (std::map<std::string, std::string>{{"bin/sh", "busybox"}, {"lib", "usr/lib"}}));

    // A developer with an empty local cache downloads it, links and all.
    auto other = local("dev");
    Printed p2;
    auto dev = SharedCache::Open(options(*other, server->Token(Role::developer), p2));
    EXPECT_TRUE(dev->Fetch(fp(8), "j"));
    dev->Finish();
    EXPECT_EQ(p2.all(), "");
    ASSERT_FALSE(other->Extract(jolt::ident::Hex(fp(8)), join(dir, "placed")));
    ASSERT_TRUE(isSymlink(join(dir, "placed/bin/sh")));
    EXPECT_EQ(readLink(join(dir, "placed/bin/sh")), std::string("busybox"));
    EXPECT_EQ(readFile(join(dir, "placed/bin/sh")), "busybox");
    EXPECT_EQ(readLink(join(dir, "placed/lib")), std::string("usr/lib"));
    EXPECT_EQ(readFile(join(dir, "placed/lib/libc.so")), "libc");
    // The client's download writes them as links too.
    auto got = c->DownloadArtifact(fp(8), join(dir, "down"));
    ASSERT_TRUE(std::holds_alternative<Client::Downloaded>(got)) << std::get<CallError>(got).String();
    EXPECT_EQ(readLink(join(dir, "down/bin/sh")), std::string("busybox"));
}

TEST_F(ClientTest, CACHE004_TheServerRefusesAnUploadWhoseLinkBreaksTheTargetRule) {
    server->Start();
    auto ci = dial(server->Url(), server->Token(Role::ci));
    std::string src = join(dir, "src");
    writeFile(join(src, "bin/busybox"), "busybox");
    jolt::cache::FileEntry link;
    link.path = "bin/sh";
    link.link_target = "/bin/busybox";
    std::vector<jolt::cache::FileEntry> files = {{"bin/busybox", 7, HashBytes("busybox"), true}, link};
    CallError up = ci->UploadArtifact(jolt::cache::NewBuildId(), fp(9), src, files, "");
    EXPECT_EQ(up.code, codes::InvalidArgument) << up.String();
    EXPECT_NE(up.message.find("\"bin/sh\""), std::string::npos) << up.message;
    EXPECT_NE(up.message.find("\"/bin/busybox\""), std::string::npos) << up.message;
    auto hits = ci->Lookup(jolt::cache::NewBuildId(), {{fp(9), std::nullopt}});
    ASSERT_TRUE(std::holds_alternative<std::vector<bool>>(hits));
    EXPECT_EQ(std::get<std::vector<bool>>(hits), (std::vector<bool>{false}));
}

TEST_F(ClientTest, CACHE005_S02_EmptyDirectoriesSurviveTheSharedCache) {
    server->Start();
    // CI's local cache holds rootfs's artifact: bin/busybox, the empty
    // directories tmp and usr/lib, a link to one of them, and an empty file
    // (whose object is the empty tree object's too).
    auto lc = local("ci");
    std::string src = join(dir, "src");
    writeFile(join(src, "bin/busybox"), "busybox");
    writeFile(join(src, "etc/empty"), "");
    mkdirs(join(src, "tmp"));
    mkdirs(join(src, "usr/lib"));
    createLink("usr/lib", join(src, "lib"));
    ASSERT_FALSE(lc->Store(jolt::ident::Hex(fp(10)), src, {"bin/busybox", "etc/empty", "lib", "tmp", "usr/lib"}, ""));
    Printed printed;
    auto ci = SharedCache::Open(options(*lc, server->Token(Role::ci), printed));
    ci->Upload("rootfs job", fp(10));
    ci->Finish();
    EXPECT_EQ(printed.all(), "");

    // The manifest lists them by path, with nothing else.
    auto c = dial(server->Url(), server->Token(Role::developer));
    auto m = c->GetArtifact(fp(10));
    ASSERT_TRUE(std::holds_alternative<jolt::cache::SharedArtifact>(m)) << std::get<CallError>(m).String();
    std::vector<std::string> dirs;
    for (const auto& f : std::get<jolt::cache::SharedArtifact>(m).files) {
        if (!f.IsDirectory()) continue;
        dirs.push_back(f.path);
        EXPECT_EQ(f.size, 0u);
        EXPECT_FALSE(f.executable);
        EXPECT_EQ(f.hash, jolt::ident::Digest{});
    }
    EXPECT_EQ(dirs, (std::vector<std::string>{"tmp", "usr/lib"}));

    // A developer with an empty local cache downloads it, empty
    // directories and all.
    auto other = local("dev");
    Printed p2;
    auto dev = SharedCache::Open(options(*other, server->Token(Role::developer), p2));
    EXPECT_TRUE(dev->Fetch(fp(10), "j"));
    dev->Finish();
    EXPECT_EQ(p2.all(), "");
    auto a = std::get<jolt::cache::Artifact>(other->Read(jolt::ident::Hex(fp(10))));
    ASSERT_EQ(a.files.size(), 5u);
    ASSERT_FALSE(other->Extract(jolt::ident::Hex(fp(10)), join(dir, "placed")));
    for (const char* d : {"tmp", "usr/lib"}) {
        EXPECT_TRUE(isDir(join(dir, "placed", d))) << d;
        EXPECT_TRUE(isEmptyDir(join(dir, "placed", d))) << d;
    }
    EXPECT_EQ(readLink(join(dir, "placed/lib")), std::string("usr/lib"));
    EXPECT_TRUE(isRegular(join(dir, "placed/etc/empty")));
    EXPECT_EQ(readFile(join(dir, "placed/etc/empty")), "");
    // The client's download creates them too.
    auto got = c->DownloadArtifact(fp(10), join(dir, "down"));
    ASSERT_TRUE(std::holds_alternative<Client::Downloaded>(got)) << std::get<CallError>(got).String();
    EXPECT_TRUE(isDir(join(dir, "down/tmp")));
    EXPECT_TRUE(isEmptyDir(join(dir, "down/usr/lib")));
    EXPECT_TRUE(isRegular(join(dir, "down/etc/empty")));
}

TEST_F(ClientTest, CACHE005_S06_TheServerRefusesAnUploadWithAnEntryBelowAnEmptyDirectory) {
    server->Start();
    auto ci = dial(server->Url(), server->Token(Role::ci));
    std::string src = join(dir, "src");
    writeFile(join(src, "tmp/x"), "x");
    jolt::cache::FileEntry tmp;
    tmp.path = "tmp";
    tmp.directory = true;
    std::vector<jolt::cache::FileEntry> files = {tmp, {"tmp/x", 1, HashBytes("x"), false}};
    CallError up = ci->UploadArtifact(jolt::cache::NewBuildId(), fp(11), src, files, "");
    EXPECT_EQ(up.code, codes::InvalidArgument) << up.String();
    EXPECT_NE(up.message.find("\"tmp\""), std::string::npos) << up.message;
    auto hits = ci->Lookup(jolt::cache::NewBuildId(), {{fp(11), std::nullopt}});
    ASSERT_TRUE(std::holds_alternative<std::vector<bool>>(hits));
    EXPECT_EQ(std::get<std::vector<bool>>(hits), (std::vector<bool>{false}));
}

TEST_F(ClientTest, CACHE002_S02_ADeveloperTokenUploadsNothing) {
    server->Start();
    auto lc = local("local");
    store(*lc, fp(8), {{"f", "dev"}}, "");
    Printed printed;
    auto shared = SharedCache::Open(options(*lc, server->Token(Role::developer), printed));
    shared->Upload("lib job f", fp(8));
    shared->Upload("lib job g", fp(8));
    shared->Finish();
    EXPECT_EQ(printed.all(), "");  // not a failure: it may not write
    EXPECT_FALSE(server->Logged("published")) << server->Log();
    EXPECT_FALSE(server->Logged("PutArtifact")) << server->Log();
    auto c = dial(server->Url(), server->Token(Role::ci));
    auto hits = c->Lookup(jolt::cache::NewBuildId(), {{fp(8), std::nullopt}});
    EXPECT_EQ(std::get<std::vector<bool>>(hits), std::vector<bool>{false});
}

// DIST-006: a dependent cluster job waits for a local job's upload.
TEST_F(ClientTest, DIST006_WaitUploadedReturnsOnceTheArtifactIsAHit) {
    server->Start();
    auto lc = local("local");
    store(*lc, fp(11), {{"f", "pushed"}}, "");
    Printed printed;
    auto shared = SharedCache::Open(options(*lc, server->Token(Role::ci), printed));
    EXPECT_EQ(shared->WaitUploaded(fp(12)), std::nullopt);  // none started
    shared->Upload("app.push job f", fp(11));
    EXPECT_EQ(shared->WaitUploaded(fp(11)), std::nullopt);
    auto c = dial(server->Url(), server->Token(Role::ci));
    auto hits = c->Lookup(jolt::cache::NewBuildId(), {{fp(11), std::nullopt}});
    EXPECT_EQ(std::get<std::vector<bool>>(hits), std::vector<bool>{true});
    shared->Finish();
}

TEST_F(ClientTest, DIST006_WaitUploadedSaysWhyAnUploadFailed) {
    server->Start();
    auto lc = local("local");
    store(*lc, fp(13), {{"f", "pushed"}}, "");
    Printed printed;
    auto shared = SharedCache::Open(options(*lc, server->Token(Role::developer), printed));
    shared->Upload("app.push job f", fp(13));
    auto e = shared->WaitUploaded(fp(13));
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("may not write"), std::string::npos) << *e;
    // Asked again, once the token is known not to write.
    shared->Upload("app.push job f", fp(13));
    e = shared->WaitUploaded(fp(13));
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("may not write"), std::string::npos) << *e;
    // An artifact the local cache doesn't hold.
    auto ci = SharedCache::Open(options(*lc, server->Token(Role::ci), printed));
    ci->Upload("app.push job g", fp(14));
    EXPECT_TRUE(ci->WaitUploaded(fp(14)));
    shared->Finish();
    ci->Finish();
}

TEST_F(ClientTest, CACHE002_S05_AnUploadRefusedForLackOfSpaceWarnsNamingTheJobAndTheReason) {
    server->Config().free_space = [] { return std::optional<std::uint64_t>(0); };
    server->Start();
    auto lc = local("local");
    store(*lc, fp(9), {{"f", "too big"}}, "");
    Printed printed;
    auto shared = SharedCache::Open(options(*lc, server->Token(Role::ci), printed));
    shared->Upload("lib/compile", fp(9));
    shared->Finish();
    auto w = printed.containing("lib/compile");
    ASSERT_EQ(w.size(), 1u) << printed.all();
    EXPECT_NE(w[0].find("warning"), std::string::npos) << w[0];
    EXPECT_NE(w[0].find("out of space"), std::string::npos) << w[0];
    // Only the upload failed: the cache stays reachable.
    EXPECT_TRUE(printed.containing("unreachable").empty()) << printed.all();
}

TEST_F(ClientTest, CACHE002_S15_AnUploadThatDoesntFitInTheMinimumFreeSpaceIsRefused) {
    constexpr std::uint64_t GiB = 1ull << 30;
    auto free = std::make_shared<std::atomic<std::uint64_t>>(50 * GiB);
    server->Config().fs_size = [] { return std::optional<std::uint64_t>(100 * GiB); };
    server->Config().free_space = [free] { return std::optional<std::uint64_t>(free->load()); };
    server->Config().min_free = 10 * GiB;
    server->Start();
    auto lc = local("local");
    store(*lc, fp(8), {{"f", "held"}}, "");
    store(*lc, fp(9), {{"f", "lib"}}, "");
    Printed printed;
    auto shared = SharedCache::Open(options(*lc, server->Token(Role::ci), printed));
    shared->Upload("app/compile", fp(8));
    EXPECT_FALSE(shared->WaitUploaded(fp(8)));
    // Every artifact in the cache is held by a build.
    auto dev = dial(server->Url(), server->Token(Role::developer));
    auto held = dev->Lookup(jolt::cache::NewBuildId(), {{fp(8), std::nullopt}});
    ASSERT_TRUE(std::holds_alternative<std::vector<bool>>(held)) << std::get<CallError>(held).String();
    EXPECT_EQ(std::get<std::vector<bool>>(held), (std::vector<bool>{true}));
    // Other files leave 9 GiB free.
    *free = 9 * GiB;
    shared->Upload("lib/compile", fp(9));
    auto e = shared->WaitUploaded(fp(9));
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("the shared cache is out of space"), std::string::npos) << *e;
    shared->Finish();
    auto w = printed.containing("lib/compile");
    ASSERT_EQ(w.size(), 1u) << printed.all();
    EXPECT_NE(w[0].find("warning"), std::string::npos) << w[0];
    EXPECT_NE(w[0].find("out of space"), std::string::npos) << w[0];
    EXPECT_TRUE(printed.containing("unreachable").empty()) << printed.all();
    // A lookup of it misses; the held artifact is still there.
    auto hits = dev->Lookup(jolt::cache::NewBuildId(), {{fp(9), std::nullopt}, {fp(8), std::nullopt}});
    ASSERT_TRUE(std::holds_alternative<std::vector<bool>>(hits)) << std::get<CallError>(hits).String();
    EXPECT_EQ(std::get<std::vector<bool>>(hits), (std::vector<bool>{false, true}));
}

TEST_F(ClientTest, CACHE002_S10_AnUnreachableCachePrintsOneWarningAndLookupsMiss) {
    jolt::testing::SilentServer silent;
    auto lc = local("local");
    store(*lc, fp(10), {{"f", "x"}}, "");
    Printed printed;
    SharedCacheOptions o = options(*lc, "jolt_x", printed, silent.Url());
    o.timeout = std::chrono::milliseconds(200);
    o.retry = std::chrono::milliseconds(300);
    auto shared = SharedCache::Open(o);
    EXPECT_FALSE(shared->Fetch(fp(11), "j"));
    EXPECT_FALSE(shared->Fetch(fp(12), "j"));  // marked unreachable: not tried
    shared->Upload("lib/compile", fp(10));
    gopp::time::Sleep(400 * gopp::time::Millisecond);
    EXPECT_FALSE(shared->Fetch(fp(13), "j"));  // tried again, unreachable again
    shared->Finish();
    auto w = printed.containing(silent.Url());
    ASSERT_EQ(w.size(), 1u) << printed.all();
    EXPECT_NE(w[0].find("warning"), std::string::npos);
    EXPECT_EQ(printed.lines.size(), 1u) << printed.all();
}

TEST_F(ClientTest, CACHE002_AnInterruptStopsTheWaitingForUploads) {
    // An upload to a cache that doesn't answer takes the whole timeout; an
    // interrupt (ENGINE-003) ends Finish's wait for it at once, and no
    // upload starts after it.
    jolt::testing::SilentServer silent;
    auto lc = local("local");
    store(*lc, fp(20), {{"f", "x"}}, "");
    Printed printed;
    SharedCacheOptions o = options(*lc, "jolt_x", printed, silent.Url());
    o.timeout = std::chrono::milliseconds(4000);
    auto shared = SharedCache::Open(o);
    shared->Upload("lib/compile", fp(20));
    gopp::go([s = shared.get()] {
        gopp::time::Sleep(200 * gopp::time::Millisecond);
        s->Drop();
    });
    auto start = jolt::util::SteadyClock::now();
    shared->Finish();
    EXPECT_LT(jolt::util::SteadyClock::now() - start, std::chrono::milliseconds(2500));
    shared->Upload("lib/link", fp(20));
    auto why = shared->WaitUploaded(fp(20));
    ASSERT_TRUE(why.has_value());
    EXPECT_NE(why->find("ended"), std::string::npos) << *why;
}

TEST_F(ClientTest, ENGINE003_AStoppedBuildCancelsAFetchAtOnce) {
    // A lookup in a cache that doesn't answer takes the whole timeout; once
    // the build stops (ENGINE-003 rule 14) it ends at once, as a miss, and
    // the cache isn't taken for unreachable.
    jolt::testing::SilentServer silent;
    auto lc = local("local");
    Printed printed;
    SharedCacheOptions o = options(*lc, "jolt_x", printed, silent.Url());
    o.timeout = std::chrono::milliseconds(10000);
    auto shared = SharedCache::Open(o);
    auto [ctx, cancel] = gopp::context::WithCancel(gopp::context::Background());
    gopp::go([cancel] {
        gopp::time::Sleep(200 * gopp::time::Millisecond);
        cancel();
    });
    auto start = jolt::util::SteadyClock::now();
    EXPECT_FALSE(shared->Fetch(fp(30), "j", ctx));
    EXPECT_LT(jolt::util::SteadyClock::now() - start, std::chrono::milliseconds(2000));
    EXPECT_TRUE(printed.lines.empty()) << printed.all();
    // Not tried once the build has stopped.
    start = jolt::util::SteadyClock::now();
    EXPECT_FALSE(shared->Fetch(fp(31), "j", ctx));
    EXPECT_LT(jolt::util::SteadyClock::now() - start, std::chrono::milliseconds(500));
    shared->Finish();
}

TEST_F(ClientTest, CACHE002_S11_TheClientTriesTheCacheAgainAfterTheRetryDelay) {
    std::string addr = jolt::testing::FreeAddr();
    server->Config().listen = addr;
    std::string token = server->Token(Role::ci);
    auto lc = local("local");
    Printed printed;
    SharedCacheOptions o = options(*lc, token, printed, "https://" + addr);
    o.retry = std::chrono::milliseconds(1000);
    auto shared = SharedCache::Open(o);
    EXPECT_FALSE(shared->Fetch(fp(14), "j"));
    ASSERT_EQ(printed.containing("unreachable").size(), 1u) << printed.all();
    server->Start();
    // Within the delay, it isn't asked.
    EXPECT_FALSE(shared->Fetch(fp(14), "j"));
    EXPECT_TRUE(printed.containing("reachable again").empty());
    gopp::time::Sleep(1100 * gopp::time::Millisecond);
    EXPECT_FALSE(shared->Fetch(fp(14), "j"));  // asked: a miss
    auto again = printed.containing("reachable again");
    ASSERT_EQ(again.size(), 1u) << printed.all();
    EXPECT_NE(again[0].find(o.url), std::string::npos);
    shared->Finish();
}

TEST_F(ClientTest, CACHE002_S12_ARefusedTokenMakesTheCacheUnreachableWithOneWarningWithoutTheToken) {
    std::string token = server->Token(Role::ci);
    server->RevokeAll();
    server->Start();
    auto lc = local("local");
    store(*lc, fp(15), {{"f", "x"}}, "");
    Printed printed;
    auto shared = SharedCache::Open(options(*lc, token, printed));
    EXPECT_FALSE(shared->Fetch(fp(16), "j"));
    EXPECT_FALSE(shared->Fetch(fp(17), "j"));
    shared->Upload("lib/compile", fp(15));
    shared->Finish();
    ASSERT_EQ(printed.lines.size(), 1u) << printed.all();
    EXPECT_NE(printed.lines[0].find(server->Url()), std::string::npos) << printed.lines[0];
    EXPECT_NE(printed.lines[0].find("refused the token"), std::string::npos) << printed.lines[0];
    EXPECT_EQ(printed.all().find(token), std::string::npos);
    EXPECT_EQ(printed.all().find(token.substr(5)), std::string::npos);
}

TEST_F(ClientTest, SEC001_S10_WithoutATokenTheCacheIsUnreachableWithAWarning) {
    server->Start();
    auto lc = local("local");
    Printed printed;
    SharedCacheOptions o = options(*lc, "", printed);
    o.token.reset();
    auto shared = SharedCache::Open(o);
    EXPECT_FALSE(shared->Fetch(fp(18), "j"));
    EXPECT_FALSE(shared->Fetch(fp(19), "j"));
    shared->Finish();
    ASSERT_EQ(printed.lines.size(), 1u) << printed.all();
    EXPECT_NE(printed.lines[0].find("no token is configured"), std::string::npos) << printed.lines[0];
}

TEST_F(ClientTest, CACHE002_S09_AHitIsHeldWhileTheBuildNeedsItAndReleasedOnceDownloaded) {
    server->Config().size_limit = 1;  // everything unheld is evicted
    server->Start();
    auto ci = dial(server->Url(), server->Token(Role::ci));
    writeFile(join(dir, "a", "f"), "held");
    writeFile(join(dir, "b", "f"), "free");
    ASSERT_FALSE(ci->UploadArtifact(jolt::cache::NewBuildId(), fp(20), join(dir, "a"), {{"f", 4, HashBytes("held"), false}}, ""));
    // Another build's lookup holds fp(20): it survives eviction.
    auto other = jolt::cache::NewBuildId();
    auto hits = ci->Lookup(other, {{fp(20), std::nullopt}});
    ASSERT_EQ(std::get<std::vector<bool>>(hits), std::vector<bool>{true});
    ASSERT_FALSE(ci->UploadArtifact(jolt::cache::NewBuildId(), fp(21), join(dir, "b"), {{"f", 4, HashBytes("free"), false}}, ""));
    auto lc = local("local");
    Printed printed;
    auto shared = SharedCache::Open(options(*lc, server->Token(Role::developer), printed));
    // This build's hit on fp(21) is downloaded, then released.
    EXPECT_TRUE(shared->Fetch(fp(21), "j"));
    EXPECT_TRUE(lc->Contains(jolt::ident::Hex(fp(21))));
    server->Store().EvictToLimit();
    auto after = ci->Lookup(jolt::cache::NewBuildId(), {{fp(20), std::nullopt}, {fp(21), std::nullopt}});
    EXPECT_EQ(std::get<std::vector<bool>>(after), (std::vector<bool>{true, false}));
    shared->Finish();
    EXPECT_EQ(printed.all(), "");
}
