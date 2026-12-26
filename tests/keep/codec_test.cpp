// The written form of what Jolt keeps between builds (ADR-0025,
// ENGINE-020): values, containers and structs read back as they were, with
// the storage they shared, and bytes that aren't a written value refused.
#include "keep/codec.hpp"

#include "dsl/rules.hpp"

#include <gtest/gtest.h>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

using namespace jolt;
using dsl::Value;

namespace {

struct Inner {
    std::string name;
    std::int64_t n = 0;
    bool operator==(const Inner&) const = default;
};

struct Record {
    enum class Color { red, green };
    std::string text;
    bool flag = false;
    int small = 0;
    std::uint64_t big = 0;
    double ratio = 0;
    Color color = Color::red;
    std::vector<Inner> list;
    std::map<std::string, std::vector<std::string>> by_name;
    std::set<std::string> names;
    std::pair<std::string, bool> pair;
    std::optional<Inner> maybe;
    std::variant<int, std::string, Inner> either;
    [[=keep::skip]] std::function<void()> callback;
    [[=keep::skip]] const Inner* borrowed = nullptr;
    [[=keep::skip]] int of_this_build = 0;
    bool operator==(const Record& o) const {
        return text == o.text && flag == o.flag && small == o.small && big == o.big && ratio == o.ratio && color == o.color && list == o.list &&
               by_name == o.by_name && names == o.names && pair == o.pair && maybe == o.maybe && either == o.either;
    }
};

template <class T>
T roundTrip(const T& v) {
    T out;
    EXPECT_TRUE(keep::Decode(keep::Encode(v), out));
    return out;
}

Value sample() {
    Value s = Value::String("-I");
    s.segments.push_back(dsl::Segment(dsl::Segment::Kind::path, "include", "lib:gen#1"));
    s.segments.push_back(dsl::Segment(dsl::Segment::Kind::placeholder, "out"));
    Value placed = Value::Generated("lib:cxx.compile#2", "obj/a.o");
    placed.place = std::make_shared<const dsl::Placement>(dsl::Placement{dsl::Placement::Kind::as, "bin/a", 2, true});
    return Value::Map({
        {"args", Value::List({s, Value::String("plain"), Value::String("")})},
        {"flag", Value::Bool(true)},
        {"none", Value::None()},
        {"count", Value::Int(-42)},
        {"size", Value::Size(1ll << 40)},
        {"wait", Value::Duration(90)},
        {"path", Value::Path("src/a.cpp")},
        {"out", placed},
        {"hole", Value::Placeholder("root")},
        {"host", Value::HostTool("protoc")},
        {"tool", Value::TaskTool("gen", "linux-amd64-gcc")},
        {"task", Value::Task("lib", "linux-amd64-gcc", true, {{"mode", Value::String("debug")}}, "lib/jolt.build", 3, 7)},
    });
}

}  // namespace

TEST(ENGINE020, Codec_AStructIsReadBackMemberByMember) {
    Inner target{"elsewhere", 1};
    Record r;
    r.text = std::string("a\0b", 3);
    r.flag = true;
    r.small = -7;
    r.big = ~0ull;
    r.ratio = 0.25;
    r.color = Record::Color::green;
    r.list = {{"x", 1}, {"y", -(1ll << 62)}};
    r.by_name = {{"a", {"1", "2"}}, {"b", {}}};
    r.names = {"p", "q"};
    r.pair = {"k", true};
    r.maybe = Inner{"m", 9};
    r.either = Inner{"v", 3};
    r.callback = [] {};
    r.borrowed = &target;
    r.of_this_build = 5;

    Record back = roundTrip(r);
    EXPECT_EQ(back, r);
    // What is skipped is as a new Record has it.
    EXPECT_FALSE(back.callback);
    EXPECT_EQ(back.borrowed, nullptr);
    EXPECT_EQ(back.of_this_build, 0);

    r.either = std::string("s");
    r.maybe.reset();
    EXPECT_EQ(roundTrip(r), r);
}

TEST(ENGINE020, Codec_ValuesOfEveryKindAreReadBack) {
    const Value v = sample();
    const Value back = roundTrip(v);
    EXPECT_EQ(back, v);
    // operator== doesn't compare everything: the bytes do.
    EXPECT_EQ(keep::Encode(back), keep::Encode(v));
    const Value& out = back.entries[std::find_if(back.entries.begin(), back.entries.end(), [](const auto& e) { return e.first == "out"; }) - back.entries.begin()].second;
    ASSERT_TRUE(out.place);
    EXPECT_EQ(*out.place, (dsl::Placement{dsl::Placement::Kind::as, "bin/a", 2, true}));
    EXPECT_EQ(out.producer, "lib:cxx.compile#2");
}

TEST(ENGINE020, Codec_APartThatAValuesKindDoesNotUseIsNotLost) {
    Value v = Value::Path("a.h");
    v.i = 3;
    v.b = true;
    v.items = {Value::String("odd")};
    const Value back = roundTrip(v);
    EXPECT_EQ(back.i, 3);
    EXPECT_TRUE(back.b);
    ASSERT_EQ(back.items.size(), 1u);
    EXPECT_EQ(back.items[0], Value::String("odd"));
    EXPECT_EQ(back.text, "a.h");
}

TEST(ENGINE020, Codec_APathIsAByteAndItsText) {
    EXPECT_EQ(keep::Encode(Value::Path("include/lib.h")).size(), 2 + std::string("include/lib.h").size());
    EXPECT_EQ(keep::Encode(Value::String("-O2")).size(), 2 + 3u);
}

// A value whose parts are bytes alone, as a file of a list is, is passed
// without being made, to where reading it ends; any other isn't passed.
TEST(ENGINE020, Codec_AValueWhosePartsAreBytesIsPassedWithoutBeingMade) {
    auto passed = [](const Value& v) {
        const std::string bytes = keep::Encode(v);
        keep::Reader r(bytes);
        const bool ok = keep::Codec<Value>::Skip(r);
        if (ok) {
            EXPECT_EQ(r.at, bytes.size()) << bytes;
        }
        // Cut short anywhere, it isn't.
        for (std::size_t n = 0; ok && n < bytes.size(); ++n) {
            keep::Reader cut(std::string_view(bytes).substr(0, n));
            EXPECT_FALSE(keep::Codec<Value>::Skip(cut)) << n;
        }
        return ok;
    };
    Value generated = Value::Path("gen/a.pb.h");
    generated.producer = "lib:protoc#1";
    EXPECT_TRUE(passed(Value::Path("include/lib.h")));
    EXPECT_TRUE(passed(generated));
    EXPECT_TRUE(passed(Value::String("-O2")));
    EXPECT_TRUE(passed(Value::Int(-7)));
    EXPECT_TRUE(passed(Value::Size(4096)));
    EXPECT_TRUE(passed(Value::Bool(true)));
    // Segments (those of "" among them: it has none), items, entries, a
    // place, a part its kind doesn't use.
    EXPECT_FALSE(passed(Value::String("")));
    Value placeholder = Value::String("x");
    placeholder.segments = {dsl::Segment(dsl::Segment::Kind::text, "-o"), dsl::Segment(dsl::Segment::Kind::placeholder, "out")};
    EXPECT_FALSE(passed(placeholder));
    Value list;
    list.kind = Value::Kind::list;
    list.items = {Value::Path("a.h")};
    EXPECT_FALSE(passed(list));
    Value placed = Value::Path("a.out");
    placed.place = std::make_shared<const dsl::Placement>(dsl::Placement{dsl::Placement::Kind::as, "bin/a", 2, true});
    EXPECT_FALSE(passed(placed));
    Value odd = Value::Path("a.h");
    odd.i = 3;
    EXPECT_FALSE(passed(odd));
    EXPECT_FALSE(passed(sample()));
    // Bytes that are no value.
    for (const std::string& bytes : {std::string("\x0f"), std::string("\x45x", 2), std::string("\x01\x02", 2)}) {
        keep::Reader r(bytes);
        EXPECT_FALSE(keep::Codec<Value>::Skip(r)) << bytes;
    }
}

TEST(ENGINE020, Codec_SharedStorageIsWrittenOnceAndSharedAgain) {
    std::vector<Value> headers;
    for (int k = 0; k < 100; ++k) headers.push_back(Value::Path("include/h" + std::to_string(k) + ".h"));
    auto shared = std::make_shared<const std::vector<Value>>(headers);

    std::vector<dsl::DeclaredJob> jobs(3);
    for (int k = 0; k < 3; ++k) {
        jobs[k].id = "cxx.compile#" + std::to_string(k);
        jobs[k].inputs = dsl::ValueList({Value::Path("src/" + std::to_string(k) + ".cpp")}, shared);
        jobs[k].candidates = dsl::CowVector<Value>(shared);
    }
    const std::string one = keep::Encode(std::vector<dsl::DeclaredJob>{jobs[0]});
    const std::string all = keep::Encode(jobs);
    // The list is in the bytes once, not six times.
    EXPECT_LT(all.size(), one.size() + 200);

    std::vector<dsl::DeclaredJob> back;
    ASSERT_TRUE(keep::Decode(all, back));
    ASSERT_EQ(back.size(), 3u);
    for (int k = 0; k < 3; ++k) {
        EXPECT_EQ(back[k].id, jobs[k].id);
        EXPECT_EQ(back[k].inputs, jobs[k].inputs);
        ASSERT_TRUE(back[k].inputs.Shared());
        EXPECT_EQ(back[k].inputs.Shared(), back[0].inputs.Shared());
        EXPECT_EQ(back[k].candidates.Share(), back[0].inputs.Shared());
    }
    EXPECT_EQ(keep::Encode(back), all);
}

TEST(ENGINE020, Codec_DigestBytesDependOnTheValuesNotOnWhatTheyShare) {
    std::vector<Value> list;
    for (int k = 0; k < 1000; ++k) list.push_back(Value::Path("include/h" + std::to_string(k) + ".h"));
    dsl::CowVector<Value> a(list);
    std::vector<dsl::CowVector<Value>> sharing = {a, a};
    std::vector<dsl::CowVector<Value>> apart = {dsl::CowVector<Value>(list), dsl::CowVector<Value>(list)};
    EXPECT_NE(keep::Encode(sharing), keep::Encode(apart));
    EXPECT_EQ(keep::DigestBytes(sharing), keep::DigestBytes(apart));
    EXPECT_EQ(keep::DigestOf(sharing), keep::DigestOf(apart));
    // A count, and a mark and a hash for each: not the lists.
    EXPECT_EQ(keep::DigestBytes(sharing).size(), 1 + 2 * 33u);
    // Another value: other bytes.
    list.back() = Value::Path("include/other.h");
    std::vector<dsl::CowVector<Value>> other = {a, dsl::CowVector<Value>(list)};
    EXPECT_NE(keep::DigestBytes(other), keep::DigestBytes(sharing));
}

TEST(ENGINE020, Codec_AMemoHashesSharedStorageOnce) {
    struct Counting : keep::Memo {
        std::map<std::pair<const void*, const char*>, ident::Digest> known;
        std::vector<std::shared_ptr<const void>> held;
        int found = 0;
        std::optional<ident::Digest> Find(const void* p, const char* type) override {
            auto it = known.find({p, type});
            if (it == known.end()) return std::nullopt;
            ++found;
            return it->second;
        }
        void Add(std::shared_ptr<const void> p, const char* type, const ident::Digest& d) override {
            known[{p.get(), type}] = d;
            held.push_back(std::move(p));
        }
    } memo;
    dsl::CowVector<Value> a(std::vector<Value>{Value::Path("a.h"), Value::Path("b.h")});
    std::vector<dsl::CowVector<Value>> sharing = {a, a, a};
    const std::string with = keep::DigestBytes(sharing, &memo);
    EXPECT_EQ(memo.known.size(), 1u);
    EXPECT_EQ(memo.found, 2);
    EXPECT_EQ(with, keep::DigestBytes(sharing));
}

TEST(ENGINE020, Codec_ASharedMapIsReadBackSharing) {
    engine::SharedMap<std::string, std::string> m{{"a", "1"}, {"b", "2"}};
    std::vector<engine::SharedMap<std::string, std::string>> maps = {m, m, {}};
    std::vector<engine::SharedMap<std::string, std::string>> back;
    ASSERT_TRUE(keep::Decode(keep::Encode(maps), back));
    ASSERT_EQ(back.size(), 3u);
    EXPECT_EQ(back[0], m);
    EXPECT_TRUE(back[0].SharesWith(back[1]));
    EXPECT_TRUE(back[2].empty());
    // One that is written to afterwards gets its own.
    back[1]["c"] = "3";
    EXPECT_EQ(back[0].size(), 2u);
}

TEST(ENGINE020, Codec_BytesThatAreNotAWrittenValueAreRefused) {
    const std::string bytes = keep::Encode(sample());
    Value v;
    // Cut short anywhere.
    for (std::size_t n = 0; n < bytes.size(); ++n) EXPECT_FALSE(keep::Decode(std::string_view(bytes).substr(0, n), v)) << n;
    // More bytes than the value.
    EXPECT_FALSE(keep::Decode(bytes + "x", v));
    // A length beyond the bytes reserves nothing.
    std::vector<std::string> strings;
    EXPECT_FALSE(keep::Decode(std::string("\xff\xff\xff\xff\xff\xff\xff\xff\x7f", 9), strings));
    // A reference to storage that wasn't written.
    dsl::CowVector<Value> list;
    EXPECT_FALSE(keep::Decode(std::string("\x02\x05", 2), list));
    // Any byte changed: refused, or another value, never a crash.
    for (std::size_t k = 0; k < bytes.size(); ++k) {
        std::string changed = bytes;
        changed[k] = static_cast<char>(changed[k] ^ 0x5a);
        Value other;
        keep::Decode(changed, other);
    }
}

TEST(ENGINE020, Codec_StorageOfAnotherTypeIsNotTakenForTheOneAsked) {
    // Two kinds of storage in one record: the second refers to the first's number.
    struct Two {
        std::shared_ptr<const std::vector<std::string>> strings;
        std::shared_ptr<const std::vector<std::int64_t>> numbers;
    };
    Two t;
    t.strings = std::make_shared<const std::vector<std::string>>(std::vector<std::string>{"a"});
    std::string bytes = keep::Encode(t);
    bytes.back() = 2;      // numbers: a reference
    bytes.push_back(0);    // to storage 0, the strings
    Two back;
    EXPECT_FALSE(keep::Decode(bytes, back));
}
