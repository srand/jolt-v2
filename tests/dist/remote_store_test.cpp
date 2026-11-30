// dist::ObjectStore backed by the shared cache's ObjectStore service
// (DIST-003, DIST-001, contracts/cache.proto): trees pushed by a client and
// staged by a worker through a real jolt cache serve in process.
#include "cache/client.hpp"
#include "cache/testserver.hpp"
#include "dist/push.hpp"
#include "dist/remote_store.hpp"
#include "dist/stage.hpp"
#include "dist/tree.hpp"
#include "sec/testcert.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include <unistd.h>

using namespace jolt::dist;
namespace fs = std::filesystem;
namespace certs = jolt::testing::certs;
using jolt::sec::Role;
using jolt::testing::TestCacheServer;

namespace {

class RemoteStoreTest : public ::testing::Test {
protected:
    fs::path base, ws;
    std::unique_ptr<TestCacheServer> server;
    std::unique_ptr<jolt::ident::WorkspaceIndex> index;

    void SetUp() override {
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("remote-store-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        server = std::make_unique<TestCacheServer>(base / "server");
        server->Start();
        index = std::make_unique<jolt::ident::WorkspaceIndex>(ws, base / "index");
    }
    void TearDown() override {
        server.reset();
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    std::unique_ptr<jolt::cache::Client> dial(Role role) {
        auto c = jolt::cache::Client::Dial({server->Url(), std::string(certs::Ca1), server->Token(role)});
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::Client>>(c));
        return std::move(std::get<std::unique_ptr<jolt::cache::Client>>(c));
    }
    MerkleTree tree(const std::vector<std::string>& paths) {
        auto t = InputTree(paths, ws, *index);
        if (auto* e = std::get_if<std::string>(&t)) {
            ADD_FAILURE() << *e;
            return {};
        }
        return std::get<MerkleTree>(t);
    }
    static std::string read(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
};

}  // namespace

// A developer's client pushes an input tree with small files, a file over
// the streaming threshold and more than one batch of content; a worker
// stages it from the shared cache and places it read-only.
TEST_F(RemoteStoreTest, DIST003_ATreePushedByAClientIsStagedByAWorkerThroughTheSharedCache) {
    std::vector<std::string> paths;
    for (int k = 0; k < 20; ++k) {
        paths.push_back(std::format("net/include/h{}.h", k));
        write(paths.back(), std::format("// header {}\n", k));
    }
    // Four files of 900 KiB: more than one PutObjects batch of 3 MiB.
    for (int k = 0; k < 4; ++k) {
        paths.push_back(std::format("net/data/d{}.bin", k));
        write(paths.back(), std::string(900 << 10, static_cast<char>('a' + k)));
    }
    paths.push_back("net/big.bin");
    write("net/big.bin", std::string(3 << 20, 'z'));  // streamed
    MerkleTree t = tree(paths);

    auto dev = dial(Role::developer);
    RemoteStore pushStore(*dev, jolt::cache::NewBuildId());
    PushResult pushed = Push({&t}, pushStore);
    ASSERT_FALSE(pushed.error) << *pushed.error;
    EXPECT_EQ(pushed.uploaded, t.objects);
    EXPECT_EQ(pushStore.Has({t.root}), std::vector<bool>{true});

    // Again: the store holds the root, so nothing more is asked or pushed.
    PushResult again = Push({&t}, pushStore);
    EXPECT_EQ(again.queried, 1u);
    EXPECT_EQ(again.uploaded, 0u);

    auto worker = dial(Role::worker);
    RemoteStore workerStore(*worker, jolt::cache::NewBuildId());
    DirStore local(base / "worker" / "objects");
    Stager stager(local);
    FetchResult fetched = stager.Fetch(t.root, workerStore);
    ASSERT_FALSE(fetched.error) << *fetched.error;
    EXPECT_EQ(fetched.fetched, t.objects);
    ASSERT_FALSE(stager.Place(t.root, base / "sandbox"));
    EXPECT_EQ(read(base / "sandbox" / "net/big.bin"), std::string(3 << 20, 'z'));
    EXPECT_EQ(read(base / "sandbox" / "net/include/h3.h"), "// header 3\n");
    EXPECT_EQ(fs::status(base / "sandbox" / "net/include/h3.h").permissions() & fs::perms::owner_write, fs::perms::none);
    // Held now: a second fetch transfers nothing.
    EXPECT_EQ(stager.Fetch(t.root, workerStore).fetched, 0u);
}

// An object whose content doesn't match its digest is refused, and none of
// its batch is stored (DIST-001 S05).
TEST_F(RemoteStoreTest, DIST001_S05_ADamagedObjectIsRefusedAndNothingOfItsBatchIsStored) {
    auto dev = dial(Role::developer);
    RemoteStore store(*dev, jolt::cache::NewBuildId());
    std::string good = "good\n";
    auto e = store.Put({{ObjectDigest(good), good}, {ObjectDigest("other"), "damaged"}});
    ASSERT_TRUE(e);
    EXPECT_EQ(store.Has({ObjectDigest(good)}), std::vector<bool>{false});
}

// An unreachable cache: Has holds nothing, Put fails naming the cache, and
// LastError says why.
TEST_F(RemoteStoreTest, DIST003_AnUnreachableCacheIsAnErrorNamingIt) {
    auto c = jolt::cache::Client::Dial({"https://" + jolt::testing::FreeAddr(), std::string(certs::Ca1), "jolt_x", std::chrono::milliseconds(2000)});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::Client>>(c));
    RemoteStore store(*std::get<std::unique_ptr<jolt::cache::Client>>(c), jolt::cache::NewBuildId());
    EXPECT_EQ(store.Has({ObjectDigest("a")}), std::vector<bool>{false});
    ASSERT_TRUE(store.LastError());
    EXPECT_EQ(jolt::cache::FailureOf(*store.LastError(), false), jolt::cache::Failure::unreachable);
    auto e = store.Put({{ObjectDigest("a"), "a"}});
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("the shared cache https://"), std::string::npos) << *e;
}
