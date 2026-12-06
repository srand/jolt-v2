// The containers of values: ValueHash, KeepLast (DSL-009) and ValueList,
// whose shared tail holds a task's candidate headers (IDENT-002).
#include "dsl/value.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;
using dsl::ValueList;

namespace {

std::vector<Value> paths(std::initializer_list<const char*> ps) {
    std::vector<Value> out;
    for (const char* p : ps) out.push_back(Value::Path(p));
    return out;
}

}  // namespace

// Equal values hash alike, whatever their kind.
TEST(ValueHash, EqualValuesHashAlike) {
    std::vector<Value> values{Value::Path("a.h"),
                              Value::Generated("x#0", "a.h"),
                              Value::String("a.h"),
                              Value::Int(3),
                              Value::Size(3),
                              Value::Bool(true),
                              Value::Placeholder("out"),
                              Value::HostTool("sh"),
                              Value::TaskTool("t", "c"),
                              Value::List(paths({"a.h", "b.h"})),
                              Value::Map({{"k", Value::Int(1)}})};
    dsl::ValueHash hash;
    for (const auto& a : values) {
        Value copy = a;
        EXPECT_EQ(hash(a), hash(copy)) << a.String();
        for (const auto& b : values) {
            if (&a != &b) {
                EXPECT_FALSE(a == b) << a.String() << " " << b.String();
            }
        }
    }
    // Fields a kind doesn't compare don't change its hash.
    Value p = Value::Path("a.h");
    Value q = p;
    q.i = 7;
    q.b = true;
    EXPECT_TRUE(p == q);
    EXPECT_EQ(hash(p), hash(q));
}

// Duplicates are removed keeping the last of each, in order, as merged
// artifact lists are, so that static libraries link in dependency order
// (DSL-009).
TEST(DSL009, KeepLastKeepsTheLastOfEachValueInOrder) {
    std::vector<Value> v = paths({"a", "b", "a", "c", "b", "d"});
    dsl::KeepLast(v);
    EXPECT_EQ(v, paths({"a", "c", "b", "d"}));
    // A generated file with the same path isn't the same value.
    std::vector<Value> g{Value::Path("a"), Value::Generated("x#0", "a"), Value::Path("a")};
    dsl::KeepLast(g);
    EXPECT_EQ(g, (std::vector<Value>{Value::Generated("x#0", "a"), Value::Path("a")}));
    std::vector<Value> none;
    dsl::KeepLast(none);
    EXPECT_TRUE(none.empty());
}

// The same result as the quadratic search it replaces, on a long list with
// many duplicates.
TEST(DSL009, KeepLastMatchesASearchFromTheEnd) {
    std::vector<Value> v;
    for (int k = 0; k < 5000; ++k) v.push_back(Value::Path("h" + std::to_string((k * 7919) % 1300)));
    std::vector<Value> want;
    for (auto it = v.rbegin(); it != v.rend(); ++it) {
        if (std::find(want.begin(), want.end(), *it) == want.end()) want.push_back(*it);
    }
    std::reverse(want.begin(), want.end());
    dsl::KeepLast(v);
    EXPECT_EQ(v, want);
}

// Appending lists one at a time, without duplicates as it goes, gives what
// removing them once from all the lists one after the other gives, as the
// merge of dependencies' artifacts requires (DSL-009).
TEST(DSL009, AppendKeepLastIsKeepLastOfTheConcatenation) {
    std::vector<Value> v = paths({"a", "b", "c"});
    dsl::AppendKeepLast(v, paths({"d", "b", "d", "e"}));
    EXPECT_EQ(v, paths({"a", "c", "b", "d", "e"}));
    dsl::AppendKeepLast(v, {});
    EXPECT_EQ(v, paths({"a", "c", "b", "d", "e"}));
    std::vector<Value> e;
    dsl::AppendKeepLast(e, paths({"x", "y", "x"}));
    EXPECT_EQ(e, paths({"y", "x"}));
    // Many lists with overlaps, against KeepLast of all of them at once.
    std::vector<Value> all, merged;
    for (int l = 0; l < 40; ++l) {
        std::vector<Value> list;
        for (int k = 0; k < 60; ++k) list.push_back(Value::Path("h" + std::to_string((l * 37 + k * 11) % 300)));
        all.insert(all.end(), list.begin(), list.end());
        dsl::AppendKeepLast(merged, list);
    }
    dsl::KeepLast(all);
    EXPECT_EQ(merged, all);
}

// A list with a shared tail reads as the whole list, in order.
TEST(ValueList, ReadsAsHeadThenSharedTail) {
    auto tail = std::make_shared<const std::vector<Value>>(paths({"b", "c"}));
    ValueList l({Value::Path("a")}, tail);
    ASSERT_EQ(l.size(), 3u);
    EXPECT_FALSE(l.empty());
    EXPECT_EQ(l[0], Value::Path("a"));
    EXPECT_EQ(l[2], Value::Path("c"));
    EXPECT_EQ(l.front(), Value::Path("a"));
    EXPECT_EQ(l.back(), Value::Path("c"));
    EXPECT_EQ(l.at(1), Value::Path("b"));
    EXPECT_THROW((void)l.at(3), std::out_of_range);
    std::vector<Value> seen;
    for (const auto& v : l) seen.push_back(v);
    EXPECT_EQ(seen, paths({"a", "b", "c"}));
    EXPECT_EQ(l.Vector(), paths({"a", "b", "c"}));
    EXPECT_EQ(std::vector<Value>(l.begin() + 1, l.end()), paths({"b", "c"}));
    EXPECT_EQ(std::find(l.begin(), l.end(), Value::Path("c")) - l.begin(), 2);
    EXPECT_EQ(std::vector<Value>(l.rbegin(), l.rend()), paths({"c", "b", "a"}));
    EXPECT_EQ(l, ValueList(paths({"a", "b", "c"})));
    EXPECT_FALSE(l == ValueList(paths({"a", "b"})));
    // An empty tail is no tail.
    EXPECT_EQ(ValueList({Value::Path("a")}, std::make_shared<const std::vector<Value>>()).Shared(), nullptr);
}

// Copies share the tail; a change makes the list its own and leaves the
// others as they were (copy on write).
TEST(ValueList, ChangingACopyLeavesTheSharedTail) {
    auto tail = std::make_shared<const std::vector<Value>>(paths({"b", "c"}));
    ValueList a({Value::Path("a")}, tail);
    ValueList b = a;
    EXPECT_EQ(a.Shared(), b.Shared());
    b.push_back(Value::Path("d"));
    EXPECT_EQ(b.Shared(), nullptr);
    EXPECT_EQ(b, ValueList(paths({"a", "b", "c", "d"})));
    EXPECT_EQ(a, ValueList(paths({"a", "b", "c"})));
    EXPECT_EQ(*tail, paths({"b", "c"}));
    ValueList c = a;
    c.Own()[1] = Value::Path("x");
    EXPECT_EQ(c, ValueList(paths({"a", "x", "c"})));
    EXPECT_EQ(a[1], Value::Path("b"));
    c.clear();
    EXPECT_TRUE(c.empty());
}
