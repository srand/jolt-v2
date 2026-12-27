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

// A list in runs of other lists' values (dsl::KeepLastOf, dsl::JoinLater),
// as the headers of a task's dependencies are while they are evaluated, is
// kept as its runs give it: its hash and what it adds to a base are those
// of a vector of its values, and it is never made into one. What it has
// from where its base has it is found by where that is, without a look at
// the values.
TEST(ENGINE020, Blobs_AListInRunsIsKeptWithoutBeingMade) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    auto flat = [](const dsl::CowVector<Value>& list) {
        keep::ListStorage out;
        dsl::ForEachRun(list, [&](std::span<const Value> run) { out.insert(out.end(), run.begin(), run.end()); });
        return out;
    };
    // Forty libraries, each with 50 headers of its own and those of the one below it.
    std::vector<dsl::CowVector<Value>> lists;
    std::vector<ident::Digest> digests;
    std::size_t whole = 0, kept = 0;
    {
        keep::BlobStore blobs(&store, nullptr);
        for (int k = 0; k < 40; ++k) {
            dsl::CowVector<Value> own(headers("lib" + std::to_string(k), 50));
            dsl::CowVector<Value> list = k > 0 ? dsl::JoinLater({own, lists.back()}) : own;
            std::vector<std::shared_ptr<const keep::ListStorage>> bases;
            if (k > 0) bases.push_back(lists.back().Hold());
            auto d = blobs.Keep(list, bases);
            ASSERT_TRUE(d);
            const keep::ListStorage values = flat(list);
            ASSERT_EQ(values.size(), 50u * (k + 1));
            EXPECT_EQ(*d, keep::DigestOf(values));
            // Kept once: again gives the same hash, and so does a vector of them.
            EXPECT_EQ(blobs.Keep(list, {}), d);
            EXPECT_EQ(blobs.Keep(std::make_shared<const keep::ListStorage>(values), {}), d);
            whole += keep::Encode(values).size();
            kept += fileSize(store.BlobFile(*d));
            lists.push_back(list);
            digests.push_back(*d);
        }
        for (std::size_t k = 1; k < lists.size(); ++k) {
            ASSERT_NE(lists[k].Pieces(), nullptr);
            EXPECT_FALSE(lists[k].Pieces()->Made()) << k;
            EXPECT_EQ(lists[k].Pieces()->Pieces().size(), k + 1);
        }
        // A record holds its hash, and a digest counts it as a vector of
        // its values is counted.
        keep::RecordBlobs record(&blobs);
        keep::Writer w;
        w.blobs = &record;
        keep::Put(w, lists.back());
        EXPECT_EQ(w.out.size(), 1 + digests.back().size());
        EXPECT_EQ(keep::DigestBytes(lists.back()), keep::DigestBytes(dsl::CowVector<Value>(flat(lists.back()))));
        EXPECT_FALSE(lists.back().Pieces()->Made());
        keep::Reader reader(w.out);
        reader.blobs = &record;
        dsl::CowVector<Value> back;
        keep::Get(reader, back);
        ASSERT_TRUE(reader.ok);
        // Read in the session that kept it, it is that list, made.
        EXPECT_TRUE(same(back.Get(), flat(lists.back())));
        EXPECT_TRUE(lists.back().Pieces()->Made());
        EXPECT_FALSE(lists[20].Pieces()->Made());
    }
    EXPECT_LT(kept * 10, whole);
    // Another session reads any of them.
    keep::BlobStore blobs(&store, nullptr);
    auto top = blobs.List(digests.back());
    ASSERT_TRUE(top);
    EXPECT_TRUE(same(*top, flat(lists.back())));
    auto mid = blobs.List(digests[20]);
    ASSERT_TRUE(mid);
    EXPECT_TRUE(same(*mid, flat(lists[20])));
}

// What a list is of a base is found by where the two hold their values
// first: a list whose values are the base's own, in other places, is
// found by the values.
TEST(ENGINE020, Blobs_ADeltaOfListsInRunsIsThatOfTheirValues) {
    dsl::CowVector<Value> a(headers("a", 40)), b(headers("b", 40)), c(headers("c", 40));
    const dsl::CowVector<Value> base = dsl::JoinLater({a, b});
    const dsl::CowVector<Value> list = dsl::JoinLater({c, b, a});
    keep::ListStorage baseValues, listValues;
    dsl::ForEachRun(base, [&](std::span<const Value> run) { baseValues.insert(baseValues.end(), run.begin(), run.end()); });
    dsl::ForEachRun(list, [&](std::span<const Value> run) { listValues.insert(listValues.end(), run.begin(), run.end()); });
    auto delta = keep::DeltaOf(listValues, baseValues);
    ASSERT_TRUE(delta);
    ASSERT_EQ(delta->parts.size(), 3u);
    EXPECT_FALSE(delta->parts[0].run);
    EXPECT_EQ(delta->parts[0].values.size(), 40u);
    EXPECT_TRUE(delta->parts[1].run);
    EXPECT_EQ(delta->parts[1].start, 40u);
    EXPECT_EQ(delta->parts[1].count, 40u);
    EXPECT_EQ(delta->parts[2].start, 0u);
    auto applied = keep::Apply(*delta, baseValues);
    ASSERT_TRUE(applied);
    EXPECT_TRUE(same(*applied, listValues));
    // A list held in the base's own vector: its runs, without a look.
    const keep::ListStorage& all = baseValues;
    auto self = keep::DeltaOf(all, all);
    ASSERT_TRUE(self);
    ASSERT_EQ(self->parts.size(), 1u);
    EXPECT_EQ(self->parts[0].count, 80u);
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

// What a job's declaration looks for among its inputs, the files that
// jobs generate, is found in a kept list without making it.
TEST(ENGINE020, Blobs_TheValuesOfAKeptListThatArentPlainPathsAreFoundWithoutMakingIt) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    auto generated = [](const std::string& job, const std::string& path) {
        Value v = Value::Path(path);
        v.producer = job;
        return v;
    };
    // The list below: 60 headers, a generated one at 10 and at 59.
    keep::ListStorage below = headers("b", 60);
    below[10] = generated("b gen", "b.pb.h");
    below[59] = generated("b gen", "b2.pb.h");
    // The list above: 40 of its own, a generated one at 5, then the list
    // below without its first 20, then its first 5.
    keep::ListStorage above = headers("a", 40);
    above[5] = generated("a gen", "a.pb.h");
    above.insert(above.end(), below.begin() + 20, below.end());
    above.insert(above.end(), below.begin(), below.begin() + 5);
    ident::Digest belowDigest{}, aboveDigest{};
    {
        keep::BlobStore blobs(&store, nullptr);
        auto b = std::make_shared<const keep::ListStorage>(below);
        belowDigest = *blobs.Keep(b, {});
        aboveDigest = *blobs.Keep(std::make_shared<const keep::ListStorage>(above), {b});
    }
    keep::BlobStore blobs(&store, nullptr);
    dsl::CowVector<Value> list = blobs.Lazy(aboveDigest);
    ASSERT_NE(list.Pieces(), nullptr);
    ASSERT_GE(list.Pieces()->Pieces().size(), 2u);  // kept as what it adds
    auto others = list.Pieces()->Others();
    ASSERT_EQ(others.size(), 2u);
    EXPECT_EQ(others[0].at, 5u);
    EXPECT_EQ(others[0].item->text, "a.pb.h");
    EXPECT_EQ(others[1].at, 40u + 39u);
    EXPECT_EQ(others[1].item->text, "b2.pb.h");
    EXPECT_EQ(others[1].item->producer, "b gen");
    // Those of the list below are its own.
    auto belowOthers = blobs.Lazy(belowDigest).Pieces()->Others();
    ASSERT_EQ(belowOthers.size(), 2u);
    EXPECT_EQ(belowOthers[0].at, 10u);
    EXPECT_EQ(belowOthers[1].at, 59u);
    // A job's inputs: its source, an object that a job makes, and the list.
    dsl::ValueList inputs({Value::Path("a.cpp"), generated("gen", "x.o")}, list);
    std::vector<std::string> found;
    inputs.ForEachOther([&](const Value& v) { found.push_back(v.producer + ":" + v.text); });
    EXPECT_EQ(found, (std::vector<std::string>{"gen:x.o", "a gen:a.pb.h", "b gen:b2.pb.h"}));
    EXPECT_FALSE(list.Pieces()->Made());
    // As walking the made list finds them.
    std::vector<std::string> walked;
    for (const Value& v : inputs) {
        if (!dsl::Plain(v)) walked.push_back(v.producer + ":" + v.text);
    }
    EXPECT_EQ(walked, found);
    EXPECT_TRUE(same(list.Get(), above));
    (void)gopp::os::RemoveAll(cache);
}

// A list of files is its file's bytes until its pieces or its vector are
// asked for, whole or as what it adds to a base; a list with a value that
// isn't told without being made (a command's argument with a placeholder)
// is read as it was, and both read back what was kept.
TEST(ENGINE020, Blobs_AKeptListIsReadBackWhateverItsValuesAre) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    Value generated = Value::Path("gen/a.pb.h");
    generated.producer = "lib:protoc#1";
    Value placeholder = Value::String("x");
    placeholder.segments = {dsl::Segment(dsl::Segment::Kind::text, "-o"), dsl::Segment(dsl::Segment::Kind::placeholder, "out")};
    Value nested;
    nested.kind = Value::Kind::list;
    nested.items = {Value::Path("n.h"), Value::String("s")};
    for (bool files : {true, false}) {
        keep::ListStorage below = headers("b", 60);
        below[7] = generated;
        below[8] = Value::String("-DX");
        below[9] = Value::Int(3);
        if (!files) below[20] = placeholder;
        keep::ListStorage above = headers("a", 40);
        above.insert(above.end(), below.begin(), below.end());
        if (!files) above[3] = nested;
        ident::Digest belowDigest{}, aboveDigest{};
        {
            keep::BlobStore blobs(&store, nullptr);
            auto b = std::make_shared<const keep::ListStorage>(below);
            belowDigest = *blobs.Keep(b, {});
            aboveDigest = *blobs.Keep(std::make_shared<const keep::ListStorage>(above), {b});
        }
        {
            keep::BlobStore blobs(&store, nullptr);
            dsl::CowVector<Value> list = blobs.Lazy(aboveDigest);
            ASSERT_EQ(list.size(), 100u) << files;
            ASSERT_NE(list.Pieces(), nullptr);
            EXPECT_FALSE(list.Pieces()->Made());
            EXPECT_EQ(*list.Pieces()->Digest(), aboveDigest);
            EXPECT_EQ(keep::DigestOf(list), keep::DigestOf(dsl::CowVector<Value>(std::make_shared<const keep::ListStorage>(above))));
            // Its pieces: its own 40, then the list below, which isn't made
            // for them: kept whole, a list of files is its bytes, and any
            // other a vector from the start.
            auto pieces = list.Pieces()->Pieces();
            ASSERT_EQ(pieces.size(), 2u) << files;
            ASSERT_EQ(pieces[0].own.size(), 40u);
            EXPECT_TRUE(dsl::Identical(pieces[0].own[3], above[3]));
            ASSERT_NE(pieces[1].base, nullptr);
            EXPECT_EQ(pieces[1].count, 60u);
            EXPECT_EQ(pieces[1].base->Made(), !files);
            EXPECT_FALSE(list.Pieces()->Made());
            // The pieces of a list kept whole are its vector's values.
            auto whole = pieces[1].base->Pieces();
            EXPECT_TRUE(pieces[1].base->Made());
            ASSERT_EQ(whole.size(), 1u);
            ASSERT_EQ(whole[0].own.size(), 60u);
            EXPECT_TRUE(dsl::Identical(whole[0].own[7], generated));
            EXPECT_TRUE(same(list.Get(), above)) << files;
            EXPECT_TRUE(same(blobs.Lazy(belowDigest).Get(), below)) << files;
        }
        {
            // Read as a vector first, and by its pieces after.
            keep::BlobStore blobs(&store, nullptr);
            dsl::CowVector<Value> list = blobs.Lazy(aboveDigest);
            EXPECT_TRUE(same(list.Get(), above)) << files;
            auto pieces = list.Pieces()->Pieces();
            ASSERT_EQ(pieces.size(), 2u);
            EXPECT_TRUE(dsl::Identical(pieces[0].own[39], above[39]));
            EXPECT_EQ(blobs.List(belowDigest)->size(), 60u);
        }
    }
    (void)gopp::os::RemoveAll(cache);
}

// A list's file that the store reads (its bytes are those written) and
// that isn't a list's is found so when it is read, whatever its values
// are: the list is read as nothing, and the file dropped (ENGINE-020
// rule 6).
TEST(ENGINE020, Blobs_AListsFileThatIsntAListsIsReadAsNothing) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    Value placeholder = Value::String("x");
    placeholder.segments = {dsl::Segment(dsl::Segment::Kind::text, "-o"), dsl::Segment(dsl::Segment::Kind::placeholder, "out")};
    auto read = [&](const std::string& name, const std::string& bytes) {
        const ident::Digest d = ident::HashBytes(name);
        store.WriteBlob(d, bytes);
        EXPECT_TRUE(store.HasBlob(d)) << name;
        keep::BlobStore blobs(&store, nullptr);
        const bool has = !blobs.Lazy(d).empty();
        EXPECT_EQ(store.HasBlob(d), has) << name;
        return has;
    };
    for (bool files : {true, false}) {
        const std::string tag = files ? "files " : "args ";
        keep::ListStorage l = headers("lib", 40);
        if (!files) l[4] = placeholder;
        keep::Writer whole;
        whole.Byte(0);
        keep::Put(whole, l);
        EXPECT_TRUE(read(tag + "whole", whole.out));
        EXPECT_FALSE(read(tag + "cut", whole.out.substr(0, whole.out.size() - 3)));
        EXPECT_FALSE(read(tag + "more", whole.out + "x"));
        EXPECT_FALSE(read(tag + "kind", std::string(1, '\x07') + whole.out.substr(1)));
        keep::Writer none;
        none.Byte(0);
        keep::Put(none, keep::ListStorage{});
        EXPECT_FALSE(read(tag + "none", none.out));
        // What it adds to a base: values of its own, and a run of the base.
        const ident::Digest base = ident::HashBytes(tag + "whole");
        store.WriteBlob(base, whole.out);
        auto adds = [&](std::size_t start, std::size_t count) {
            keep::ListDelta delta;
            delta.parts.emplace_back();
            delta.parts.back().values = {Value::Path("own.h"), files ? Value::Path("own2.h") : placeholder};
            delta.parts.emplace_back();
            delta.parts.back().run = true;
            delta.parts.back().start = start;
            delta.parts.back().count = count;
            keep::Writer w;
            w.Byte(1);
            keep::Put(w, base);
            keep::Put(w, delta);
            return w.out;
        };
        {
            const ident::Digest d = ident::HashBytes(tag + "adds");
            store.WriteBlob(d, adds(10, 30));
            keep::BlobStore blobs(&store, nullptr);
            dsl::CowVector<Value> kept = blobs.Lazy(d);
            ASSERT_EQ(kept.size(), 32u) << tag;
            EXPECT_EQ(kept.Get()[0].text, "own.h");
            EXPECT_TRUE(dsl::Identical(kept.Get()[2], l[10]));
            EXPECT_TRUE(dsl::Identical(kept.Get()[31], l[39]));
        }
        EXPECT_FALSE(read(tag + "adds beyond", adds(10, 31)));
        EXPECT_FALSE(read(tag + "adds cut", adds(10, 30).substr(0, adds(10, 30).size() - 1)));
        EXPECT_FALSE(read(tag + "adds more", adds(10, 30) + "x"));
        EXPECT_TRUE(store.HasBlob(base));
    }
    (void)gopp::os::RemoveAll(cache);
}

// A map read from what is kept isn't made until it is read: a build that
// runs no job of a task instance never reads where its dependencies'
// files are staged.
TEST(ENGINE020, Blobs_AMapIsReadAsItIsKeptAndMadeWhenRead) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    std::vector<std::shared_ptr<const keep::MapStorage>> maps;
    std::vector<ident::Digest> digests;
    {
        keep::BlobStore blobs(&store, nullptr);
        for (int k = 0; k < 20; ++k) {
            keep::MapStorage m = k > 0 ? *maps.back() : keep::MapStorage{};
            for (int f = 0; f < 50; ++f) m["lib" + std::to_string(k) + "\ninclude/h" + std::to_string(f) + ".h"] = "linux/lib" + std::to_string(k);
            auto map = std::make_shared<const keep::MapStorage>(std::move(m));
            auto d = blobs.Keep(map, k > 0 ? std::vector{maps.back()} : std::vector<std::shared_ptr<const keep::MapStorage>>{});
            ASSERT_TRUE(d);
            maps.push_back(map);
            digests.push_back(*d);
        }
    }
    using Staged = engine::SharedMap<std::string, std::string>;
    keep::BlobStore blobs(&store, nullptr);
    Staged top = blobs.LazyMap(digests.back());
    ASSERT_TRUE(top.HasStorage());
    ASSERT_NE(top.Kept(), nullptr);
    EXPECT_FALSE(top.Kept()->Made());
    ASSERT_NE(top.Kept()->Digest(), nullptr);
    EXPECT_EQ(*top.Kept()->Digest(), digests.back());
    // Copies share it, and a record holds it by its hash, without making it.
    Staged copy = top;
    EXPECT_TRUE(copy.SharesWith(top));
    EXPECT_TRUE(blobs.LazyMap(digests.back()).SharesWith(top));
    EXPECT_EQ(keep::DigestOf(top), keep::DigestOf(Staged::Sharing(maps.back())));
    {
        keep::RecordBlobs of(&blobs);
        keep::Writer w;
        w.blobs = &of;
        keep::Put(w, top);
        EXPECT_EQ(w.out.size(), 33u);
        keep::Reader reader(w.out);
        reader.blobs = &of;
        Staged back;
        keep::Get(reader, back);
        ASSERT_TRUE(reader.ok);
        EXPECT_TRUE(back.SharesWith(top));
    }
    // Whether it has files of a producer, too: what a job's declaration
    // asks of it for the job's own outputs.
    EXPECT_TRUE(top.MayHaveGroup("lib19"));
    EXPECT_TRUE(top.MayHaveGroup("lib0"));
    EXPECT_FALSE(top.MayHaveGroup("lib20"));
    EXPECT_FALSE(top.MayHaveGroup("lib"));
    EXPECT_FALSE(top.MayHaveGroup(""));
    EXPECT_FALSE(blobs.LazyMap(digests[3]).MayHaveGroup("lib4"));
    EXPECT_FALSE(Staged().MayHaveGroup("lib0"));
    EXPECT_FALSE(top.Kept()->Made());
    // Read, it is the map.
    EXPECT_EQ(top.size(), 1000u);
    EXPECT_TRUE(top.Kept()->Made());
    EXPECT_EQ(top.Map(), *maps.back());
    EXPECT_EQ(top.at("lib3\ninclude/h7.h"), "linux/lib3");
    EXPECT_EQ(blobs.Map(digests.back()), top.Share());
    // A change gives the one changed a map of its own.
    Staged mid = blobs.LazyMap(digests[10]);
    Staged changed = mid;
    changed.emplace("new", "n");
    EXPECT_EQ(changed.size(), 551u);
    EXPECT_EQ(changed.Kept(), nullptr);
    EXPECT_EQ(mid.size(), 550u);
    EXPECT_EQ(mid.Map(), *maps[10]);
    // One whose base can't be read is read as nothing.
    ASSERT_FALSE(gopp::os::WriteFile(store.BlobFile(digests[0]), "other bytes", 0666));
    keep::BlobStore after(&store, nullptr);
    EXPECT_FALSE(after.LazyMap(digests[3]).HasStorage());
    EXPECT_FALSE(store.HasBlob(digests[3]));
    (void)gopp::os::RemoveAll(cache);
}

// The map of where a task instance's dependencies' files are staged is the
// maps of the task instances below it (engine::UnionMap): it is kept from
// those, as a map of its entries is kept, and isn't made for it.
TEST(ENGINE020, Blobs_AMapOfMapsIsKeptWithoutBeingMade) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    using Staged = engine::SharedMap<std::string, std::string>;
    auto ownOf = [](int k) {
        keep::MapStorage m;
        for (int f = 0; f < 50; ++f) m["lib" + std::to_string(k) + "\ninclude/h" + std::to_string(f) + ".h"] = "linux/lib" + std::to_string(k);
        return m;
    };
    // Forty libraries, each above the one before it: what a library passes
    // up is its own files over what the one below it passes up.
    std::vector<Staged> passed;
    std::vector<keep::MapStorage> made;
    std::vector<ident::Digest> digests;
    std::size_t whole = 0, kept = 0;
    {
        keep::BlobStore blobs(&store, nullptr);
        for (int k = 0; k < 40; ++k) {
            Staged own(ownOf(k));
            Staged map = k > 0 ? engine::UnionOf<std::string, std::string>({own, passed.back()}) : own;
            keep::MapStorage entries = ownOf(k);
            if (k > 0) entries.insert(made.back().begin(), made.back().end());
            std::vector<std::shared_ptr<const keep::MapStorage>> bases;
            if (k > 0) bases.push_back(passed.back().Hold());
            auto d = blobs.Keep(map, bases);
            ASSERT_TRUE(d);
            ASSERT_EQ(entries.size(), 50u * (k + 1));
            EXPECT_EQ(*d, keep::DigestOf(entries));
            // Kept once: again gives the same hash, and so does a map of
            // its entries.
            EXPECT_EQ(blobs.Keep(map, {}), d);
            EXPECT_EQ(blobs.Keep(std::make_shared<const keep::MapStorage>(entries), {}), d);
            whole += keep::Encode(entries).size();
            kept += fileSize(store.BlobFile(*d));
            passed.push_back(map);
            made.push_back(std::move(entries));
            digests.push_back(*d);
        }
        for (std::size_t k = 1; k < passed.size(); ++k) {
            ASSERT_NE(passed[k].Kept(), nullptr);
            EXPECT_FALSE(passed[k].Kept()->Made()) << k;
            EXPECT_EQ(passed[k].Kept()->Leaves()->size(), k + 1);
        }
        // A record holds its hash, and a digest counts it as a map of its
        // entries is counted.
        keep::RecordBlobs record(&blobs);
        keep::Writer w;
        w.blobs = &record;
        keep::Put(w, passed.back());
        EXPECT_EQ(w.out.size(), 1 + digests.back().size());
        EXPECT_EQ(keep::DigestBytes(passed.back()), keep::DigestBytes(Staged(made.back())));
        EXPECT_FALSE(passed.back().Kept()->Made());
        // Read in the session that kept it, it is that map, still not made.
        keep::Reader reader(w.out);
        reader.blobs = &record;
        Staged back;
        keep::Get(reader, back);
        ASSERT_TRUE(reader.ok);
        EXPECT_TRUE(back.SharesWith(passed.back()));
        EXPECT_FALSE(passed.back().Kept()->Made());
        EXPECT_TRUE(back.contains("lib7\ninclude/h3.h"));
        EXPECT_FALSE(back.contains("lib40\ninclude/h3.h"));
        EXPECT_FALSE(passed.back().Kept()->Made());
        // As the map of its entries, it is made.
        auto storage = blobs.Map(digests[30]);
        ASSERT_TRUE(storage);
        EXPECT_EQ(*storage, made[30]);
        EXPECT_TRUE(passed[30].Kept()->Made());
        EXPECT_FALSE(passed[20].Kept()->Made());
        EXPECT_EQ(back.Map(), made.back());
    }
    // Each is what it adds to the one below it.
    EXPECT_LT(kept * 10, whole);
    // Another session reads any of them.
    keep::BlobStore blobs(&store, nullptr);
    for (std::size_t k : {std::size_t{0}, std::size_t{1}, std::size_t{17}, digests.size() - 1}) {
        Staged read = blobs.LazyMap(digests[k]);
        ASSERT_TRUE(read.HasStorage()) << k;
        EXPECT_EQ(read.Map(), made[k]) << k;
    }
    (void)gopp::os::RemoveAll(cache);
}

// A map of maps that share keys, as the files of a task that several
// below pass up: kept as the map of its entries, whether what it adds to
// is made or not, and a small one isn't kept apart.
TEST(ENGINE020, Blobs_AMapOfMapsWithTheSameKeysIsKeptAsItsEntries) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    using Staged = engine::SharedMap<std::string, std::string>;
    auto filesOf = [](const std::string& lib, int n, const std::string& at) {
        keep::MapStorage m;
        for (int f = 0; f < n; ++f) m[lib + "\ninclude/h" + std::to_string(f) + ".h"] = at;
        return m;
    };
    keep::BlobStore blobs(&store, nullptr);
    // The same files staged at two places: the first map's place is kept.
    Staged a(filesOf("a", 60, "first")), a2(filesOf("a", 80, "second")), b(filesOf("b", 40, "b"));
    Staged all = engine::UnionOf<std::string, std::string>({a, b, a2});
    keep::MapStorage entries = filesOf("a", 60, "first");
    for (const auto& e : filesOf("b", 40, "b")) entries.insert(e);
    for (const auto& e : filesOf("a", 80, "second")) entries.insert(e);
    ASSERT_EQ(entries.size(), 120u);
    // A made base, and then one that isn't.
    auto base = std::make_shared<const keep::MapStorage>(filesOf("a", 80, "second"));
    ASSERT_TRUE(blobs.Keep(base, {}));
    auto d = blobs.Keep(all, {base});
    ASSERT_TRUE(d);
    EXPECT_EQ(*d, keep::DigestOf(entries));
    EXPECT_FALSE(all.Kept()->Made());
    Staged c(filesOf("c", 10, "c"));
    Staged above = engine::UnionOf<std::string, std::string>({c, all});
    keep::MapStorage more = entries;
    for (const auto& e : filesOf("c", 10, "c")) more.insert(e);
    auto d2 = blobs.Keep(above, {all.Hold()});
    ASSERT_TRUE(d2);
    EXPECT_EQ(*d2, keep::DigestOf(more));
    EXPECT_LT(fileSize(store.BlobFile(*d2)), keep::Encode(more).size() / 4);
    EXPECT_FALSE(all.Kept()->Made());
    EXPECT_FALSE(above.Kept()->Made());
    // Maps whose keys are all the same ones are few entries: not kept apart.
    Staged x(filesOf("x", 20, "1")), y(filesOf("x", 20, "2"));
    Staged few = engine::UnionOf<std::string, std::string>({x, y});
    EXPECT_FALSE(blobs.Keep(few, {}));
    keep::RecordBlobs record(&blobs);
    keep::Writer w;
    w.blobs = &record;
    keep::Put(w, few);
    keep::Reader reader(w.out);
    reader.blobs = &record;
    Staged back;
    keep::Get(reader, back);
    ASSERT_TRUE(reader.ok);
    EXPECT_EQ(back.Map(), filesOf("x", 20, "1"));
    // Another session reads them.
    keep::BlobStore other(&store, nullptr);
    EXPECT_EQ(other.LazyMap(*d).Map(), entries);
    EXPECT_EQ(other.LazyMap(*d2).Map(), more);
    (void)gopp::os::RemoveAll(cache);
}

// Whether a kept map has a key is found in what each map of its chain adds
// and removes, the nearest first: the answer is the made map's, and no map
// is made for it.
TEST(ENGINE020, Blobs_AKeptMapSaysWhetherItHasAKeyWithoutBeingMade) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    std::vector<std::shared_ptr<const keep::MapStorage>> maps;
    std::vector<ident::Digest> digests;
    {
        keep::BlobStore blobs(&store, nullptr);
        for (int k = 0; k < 12; ++k) {
            keep::MapStorage m = k > 0 ? *maps.back() : keep::MapStorage{};
            for (int f = 0; f < 50; ++f) m["lib" + std::to_string(k) + "\ninclude/h" + std::to_string(f) + ".h"] = "linux/lib" + std::to_string(k);
            // Each also drops a key of the one before, changes the value
            // of another, and puts back a key that one dropped.
            if (k > 0) {
                m.erase("lib" + std::to_string(k - 1) + "\ninclude/h0.h");
                m["lib" + std::to_string(k - 1) + "\ninclude/h1.h"] = "elsewhere";
            }
            if (k == 8) m["lib3\ninclude/h0.h"] = "back";
            auto map = std::make_shared<const keep::MapStorage>(std::move(m));
            auto d = blobs.Keep(map, k > 0 ? std::vector{maps.back()} : std::vector<std::shared_ptr<const keep::MapStorage>>{});
            ASSERT_TRUE(d);
            maps.push_back(map);
            digests.push_back(*d);
        }
    }
    using Staged = engine::SharedMap<std::string, std::string>;
    keep::BlobStore blobs(&store, nullptr);
    for (int k : {11, 8, 5, 1, 0}) {
        Staged kept = blobs.LazyMap(digests[k]);
        ASSERT_TRUE(kept.HasStorage());
        const keep::MapStorage& made = *maps[k];
        std::vector<std::string> keys{"", "lib", "lib0", "lib0\n", "lib12\ninclude/h0.h", "lib3\ninclude/h50.h"};
        for (int of = 0; of < 12; ++of) {
            for (int f : {0, 1, 2, 49}) keys.push_back("lib" + std::to_string(of) + "\ninclude/h" + std::to_string(f) + ".h");
        }
        for (const auto& key : keys) EXPECT_EQ(kept.contains(key), made.contains(key)) << k << " " << key;
        // The first maps are kept whole (the second shares less than half
        // of its entries with the first): one of those is made to say
        // whether it has a key that nothing above it adds or removes.
        if (k >= 5) {
            ASSERT_NE(kept.Kept(), nullptr);
            EXPECT_FALSE(kept.Kept()->Made()) << k;
        }
    }
    // One below it that is made answers for the rest of the chain.
    Staged mid = blobs.LazyMap(digests[5]);
    EXPECT_EQ(mid.size(), maps[5]->size());
    Staged top = blobs.LazyMap(digests[11]);
    for (const auto& [key, value] : *maps[11]) EXPECT_TRUE(top.contains(key)) << key;
    EXPECT_FALSE(top.contains("lib4\ninclude/h0.h"));
    EXPECT_TRUE(top.contains("lib3\ninclude/h0.h"));
    EXPECT_FALSE(top.Kept()->Made());
    EXPECT_EQ(top.Map(), *maps[11]);
    (void)gopp::os::RemoveAll(cache);
}

// A map kept whole is its file's bytes until it is read, as one kept as
// what it adds to a base is: a build that runs none of a task instance's
// jobs reads no map of where its dependencies' files are staged.
TEST(ENGINE020, Blobs_AMapKeptWholeIsntMadeUntilItIsRead) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    keep::MapStorage m;
    for (int f = 0; f < 60; ++f) m["lib" + std::to_string(f % 3) + "\ninclude/h" + std::to_string(f) + ".h"] = "linux/lib" + std::to_string(f % 3);
    auto map = std::make_shared<const keep::MapStorage>(m);
    ident::Digest digest{};
    {
        keep::BlobStore blobs(&store, nullptr);
        auto d = blobs.Keep(map, {});
        ASSERT_TRUE(d);
        digest = *d;
    }
    using Staged = engine::SharedMap<std::string, std::string>;
    keep::BlobStore blobs(&store, nullptr);
    Staged kept = blobs.LazyMap(digest);
    ASSERT_TRUE(kept.HasStorage());
    ASSERT_NE(kept.Kept(), nullptr);
    EXPECT_FALSE(kept.Kept()->Made());
    ASSERT_NE(kept.Kept()->Digest(), nullptr);
    EXPECT_EQ(*kept.Kept()->Digest(), digest);
    EXPECT_EQ(keep::DigestOf(kept), keep::DigestOf(Staged::Sharing(map)));
    // Whether it has files of a producer is told of its bytes.
    EXPECT_TRUE(kept.MayHaveGroup("lib0"));
    EXPECT_TRUE(kept.MayHaveGroup("lib2"));
    EXPECT_FALSE(kept.MayHaveGroup("lib3"));
    EXPECT_FALSE(kept.MayHaveGroup("lib"));
    EXPECT_FALSE(kept.Kept()->Made());
    // Read, it is the map; whether it has a key is asked of the map.
    EXPECT_TRUE(kept.contains("lib1\ninclude/h1.h"));
    EXPECT_FALSE(kept.contains("lib1\ninclude/h2.h"));
    EXPECT_TRUE(kept.Kept()->Made());
    EXPECT_EQ(kept.Map(), m);
    EXPECT_TRUE(kept.MayHaveGroup("lib0"));
    EXPECT_EQ(blobs.Map(digest), kept.Share());
    // One that is made first says the same of its producers.
    keep::BlobStore other(&store, nullptr);
    Staged read = other.LazyMap(digest);
    EXPECT_EQ(read.size(), 60u);
    EXPECT_TRUE(read.Kept()->MayHaveGroup("lib2"));
    EXPECT_FALSE(read.Kept()->MayHaveGroup("lib3"));
    (void)gopp::os::RemoveAll(cache);
}

// A map's file that the store reads (its bytes are those written) and
// that isn't a map's is found so when it is read, not when the map is
// made: the map is read as nothing, and the file dropped, so that the
// evaluation that refers to it is ignored and kept again (ENGINE-020
// rule 6).
TEST(ENGINE020, Blobs_AMapsFileThatIsntAMapsIsReadAsNothing) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    keep::MapStorage m;
    for (int f = 0; f < 40; ++f) m["lib\nh" + std::to_string(f) + ".h"] = "linux/lib";
    keep::Writer whole;
    whole.Byte(0);
    keep::Put(whole, m);
    using Staged = engine::SharedMap<std::string, std::string>;
    auto read = [&](const std::string& name, const std::string& bytes) {
        const ident::Digest d = ident::HashBytes(name);
        store.WriteBlob(d, bytes);
        EXPECT_TRUE(store.HasBlob(d)) << name;
        keep::BlobStore blobs(&store, nullptr);
        const bool has = blobs.LazyMap(d).HasStorage();
        EXPECT_EQ(store.HasBlob(d), has) << name;
        return has;
    };
    EXPECT_TRUE(read("whole", whole.out));
    EXPECT_FALSE(read("cut", whole.out.substr(0, whole.out.size() - 3)));
    EXPECT_FALSE(read("more", whole.out + "x"));
    EXPECT_FALSE(read("kind", std::string(1, '\x07') + whole.out.substr(1)));
    EXPECT_FALSE(read("empty", ""));
    // What it adds to a base: the keys it removes, then its entries.
    const ident::Digest base = ident::HashBytes("whole");
    store.WriteBlob(base, whole.out);
    keep::MapDelta delta;
    delta.removed = {"lib\nh0.h"};
    delta.added = {{"lib\nh40.h", "linux/lib"}};
    keep::Writer adds;
    adds.Byte(1);
    keep::Put(adds, base);
    keep::Put(adds, delta);
    {
        const ident::Digest d = ident::HashBytes("adds");
        store.WriteBlob(d, adds.out);
        keep::BlobStore blobs(&store, nullptr);
        Staged kept = blobs.LazyMap(d);
        ASSERT_TRUE(kept.HasStorage());
        EXPECT_FALSE(kept.Kept()->Made());
        EXPECT_EQ(kept.size(), 40u);
        EXPECT_FALSE(kept.contains("lib\nh0.h"));
        EXPECT_TRUE(kept.contains("lib\nh40.h"));
    }
    EXPECT_FALSE(read("adds cut", adds.out.substr(0, adds.out.size() - 3)));
    EXPECT_FALSE(read("adds more", adds.out + "x"));
    // The base of one that isn't a map's stays: it is one.
    EXPECT_TRUE(store.HasBlob(base));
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

TEST(ENGINE020, Blobs_AJobsCommandIsHeldAsWhatItIsOfTheOneBeforeIt) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    // The commands of a task instance's compiles: the same options, and
    // each its source and its object file.
    auto command = [](int k) {
        keep::ListStorage run;
        run.push_back(Value::String("g++"));
        for (int i = 0; i < 60; ++i) run.push_back(Value::String("-Ilib" + std::to_string(i) + "/include"));
        run.push_back(Value::String("-c"));
        run.push_back(Value::Path("src/s" + std::to_string(k) + ".cpp"));
        run.push_back(Value::String("-o"));
        run.push_back(Value::String("out/s" + std::to_string(k) + ".o"));
        return run;
    };
    struct Job {
        [[=keep::beside]] dsl::CowVector<Value> run;
        dsl::CowVector<Value> files;  // as any other list: kept apart
    };
    std::vector<Job> jobs(10);
    for (int k = 0; k < 10; ++k) {
        jobs[k].run = dsl::CowVector<Value>(command(k));
        jobs[k].files = dsl::CowVector<Value>(joined({headers("lib", 40), headers("own" + std::to_string(k), 2)}));
    }
    auto written = [&](const std::vector<Job>& of) {
        keep::BlobStore blobs(&store, nullptr);
        keep::RecordBlobs record(&blobs);
        keep::Writer w;
        w.blobs = &record;
        keep::Put(w, of);
        return std::move(w.out);
    };
    const std::string bytes = written(jobs);
    // The first command is kept apart, and no other: a build that reads
    // the record reads one file for them, not ten.
    auto apart = [&](const dsl::CowVector<Value>& list) { return store.HasBlob(keep::DigestOf(*list.Share())); };
    EXPECT_TRUE(apart(jobs[0].run));
    for (int k = 1; k < 10; ++k) EXPECT_FALSE(apart(jobs[k].run)) << k;
    for (int k = 0; k < 10; ++k) EXPECT_TRUE(apart(jobs[k].files)) << k;

    std::vector<Job> back;
    {
        keep::BlobStore blobs(&store, nullptr);
        keep::RecordBlobs record(&blobs);
        keep::Reader reader(bytes);
        reader.blobs = &record;
        keep::Get(reader, back);
        ASSERT_TRUE(reader.ok);
        ASSERT_EQ(back.size(), jobs.size());
        // As it is kept until it is read as a vector, and then the same
        // values.
        for (int k = 1; k < 10; ++k) {
            ASSERT_NE(back[k].run.Pieces(), nullptr) << k;
            EXPECT_FALSE(back[k].run.Pieces()->Made()) << k;
            EXPECT_EQ(back[k].run.Pieces()->Digest(), nullptr) << k;
        }
        for (int k = 0; k < 10; ++k) {
            EXPECT_EQ(back[k].run, jobs[k].run) << k;
            EXPECT_EQ(back[k].files, jobs[k].files) << k;
        }
    }
    // What was read has the digest of what was written.
    EXPECT_EQ(keep::DigestBytes(back), keep::DigestBytes(jobs));

    // A command that differs from the first in more than a value or two is
    // kept apart, and so is one of a record with none before it.
    std::vector<Job> other(2);
    other[0].run = jobs[0].run;
    keep::ListStorage far = command(1);
    for (int i = 0; i < 20; ++i) far[1 + i] = Value::String("-DX" + std::to_string(i));
    other[1].run = dsl::CowVector<Value>(far);
    (void)written(other);
    EXPECT_TRUE(apart(other[1].run));

    // Without the one it is of, the record can't be read.
    store.DropBlob(keep::DigestOf(*jobs[0].run.Share()));
    keep::BlobStore blobs(&store, nullptr);
    keep::RecordBlobs record(&blobs);
    std::vector<Job> none;
    keep::Reader reader(bytes);
    reader.blobs = &record;
    keep::Get(reader, none);
    EXPECT_FALSE(reader.ok);
    (void)gopp::os::RemoveAll(cache);
}

// The commands of a task instance's jobs that share what they begin with
// (lists in runs, DSL-008) are held as those that are vectors are: the
// same bytes, and none of them is made for it.
TEST(ENGINE020, Blobs_AJobsCommandInRunsIsHeldAsOneThatIsAVector) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", ident::HashBytes("build"));
    auto lead = [] {
        keep::ListStorage run;
        run.push_back(Value::String("g++"));
        for (int i = 0; i < 80; ++i) run.push_back(Value::String("-Ilib" + std::to_string(i) + "/include"));
        run.push_back(Value::String("-c"));
        return run;
    };
    auto own = [](int k) {
        return keep::ListStorage{Value::Path("src/s" + std::to_string(k) + ".cpp"), Value::String("-o"), Value::String("out/s" + std::to_string(k) + ".o")};
    };
    struct Job {
        [[=keep::beside]] dsl::CowVector<Value> run;
    };
    const dsl::CowVector<Value> shared(lead());
    std::vector<Job> vectors(10), runs(10);
    for (int k = 0; k < 10; ++k) {
        keep::ListStorage whole = lead();
        for (const auto& v : own(k)) whole.push_back(v);
        vectors[k].run = dsl::CowVector<Value>(whole);
        // The first as a vector, as an evaluation leaves it.
        runs[k].run = k == 0 ? dsl::CowVector<Value>(whole) : dsl::JoinLater({shared, dsl::CowVector<Value>(own(k))});
    }
    auto written = [&](const std::vector<Job>& of) {
        keep::BlobStore blobs(&store, nullptr);
        keep::RecordBlobs record(&blobs);
        keep::Writer w;
        w.blobs = &record;
        keep::Put(w, of);
        return std::move(w.out);
    };
    const std::string bytes = written(runs);
    for (int k = 1; k < 10; ++k) {
        ASSERT_NE(runs[k].run.Pieces(), nullptr) << k;
        EXPECT_FALSE(runs[k].run.Pieces()->Made()) << k;
    }
    EXPECT_EQ(bytes, written(vectors));
    // Their digest is that of the vectors too, and they still aren't made.
    EXPECT_EQ(keep::DigestBytes(runs), keep::DigestBytes(vectors));
    for (int k = 1; k < 10; ++k) EXPECT_FALSE(runs[k].run.Pieces()->Made()) << k;
    // Only the first is kept apart.
    EXPECT_TRUE(store.HasBlob(keep::DigestOf(*vectors[0].run.Share())));
    for (int k = 1; k < 10; ++k) EXPECT_FALSE(store.HasBlob(keep::DigestOf(*vectors[k].run.Share()))) << k;

    std::vector<Job> back;
    keep::BlobStore blobs(&store, nullptr);
    keep::RecordBlobs record(&blobs);
    keep::Reader reader(bytes);
    reader.blobs = &record;
    keep::Get(reader, back);
    ASSERT_TRUE(reader.ok);
    ASSERT_EQ(back.size(), vectors.size());
    for (int k = 0; k < 10; ++k) EXPECT_EQ(back[k].run, vectors[k].run) << k;
    (void)gopp::os::RemoveAll(cache);
}
