// Big lists and maps of kept evaluations, each kept once, as what it adds
// to one kept before (ADR-0025, ENGINE-020).
#include "keep/blobs.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;

namespace {

std::string tempDir() {
    auto [dir, err] = gopp::os::MkdirTemp("", "jolt-blobs-");
    EXPECT_FALSE(err);
    return dir.str();
}

keep::ListStorage headers(const std::string& of, int n) {
    keep::ListStorage out;
    for (int k = 0; k < n; ++k) out.push_back(Value::Path(of + "/include/h" + std::to_string(k) + ".h"));
    return out;
}

keep::ListStorage joined(std::initializer_list<keep::ListStorage> lists) {
    keep::ListStorage out;
    for (const auto& l : lists) out.insert(out.end(), l.begin(), l.end());
    return out;
}

std::size_t fileSize(const std::string& file) {
    auto [info, err] = gopp::os::Stat(file);
    return err ? 0 : static_cast<std::size_t>(info->Size());
}

bool same(const keep::ListStorage& a, const keep::ListStorage& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), dsl::Identical);
}

}  // namespace

TEST(ENGINE020, Blobs_AListIsWhatItAddsToABase) {
    const keep::ListStorage base = joined({headers("b", 50), headers("c", 50)});
    // Its own first, then the base's; the base's in another order; one of
    // the base's left out.
    for (const keep::ListStorage& list :
         {joined({headers("a", 10), base}), joined({headers("a", 10), headers("c", 50), headers("b", 50)}), joined({headers("b", 49), headers("a", 3), headers("c", 50)})}) {
        auto delta = keep::DeltaOf(list, base);
        ASSERT_TRUE(delta);
        EXPECT_LE(delta->parts.size(), 4u);
        auto back = keep::Apply(*delta, base);
        ASSERT_TRUE(back);
        EXPECT_TRUE(same(*back, list));
    }
    // A list that holds little of the base isn't one.
    EXPECT_FALSE(keep::DeltaOf(headers("x", 100), base));
    // A value that is equal but not identical is the list's own.
    keep::ListStorage placed = base;
    placed[5].place = std::make_shared<const dsl::Placement>(dsl::Placement{dsl::Placement::Kind::as, "x", 0, false});
    auto delta = keep::DeltaOf(placed, base);
    ASSERT_TRUE(delta);
    auto back = keep::Apply(*delta, base);
    ASSERT_TRUE(back);
    EXPECT_TRUE(same(*back, placed));
    // A delta that names values the base hasn't gives nothing.
    keep::ListDelta bad;
    bad.parts.push_back({true, 90, 20, {}});
    EXPECT_FALSE(keep::Apply(bad, base));
}

TEST(ENGINE020, Blobs_AMapIsWhatItAddsToABase) {
    keep::MapStorage base;
    for (int k = 0; k < 100; ++k) base["key" + std::to_string(k)] = "value" + std::to_string(k);
    keep::MapStorage map = base;
    map["new"] = "n";
    map["key7"] = "changed";
    map.erase("key9");
    auto delta = keep::DeltaOf(map, base);
    ASSERT_TRUE(delta);
    EXPECT_EQ(delta->removed, (std::vector<std::string>{"key9"}));
    EXPECT_EQ(delta->added.size(), 2u);
    EXPECT_EQ(keep::Apply(*delta, base), map);
    EXPECT_FALSE(keep::DeltaOf(keep::MapStorage{{"a", "1"}, {"b", "2"}}, base));
}

TEST(ENGINE020, Blobs_ListsOfTaskInstancesAboveEachOtherAreKeptAsWhatEachAdds) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    // Forty libraries, each with the headers of those below it and 50 of its own.
    std::vector<std::shared_ptr<const keep::ListStorage>> lists;
    std::vector<ident::Digest> digests;
    std::size_t whole = 0, kept = 0;
    {
        keep::BlobStore blobs(&store, nullptr);
        for (int k = 0; k < 40; ++k) {
            keep::ListStorage l = headers("lib" + std::to_string(k), 50);
            if (k > 0) l.insert(l.end(), lists.back()->begin(), lists.back()->end());
            auto list = std::make_shared<const keep::ListStorage>(std::move(l));
            auto d = blobs.Keep(list, k > 0 ? std::vector{lists.back()} : std::vector<std::shared_ptr<const keep::ListStorage>>{});
            ASSERT_TRUE(d);
            // Kept once: again gives the same hash, and so does a copy.
            EXPECT_EQ(blobs.Keep(list, {}), d);
            EXPECT_EQ(blobs.Keep(std::make_shared<const keep::ListStorage>(*list), {}), d);
            whole += keep::Encode(*list).size();
            kept += fileSize(store.BlobFile(*d));
            lists.push_back(list);
            digests.push_back(*d);
        }
        // A short one stays where it is.
        EXPECT_FALSE(blobs.Keep(std::make_shared<const keep::ListStorage>(headers("s", 5)), {}));
    }
    EXPECT_LT(kept * 10, whole);
    // Another session reads any of them, and each once.
    keep::BlobStore blobs(&store, nullptr);
    auto top = blobs.List(digests.back());
    ASSERT_TRUE(top);
    EXPECT_TRUE(same(*top, *lists.back()));
    EXPECT_EQ(blobs.List(digests.back()), top);
    auto mid = blobs.List(digests[20]);
    ASSERT_TRUE(mid);
    EXPECT_TRUE(same(*mid, *lists[20]));
    // One whose base can't be read is read as nothing, and kept again.
    ASSERT_FALSE(gopp::os::WriteFile(store.BlobFile(digests[0]), "other bytes", 0666));
    keep::BlobStore after(&store, nullptr);
    EXPECT_FALSE(after.List(digests[3]));
    EXPECT_FALSE(store.HasBlob(digests[3]));
    EXPECT_FALSE(store.HasBlob(digests[0]));
    EXPECT_EQ(after.Keep(lists[3], {}), digests[3]);
    auto again = after.List(digests[3]);
    ASSERT_TRUE(again);
    EXPECT_TRUE(same(*again, *lists[3]));
    (void)gopp::os::RemoveAll(cache);
}

// A list read from what is kept stays what it adds to its base, until it
// is read as a vector: a build that changes nothing reads the big lists of
// its task instances by their pieces or not at all.
TEST(ENGINE020, Blobs_AListIsReadAsItIsKeptAndMadeWhenReadAsAVector) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    std::vector<std::shared_ptr<const keep::ListStorage>> lists;
    std::vector<ident::Digest> digests;
    {
        keep::BlobStore blobs(&store, nullptr);
        for (int k = 0; k < 40; ++k) {
            keep::ListStorage l = headers("lib" + std::to_string(k), 50);
            if (k > 0) l.insert(l.end(), lists.back()->begin(), lists.back()->end());
            auto list = std::make_shared<const keep::ListStorage>(std::move(l));
            auto d = blobs.Keep(list, k > 0 ? std::vector{lists.back()} : std::vector<std::shared_ptr<const keep::ListStorage>>{});
            ASSERT_TRUE(d);
            lists.push_back(list);
            digests.push_back(*d);
        }
    }
    keep::BlobStore blobs(&store, nullptr);
    dsl::CowVector<Value> top = blobs.Lazy(digests.back());
    ASSERT_EQ(top.size(), 2000u);
    const auto* node = top.Pieces();
    ASSERT_NE(node, nullptr);
    EXPECT_FALSE(node->Made());
    ASSERT_NE(node->Digest(), nullptr);
    EXPECT_EQ(*node->Digest(), digests.back());
    // Its own 50 headers, then all of the list below it, which is the
    // same of the one below that.
    auto pieces = node->Pieces();
    ASSERT_EQ(pieces.size(), 2u);
    EXPECT_EQ(pieces[0].base, nullptr);
    EXPECT_EQ(pieces[0].own.size(), 50u);
    EXPECT_EQ(pieces[0].own[0].text, "lib39/include/h0.h");
    ASSERT_NE(pieces[1].base, nullptr);
    EXPECT_EQ(pieces[1].start, 0u);
    EXPECT_EQ(pieces[1].count, 1950u);
    EXPECT_EQ(pieces[1].base->Count(), 1950u);
    EXPECT_FALSE(pieces[1].base->Made());
    // The one below, read too, is that base.
    dsl::CowVector<Value> below = blobs.Lazy(digests[38]);
    EXPECT_EQ(below.Pieces(), pieces[1].base);
    EXPECT_TRUE(blobs.Lazy(digests.back()).SharesWith(top));
    // Its hash is counted, and a record holds it, without making it.
    EXPECT_EQ(keep::DigestOf(top), keep::DigestOf(dsl::CowVector<Value>(lists.back())));
    {
        keep::RecordBlobs of(&blobs);
        keep::Writer w;
        w.blobs = &of;
        keep::Put(w, top);
        EXPECT_EQ(w.out.size(), 33u);
        keep::Reader reader(w.out);
        reader.blobs = &of;
        dsl::CowVector<Value> back;
        keep::Get(reader, back);
        ASSERT_TRUE(reader.ok);
        EXPECT_TRUE(back.SharesWith(top));
    }
    EXPECT_FALSE(node->Made());
    EXPECT_FALSE(pieces[1].base->Made());
    // Read as a vector, it is the list, and so are those below it.
    EXPECT_TRUE(same(top.Get(), *lists.back()));
    EXPECT_TRUE(node->Made());
    EXPECT_TRUE(same(below.Get(), *lists[38]));
    EXPECT_EQ(blobs.List(digests.back()), top.Share());
    // A list that the session keeps itself is its vector.
    keep::BlobStore other(&store, nullptr);
    ASSERT_EQ(other.Keep(lists[10], {}), digests[10]);
    dsl::CowVector<Value> held = other.Lazy(digests[10]);
    EXPECT_EQ(held.Share(), lists[10]);
    EXPECT_EQ(held.Pieces(), nullptr);
    // And the base of the one above it, which is read as it is kept.
    dsl::CowVector<Value> above = other.Lazy(digests[11]);
    ASSERT_NE(above.Pieces(), nullptr);
    EXPECT_FALSE(above.Pieces()->Made());
    EXPECT_TRUE(same(above.Get(), *lists[11]));
    // One whose base can't be read is read as nothing.
    ASSERT_FALSE(gopp::os::WriteFile(store.BlobFile(digests[0]), "other bytes", 0666));
    keep::BlobStore after(&store, nullptr);
    EXPECT_TRUE(after.Lazy(digests[3]).empty());
    EXPECT_FALSE(store.HasBlob(digests[3]));
    (void)gopp::os::RemoveAll(cache);
}

TEST(ENGINE020, Blobs_ARecordRefersToItsBigStorageByHash) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    struct Record {
        dsl::CowVector<Value> files, few;
        engine::SharedMap<std::string, std::string> staged;
    };
    Record rec;
    rec.files = dsl::CowVector<Value>(headers("lib", 500));
    rec.few = dsl::CowVector<Value>(headers("lib", 3));
    keep::MapStorage m;
    for (int k = 0; k < 500; ++k) m["lib/include/h" + std::to_string(k) + ".h"] = "linux/lib/headers/include/h" + std::to_string(k) + ".h";
    rec.staged = engine::SharedMap<std::string, std::string>(m);
    std::string bytes;
    {
        keep::BlobStore blobs(&store, nullptr);
        keep::RecordBlobs of(&blobs);
        keep::Writer w;
        w.blobs = &of;
        keep::Put(w, rec);
        bytes = std::move(w.out);
    }
    // Two hashes and three short values, not a thousand paths.
    EXPECT_LT(bytes.size(), 200u);
    keep::BlobStore blobs(&store, nullptr);
    keep::RecordBlobs of(&blobs);
    Record back, twice;
    for (Record* r : {&back, &twice}) {
        keep::Reader reader(bytes);
        reader.blobs = &of;
        keep::Get(reader, *r);
        ASSERT_TRUE(reader.ok);
    }
    EXPECT_EQ(back.files, rec.files);
    EXPECT_EQ(back.few, rec.few);
    EXPECT_EQ(back.staged, rec.staged);
    // Every record that refers to it shares the one storage.
    EXPECT_TRUE(back.files.SharesWith(twice.files));
    EXPECT_TRUE(back.staged.SharesWith(twice.staged));
    // Without the store, the record can't be read.
    Record none;
    keep::Reader reader(bytes);
    keep::Get(reader, none);
    EXPECT_FALSE(reader.ok);
    (void)gopp::os::RemoveAll(cache);
}
