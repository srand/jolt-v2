// Merkle trees, pushing them to the workspace object store and staging them
// on a worker (DIST-003), with an in-memory store in place of the shared
// cache's.
#include "cache/local.hpp"
#include "files/paths.hpp"
#include "dist/push.hpp"
#include "dist/stage.hpp"
#include "dist/tree.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>

using namespace jolt::dist;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

void mkdirAll(std::string_view p) { os::MkdirAll(p, 0777); }
void writeFile(std::string_view p, std::string_view text) { os::WriteFile(p, text, 0666); }
std::string readFile(std::string_view p) { return std::string(gopp::asStringView(os::ReadFile(p).first)); }
std::string linkTarget(std::string_view p) { return jolt::paths::Readlink(p).first.str(); }
bool isDir(std::string_view p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir();
}
bool isRegular(std::string_view p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->Mode().IsRegular();
}
bool isSymlink(std::string_view p) {
    auto [fi, err] = os::Lstat(p);
    return !err && (fi->Mode() & gopp::fs::ModeSymlink) != gopp::fs::FileMode(0);
}
// An empty directory, or an empty file.
bool isEmpty(std::string_view p) {
    auto [fi, err] = os::Stat(p);
    if (err) return false;
    if (!fi->IsDir()) return fi->Size() == 0;
    auto [entries, derr] = os::ReadDir(p);
    return !derr && entries.empty();
}

// The workspace of DIST-003's background, smaller: net and ui, each with
// sources and headers, and app.
class TreesTest : public ::testing::Test {
protected:
    std::string base, ws;
    std::unique_ptr<jolt::ident::WorkspaceIndex> index;

    void SetUp() override {
        auto [home, set] = os::LookupEnv("HOME");
        base = filepath::Join(set ? home.view() : std::string_view("."), ".cache", "jolt-tests",
                              "trees-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name())
                   .str();
        os::RemoveAll(base);
        ws = filepath::Join(base, "ws").str();
        for (const char* lib : {"net", "ui"}) {
            for (int k = 0; k < 10; ++k) write(std::format("{}/src/s{}.cpp", lib, k), std::format("// {} source {}\n", lib, k));
            for (int k = 0; k < 20; ++k) write(std::format("{}/include/{}/h{}.h", lib, lib, k), std::format("// {} header {}\n", lib, k));
        }
        write("app/main.cpp", "int main() {}\n");
        index = std::make_unique<jolt::ident::WorkspaceIndex>(ws, filepath::Join(base, "index").str());
    }
    void TearDown() override {
        os::RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) {
        mkdirAll(filepath::Dir(filepath::Join(ws, rel)));
        writeFile(filepath::Join(ws, rel).str(), text);
    }
    std::vector<std::string> headers(const std::string& lib) {
        std::vector<std::string> out;
        for (int k = 0; k < 20; ++k) out.push_back(std::format("{}/include/{}/h{}.h", lib, lib, k));
        return out;
    }
    // The input tree of a compile of lib's source k: the source and the
    // library's headers.
    MerkleTree compile(const std::string& lib, int k) {
        auto paths = headers(lib);
        paths.push_back(std::format("{}/src/s{}.cpp", lib, k));
        return tree(paths);
    }
    MerkleTree tree(const std::vector<std::string>& paths) {
        auto t = InputTree(paths, ws, *index);
        if (auto* e = std::get_if<std::string>(&t)) {
            ADD_FAILURE() << *e;
            return {};
        }
        return std::get<MerkleTree>(t);
    }
    // The digest of the tree at a directory of a tree, as its parent lists it.
    static Digest subtree(const MerkleTree& t, const std::string& dir) {
        Digest d = t.root;
        std::string_view rest = dir;
        while (!rest.empty()) {
            auto slash = rest.find('/');
            std::string part(rest.substr(0, slash));
            const Tree* tree = t.TreeOf(d);
            auto e = std::find_if(tree->entries.begin(), tree->entries.end(), [&](const TreeEntry& x) { return x.name == part; });
            if (e == tree->entries.end()) {
                ADD_FAILURE() << "no " << dir;
                return {};
            }
            d = e->digest;
            rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
        }
        return d;
    }
    jolt::ident::Digest fileDigest(const std::string& rel) { return *jolt::ident::HashFile(filepath::Join(ws, rel).str()); }
};

}  // namespace

TEST(DIST003, ATreeObjectRoundTrips) {
    Tree t;
    t.entries.push_back(TreeEntry{"a.h", EntryKind::file, ObjectDigest("a"), 1, 1, {}});
    t.entries.push_back(TreeEntry{"bin", EntryKind::directory, ObjectDigest("x"), 10, 3, {}});
    t.entries.push_back(TreeEntry{"link", EntryKind::symlink, {}, 0, 1, "a.h"});
    t.entries.push_back(TreeEntry{"run.sh", EntryKind::executable, ObjectDigest("r"), 2, 1, {}});
    auto back = Tree::Decode(t.Encode());
    ASSERT_TRUE(back);
    EXPECT_EQ(back->entries, t.entries);
    EXPECT_FALSE(Tree::Decode("not a tree"));
    std::string truncated = t.Encode();
    truncated.pop_back();
    EXPECT_FALSE(Tree::Decode(truncated));
}

// contracts/cache.proto TreeObject: "fields in field-number order, every
// field written only when it isn't its default, no unknown fields, and
// entries sorted by name"; bytes that break a rule are refused.
TEST(DIST003, ATreeObjectThatIsntTheDeterministicEncodingIsRefused) {
    const Digest d = ObjectDigest("a");
    const std::string digest(reinterpret_cast<const char*>(d.data()), d.size());
    auto object = [](const std::vector<std::string>& entries) {
        std::string out;
        for (const auto& e : entries) out += std::string("\x0a") + static_cast<char>(e.size()) + e;
        return out;
    };
    const std::string name = std::string("\x0a\x01") + "a";
    const std::string kind = "\x10\x01";
    const std::string dig = std::string("\x1a\x20") + digest;
    const std::string sizes = "\x20\x01\x28\x01";
    const std::string good = object({name + kind + dig + sizes});
    Tree t{{TreeEntry{"a", EntryKind::file, d, 1, 1, {}}}};
    EXPECT_EQ(t.Encode(), good);
    ASSERT_TRUE(Tree::Decode(good));
    EXPECT_EQ(Tree::Decode(good)->entries, t.entries);

    EXPECT_FALSE(Tree::Decode(object({kind + name + dig + sizes}))) << "fields out of order";
    EXPECT_FALSE(Tree::Decode(object({name + kind + dig + sizes + "\x32\x00"}))) << "a default written";
    EXPECT_FALSE(Tree::Decode(object({name + kind + dig + sizes + "\x38\x01"}))) << "an unknown field";
    EXPECT_FALSE(Tree::Decode(good + "\x10\x01")) << "an unknown field of the tree object";
    EXPECT_FALSE(Tree::Decode(object({name + kind + kind + dig + sizes}))) << "a field twice";
    EXPECT_FALSE(Tree::Decode(object({name + dig + sizes}))) << "no kind";
    EXPECT_FALSE(Tree::Decode(object({name + "\x10\x07" + dig + sizes}))) << "no such kind";
    EXPECT_FALSE(Tree::Decode(object({name + kind + "\x1a\x01x" + sizes}))) << "a digest of 1 byte";
    EXPECT_FALSE(Tree::Decode(object({name + "\x10\x04" + dig + sizes + "\x32\x01" + "b"}))) << "a symbolic link with a digest";
    EXPECT_FALSE(Tree::Decode(object({name + kind + dig + sizes + "\x32\x01" + "b"}))) << "a file with a target";
    EXPECT_FALSE(Tree::Decode(object({"\x10\x01" + dig + sizes}))) << "an empty name";
    const std::string b = std::string("\x0a\x01") + "b" + kind + dig + sizes;
    EXPECT_FALSE(Tree::Decode(object({b, name + kind + dig + sizes}))) << "unsorted";
    EXPECT_FALSE(Tree::Decode(object({name + kind + dig + sizes, name + kind + dig + sizes}))) << "a name twice";
    EXPECT_TRUE(Tree::Decode(object({name + kind + dig + sizes, b})));
    // A symbolic link: no digest, its target (CACHE-004).
    Tree link{{TreeEntry{"l", EntryKind::symlink, {}, 0, 0, "a.h"}}};
    EXPECT_EQ(link.Encode(), object({std::string("\x0a\x01l\x10\x04\x32\x03") + "a.h"}));
    // The empty directory: no bytes.
    EXPECT_EQ(Tree{}.Encode(), "");
    ASSERT_TRUE(Tree::Decode(""));
    EXPECT_TRUE(Tree::Decode("")->entries.empty());
}

TEST_F(TreesTest, DIST003_ADirectorysDigestCoversEverythingBelowIt) {
    // Two compiles of net share the subtree of net/include.
    auto a = compile("net", 0), b = compile("net", 1);
    EXPECT_NE(a.root, b.root);
    EXPECT_EQ(subtree(a, "net/include"), subtree(b, "net/include"));
    EXPECT_NE(subtree(a, "net/src"), subtree(b, "net/src"));
    // A changed header changes every tree above it.
    Digest before = subtree(a, "net/include");
    write("net/include/net/h3.h", "// changed\n");
    os::Chtimes(filepath::Join(ws, "net/include/net/h3.h"), gopp::time::Time{}, gopp::time::Now().Add(-gopp::time::Hour));
    auto c = compile("net", 0);
    EXPECT_NE(subtree(c, "net/include"), before);
    EXPECT_NE(c.root, a.root);
    // Sizes and object counts add up.
    EXPECT_EQ(a.objects, a.trees.size() + a.files.size());
}

TEST_F(TreesTest, DIST003_S01_OnlyTheInputsOfRemoteJobsArePushed) {
    std::vector<MerkleTree> trees;
    for (int k = 0; k < 10; ++k) trees.push_back(compile("net", k));
    trees.push_back(tree({"app/main.cpp", "net/include/net/h0.h"}));
    std::vector<const MerkleTree*> ptrs;
    for (const auto& t : trees) ptrs.push_back(&t);
    MemoryStore store;
    auto r = Push(ptrs, store);
    ASSERT_FALSE(r.error) << *r.error;
    // Every file of net and app they declare, and none of ui.
    for (int k = 0; k < 10; ++k) EXPECT_TRUE(store.Has({fileDigest(std::format("net/src/s{}.cpp", k))})[0]);
    for (const auto& h : headers("net")) EXPECT_TRUE(store.Has({fileDigest(h)})[0]) << h;
    EXPECT_TRUE(store.Has({fileDigest("app/main.cpp")})[0]);
    for (const auto& h : headers("ui")) EXPECT_FALSE(store.Has({fileDigest(h)})[0]) << h;
    for (int k = 0; k < 10; ++k) EXPECT_FALSE(store.Has({fileDigest(std::format("ui/src/s{}.cpp", k))})[0]);
    // Each object once, in batches: far fewer calls than objects.
    EXPECT_EQ(r.uploaded, store.size());
    EXPECT_LT(r.uploads, 5u);
    EXPECT_LT(r.queries, 10u);
}

TEST_F(TreesTest, DIST003_S02_ASubtreeTheStoreHoldsIsntQueriedBelowItsRoot) {
    MemoryStore store;
    // An earlier build pushed the tree of net/include.
    auto earlier = tree(headers("net"));
    ASSERT_FALSE(Push({&earlier}, store).error);
    Digest include = subtree(earlier, "net/include");
    std::size_t before = store.calls().has.size();

    std::vector<MerkleTree> trees;
    for (int k = 0; k < 10; ++k) trees.push_back(compile("net", k));
    std::vector<const MerkleTree*> ptrs;
    for (const auto& t : trees) ptrs.push_back(&t);
    auto r = Push(ptrs, store);
    ASSERT_FALSE(r.error) << *r.error;
    std::size_t askedInclude = 0, askedBelow = 0;
    std::set<Digest> below;
    for (const auto& h : headers("net")) below.insert(fileDigest(h));
    below.insert(subtree(earlier, "net/include/net"));
    auto calls = store.calls().has;
    for (std::size_t c = before; c < calls.size(); ++c) {
        for (const auto& d : calls[c]) {
            askedInclude += d == include;
            askedBelow += below.contains(d);
        }
    }
    EXPECT_EQ(askedInclude, 1u);
    EXPECT_EQ(askedBelow, 0u);
    // Only the sources and the trees above them were pushed.
    EXPECT_EQ(r.uploaded, 10u + 10u * 3u);  // a source, and the trees of net/src, net and the root, per compile
}

TEST_F(TreesTest, DIST003_APushedTreeIsCompleteInTheStore) {
    // Each tree object is uploaded after everything below it, even in
    // batches of one.
    struct Checking final : ObjectStore {
        MemoryStore inner;
        std::vector<std::string> problems;
        std::vector<bool> Has(const std::vector<Digest>& d) override { return inner.Has(d); }
        std::map<Digest, std::string> Get(const std::vector<Digest>& d) override { return inner.Get(d); }
        std::optional<std::string> Put(const std::vector<std::pair<Digest, std::string>>& objects) override {
            for (const auto& [d, content] : objects) {
                if (auto t = Tree::Decode(content)) {
                    for (const auto& e : t->entries) {
                        if (e.kind != EntryKind::symlink && !inner.Has({e.digest})[0]) problems.push_back(e.name);
                    }
                }
                if (auto err = inner.Put({{d, content}})) return err;
            }
            return std::nullopt;
        }
    } store;
    auto t = compile("ui", 3);
    auto r = Push({&t}, store, 1);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_TRUE(store.problems.empty()) << store.problems.front();
    EXPECT_EQ(r.uploaded, t.objects);
}

TEST_F(TreesTest, DIST003_AStoreRefusesAnObjectThatDoesntMatchItsDigest) {
    MemoryStore store;
    auto err = store.Put({{ObjectDigest("a"), "b"}});
    ASSERT_TRUE(err);
    EXPECT_EQ(store.size(), 0u);
}

TEST_F(TreesTest, DIST003_S03_CompilesSharingHeadersFetchThemOncePerWorker) {
    MemoryStore remote;
    std::vector<MerkleTree> trees;
    for (int k = 0; k < 8; ++k) trees.push_back(compile("net", k));
    std::vector<const MerkleTree*> ptrs;
    for (const auto& t : trees) ptrs.push_back(&t);
    ASSERT_FALSE(Push(ptrs, remote).error);

    DirStore local(filepath::Join(base, "w1", "objects").str());
    Stager w1(local);
    Digest include = subtree(trees[0], "net/include");
    std::size_t gotBefore = remote.calls().got_objects;
    std::size_t includeFetches = 0;
    for (int k = 0; k < 8; ++k) {
        bool held = local.Has({include})[0];
        auto r = w1.Fetch(trees[k].root, remote);
        ASSERT_FALSE(r.error) << *r.error;
        includeFetches += !held && local.Has({include})[0];
        std::string sandbox = filepath::Join(base, "w1", std::format("job{}", k)).str();
        ASSERT_FALSE(w1.Place(trees[k].root, sandbox));
        for (const auto& h : headers("net")) {
            EXPECT_EQ(readFile(filepath::Join(sandbox, h)), readFile(filepath::Join(ws, h))) << h;
            // Read-only, and the worker's one copy.
            auto [fi, serr] = os::Stat(filepath::Join(sandbox, h));
            ASSERT_FALSE(serr) << h;
            EXPECT_EQ(fi->Mode().Perm() & gopp::fs::FileMode(0222), gopp::fs::FileMode(0)) << h;
            auto [orig, oerr] = os::Stat(local.PathOf(fileDigest(h)));
            EXPECT_TRUE(!oerr && os::SameFile(fi, orig)) << h;
        }
    }
    EXPECT_EQ(includeFetches, 1u);
    // The headers and the tree of net/include once, then a source and its
    // trees per compile.
    std::size_t got = remote.calls().got_objects - gotBefore;
    EXPECT_EQ(got, (20u + 2u) + 8u * (1u + 3u));
}

// A worker stages a dependency's artifact from its tree (DIST-003) and
// stores it in its local cache with its links as links (CACHE-004).
TEST_F(TreesTest, CACHE004_AWorkerStagesAnArtifactsLinksAsLinks) {
    MemoryStore remote;
    // The tree the shared cache builds for bin/busybox and bin/sh -> busybox.
    const std::string busybox = "busybox";
    Tree bin;
    bin.entries.push_back(TreeEntry{"busybox", EntryKind::executable, ObjectDigest(busybox), busybox.size(), 1, {}});
    bin.entries.push_back(TreeEntry{"sh", EntryKind::symlink, {}, 0, 0, "busybox"});
    std::string binContent = bin.Encode();
    Tree top;
    top.entries.push_back(TreeEntry{"bin", EntryKind::directory, ObjectDigest(binContent), busybox.size(), 2, {}});
    std::string topContent = top.Encode();
    ASSERT_FALSE(remote.Put({{ObjectDigest(busybox), busybox}}));
    ASSERT_FALSE(remote.Put({{ObjectDigest(binContent), binContent}}));
    ASSERT_FALSE(remote.Put({{ObjectDigest(topContent), topContent}}));

    DirStore objects(filepath::Join(base, "w1", "objects").str());
    Stager w1(objects);
    ASSERT_FALSE(w1.Fetch(ObjectDigest(topContent), remote).error);
    std::string staged = filepath::Join(base, "w1", "dep").str();
    ASSERT_FALSE(w1.Place(ObjectDigest(topContent), staged));
    ASSERT_TRUE(isSymlink(filepath::Join(staged, "bin/sh").str()));
    EXPECT_EQ(linkTarget(filepath::Join(staged, "bin/sh").str()), std::string("busybox"));

    auto lc = std::get<std::unique_ptr<jolt::cache::LocalCache>>(jolt::cache::LocalCache::Open(filepath::Join(base, "w1", "cache").str()));
    const std::string fp(64, 'a');
    ASSERT_FALSE(lc->Store(fp, staged, {"bin/busybox", "bin/sh"}, "", {{"bin/sh", "busybox"}}));
    auto a = std::get<jolt::cache::Artifact>(lc->Read(fp));
    ASSERT_EQ(a.files.size(), 2u);
    EXPECT_EQ(a.files[1].link_target, "busybox");
    ASSERT_FALSE(lc->Extract(fp, filepath::Join(base, "w1", "job", "deps").str(), jolt::cache::LocalCache::Place::link));
    EXPECT_EQ(linkTarget(filepath::Join(base, "w1", "job", "deps", "bin/sh").str()), std::string("busybox"));
}

// A worker stages an artifact's empty directories, directory entries whose
// tree object is empty (CACHE-005); the empty tree object has the digest
// of an empty file, and the worker tells them apart by their entries.
TEST_F(TreesTest, CACHE005_AWorkerStagesAnArtifactsEmptyDirectories) {
    MemoryStore remote;
    const std::string empty;
    Tree etc;
    etc.entries.push_back(TreeEntry{"empty", EntryKind::file, ObjectDigest(empty), 0, 1, {}});
    std::string etcContent = etc.Encode();
    Tree usr;
    usr.entries.push_back(TreeEntry{"lib", EntryKind::directory, ObjectDigest(Tree{}.Encode()), 0, 1, {}});
    std::string usrContent = usr.Encode();
    EXPECT_EQ(Tree{}.Encode(), empty) << "an empty tree object is zero bytes";
    Tree top;
    top.entries.push_back(TreeEntry{"etc", EntryKind::directory, ObjectDigest(etcContent), 0, 2, {}});
    top.entries.push_back(TreeEntry{"lib", EntryKind::symlink, {}, 0, 0, "usr/lib"});
    top.entries.push_back(TreeEntry{"tmp", EntryKind::directory, ObjectDigest(empty), 0, 1, {}});
    top.entries.push_back(TreeEntry{"usr", EntryKind::directory, ObjectDigest(usrContent), 0, 2, {}});
    std::string topContent = top.Encode();
    ASSERT_FALSE(remote.Put({{ObjectDigest(empty), empty}}));
    ASSERT_FALSE(remote.Put({{ObjectDigest(etcContent), etcContent}, {ObjectDigest(usrContent), usrContent}}));
    ASSERT_FALSE(remote.Put({{ObjectDigest(topContent), topContent}}));

    DirStore objects(filepath::Join(base, "w1", "objects").str());
    Stager w1(objects);
    ASSERT_FALSE(w1.Fetch(ObjectDigest(topContent), remote).error);
    std::string staged = filepath::Join(base, "w1", "dep").str();
    ASSERT_FALSE(w1.Place(ObjectDigest(topContent), staged));
    EXPECT_TRUE(isDir(filepath::Join(staged, "tmp").str()));
    EXPECT_TRUE(isEmpty(filepath::Join(staged, "tmp").str()));
    EXPECT_TRUE(isEmpty(filepath::Join(staged, "usr/lib").str()));
    EXPECT_TRUE(isRegular(filepath::Join(staged, "etc/empty").str()));
    EXPECT_EQ(linkTarget(filepath::Join(staged, "lib").str()), std::string("usr/lib"));

    auto lc = std::get<std::unique_ptr<jolt::cache::LocalCache>>(jolt::cache::LocalCache::Open(filepath::Join(base, "w1", "cache").str()));
    const std::string fp(64, 'b');
    ASSERT_FALSE(lc->Store(fp, staged, {"etc/empty", "lib", "tmp", "usr/lib"}, "", {{"lib", "usr/lib"}}));
    auto a = std::get<jolt::cache::Artifact>(lc->Read(fp));
    ASSERT_EQ(a.files.size(), 4u);
    EXPECT_TRUE(a.files[0].IsFile());
    EXPECT_TRUE(a.files[2].IsDirectory());
    EXPECT_TRUE(a.files[3].IsDirectory());
    ASSERT_FALSE(lc->Extract(fp, filepath::Join(base, "w1", "job", "deps").str(), jolt::cache::LocalCache::Place::link));
    EXPECT_TRUE(isEmpty(filepath::Join(base, "w1", "job", "deps", "tmp").str()));
}

TEST_F(TreesTest, DIST003_AWorkerThatHoldsATreeFetchesNothing) {
    MemoryStore remote;
    auto t = compile("net", 0);
    ASSERT_FALSE(Push({&t}, remote).error);
    DirStore local(filepath::Join(base, "w1", "objects").str());
    Stager w1(local);
    ASSERT_FALSE(w1.Fetch(t.root, remote).error);
    auto again = w1.Fetch(t.root, remote);
    EXPECT_FALSE(again.error);
    EXPECT_EQ(again.fetched, 0u);
    EXPECT_EQ(again.gets, 0u);
}

TEST_F(TreesTest, DIST003_AnObjectMissingFromTheStoreIsAnError) {
    MemoryStore remote;
    auto t = compile("net", 0);
    DirStore local(filepath::Join(base, "w1", "objects").str());
    auto r = Stager(local).Fetch(t.root, remote);
    ASSERT_TRUE(r.error);
    EXPECT_NE(r.error->find("isn't in the store"), std::string::npos) << *r.error;
}
