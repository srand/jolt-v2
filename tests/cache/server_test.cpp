// The shared cache server over the network (CACHE-002, CACHE-003, SEC-001,
// contracts/cache.proto): a real server in process, on a loopback port with
// TLS 1.3, called through a real gRPC client.
#include "files/paths.hpp"
#include "cache/server.hpp"
#include "cache/testserver.hpp"
#include "cli/cache.hpp"
#include "cli/main.hpp"
#include "cli/token.hpp"
#include "ident/hash.hpp"
#include "sec/grpc.hpp"
#include "sec/testcert.hpp"
#include "sec/token.hpp"

#include "cache_grpc.pb.hpp"

#include <gopp/crypto/tls.hpp>
#include <gopp/grpc.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>

#include <cstring>
#include <sstream>

using namespace gopp;
namespace pb = jolt::cache::v1;
namespace certs = jolt::testing::certs;
using jolt::cache::CacheServer;
using jolt::cache::ServerConfig;
using jolt::ident::Digest;
using jolt::ident::HashBytes;
namespace codes = gopp::grpc::codes;

namespace {

slice<byte> bytes(std::string_view s) {
    auto out = slice<byte>::make(s.size());
    if (!s.empty()) std::memcpy(out.data(), s.data(), s.size());
    return out;
}
slice<byte> bytes(const Digest& d) { return bytes(std::string_view(reinterpret_cast<const char*>(d.data()), d.size())); }
std::string str(const slice<byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }

// Paths are strings (ADR-0021): b below a, as filepath::Join joins them.
template <typename... S>
std::string join(const S&... parts) {
    return gopp::filepath::Join(std::string_view(parts)...).str();
}

[[maybe_unused]] std::string readFile(const std::string& p) {
    auto [data, err] = gopp::os::ReadFile(p);
    return err ? std::string() : std::string(gopp::asStringView(data));
}

// Written aside and renamed over p: a new file, as a deployment replaces one.
[[maybe_unused]] void writeFile(const std::string& p, std::string_view content) {
    (void)gopp::os::MkdirAll(gopp::filepath::Dir(p), 0777);
    const std::string tmp = p + ".tmp";
    (void)gopp::os::WriteFile(tmp, content, 0666);
    (void)gopp::os::Rename(tmp, p);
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

// Lines written by fibers, collected safely.
struct Lines {
    sync::Mutex mu;
    std::vector<std::string> lines;
    void add(const std::string& l) {
        std::lock_guard g(mu);
        lines.push_back(l);
    }
    std::string all() {
        std::lock_guard g(mu);
        std::string out;
        for (const auto& l : lines) out += l + "\n";
        return out;
    }
    bool has(std::initializer_list<std::string_view> parts) {
        std::lock_guard g(mu);
        for (const auto& l : lines) {
            bool ok = true;
            for (auto p : parts) ok = ok && l.find(p) != std::string::npos;
            if (ok) return true;
        }
        return false;
    }
};

struct LinesWriter final : io::Writer {
    explicit LinesWriter(Lines& l) : lines(l) {}
    std::pair<isize, error> Write(std::span<const byte> p) override {
        std::lock_guard g(mu);
        buf.append(reinterpret_cast<const char*>(p.data()), p.size());
        for (auto nl = buf.find('\n'); nl != std::string::npos; nl = buf.find('\n')) {
            lines.add(buf.substr(0, nl));
            buf.erase(0, nl + 1);
        }
        return {static_cast<isize>(p.size()), nullptr};
    }
    Lines& lines;
    sync::Mutex mu;
    std::string buf;
};

class Bearer final : public grpc::credentials::PerRPCCredentials {
public:
    explicit Bearer(std::string t) : token_(std::move(t)) {}
    std::pair<std::map<string, string>, gopp::error> GetRequestMetadata(ptr<context::Context>, std::span<const string>) override {
        return {{{string("authorization"), string("Bearer " + token_)}}, nullptr};
    }
    bool RequireTransportSecurity() const override { return true; }

private:
    std::string token_;
};

tls::Config clientTLS(std::string_view ca, uint16 maxVersion = 0) {
    tls::Config cfg;
    cfg.RootCAs = x509::NewCertPool();
    cfg.RootCAs->AppendCertsFromPEM(ca);
    cfg.MaxVersion = maxVersion;
    return cfg;
}

struct Client {
    ptr<grpc::ClientConn> cc;
    ptr<pb::CacheClient> cache;
    ptr<pb::ObjectStoreClient> objects;
    ~Client() {
        if (cc) cc->Close();
    }
};

std::unique_ptr<Client> dial(const std::string& addr, const std::string& token, std::string_view ca = certs::Ca1) {
    auto c = std::make_unique<Client>();
    grpc::dialOptions d;
    grpc::WithTransportCredentials(grpc::credentials::NewTLS(clientTLS(ca))).apply(d);
    if (!token.empty()) grpc::WithPerRPCCredentials(make_ptr<Bearer>(token)).apply(d);
    c->cc = make_ptr<grpc::ClientConn>(string(addr), std::move(d));
    c->cache = pb::NewCacheClient(c->cc);
    c->objects = pb::NewObjectStoreClient(c->cc);
    return c;
}

ptr<context::Context> bg() { return context::Background(); }

// The address jolt cache serve listens on, or "" if it exited first.
std::string waitListening(const chan<std::string>& listening, const chan<int>& done, Lines& err) {
    std::string addr;
    select(recv(listening, [&](std::string a) { addr = std::move(a); }),
           recv(done, [&](int code) { ADD_FAILURE() << "jolt cache serve exited with " << code << ":\n" << err.all(); }));
    return addr;
}

slice<byte> buildId(std::uint8_t n) { return bytes(std::string(16, static_cast<char>(n))); }

codes::Code lookup(Client& c, const Digest& fp, bool* hit = nullptr) {
    pb::LookupRequest req;
    req.BuildId = buildId(1);
    auto e = make_ptr<pb::LookupEntry>();
    e->Fingerprint = bytes(fp);
    req.Entries = append(std::move(req.Entries), e);
    auto [res, err] = c.cache->Lookup(bg(), req);
    if (!err && hit) *hit = res->Hit.size() == 1 && res->Hit[0];
    return grpc::status::Code(err);
}

Digest fp(std::uint8_t n) {
    Digest d{};
    d.fill(n);
    return d;
}

// Puts files and publishes them as the artifact of fingerprint f.
codes::Code publish(Client& c, const Digest& f, const std::map<std::string, std::string>& files, std::string* message = nullptr) {
    pb::PutObjectsRequest put;
    put.BuildId = buildId(2);
    pb::PutArtifactRequest art;
    art.Fingerprint = bytes(f);
    for (const auto& [path, content] : files) {
        auto o = make_ptr<pb::Object>();
        o->Digest = bytes(HashBytes(content));
        o->Kind = pb::ObjectKind::OBJECT_KIND_FILE;
        o->Content = bytes(content);
        put.Objects = append(std::move(put.Objects), o);
        auto e = make_ptr<pb::FileEntry>();
        e->Path = string(path);
        e->Size_ = content.size();
        e->Hash = bytes(HashBytes(content));
        art.Files = append(std::move(art.Files), e);
    }
    if (auto [r, err] = c.objects->PutObjects(bg(), put); err) {
        if (message) *message = std::string(grpc::status::Convert(err)->Message().view());
        return grpc::status::Code(err);
    }
    auto [r, err] = c.cache->PutArtifact(bg(), art);
    if (message && err) *message = std::string(grpc::status::Convert(err)->Message().view());
    return grpc::status::Code(err);
}

class ServerTest : public ::testing::Test {
protected:
    std::string dir;
    Lines log;
    std::unique_ptr<CacheServer> server;
    chan<gopp::error> served;

    void SetUp() override {
        dir = join(os::TempDir(), "jolt-server-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        removeAll(dir);
        mkdirs(dir);
        writeFile(join(dir, "tls", "cache.pem"), certs::Leaf1);
        writeFile(join(dir, "tls", "cache.key"), certs::LeafKey1);
    }
    void TearDown() override {
        stop();
        // Everything made writable by its owner again, then removed.
        (void)filepath::WalkDir(dir, [](std::string_view p, const ptr<fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err || !d) return nullptr;
            if (auto [fi, ierr] = d->Info(); !ierr && !(fi->Mode() & os::ModeSymlink)) (void)os::Chmod(p, fi->Mode().Perm() | 0700);
            return nullptr;
        });
        (void)os::Chmod(dir, permOf(dir) | 0700);
        removeAll(dir);
    }

    ServerConfig config() {
        ServerConfig c;
        c.listen = "127.0.0.1:0";
        c.storage = join(dir, "storage");
        c.certificate = join(dir, "tls", "cache.pem");
        c.key = join(dir, "tls", "cache.key");
        // Independent of the test machine's free space (CACHE-002 rule 15).
        c.min_free = 0;
        return c;
    }

    void start(ServerConfig c) {
        auto r = CacheServer::Start(c, [this](const std::string& l) { log.add(l); });
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<CacheServer>>(r)) << std::get<std::string>(r);
        server = std::move(std::get<std::unique_ptr<CacheServer>>(r));
        served = make_chan<gopp::error>(1);
        CacheServer* s = server.get();
        auto ch = served;
        go([s, ch] { ch.send(s->Serve()); });
        // Serve logs the ready line before it accepts a connection.
        for (int i = 0; i < 500 && !log.has({"ready on"}); ++i) time::Sleep(10 * time::Millisecond);
    }
    void start() { start(config()); }

    void stop() {
        if (!server) return;
        EXPECT_TRUE(server->Shutdown(5 * time::Second));
        EXPECT_FALSE(served.recv());
        server.reset();
    }

    std::string token(jolt::sec::Role role, const ServerConfig& c) {
        auto r = jolt::sec::TokenStore(c.TokenStore()).Create(role);
        return std::get<jolt::sec::TokenStore::Created>(r).token;
    }
    std::string token(jolt::sec::Role role) { return token(role, config()); }

    std::string writeConfig(std::string_view body) {
        std::string p = join(dir, "cache.conf");
        writeFile(p, body);
        return p;
    }
};

}  // namespace

// ------------------------------------------------------------- CACHE-003

TEST_F(ServerTest, CACHE003_S01_ServerStartsAndSaysWhenReady) {
    std::string t = token(jolt::sec::Role::developer);
    start();
    EXPECT_TRUE(log.has({"ready on 127.0.0.1:0", "with storage " + join(dir, "storage")})) << log.all();
    auto c = dial(server->Addr(), t);
    bool hit = true;
    EXPECT_EQ(lookup(*c, fp(1), &hit), codes::OK);
    EXPECT_FALSE(hit);

    // Over TLS 1.3, with HTTP/2.
    auto [conn, err] = tls::Dial("tcp", server->Addr(), clientTLS(certs::Ca1));
    ASSERT_FALSE(err) << err;
    EXPECT_EQ(conn->ConnectionState().Version, tls::VersionTLS13);
    conn->Close();
    tls::Config h2 = clientTLS(certs::Ca1);
    h2.NextProtos = {string("h2")};
    auto [conn2, err2] = tls::Dial("tcp", server->Addr(), h2);
    ASSERT_FALSE(err2) << err2;
    EXPECT_EQ(conn2->ConnectionState().NegotiatedProtocol, "h2");
    conn2->Close();
}

TEST_F(ServerTest, CACHE003_S02_CommandLineOptionsOverrideTheFile) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    std::string conf = writeConfig(std::format("cache {{\n  listen = \":9090\"\n  storage = \"{}\"\n  certificate = \"tls/cache.pem\"\n"
                                               "  key = \"tls/cache.key\"\n}}\n",
                                               join(dir, "storage")));
    Lines err;
    LinesWriter w(err);
    jolt::cli::CacheServeOptions o;
    o.config = conf;
    o.listen = "127.0.0.1:0";
    o.signals = make_chan<os::Signal>(2);
    auto listening = make_chan<std::string>(1);
    o.on_listening = [listening](const std::string& a) { listening.send(a); };
    auto done = make_chan<int>(1);
    go([&o, &w, done] { done.send(jolt::cli::CacheServe(o, w)); });
    std::string addr = waitListening(listening, done, err);
    ASSERT_FALSE(addr.empty());
    EXPECT_TRUE(addr.starts_with("127.0.0.1:")) << addr;
    EXPECT_NE(addr, "127.0.0.1:9090");
    // The ready line comes once it serves, just after it listens.
    for (int i = 0; i < 500 && !err.has({"ready on"}); ++i) time::Sleep(10 * time::Millisecond);
    o.signals->send(os::Interrupt);
    EXPECT_EQ(done.recv(), 0);
    EXPECT_TRUE(err.has({"ready on 127.0.0.1:0"})) << err.all();
    EXPECT_FALSE(err.has({":9090"})) << err.all();
}

#if defined(__APPLE__)
TEST_F(ServerTest, CACHE003_TheSharedCacheRunsOnlyOnLinux) {
    std::string conf = writeConfig(std::format("cache {{\n  listen = \"127.0.0.1:0\"\n  storage = \"{}\"\n  certificate = \"tls/cache.pem\"\n"
                                               "  key = \"tls/cache.key\"\n}}\n",
                                               join(dir, "storage")));
    Lines err;
    LinesWriter w(err);
    jolt::cli::CacheServeOptions o;
    o.config = conf;
    o.on_listening = [](const std::string&) { ADD_FAILURE() << "it listened"; };
    EXPECT_NE(jolt::cli::CacheServe(o, w), 0);
    EXPECT_TRUE(err.has({"runs only on Linux"})) << err.all();
}
#endif

TEST_F(ServerTest, CACHE003_S03_UnknownSettingStopsTheServerBeforeItListens) {
    std::string conf = writeConfig("cache {\n  storage_dir = \"/tmp/x\"\n  certificate = \"tls/cache.pem\"\n  key = \"tls/cache.key\"\n}\n");
    Lines err;
    LinesWriter w(err);
    jolt::cli::CacheServeOptions o;
    o.config = conf;
    o.on_listening = [](const std::string&) { ADD_FAILURE() << "it listened"; };
    EXPECT_NE(jolt::cli::CacheServe(o, w), 0);
    EXPECT_TRUE(err.has({conf, "storage_dir"})) << err.all();
    EXPECT_FALSE(err.has({"ready"}));

    // A missing file, an invalid value and a syntax error, too.
    Lines err2;
    LinesWriter w2(err2);
    o.config = join(dir, "missing.conf");
    EXPECT_NE(jolt::cli::CacheServe(o, w2), 0);
    EXPECT_TRUE(err2.has({join(dir, "missing.conf")})) << err2.all();
    Lines err3;
    LinesWriter w3(err3);
    o.config = writeConfig("cache {\n  size_limit = \"big\"\n  certificate = \"a\"\n  key = \"b\"\n}\n");
    EXPECT_NE(jolt::cli::CacheServe(o, w3), 0);
    EXPECT_TRUE(err3.has({conf, ":2:"})) << err3.all();
}

TEST_F(ServerTest, CACHE003_S04_StorageDirectoryTheServerCantWriteStopsIt) {
    if (gopp::os::Geteuid() == 0) GTEST_SKIP() << "root can write anywhere";
    mkdirs(join(dir, "locked"));
    ASSERT_FALSE(os::Chmod(join(dir, "locked"), 0500));
    ServerConfig c = config();
    c.storage = join(dir, "locked", "cache");
    auto r = CacheServer::Start(c, [this](const std::string& l) { log.add(l); });
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find(c.storage), std::string::npos) << std::get<std::string>(r);
}

TEST_F(ServerTest, CACHE003_S05_PartialUploadLeftByACrashIsRemovedAtStartup) {
    std::string t = token(jolt::sec::Role::worker);
    start();
    stop();
    // What a killed server leaves of an upload: a file in tmp/.
    writeFile(join(dir, "storage", "tmp", "upload-123"), std::string(1000, 'x'));
    start();
    auto c = dial(server->Addr(), t);
    bool hit = true;
    EXPECT_EQ(lookup(*c, fp(7), &hit), codes::OK);
    EXPECT_FALSE(hit);
    EXPECT_FALSE(exists(join(dir, "storage", "tmp", "upload-123")));
}

TEST_F(ServerTest, CACHE003_S06_StoppingLetsCallsInProgressFinish) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    std::string conf = writeConfig("cache {\n  certificate = \"tls/cache.pem\"\n  key = \"tls/cache.key\"\n  storage = \"storage\"\n  min_free = 0 B\n}\n");
    std::string t = token(jolt::sec::Role::ci);
    Lines err;
    LinesWriter w(err);
    jolt::cli::CacheServeOptions o;
    o.config = conf;
    o.listen = "127.0.0.1:0";
    o.signals = make_chan<os::Signal>(2);
    auto listening = make_chan<std::string>(1);
    o.on_listening = [listening](const std::string& a) { listening.send(a); };
    auto done = make_chan<int>(1);
    go([&o, &w, done] { done.send(jolt::cli::CacheServe(o, w)); });
    std::string addr = waitListening(listening, done, err);
    ASSERT_FALSE(addr.empty());

    // An object of 8 MiB, streamed in chunks of 1 MiB.
    std::string big;
    for (int i = 0; i < 8 << 20; ++i) big.push_back(static_cast<char>(i * 7 + i / 4096));
    Digest d = HashBytes(big);
    auto c = dial(addr, t);
    {
        auto [ws, err1] = c->objects->WriteObject(bg());
        ASSERT_FALSE(err1) << err1;
        pb::WriteObjectRequest first;
        first.BuildId = buildId(3);
        first.Digest = bytes(d);
        first.Size_ = big.size();
        ASSERT_FALSE(ws->Send(first));
        for (std::size_t off = 0; off < big.size(); off += 1 << 20) {
            pb::WriteObjectRequest m;
            m.Data = bytes(std::string_view(big).substr(off, 1 << 20));
            ASSERT_FALSE(ws->Send(m));
        }
        auto [res, err2] = ws->CloseAndRecv();
        ASSERT_FALSE(err2) << err2;
    }

    // A download in progress when the server is asked to stop.
    pb::ReadObjectRequest rr;
    rr.Digest = bytes(d);
    auto [rs, err3] = c->objects->ReadObject(bg(), rr);
    ASSERT_FALSE(err3) << err3;
    auto [chunk, err4] = rs->Recv();
    ASSERT_FALSE(err4) << err4;
    std::string got = str(chunk->Data);
    o.signals->send(syscall::SIGTERM_);
    // It accepts no new connection.
    for (int i = 0; i < 100; ++i) {
        auto [conn, derr] = tls::Dial("tcp", addr, clientTLS(certs::Ca1));
        if (derr) break;
        conn->Close();
        time::Sleep(20 * time::Millisecond);
        if (i == 99) ADD_FAILURE() << "the server still accepts connections";
    }
    // The download completes.
    for (;;) {
        auto [m, e] = rs->Recv();
        if (e == io::EOF_) break;
        ASSERT_FALSE(e) << e;
        got += str(m->Data);
    }
    EXPECT_EQ(got.size(), big.size());
    EXPECT_TRUE(got == big);
    EXPECT_EQ(done.recv(), 0);
    EXPECT_TRUE(err.has({"stopping"})) << err.all();
    EXPECT_FALSE(err.has({"after the time limit"})) << err.all();
}

TEST_F(ServerTest, CACHE003_S06_SecondRequestToStopExitsAtOnce) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    std::string conf = writeConfig("cache {\n  certificate = \"tls/cache.pem\"\n  key = \"tls/cache.key\"\n  storage = \"storage\"\n  min_free = 0 B\n}\n");
    std::string t = token(jolt::sec::Role::ci);
    Lines err;
    LinesWriter w(err);
    jolt::cli::CacheServeOptions o;
    o.config = conf;
    o.listen = "127.0.0.1:0";
    o.signals = make_chan<os::Signal>(2);
    auto listening = make_chan<std::string>(1);
    o.on_listening = [listening](const std::string& a) { listening.send(a); };
    auto done = make_chan<int>(1);
    go([&o, &w, done] { done.send(jolt::cli::CacheServe(o, w)); });
    std::string addr = waitListening(listening, done, err);
    ASSERT_FALSE(addr.empty());

    // An upload that never finishes.
    std::string content(3 << 20, 'u');
    Digest d = HashBytes(content);
    auto c = dial(addr, t);
    auto [ws, err1] = c->objects->WriteObject(bg());
    ASSERT_FALSE(err1) << err1;
    pb::WriteObjectRequest first;
    first.BuildId = buildId(3);
    first.Digest = bytes(d);
    first.Size_ = content.size();
    ASSERT_FALSE(ws->Send(first));
    pb::WriteObjectRequest m;
    m.Data = bytes(std::string_view(content).substr(0, 1 << 20));
    ASSERT_FALSE(ws->Send(m));
    time::Sleep(100 * time::Millisecond);

    o.signals->send(os::Interrupt);
    time::Sleep(100 * time::Millisecond);
    o.signals->send(os::Interrupt);
    EXPECT_EQ(done.recv(), 1);
    c.reset();
    // The upload was discarded and never becomes visible.
    ServerConfig sc = config();
    start(sc);
    auto c2 = dial(server->Addr(), t);
    pb::FindMissingRequest fm;
    fm.BuildId = buildId(4);
    fm.Digests = append(std::move(fm.Digests), bytes(d));
    auto [res, err2] = c2->objects->FindMissing(bg(), fm);
    ASSERT_FALSE(err2) << err2;
    EXPECT_EQ(res->Missing.size(), 1u);
    EXPECT_TRUE(isEmptyDir(join(dir, "storage", "tmp")));
}

TEST_F(ServerTest, CACHE003_S07_RestartKeepsPublishedArtifacts) {
    std::string t = token(jolt::sec::Role::ci);
    start();
    {
        auto c = dial(server->Addr(), t);
        ASSERT_EQ(publish(*c, fp(9), {{"lib/libx.a", "archive"}}), codes::OK);
    }
    EXPECT_TRUE(log.has({"published artifact " + jolt::ident::Hex(fp(9)), "7 bytes"})) << log.all();
    stop();
    start();
    auto c = dial(server->Addr(), t);
    bool hit = false;
    EXPECT_EQ(lookup(*c, fp(9), &hit), codes::OK);
    EXPECT_TRUE(hit);
}

TEST_F(ServerTest, CACHE003_S09_RevokedTokenIsRefusedWithoutRestartAndTheLogNamesOnlyItsId) {
    ServerConfig sc = config();
    jolt::sec::TokenStore store(sc.TokenStore());
    auto created = std::get<jolt::sec::TokenStore::Created>(store.Create(jolt::sec::Role::developer));
    start(sc);
    auto c = dial(server->Addr(), created.token);
    ASSERT_EQ(lookup(*c, fp(1)), codes::OK);

    ASSERT_TRUE(std::holds_alternative<jolt::sec::TokenInfo>(store.Revoke(created.info.id)));
    EXPECT_EQ(lookup(*c, fp(1)), codes::Unauthenticated);
    EXPECT_TRUE(log.has({"/jolt.cache.v1.Cache/Lookup", "UNAUTHENTICATED", created.info.id, "127.0.0.1:"})) << log.all();
    EXPECT_TRUE(log.has({"reloaded token store"})) << log.all();
    EXPECT_EQ(log.all().find(created.token), std::string::npos);
    EXPECT_EQ(log.all().find(created.token.substr(5)), std::string::npos);
}

// The security checks of CACHE-003: no clear-text listener, TLS 1.3 only,
// storage directory mode 0700, no token or key in the log.
TEST_F(ServerTest, CACHE003_Security_NoClearTextListenerAndNothingSecretInTheLog) {
    std::string t = token(jolt::sec::Role::ci);
    start();
    ASSERT_TRUE(exists(join(dir, "storage")));
    EXPECT_EQ(permOf(join(dir, "storage")), 0700u);

    // Clear-text HTTP/2 (h2c) isn't served.
    {
        grpc::dialOptions d;
        grpc::WithTransportCredentials(grpc::insecure::NewCredentials()).apply(d);
        auto cc = make_ptr<grpc::ClientConn>(string(server->Addr()), std::move(d));
        auto client = pb::NewCacheClient(cc);
        pb::RenewHoldsRequest req;
        req.BuildId = buildId(1);
        auto [res, err] = client->RenewHolds(bg(), req);
        EXPECT_TRUE(err);
        cc->Close();
    }
    // TLS 1.2 isn't accepted.
    auto [conn, err] = tls::Dial("tcp", server->Addr(), clientTLS(certs::Ca1, tls::VersionTLS12));
    EXPECT_TRUE(err);
    if (conn) conn->Close();

    auto c = dial(server->Addr(), t);
    EXPECT_EQ(publish(*c, fp(3), {{"a", "1"}}), codes::OK);
    std::string all = log.all();
    EXPECT_EQ(all.find(t), std::string::npos);
    EXPECT_EQ(readFile(config().TokenStore()).find(t), std::string::npos);
    EXPECT_EQ(all.find("PRIVATE KEY"), std::string::npos);
    EXPECT_EQ(all.find(std::string(certs::LeafKey1).substr(40, 30)), std::string::npos);
}

TEST_F(ServerTest, SEC001_CertificateIsReloadedWhenItsFilesChange) {
    std::string t = token(jolt::sec::Role::developer);
    start();
    {
        auto c = dial(server->Addr(), t, certs::Ca2);
        EXPECT_NE(lookup(*c, fp(1)), codes::OK);  // the certificate does not verify
    }
    writeFile(join(dir, "tls", "cache.key"), certs::LeafKey2);
    writeFile(join(dir, "tls", "cache.pem"), certs::Leaf2);
    {
        auto c = dial(server->Addr(), t, certs::Ca2);
        EXPECT_EQ(lookup(*c, fp(1)), codes::OK);
    }
    EXPECT_TRUE(log.has({"reloaded the certificate"})) << log.all();
}

TEST_F(ServerTest, SEC001_AFailedCertificateReloadKeepsTheLastGoodCertificateAndIsLogged) {
    std::string t = token(jolt::sec::Role::developer);
    start();
    // A certificate replaced before its key: the pair doesn't load.
    writeFile(join(dir, "tls", "cache.pem"), certs::Leaf2);
    {
        auto c = dial(server->Addr(), t, certs::Ca1);
        EXPECT_EQ(lookup(*c, fp(1)), codes::OK);  // still the last good certificate
    }
    EXPECT_TRUE(log.has({"certificate reload failed, keeping the current certificate", "private key does not match"})) << log.all();
    // Once the key follows, new connections get the new certificate.
    writeFile(join(dir, "tls", "cache.key"), certs::LeafKey2);
    {
        auto c = dial(server->Addr(), t, certs::Ca2);
        EXPECT_EQ(lookup(*c, fp(1)), codes::OK);
    }
    EXPECT_TRUE(log.has({"reloaded the certificate"})) << log.all();
}

TEST_F(ServerTest, CACHE003_S08_HealthCheckNeedsNoToken) {
    start();
    std::string conf = writeConfig(std::format("cache {{\n  listen = \"{}\"\n  storage = \"{}\"\n  certificate = \"tls/cache.pem\"\n"
                                               "  key = \"tls/cache.key\"\n}}\n",
                                               server->Addr(), join(dir, "storage")));
    std::string before = log.all();
    Lines err;
    LinesWriter w(err);
    EXPECT_EQ(jolt::cli::Main({"cache", "check", "--config", conf}, dir, w, w), 0) << err.all();
    time::Sleep(50 * time::Millisecond);
    EXPECT_EQ(log.all(), before);  // no request from it
    // The leaf of the configuration's certificate file only: another leaf
    // fails it, though it is a valid certificate of the same names.
    writeFile(join(dir, "tls", "other.pem"), certs::Leaf2);
    std::string other = writeConfig(std::format("cache {{\n  listen = \"{}\"\n  certificate = \"tls/other.pem\"\n  key = \"tls/cache.key\"\n}}\n",
                                                server->Addr()));
    Lines err2;
    LinesWriter w2(err2);
    EXPECT_EQ(jolt::cli::CacheCheck(std::string(other), w2), 1);
    EXPECT_TRUE(err2.has({"jolt cache check", server->Addr(), "isn't the one in"})) << err2.all();
}

TEST_F(ServerTest, CACHE003_S08_HealthCheckFailsWhenNoServerAnswers) {
    auto [ln, lerr] = net::Listen("tcp", "127.0.0.1:0");
    ASSERT_FALSE(lerr);
    std::string addr(ln->Addr()->String().view());
    ln->Close();
    std::string conf = writeConfig(std::format("cache {{\n  listen = \"{}\"\n  certificate = \"tls/cache.pem\"\n  key = \"tls/cache.key\"\n}}\n", addr));
    Lines err;
    LinesWriter w(err);
    EXPECT_EQ(jolt::cli::CacheCheck(std::string(conf), w), 1);
    EXPECT_TRUE(err.has({addr, "refused"})) << err.all();
    // A configuration without a certificate names the file.
    std::string none = writeConfig(std::format("cache {{\n  listen = \"{}\"\n}}\n", addr));
    Lines err2;
    LinesWriter w2(err2);
    EXPECT_EQ(jolt::cli::CacheCheck(std::string(none), w2), 1);
    EXPECT_TRUE(err2.has({none, "certificate is missing"})) << err2.all();
}

TEST_F(ServerTest, CACHE003_TheMinimumFreeSpaceIsASettingOfTheFile) {
    auto load = [&](std::string_view setting) {
        return jolt::cache::LoadServerConfig(
            writeConfig(std::format("cache {{\n  certificate = \"a\"\n  key = \"b\"\n  {}\n}}\n", setting)));
    };
    auto c = load("min_free = 50 GiB");
    ASSERT_TRUE(std::holds_alternative<ServerConfig>(c)) << std::get<std::string>(c);
    EXPECT_EQ(std::get<ServerConfig>(c).min_free, 50ull << 30);
    // Unset: 10% of the file system.
    auto unset = load("size_limit = 2 TiB");
    ASSERT_TRUE(std::holds_alternative<ServerConfig>(unset));
    EXPECT_FALSE(std::get<ServerConfig>(unset).min_free);
    // 0 B keeps no minimum.
    auto zero = load("min_free = 0 B");
    ASSERT_TRUE(std::holds_alternative<ServerConfig>(zero)) << std::get<std::string>(zero);
    EXPECT_EQ(std::get<ServerConfig>(zero).min_free, 0u);
    // An invalid value names the file, the line and the setting.
    std::string conf = join(dir, "cache.conf");
    for (std::string_view bad : {"min_free = \"lots\"", "min_free = -1 GiB", "min_free = true"}) {
        auto r = load(bad);
        ASSERT_TRUE(std::holds_alternative<std::string>(r)) << bad;
        EXPECT_NE(std::get<std::string>(r).find(conf + ":4:"), std::string::npos) << std::get<std::string>(r);
    }
    // An unknown setting's error lists it among the settings.
    auto unknown = load("minfree = 1 GiB");
    ASSERT_TRUE(std::holds_alternative<std::string>(unknown));
    EXPECT_NE(std::get<std::string>(unknown).find("min_free"), std::string::npos) << std::get<std::string>(unknown);
}

TEST_F(ServerTest, CACHE003_TheMinFreeOptionOverridesTheFile) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    std::string conf = writeConfig("cache {\n  certificate = \"tls/cache.pem\"\n  key = \"tls/cache.key\"\n  storage = \"storage\"\n"
                                   "  min_free = 50 GiB\n}\n");
    Lines err;
    LinesWriter w(err);
    jolt::cli::CacheServeOptions o;
    o.config = conf;
    o.listen = "127.0.0.1:0";
    o.min_free = "2 GiB";
    o.signals = make_chan<os::Signal>(2);
    auto listening = make_chan<std::string>(1);
    o.on_listening = [listening](const std::string& a) { listening.send(a); };
    auto done = make_chan<int>(1);
    go([&o, &w, done] { done.send(jolt::cli::CacheServe(o, w)); });
    std::string addr = waitListening(listening, done, err);
    ASSERT_FALSE(addr.empty());
    o.signals->send(os::Interrupt);
    EXPECT_EQ(done.recv(), 0);
    EXPECT_TRUE(err.has({"minimum free space 2147483648 bytes"})) << err.all();

    // Without either, 10% of the file system; through jolt's command tree.
    Lines err2;
    LinesWriter w2(err2);
    jolt::cli::CacheServeOptions o2;
    o2.config = writeConfig("cache {\n  certificate = \"tls/cache.pem\"\n  key = \"tls/cache.key\"\n}\n");
    o2.min_free = "lots";
    o2.on_listening = [](const std::string&) { ADD_FAILURE() << "it listened"; };
    EXPECT_EQ(jolt::cli::CacheServe(o2, w2), 1);
    EXPECT_TRUE(err2.has({"--min-free", "lots"})) << err2.all();
    Lines out3, err3;
    LinesWriter wo3(out3), we3(err3);
    EXPECT_EQ(jolt::cli::Main({"cache", "serve", "--config", join(dir, "missing.conf"), "--min-free", "1 GiB"}, dir, wo3, we3), 1);
    EXPECT_FALSE(err3.has({"unknown flag"})) << err3.all();
    EXPECT_TRUE(err3.has({join(dir, "missing.conf")})) << err3.all();
}

TEST_F(ServerTest, CACHE003_SizeLimitIsMoreThanZeroAndMinFreeMayBeZero) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    auto load = [&](std::string_view setting) {
        return jolt::cache::LoadServerConfig(
            writeConfig(std::format("cache {{\n  certificate = \"a\"\n  key = \"b\"\n  {}\n}}\n", setting)));
    };
    std::string conf = join(dir, "cache.conf");
    // size_limit 0 is an invalid value, in the file and as an option.
    auto zero = load("size_limit = 0 B");
    ASSERT_TRUE(std::holds_alternative<std::string>(zero));
    EXPECT_NE(std::get<std::string>(zero).find(conf + ":4:"), std::string::npos) << std::get<std::string>(zero);
    EXPECT_NE(std::get<std::string>(zero).find("size_limit"), std::string::npos) << std::get<std::string>(zero);
    EXPECT_FALSE(jolt::cache::ParseSize("0"));
    EXPECT_FALSE(jolt::cache::ParseSize("0 GiB"));
    Lines err;
    LinesWriter w(err);
    jolt::cli::CacheServeOptions o;
    o.config = writeConfig("cache {\n  certificate = \"tls/cache.pem\"\n  key = \"tls/cache.key\"\n  storage = \"storage\"\n}\n");
    o.size_limit = "0 B";
    o.on_listening = [](const std::string&) { ADD_FAILURE() << "it listened"; };
    EXPECT_EQ(jolt::cli::CacheServe(o, w), 1);
    EXPECT_TRUE(err.has({"--size-limit", "0 B"})) << err.all();

    // min_free 0 keeps no minimum free space: the server starts with it,
    // from the file and from --min-free, and refuses nothing for free space.
    for (bool option : {false, true}) {
        Lines err2;
        LinesWriter w2(err2);
        jolt::cli::CacheServeOptions o2;
        o2.config = writeConfig(std::format("cache {{\n  certificate = \"tls/cache.pem\"\n  key = \"tls/cache.key\"\n"
                                            "  storage = \"storage\"\n  {}\n}}\n",
                                            option ? "min_free = 5 GiB" : "min_free = 0 B"));
        if (option) o2.min_free = "0";
        o2.listen = "127.0.0.1:0";
        o2.signals = make_chan<os::Signal>(2);
        auto listening = make_chan<std::string>(1);
        o2.on_listening = [listening](const std::string& a) { listening.send(a); };
        auto done = make_chan<int>(1);
        go([&o2, &w2, done] { done.send(jolt::cli::CacheServe(o2, w2)); });
        std::string addr = waitListening(listening, done, err2);
        ASSERT_FALSE(addr.empty()) << err2.all();
        o2.signals->send(os::Interrupt);
        EXPECT_EQ(done.recv(), 0);
        EXPECT_TRUE(err2.has({"minimum free space 0 bytes"})) << err2.all();
    }
    // With 1000 bytes free on a file system of 10 MiB, an upload that 10%
    // of it would refuse is stored, and the checks between uploads evict
    // nothing for free space.
    ServerConfig c = config();
    c.min_free = 0;
    c.free_space = [] { return std::optional<std::uint64_t>(1000); };
    c.fs_size = [] { return std::optional<std::uint64_t>(10u << 20); };
    c.check_interval = std::chrono::milliseconds(50);
    std::string t = token(jolt::sec::Role::ci);
    start(c);
    EXPECT_EQ(server->Store().MinFree(), 0u);
    auto cl = dial(server->Addr(), t);
    EXPECT_EQ(publish(*cl, fp(5), {{"lib/libz.a", "archive"}}), codes::OK);
    time::Sleep(200 * time::Millisecond);
    EXPECT_FALSE(log.has({"evicted"})) << log.all();
    bool hit = false;
    EXPECT_EQ(lookup(*cl, fp(5), &hit), codes::OK);
    EXPECT_TRUE(hit);
}

TEST_F(ServerTest, CACHE003_S11_MinFreeAsLargeAsTheFileSystemIsRefusedAtStartup) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    auto fs100 = [] { return std::optional<std::uint64_t>(100ull << 30); };
    std::string conf = writeConfig("cache {\n  certificate = \"tls/cache.pem\"\n  key = \"tls/cache.key\"\n  storage = \"storage\"\n"
                                   "  min_free = 100 GiB\n}\n");
    Lines err;
    LinesWriter w(err);
    jolt::cli::CacheServeOptions o;
    o.config = conf;
    o.listen = "127.0.0.1:0";
    o.fs_size = fs100;
    o.on_listening = [](const std::string&) { ADD_FAILURE() << "it listened"; };
    EXPECT_NE(jolt::cli::CacheServe(o, w), 0);
    EXPECT_TRUE(err.has({conf, "min_free 100 GiB", "file system that holds the storage directory", ", 100 GiB:"})) << err.all();
    EXPECT_FALSE(err.has({"ready"})) << err.all();
    EXPECT_FALSE(err.has({"starting"})) << err.all();

    // Larger than the file system, as an option: the error names --min-free.
    Lines err2;
    LinesWriter w2(err2);
    o.min_free = "200 GiB";
    EXPECT_NE(jolt::cli::CacheServe(o, w2), 0);
    EXPECT_TRUE(err2.has({"--min-free", "min_free 200 GiB", "100 GiB"})) << err2.all();
    EXPECT_FALSE(err2.has({conf})) << err2.all();

    // Just under the file system's size, it starts.
    Lines err3;
    LinesWriter w3(err3);
    o.min_free = "102399 MiB";
    o.signals = make_chan<os::Signal>(2);
    auto listening = make_chan<std::string>(1);
    o.on_listening = [listening](const std::string& a) { listening.send(a); };
    auto done = make_chan<int>(1);
    go([&o, &w3, done] { done.send(jolt::cli::CacheServe(o, w3)); });
    std::string addr = waitListening(listening, done, err3);
    ASSERT_FALSE(addr.empty()) << err3.all();
    o.signals->send(os::Interrupt);
    EXPECT_EQ(done.recv(), 0);

    EXPECT_EQ(jolt::cache::FormatSize(100ull << 30), "100 GiB");
    EXPECT_EQ(jolt::cache::FormatSize(0), "0 B");
    EXPECT_EQ(jolt::cache::FormatSize(1536), "1.5 KiB (1536 B)");
}

TEST_F(ServerTest, CACHE002_TheServerChecksTheFreeSpaceBetweenUploads) {
    std::string t = token(jolt::sec::Role::ci);
    ServerConfig c = config();
    auto free = std::make_shared<std::atomic<std::uint64_t>>(2u << 20);
    c.fs_size = [] { return std::optional<std::uint64_t>(10u << 20); };
    c.free_space = [free] { return std::optional<std::uint64_t>(free->load()); };
    c.min_free.reset();  // 10% of the file system: 1 MiB
    c.check_interval = std::chrono::milliseconds(50);
    start(c);
    EXPECT_TRUE(log.has({"minimum free space 10% of the file system"})) << log.all();
    EXPECT_EQ(server->Store().MinFree(), 1u << 20);
    {
        auto cl = dial(server->Addr(), t);
        ASSERT_EQ(publish(*cl, fp(3), {{"lib/libx.a", "archive"}}), codes::OK);
    }
    time::Sleep(200 * time::Millisecond);
    EXPECT_FALSE(log.has({"evicted"})) << log.all();
    // Other files fill the file system: without an upload, the artifact
    // that nothing holds goes.
    *free = 1000;
    for (int i = 0; i < 500 && !log.has({"evicted 1 artifacts"}); ++i) time::Sleep(10 * time::Millisecond);
    EXPECT_TRUE(log.has({"evicted 1 artifacts"})) << log.all();
    auto cl = dial(server->Addr(), t);
    bool hit = true;
    EXPECT_EQ(lookup(*cl, fp(3), &hit), codes::OK);
    EXPECT_FALSE(hit);
}

TEST_F(ServerTest, SEC001_S05_ServerWithoutCertificateRefusesToStart) {
    Lines err;
    LinesWriter w(err);
    jolt::cli::CacheServeOptions o;
    o.config = writeConfig("cache {\n  listen = \"127.0.0.1:0\"\n}\n");
    o.on_listening = [](const std::string&) { ADD_FAILURE() << "it listened"; };
    EXPECT_NE(jolt::cli::CacheServe(o, w), 0);
    EXPECT_TRUE(err.has({"certificate and key are missing"})) << err.all();

    Lines err2;
    LinesWriter w2(err2);
    o.config = writeConfig("cache {\n  listen = \"127.0.0.1:0\"\n  certificate = \"tls/cache.pem\"\n}\n");
    EXPECT_NE(jolt::cli::CacheServe(o, w2), 0);
    EXPECT_TRUE(err2.has({"key is missing"})) << err2.all();
}

TEST_F(ServerTest, SEC001_S06_RolesLimitWhatATokenMayDoOnTheSharedCache) {
    std::string dev = token(jolt::sec::Role::developer);
    std::string ci = token(jolt::sec::Role::ci);
    std::string worker = token(jolt::sec::Role::worker);
    start();
    std::string message;
    auto d = dial(server->Addr(), dev);
    EXPECT_EQ(publish(*d, fp(4), {{"out", "x"}}, &message), codes::PermissionDenied);
    EXPECT_NE(message.find("developer"), std::string::npos) << message;
    EXPECT_NE(message.find("can't write"), std::string::npos) << message;
    pb::AddIncludeRecordsRequest add;
    auto [r1, e1] = d->cache->AddIncludeRecords(bg(), add);
    EXPECT_EQ(grpc::status::Code(e1), codes::PermissionDenied);
    EXPECT_TRUE(log.has({"/jolt.cache.v1.Cache/PutArtifact", "PERMISSION_DENIED", "t-1"})) << log.all();

    auto c = dial(server->Addr(), ci);
    EXPECT_EQ(publish(*c, fp(4), {{"out", "x"}}), codes::OK);
    auto w = dial(server->Addr(), worker);
    EXPECT_EQ(publish(*w, fp(5), {{"out", "y"}}), codes::OK);
    // Developers read.
    bool hit = false;
    EXPECT_EQ(lookup(*d, fp(4), &hit), codes::OK);
    EXPECT_TRUE(hit);
}

// ------------------------------------------------------------- CACHE-002

TEST_F(ServerTest, CACHE002_S01_ArtifactUploadedByCIIsAHitForADeveloper) {
    std::string ci = token(jolt::sec::Role::ci);
    std::string dev = token(jolt::sec::Role::developer);
    start();
    auto c = dial(server->Addr(), ci);
    ASSERT_EQ(publish(*c, fp(6), {{"bin/app", "program"}, {"lib/liba.a", "library"}}), codes::OK);

    auto d = dial(server->Addr(), dev);
    bool hit = false;
    ASSERT_EQ(lookup(*d, fp(6), &hit), codes::OK);
    EXPECT_TRUE(hit);
    pb::GetArtifactRequest ga;
    ga.Fingerprint = bytes(fp(6));
    auto [a, err] = d->cache->GetArtifact(bg(), ga);
    ASSERT_FALSE(err) << err;
    ASSERT_EQ(a->Files.size(), 2u);
    EXPECT_EQ(a->Files[0]->Path, "bin/app");
    pb::GetObjectsRequest go_;
    for (const auto& f : a->Files) go_.Digests = append(std::move(go_.Digests), f->Hash);
    auto [objs, err2] = d->objects->GetObjects(bg(), go_);
    ASSERT_FALSE(err2) << err2;
    ASSERT_EQ(objs->Objects.size(), 2u);
    EXPECT_EQ(str(objs->Objects[0]->Content), "program");
    pb::ReadObjectRequest rr;
    rr.Digest = a->Files[1]->Hash;
    auto [rs, err3] = d->objects->ReadObject(bg(), rr);
    ASSERT_FALSE(err3) << err3;
    auto [chunk, err4] = rs->Recv();
    ASSERT_FALSE(err4) << err4;
    EXPECT_EQ(str(chunk->Data), "library");
}

TEST_F(ServerTest, CACHE002_S03_RequestWithoutAValidTokenIsRefused) {
    std::string t = token(jolt::sec::Role::ci);
    start();
    // No token, a malformed one, an unknown one and a revoked one.
    auto none = dial(server->Addr(), "");
    EXPECT_EQ(lookup(*none, fp(1)), codes::Unauthenticated);
    auto bad = dial(server->Addr(), "jolt_short");
    EXPECT_EQ(lookup(*bad, fp(1)), codes::Unauthenticated);
    auto unknown = dial(server->Addr(), jolt::sec::NewToken());
    EXPECT_EQ(lookup(*unknown, fp(1)), codes::Unauthenticated);
    // No handler runs for a refused call: nothing is stored.
    EXPECT_EQ(publish(*none, fp(2), {{"f", "never stored"}}), codes::Unauthenticated);
    auto c = dial(server->Addr(), t);
    pb::FindMissingRequest fm;
    fm.BuildId = buildId(1);
    fm.Digests = append(std::move(fm.Digests), bytes(HashBytes("never stored")));
    auto [res, err] = c->objects->FindMissing(bg(), fm);
    ASSERT_FALSE(err) << err;
    EXPECT_EQ(res->Missing.size(), 1u);
    // A streamed call too.
    auto [ws, err1] = none->objects->WriteObject(bg());
    ASSERT_FALSE(err1) << err1;
    pb::WriteObjectRequest first;
    first.BuildId = buildId(3);
    first.Digest = bytes(HashBytes("x"));
    first.Size_ = 1;
    ws->Send(first);
    auto [wr, err2] = ws->CloseAndRecv();
    EXPECT_EQ(grpc::status::Code(err2), codes::Unauthenticated);
}

TEST_F(ServerTest, CACHE002_S06_ServerRefusesAnUploadWhoseFilesDontMatchTheirHashes) {
    std::string t = token(jolt::sec::Role::worker);
    start();
    auto c = dial(server->Addr(), t);
    pb::PutObjectsRequest put;
    put.BuildId = buildId(2);
    auto o = make_ptr<pb::Object>();
    o->Digest = bytes(HashBytes("original"));
    o->Kind = pb::ObjectKind::OBJECT_KIND_FILE;
    o->Content = bytes("damaged!");
    put.Objects = append(std::move(put.Objects), o);
    auto [r, err] = c->objects->PutObjects(bg(), put);
    EXPECT_EQ(grpc::status::Code(err), codes::InvalidArgument);
    pb::PutArtifactRequest art;
    art.Fingerprint = bytes(fp(8));
    auto e = make_ptr<pb::FileEntry>();
    e->Path = "f";
    e->Size_ = 8;
    e->Hash = bytes(HashBytes("original"));
    art.Files = append(std::move(art.Files), e);
    auto [r2, err2] = c->cache->PutArtifact(bg(), art);
    EXPECT_EQ(grpc::status::Code(err2), codes::FailedPrecondition);
    bool hit = true;
    EXPECT_EQ(lookup(*c, fp(8), &hit), codes::OK);
    EXPECT_FALSE(hit);
    // Malformed requests are INVALID_ARGUMENT.
    pb::GetArtifactRequest ga;
    ga.Fingerprint = bytes("short");
    auto [r3, err3] = c->cache->GetArtifact(bg(), ga);
    EXPECT_EQ(grpc::status::Code(err3), codes::InvalidArgument);
    pb::LookupRequest lr;
    auto [r4, err4] = c->cache->Lookup(bg(), lr);
    EXPECT_EQ(grpc::status::Code(err4), codes::InvalidArgument);  // no build_id
}

TEST_F(ServerTest, CACHE002_S07_SecondUploadOfTheSameFingerprintChangesNothing) {
    std::string t = token(jolt::sec::Role::ci);
    start();
    auto c = dial(server->Addr(), t);
    ASSERT_EQ(publish(*c, fp(10), {{"f", "first"}}), codes::OK);
    ASSERT_EQ(publish(*c, fp(10), {{"f", "second"}}), codes::OK);
    pb::GetArtifactRequest ga;
    ga.Fingerprint = bytes(fp(10));
    auto [a, err] = c->cache->GetArtifact(bg(), ga);
    ASSERT_FALSE(err) << err;
    ASSERT_EQ(a->Files.size(), 1u);
    EXPECT_EQ(str(a->Files[0]->Hash), str(bytes(HashBytes("first"))));
}

TEST_F(ServerTest, CACHE002_S13_FileCorruptedInTheStorageIsNeverServed) {
    std::string t = token(jolt::sec::Role::ci);
    start();
    auto c = dial(server->Addr(), t);
    ASSERT_EQ(publish(*c, fp(11), {{"f", "precious"}}), codes::OK);
    std::string hex = jolt::ident::Hex(HashBytes("precious"));
    std::string obj = join(dir, "storage", "objects", hex.substr(0, 2), hex);
    ASSERT_TRUE(exists(obj));
    ASSERT_FALSE(os::Chmod(obj, 0600));
    writeFile(obj, "tampered");
    pb::ReadObjectRequest rr;
    rr.Digest = bytes(HashBytes("precious"));
    auto [rs, err] = c->objects->ReadObject(bg(), rr);
    ASSERT_FALSE(err) << err;
    auto [m, err2] = rs->Recv();
    EXPECT_EQ(grpc::status::Code(err2), codes::NotFound);
    pb::GetArtifactRequest ga;
    ga.Fingerprint = bytes(fp(11));
    auto [a, err3] = c->cache->GetArtifact(bg(), ga);
    EXPECT_EQ(grpc::status::Code(err3), codes::NotFound);
}

// ----------------------------------------------------- SEC-001: jolt token

TEST_F(ServerTest, SEC001_S12_JoltTokenConfigChoosesWhichServersTokenStoreItManages) {
    std::string conf = writeConfig(std::format("cache {{\n  listen = \"127.0.0.1:0\"\n  storage = \"{}\"\n  certificate = \"tls/cache.pem\"\n"
                                               "  key = \"tls/cache.key\"\n  token_store = \"cache-tokens\"\n}}\n",
                                               join(dir, "storage")));
    Lines out, err;
    LinesWriter wo(out), we(err);
    EXPECT_EQ(jolt::cli::Main({"token", "create", "--role", "ci", "--config", conf}, dir, wo, we), 0) << err.all();
    ASSERT_EQ(out.lines.size(), 1u);
    std::string t = out.lines[0];
    EXPECT_TRUE(jolt::sec::IsToken(t));
    EXPECT_TRUE(exists(join(dir, "cache-tokens")));
    EXPECT_TRUE(err.has({"t-1", "ci"})) << err.all();

    ServerConfig sc = config();
    sc.token_store = join(dir, "cache-tokens");
    start(sc);
    auto c = dial(server->Addr(), t);
    EXPECT_EQ(lookup(*c, fp(1)), codes::OK);
    // Another server's store doesn't hold it.
    jolt::sec::Verifier other(join(dir, "scheduler-tokens"));
    EXPECT_TRUE(std::holds_alternative<jolt::sec::Refused>(other.Verify(t)));

    // jolt token list shows the id and role, never the token.
    Lines out2, err2;
    LinesWriter wo2(out2), we2(err2);
    EXPECT_EQ(jolt::cli::Main({"token", "list", "--config", conf}, dir, wo2, we2), 0) << err2.all();
    EXPECT_TRUE(out2.has({"t-1", "ci"})) << out2.all();
    EXPECT_EQ(out2.all().find(t), std::string::npos);

    // jolt token import reads the token from standard input.
    std::string other_token = jolt::sec::NewToken();
    std::istringstream in(other_token + "\n");
    jolt::cli::TokenOptions to;
    to.config = conf;
    to.role = "worker";
    to.in = &in;
    Lines out3, err3;
    LinesWriter wo3(out3), we3(err3);
    EXPECT_EQ(jolt::cli::TokenImport(to, wo3, we3), 0) << err3.all();
    EXPECT_EQ(out3.all().find(other_token), std::string::npos);
    auto c2 = dial(server->Addr(), other_token);
    EXPECT_EQ(lookup(*c2, fp(1)), codes::OK);

    // jolt token revoke <id>
    Lines out4, err4;
    LinesWriter wo4(out4), we4(err4);
    EXPECT_EQ(jolt::cli::Main({"token", "revoke", "t-1", "--config", conf}, dir, wo4, we4), 0) << err4.all();
    EXPECT_EQ(lookup(*c, fp(1)), codes::Unauthenticated);

    // A configuration file that is missing makes jolt token fail, naming it.
    Lines out5, err5;
    LinesWriter wo5(out5), we5(err5);
    EXPECT_NE(jolt::cli::Main({"token", "list", "--config", join(dir, "nope.conf")}, dir, wo5, we5), 0);
    EXPECT_TRUE(err5.has({join(dir, "nope.conf")})) << err5.all();
}
