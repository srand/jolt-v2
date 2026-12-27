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
    dsl::CowVector<Value> v = paths({"a", "b", "c"});
    dsl::AppendKeepLast(v, paths({"d", "b", "d", "e"}));
    EXPECT_EQ(v.Get(), paths({"a", "c", "b", "d", "e"}));
    dsl::AppendKeepLast(v, {});
    EXPECT_EQ(v.Get(), paths({"a", "c", "b", "d", "e"}));
    dsl::CowVector<Value> e;
    dsl::AppendKeepLast(e, paths({"x", "y", "x"}));
    EXPECT_EQ(e.Get(), paths({"y", "x"}));
    // Many lists with overlaps, against KeepLast of all of them at once.
    std::vector<Value> all;
    dsl::CowVector<Value> merged;
    for (int l = 0; l < 40; ++l) {
        std::vector<Value> list;
        for (int k = 0; k < 60; ++k) list.push_back(Value::Path("h" + std::to_string((l * 37 + k * 11) % 300)));
        all.insert(all.end(), list.begin(), list.end());
        dsl::AppendKeepLast(merged, list);
    }
    dsl::KeepLast(all);
    EXPECT_EQ(merged.Get(), all);
}

// Many lists at once give what appending them one at a time gives; one list
// without duplicates is shared, not copied (DSL-009).
TEST(DSL009, KeepLastOfIsAppendKeepLastOfEachInTurn) {
    std::vector<dsl::CowVector<Value>> lists;
    for (int l = 0; l < 40; ++l) {
        std::vector<Value> list;
        for (int k = 0; k < 60; ++k) list.push_back(Value::Path("h" + std::to_string((l * 37 + k * 11) % 300)));
        lists.emplace_back(std::move(list));
    }
    lists.emplace_back();
    std::vector<const dsl::CowVector<Value>*> pointers;
    dsl::CowVector<Value> appended;
    for (const auto& l : lists) {
        pointers.push_back(&l);
        dsl::AppendKeepLast(appended, l);
    }
    EXPECT_EQ(dsl::KeepLastOf(pointers).Get(), appended.Get());
    EXPECT_TRUE(dsl::KeepLastOf({}).empty());
    const dsl::CowVector<Value> one = paths({"a", "b"});
    EXPECT_TRUE(dsl::KeepLastOf({&one}).SharesWith(one));
    const dsl::CowVector<Value> two = paths({"b", "c", "a"});
    EXPECT_EQ(dsl::KeepLastOf({&one, &two}).Get(), paths({"b", "c", "a"}));
}

// Lists that share no value, and many more values together than any one of
// them has: every value is kept, in order (the set of those seen starts at
// the longest list's size and grows).
TEST(DSL009, KeepLastOfListsThatShareNothingKeepsEveryValue) {
    std::vector<dsl::CowVector<Value>> lists;
    std::vector<Value> expected;
    for (int l = 0; l < 50; ++l) {
        std::vector<Value> list;
        for (int k = 0; k < 100; ++k) list.push_back(Value::Path("l" + std::to_string(l) + "/h" + std::to_string(k)));
        expected.insert(expected.end(), list.begin(), list.end());
        lists.emplace_back(std::move(list));
    }
    std::vector<const dsl::CowVector<Value>*> pointers;
    for (const auto& l : lists) pointers.push_back(&l);
    EXPECT_EQ(dsl::KeepLastOf(pointers).Get(), expected);
    // And with every list a second time: the first of each pair is dropped.
    std::vector<const dsl::CowVector<Value>*> twice = pointers;
    twice.insert(twice.end(), pointers.begin(), pointers.end());
    EXPECT_EQ(dsl::KeepLastOf(twice).Get(), expected);
}

// A long result isn't made until it is read as a vector: it is runs of the
// values of the lists it was merged of, which it holds, so that it can be
// read from there without a vector of its own.
TEST(DSL009, ALongKeepLastOfIsntMadeUntilItIsRead) {
    auto path = [](int k) { return Value::Path("lib/h" + std::to_string(k) + ".h"); };
    std::vector<Value> first, second;
    for (int k = 0; k < 100; ++k) first.push_back(path(k));
    for (int k = 50; k < 200; ++k) second.push_back(path(k));
    std::vector<Value> expected;  // the last of each: 0 to 49 of the first, then the second
    for (int k = 0; k < 50; ++k) expected.push_back(path(k));
    for (int k = 50; k < 200; ++k) expected.push_back(path(k));

    dsl::CowVector<Value> merged;
    const Value* held = nullptr;
    {
        dsl::CowVector<Value> a(first), b(second);
        held = &a.Get()[0];
        merged = dsl::KeepLastOf({&a, &b});
    }
    ASSERT_NE(merged.Pieces(), nullptr);
    EXPECT_TRUE(merged.Pieces()->InRuns());
    EXPECT_FALSE(merged.Pieces()->Made());
    EXPECT_EQ(merged.size(), 200u);
    // Two runs, of the lists' values where the lists hold them, which it
    // keeps: the first 50 of one and all of the other.
    auto runs = merged.Pieces()->Pieces();
    ASSERT_EQ(runs.size(), 2u);
    EXPECT_EQ(runs[0].base, nullptr);
    EXPECT_EQ(runs[0].own.data(), held);
    EXPECT_EQ(runs[0].own.size(), 50u);
    EXPECT_EQ(runs[1].own.size(), 150u);
    std::vector<Value> read;
    dsl::ForEachRun(merged, [&](std::span<const Value> run) { read.insert(read.end(), run.begin(), run.end()); });
    EXPECT_EQ(read, expected);
    EXPECT_TRUE(dsl::IdenticalLists({&merged}, dsl::CowVector<Value>(expected)));
    EXPECT_FALSE(merged.Pieces()->Made());
    // Read as a vector, it is one, and its runs stay.
    EXPECT_EQ(merged.Get(), expected);
    EXPECT_TRUE(merged.Pieces()->Made());
    EXPECT_EQ(merged.Pieces()->Pieces().size(), 2u);
    // A copy that is changed has a vector of its own.
    dsl::CowVector<Value> changed = merged;
    changed.push_back(path(999));
    EXPECT_EQ(changed.size(), 201u);
    EXPECT_EQ(merged.size(), 200u);
    dsl::AppendKeepLast(changed, merged);
    EXPECT_EQ(changed.size(), 201u);
    EXPECT_EQ(changed.Get().front(), path(999));

    // A short one is made at once.
    dsl::CowVector<Value> c(std::vector<Value>{path(1), path(2)}), d(std::vector<Value>{path(2), path(3)});
    dsl::CowVector<Value> few = dsl::KeepLastOf({&c, &d});
    EXPECT_EQ(few.Pieces(), nullptr);
    EXPECT_EQ(few.Get(), (std::vector<Value>{path(1), path(2), path(3)}));
}

// A list with a tail in runs is read by its runs, the values before the
// tail first, without the tail being made; its iterators make it.
TEST(DSL009, AListWithATailInRunsIsReadByItsRunsWithoutMakingIt) {
    auto path = [](int k) { return Value::Path("lib/h" + std::to_string(k) + ".h"); };
    std::vector<Value> first, second;
    for (int k = 0; k < 100; ++k) first.push_back(path(k));
    for (int k = 50; k < 200; ++k) second.push_back(path(k));
    dsl::CowVector<Value> a(first), b(second);
    dsl::CowVector<Value> merged = dsl::KeepLastOf({&a, &b});
    ASSERT_NE(merged.Pieces(), nullptr);
    ASSERT_TRUE(merged.Pieces()->InRuns());
    const dsl::ValueList list({Value::Path("lib/a.cpp")}, merged);
    std::vector<std::string> read;
    std::size_t runs = 0;
    list.EachRun([&](std::span<const Value> run) {
        ++runs;
        for (const auto& v : run) read.push_back(v.text);
    });
    std::vector<std::string> expected{"lib/a.cpp"};
    for (int k = 0; k < 200; ++k) expected.push_back("lib/h" + std::to_string(k) + ".h");
    EXPECT_EQ(read, expected);
    EXPECT_EQ(runs, 3u);
    EXPECT_FALSE(merged.Pieces()->Made());
    // One without a tail, and an empty one.
    runs = 0;
    dsl::ValueList({path(1), path(2)}).EachRun([&](std::span<const Value> run) { runs += run.size(); });
    EXPECT_EQ(runs, 2u);
    dsl::ValueList().EachRun([&](std::span<const Value>) { ADD_FAILURE(); });
    // The iterators read the tail as one vector.
    std::size_t n = 0;
    for (const auto& v : list) n += !v.text.empty();
    EXPECT_EQ(n, 201u);
    EXPECT_TRUE(merged.Pieces()->Made());
}

// Lists in runs that are merged again, as the headers of a task's
// dependencies are at every task above them, aren't made for it, and the
// result is runs of the values that the first lists hold: a list is as big
// as its runs are many, however many values it has.
TEST(DSL009, ListsInRunsAreMergedWithoutBeingMade) {
    auto headers = [](const std::string& of) {
        std::vector<Value> out;
        for (int k = 0; k < 40; ++k) out.push_back(Value::Path(of + "/h" + std::to_string(k) + ".h"));
        return dsl::CowVector<Value>(std::move(out));
    };
    const dsl::CowVector<Value> a = headers("a"), b = headers("b"), c = headers("c"), d = headers("d");
    // b and c each require a; d requires both.
    const dsl::CowVector<Value> ab = dsl::KeepLastOf({&a, &b}), ac = dsl::KeepLastOf({&a, &c});
    ASSERT_NE(ab.Pieces(), nullptr);
    ASSERT_NE(ac.Pieces(), nullptr);
    const dsl::CowVector<Value> all = dsl::KeepLastOf({&ab, &ac, &d});
    ASSERT_NE(all.Pieces(), nullptr);
    EXPECT_FALSE(ab.Pieces()->Made());
    EXPECT_FALSE(ac.Pieces()->Made());
    EXPECT_FALSE(all.Pieces()->Made());
    // b's, then a's and c's as the second list has them, then d's: a's of
    // the first list are held again later.
    auto runs = all.Pieces()->Pieces();
    ASSERT_EQ(runs.size(), 4u);
    EXPECT_EQ(runs[0].own.data(), b.Get().data());
    EXPECT_EQ(runs[1].own.data(), a.Get().data());
    EXPECT_EQ(runs[2].own.data(), c.Get().data());
    EXPECT_EQ(runs[3].own.data(), d.Get().data());
    for (const auto& r : runs) EXPECT_EQ(r.own.size(), 40u);
    std::vector<Value> expected;
    for (const auto* l : {&b, &a, &c, &d}) expected.insert(expected.end(), l->begin(), l->end());
    EXPECT_EQ(all.size(), expected.size());
    EXPECT_TRUE(dsl::IdenticalLists({&b, &ac, &d}, all));
    EXPECT_FALSE(dsl::IdenticalLists({&ab, &ac, &d}, all));
    EXPECT_FALSE(dsl::IdenticalLists({&a, &b, &c, &d}, all));
    // One list that holds no value twice is itself, in runs or not.
    EXPECT_TRUE(dsl::KeepLastOf({&all}).SharesWith(all));
    dsl::CowVector<Value> same = all;
    dsl::KeepLast(same);
    EXPECT_TRUE(same.SharesWith(all));
    // Appended to, it stays in runs.
    dsl::CowVector<Value> more = ab;
    dsl::AppendKeepLast(more, ac);
    ASSERT_NE(more.Pieces(), nullptr);
    EXPECT_FALSE(more.Pieces()->Made());
    EXPECT_EQ(more.Pieces()->Pieces().size(), 3u);
    EXPECT_FALSE(ab.Pieces()->Made());
    EXPECT_FALSE(all.Pieces()->Made());
    EXPECT_EQ(all.Get(), expected);

    // Lists one after another, every value of them.
    const dsl::CowVector<Value> joined = dsl::JoinLater({d, ab, dsl::CowVector<Value>(), ac});
    ASSERT_NE(joined.Pieces(), nullptr);
    EXPECT_TRUE(joined.Pieces()->InRuns());
    EXPECT_EQ(joined.size(), 200u);
    EXPECT_EQ(joined.Pieces()->Pieces().size(), 5u);
    EXPECT_FALSE(joined.Pieces()->Made());
    EXPECT_TRUE(dsl::IdenticalLists({&d, &a, &b, &a, &c}, joined));
    EXPECT_TRUE(dsl::JoinLater({dsl::CowVector<Value>(), a}).SharesWith(a));
    EXPECT_TRUE(dsl::JoinLater({}).empty());
    const dsl::CowVector<Value> few = dsl::JoinLater({dsl::CowVector<Value>{Value::Path("x")}, dsl::CowVector<Value>{Value::Path("y")}});
    EXPECT_EQ(few.Pieces(), nullptr);
    EXPECT_EQ(few.Get(), (std::vector<Value>{Value::Path("x"), Value::Path("y")}));

    // a + b of a list in runs, as a rule may write of its dependencies'
    // headers, is in runs too, and the same storage when asked again.
    dsl::JoinedLists sums;
    const dsl::CowVector<Value> sum = sums.Of(d, ab);
    ASSERT_NE(sum.Pieces(), nullptr);
    EXPECT_FALSE(sum.Pieces()->Made());
    EXPECT_FALSE(ab.Pieces()->Made());
    EXPECT_EQ(sum.size(), 120u);
    EXPECT_TRUE(dsl::IdenticalLists({&d, &a, &b}, sum));
    EXPECT_TRUE(sums.Of(d, ab).SharesWith(sum));
    EXPECT_EQ(sums.Of(c, d).Pieces(), nullptr);
}

// Joining the same two lists again gives the list made the first time, which
// stays what it was when it or one of the two is changed afterwards; a join
// with an empty list is the other list (DSL-009).
TEST(DSL009, JoinedListsGiveTheListMadeForTheSameTwo) {
    dsl::JoinedLists joined;
    dsl::CowVector<Value> a = paths({"a", "b"});
    const dsl::CowVector<Value> b = paths({"c"});
    dsl::CowVector<Value> first = joined.Of(a, b);
    EXPECT_EQ(first.Get(), paths({"a", "b", "c"}));
    EXPECT_TRUE(joined.Of(a, b).SharesWith(first));
    EXPECT_EQ(joined.Of(b, a).Get(), paths({"c", "a", "b"}));

    // The lists are values: a change to one makes its own copy.
    first.Mut().push_back(Value::Path("d"));
    EXPECT_EQ(joined.Of(a, b).Get(), paths({"a", "b", "c"}));
    const dsl::CowVector<Value> before = a;
    a.Mut().push_back(Value::Path("e"));
    EXPECT_EQ(joined.Of(a, b).Get(), paths({"a", "b", "e", "c"}));
    EXPECT_EQ(joined.Of(before, b).Get(), paths({"a", "b", "c"}));

    const dsl::CowVector<Value> none;
    EXPECT_TRUE(joined.Of(b, none).SharesWith(b));
    EXPECT_TRUE(joined.Of(none, b).SharesWith(b));
    EXPECT_TRUE(joined.Of(none, none).empty());

    // More pairs than it keeps are joined all the same.
    std::vector<dsl::CowVector<Value>> many;
    for (int k = 0; k < 600; ++k) many.emplace_back(std::vector<Value>{Value::Path("p" + std::to_string(k))});
    for (int round = 0; round < 2; ++round) {
        for (int k = 0; k < 600; ++k) {
            EXPECT_EQ(joined.Of(many[k], b).Get(), (std::vector<Value>{Value::Path("p" + std::to_string(k)), Value::Path("c")}));
        }
    }
}

// A list appended to one whose values it all holds, without a duplicate, is
// the result: its storage is shared, not copied (DSL-009).
TEST(DSL009, AppendKeepLastOfASupersetSharesIt) {
    dsl::CowVector<Value> v = paths({"b", "a"});
    const dsl::CowVector<Value> more = paths({"a", "c", "b"});
    dsl::AppendKeepLast(v, more);
    EXPECT_EQ(v.Get(), paths({"a", "c", "b"}));
    EXPECT_TRUE(v.SharesWith(more));
    // With a duplicate in it, or a value it doesn't hold, a list of its own.
    dsl::CowVector<Value> w = paths({"b", "a"});
    dsl::AppendKeepLast(w, paths({"a", "c", "b", "c"}));
    EXPECT_EQ(w.Get(), paths({"a", "b", "c"}));
    dsl::CowVector<Value> x = paths({"d", "a"});
    dsl::CowVector<Value> shared = x;  // its storage held twice: copied, not changed
    dsl::AppendKeepLast(x, more);
    EXPECT_EQ(x.Get(), paths({"d", "a", "c", "b"}));
    EXPECT_EQ(shared.Get(), paths({"d", "a"}));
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

// Values are immutable in the language (DSL-002, DSL-003): a copy of a list
// or a map shares its items, and changing a copy, as Jolt itself does when
// it builds values, changes neither the original nor other copies.
TEST(DSL002, ACopyOfAListOrMapSharesItsItemsUntilOneIsChanged) {
    Value a = Value::List(paths({"a", "b", "c"}));
    Value b = a;
    EXPECT_TRUE(a.items.SharesWith(b.items));
    b.items.push_back(Value::Path("d"));
    EXPECT_FALSE(a.items.SharesWith(b.items));
    EXPECT_EQ(a.items.Get(), paths({"a", "b", "c"}));
    EXPECT_EQ(b.items.Get(), paths({"a", "b", "c", "d"}));
    Value c = a;
    c.items.Mut()[1] = Value::Path("x");
    c.items.erase(c.items.begin());
    c.items.insert(c.items.begin(), Value::Path("y"));
    EXPECT_EQ(c.items.Get(), paths({"y", "x", "c"}));
    EXPECT_EQ(a.items.Get(), paths({"a", "b", "c"}));
    Value d = a;
    d.items.clear();
    EXPECT_TRUE(d.items.empty());
    EXPECT_EQ(a.items.size(), 3u);

    // A list nested in a map: changing the copy's inner list leaves the
    // original's.
    Value m = Value::Map({{"files", a}, {"n", Value::Int(1)}});
    Value n = m;
    EXPECT_TRUE(m.entries.SharesWith(n.entries));
    n.entries.Mut()[0].second.items.push_back(Value::Path("z"));
    n.entries.Mut()[1].second = Value::Int(2);
    EXPECT_EQ(m.entries[0].second.items.Get(), paths({"a", "b", "c"}));
    EXPECT_EQ(m.entries[1].second, Value::Int(1));
    EXPECT_EQ(n.entries[0].second.items.Get(), paths({"a", "b", "c", "z"}));
    EXPECT_EQ(n.entries[1].second, Value::Int(2));
    // Equal whether shared or not.
    EXPECT_TRUE(a == Value::List(paths({"a", "b", "c"})));
    EXPECT_FALSE(a == b);
}

// Appending to an empty list shares the appended one; an empty list holds
// no storage.
TEST(DSL002, AppendingToAnEmptyListSharesTheOther) {
    dsl::CowVector<Value> e, other = paths({"a"});
    e.Append(other);
    EXPECT_TRUE(e.SharesWith(other));
    e.Append(dsl::CowVector<Value>(paths({"b"})));
    EXPECT_FALSE(e.SharesWith(other));
    EXPECT_EQ(e.Get(), paths({"a", "b"}));
    EXPECT_EQ(other.Get(), paths({"a"}));
    dsl::CowVector<Value> none;
    EXPECT_TRUE(none == dsl::CowVector<Value>(std::vector<Value>{}));
    EXPECT_EQ(none.Share(), nullptr);
}

// Storage shared from elsewhere, as a task's candidate headers (IDENT-002),
// is read in place and copied before it is changed.
TEST(DSL002, AdoptedStorageIsCopiedBeforeItIsChanged) {
    auto shared = std::make_shared<const std::vector<Value>>(paths({"a", "b"}));
    dsl::CowVector<Value> v(shared);
    EXPECT_EQ(v.Share(), shared);
    v.push_back(Value::Path("c"));
    EXPECT_EQ(*shared, paths({"a", "b"}));
    EXPECT_EQ(v.Get(), paths({"a", "b", "c"}));
}

// A value made again, as the -I<dir> argument of each compile of a task,
// becomes the one made first, sharing its storage; only an Identical one,
// the same in every field, stands for another.
TEST(DSL002, InternedValuesShareTheStorageOfAnIdenticalOne) {
    auto arg = [](const char* dir) {
        Value v = Value::String("-I");
        v.segments.push_back(dsl::Segment{dsl::Segment::Kind::path, dir});
        return v;
    };
    dsl::ValueInterner interner;
    Value a = arg("lib/include"), b = arg("lib/include"), c = arg("other/include");
    interner.Intern(a);
    interner.Intern(b);
    interner.Intern(c);
    EXPECT_TRUE(a.segments.SharesWith(b.segments));
    EXPECT_FALSE(a.segments.SharesWith(c.segments));
    EXPECT_EQ(b, arg("lib/include"));
    // Changing one leaves the other.
    b.segments.Mut()[0].text = "-isystem";
    EXPECT_EQ(a, arg("lib/include"));
    Value l = Value::List(paths({"x", "y"})), m = Value::List(paths({"x", "y"}));
    interner.Intern(l);
    interner.Intern(m);
    EXPECT_TRUE(l.items.SharesWith(m.items));

    // Equal but not Identical: a field its kind doesn't compare differs.
    Value p = Value::Path("a.h"), q = Value::Path("a.h");
    q.i = 7;
    EXPECT_TRUE(p == q);
    EXPECT_FALSE(dsl::Identical(p, q));
    interner.Intern(p);
    interner.Intern(q);
    EXPECT_EQ(q.i, 7);
    EXPECT_TRUE(dsl::Identical(Value::List(paths({"a"})), Value::List(paths({"a"}))));
    EXPECT_FALSE(dsl::Identical(Value::List(paths({"a"})), Value::List(paths({"b"}))));
    EXPECT_FALSE(dsl::Identical(Value::Map({{"k", Value::Int(1)}}), Value::Map({{"j", Value::Int(1)}})));
}

// Merging a dependency's list, already without duplicates, into an empty
// one keeps the dependency's list, shared (DSL-009).
TEST(DSL009, AppendKeepLastToAnEmptyListSharesAListWithoutDuplicates) {
    dsl::CowVector<Value> dep = paths({"a", "b"});
    dsl::CowVector<Value> merged;
    dsl::AppendKeepLast(merged, dep);
    EXPECT_TRUE(merged.SharesWith(dep));
    dsl::KeepLast(merged);
    EXPECT_TRUE(merged.SharesWith(dep));
    dsl::AppendKeepLast(merged, paths({"c", "a"}));
    EXPECT_EQ(merged.Get(), paths({"b", "c", "a"}));
    EXPECT_EQ(dep.Get(), paths({"a", "b"}));
}

namespace {

// A lazy list that counts how often it is made.
struct countedList : dsl::LazyVector<Value> {
    explicit countedList(std::vector<Value> of) : dsl::LazyVector<Value>(of.size()), of_(std::move(of)) {
        piece_.own = of_;
    }
    std::span<const Piece> Pieces() const override { return {&piece_, 1}; }
    void Fill(std::vector<Value>& into) const override {
        ++made;
        into = of_;
    }
    mutable int made = 0;
    std::vector<Value> of_;
    Piece piece_;
};

}  // namespace

// A list that is kept as what it adds to another stays that until it is
// read as a vector (ENGINE-020, ADR-0025).
TEST(ENGINE020, LazyList_IsMadeWhenItIsFirstReadAsAVector) {
    auto lazy = std::make_shared<countedList>(paths({"a", "b", "c"}));
    dsl::CowVector<Value> v = dsl::CowVector<Value>::Lazy(lazy);
    // Its size, its pieces and copies of it don't make it.
    EXPECT_EQ(v.size(), 3u);
    EXPECT_FALSE(v.empty());
    EXPECT_EQ(v.Pieces(), lazy.get());
    dsl::CowVector<Value> copy = v, moved = std::move(copy);
    EXPECT_TRUE(moved.SharesWith(v));
    EXPECT_EQ(moved.Id(), v.Id());
    EXPECT_TRUE(v.IsShared());
    EXPECT_EQ(lazy->made, 0);
    EXPECT_FALSE(lazy->Made());
    // Reading it does, once, for all that share it.
    EXPECT_EQ(v[1].text, "b");
    EXPECT_EQ(moved.back().text, "c");
    std::size_t n = 0;
    for (const auto& item : v) n += item.text.size();
    EXPECT_EQ(n, 3u);
    EXPECT_EQ(lazy->made, 1);
    EXPECT_TRUE(v == dsl::CowVector<Value>(paths({"a", "b", "c"})));
    // Its storage is the vector that others share, at the address that
    // identified it before it was made.
    auto storage = v.Share();
    EXPECT_EQ(storage.get(), v.Id());
    EXPECT_EQ(storage->size(), 3u);
    EXPECT_EQ(lazy->made, 1);
    // An empty lazy list is none.
    EXPECT_TRUE(dsl::CowVector<Value>::Lazy(std::make_shared<countedList>(paths({}))).empty());
    EXPECT_EQ(dsl::CowVector<Value>::Lazy(std::make_shared<countedList>(paths({}))).Pieces(), nullptr);
}

TEST(ENGINE020, LazyList_AChangeGivesAVectorOfItsOwn) {
    auto lazy = std::make_shared<countedList>(paths({"a", "b"}));
    dsl::CowVector<Value> v = dsl::CowVector<Value>::Lazy(lazy);
    dsl::CowVector<Value> changed = v;
    changed.push_back(Value::Path("c"));
    EXPECT_EQ(changed.size(), 3u);
    EXPECT_EQ(changed.Pieces(), nullptr);
    EXPECT_FALSE(changed.SharesWith(v));
    // The lazy one is as it was.
    EXPECT_EQ(v.size(), 2u);
    EXPECT_EQ(v.Pieces(), lazy.get());
    EXPECT_EQ(v.Get().size(), 2u);
    // Appended to an empty list, it is shared as it is.
    auto other = std::make_shared<countedList>(paths({"x"}));
    dsl::CowVector<Value> e;
    e.Append(dsl::CowVector<Value>::Lazy(other));
    EXPECT_EQ(e.Pieces(), other.get());
    EXPECT_EQ(other->made, 0);
    e.clear();
    EXPECT_TRUE(e.empty());
    EXPECT_EQ(e.Pieces(), nullptr);
}

TEST(ENGINE020, LazyList_AValueListsTailIsMadeWhenAValueOfItIsRead) {
    auto lazy = std::make_shared<countedList>(paths({"a.h", "b.h"}));
    dsl::ValueList inputs(paths({"a.cpp"}), dsl::CowVector<Value>::Lazy(lazy));
    EXPECT_EQ(inputs.size(), 3u);
    EXPECT_EQ(inputs.Head().size(), 1u);
    EXPECT_EQ(inputs[0].text, "a.cpp");
    EXPECT_EQ(inputs.Tail().Pieces(), lazy.get());
    dsl::ValueList copy = inputs;
    EXPECT_EQ(lazy->made, 0);
    EXPECT_EQ(inputs[2].text, "b.h");
    EXPECT_EQ(lazy->made, 1);
    EXPECT_TRUE(copy == inputs);
    EXPECT_EQ(inputs.Shared().get(), inputs.Tail().Id());
    // Its own vector holds the tail's values.
    copy.push_back(Value::Path("c.h"));
    EXPECT_EQ(copy.size(), 4u);
    EXPECT_TRUE(copy.Tail().empty());
    EXPECT_EQ(lazy->made, 1);
}
