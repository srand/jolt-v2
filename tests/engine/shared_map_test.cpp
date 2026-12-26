// SharedMap: the map of where a task instance's dependencies' files are
// staged, which its jobs share (RunRequest::staged, CXX-001).
#include "engine/shared_map.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using jolt::engine::SharedMap;

TEST(SharedMap, CopiesShareUntilOneChanges) {
    SharedMap<std::string, std::string> a(std::map<std::string, std::string>{{"k1", "v1"}, {"k2", "v2"}});
    SharedMap<std::string, std::string> b = a;
    EXPECT_TRUE(a.SharesWith(b));
    EXPECT_EQ(b.size(), 2u);
    EXPECT_TRUE(b.contains("k1"));
    EXPECT_EQ(b.at("k2"), "v2");
    EXPECT_EQ(b.find("k3"), b.end());
    EXPECT_EQ(b.lower_bound("k2")->second, "v2");
    b.emplace("k3", "v3");
    EXPECT_FALSE(a.SharesWith(b));
    EXPECT_EQ(a.size(), 2u);
    EXPECT_FALSE(a.contains("k3"));
    EXPECT_EQ(b.size(), 3u);
    b["k1"] = "w1";
    EXPECT_EQ(a.at("k1"), "v1");
    EXPECT_EQ(b.at("k1"), "w1");
    // Its only holder changes it in place.
    SharedMap<std::string, std::string> c = b;
    c = SharedMap<std::string, std::string>();
    b.erase("k3");
    EXPECT_EQ(b, (std::map<std::string, std::string>{{"k1", "w1"}, {"k2", "v2"}}));
}

TEST(SharedMap, EmptyReadsAsAnEmptyMap) {
    SharedMap<std::string, std::string> m;
    EXPECT_TRUE(m.empty());
    EXPECT_EQ(m.begin(), m.end());
    EXPECT_FALSE(m.contains("x"));
    EXPECT_EQ(m, (SharedMap<std::string, std::string>(std::map<std::string, std::string>{})));
    m["x"] = "y";
    EXPECT_EQ(m.size(), 1u);
    SharedMap<std::string, std::string> l = {{"a", "b"}};
    EXPECT_EQ(l.at("a"), "b");
}

namespace {

using Map = std::map<std::string, std::string>;
using Staged = SharedMap<std::string, std::string>;

// What maps one over another are: every entry of the first, then those of
// each next whose keys aren't there.
Map over(const std::vector<Map>& maps) {
    Map out;
    for (const auto& m : maps) out.insert(m.begin(), m.end());
    return out;
}

Staged unionOf(const std::vector<Staged>& maps) { return jolt::engine::UnionOf(maps); }

// The files of a task, as the keys of where they are staged: its name, a
// newline and a path.
Map files(const std::string& task, int n, const std::string& at = {}) {
    Map out;
    for (int k = 0; k < n; ++k) out.emplace(task + "\n" + "include/h" + std::to_string(k) + ".h", (at.empty() ? task : at) + "/h" + std::to_string(k));
    return out;
}

}  // namespace

TEST(SharedMap, AUnionsEntriesAreReadInKeyOrderEachFromTheFirstMapThatHasIt) {
    using jolt::engine::UnionCursor;
    auto read = [](const std::vector<Map>& maps) {
        std::vector<std::shared_ptr<const Map>> held;
        for (const auto& m : maps) held.push_back(std::make_shared<const Map>(m));
        std::vector<std::pair<std::string, std::string>> out;
        UnionCursor<std::string, std::string> entries(held);
        while (const auto* e = entries.Next()) out.emplace_back(e->first, e->second);
        return out;
    };
    auto listed = [](const Map& m) { return std::vector<std::pair<std::string, std::string>>(m.begin(), m.end()); };
    // None, one, an empty one among them.
    EXPECT_TRUE(read({}).empty());
    EXPECT_EQ(read({files("a", 3)}), listed(files("a", 3)));
    EXPECT_EQ(read({Map{}, files("a", 3), Map{}}), listed(files("a", 3)));
    // Tasks' files one after another, in any order of the maps.
    EXPECT_EQ(read({files("c", 4), files("a", 3), files("b", 5)}), listed(over({files("a", 3), files("b", 5), files("c", 4)})));
    // The same key in several: the first map's.
    EXPECT_EQ(read({files("a", 3, "first"), files("a", 5, "second"), files("a", 4, "third")}),
              listed(over({files("a", 3, "first"), files("a", 5, "second"), files("a", 4, "third")})));
    EXPECT_EQ(read({Map{{"k", "1"}}, Map{{"k", "2"}}, Map{{"k", "3"}}}), listed(Map{{"k", "1"}}));
    // Keys of one between those of another.
    EXPECT_EQ(read({Map{{"a", "1"}, {"c", "1"}, {"e", "1"}}, Map{{"b", "2"}, {"c", "2"}, {"d", "2"}, {"f", "2"}}}),
              listed(Map{{"a", "1"}, {"b", "2"}, {"c", "1"}, {"d", "2"}, {"e", "1"}, {"f", "2"}}));
    // Any maps: as a map that each is inserted into in turn.
    std::uint32_t seed = 12345;
    auto next = [&] { return seed = seed * 1664525u + 1013904223u, seed >> 8; };
    for (int round = 0; round < 200; ++round) {
        std::vector<Map> maps(next() % 7);
        for (std::size_t k = 0; k < maps.size(); ++k) {
            const int n = next() % 12;
            for (int e = 0; e < n; ++e) maps[k].emplace("k" + std::to_string(next() % 20), "m" + std::to_string(k));
        }
        EXPECT_EQ(read(maps), listed(over(maps))) << round;
    }
}

TEST(SharedMap, AUnionIsntMadeUntilItIsReadAsAMap) {
    Staged a(files("a", 3)), b(files("b", 4)), c(files("c", 5)), a2(files("a", 5, "other"));
    // No map and one map are themselves.
    EXPECT_FALSE(unionOf({}).HasStorage());
    EXPECT_TRUE(unionOf({Staged(), b, Staged()}).SharesWith(b));
    Staged all = unionOf({a, b, a2});
    ASSERT_NE(all.Kept(), nullptr);
    ASSERT_NE(all.Kept()->Leaves(), nullptr);
    EXPECT_EQ(all.Kept()->Leaves()->size(), 3u);
    // What it tells without being made.
    EXPECT_FALSE(all.empty());
    EXPECT_TRUE(all.contains("a\ninclude/h4.h"));
    EXPECT_TRUE(all.contains("b\ninclude/h0.h"));
    EXPECT_FALSE(all.contains("c\ninclude/h0.h"));
    EXPECT_TRUE(all.MayHaveGroup("a"));
    EXPECT_FALSE(all.MayHaveGroup("c"));
    EXPECT_FALSE(all.MayHaveGroup("include"));
    Staged copy = all;
    EXPECT_TRUE(copy.SharesWith(all));
    EXPECT_FALSE(all.Kept()->Made());
    // A union of unions is the maps below them, each once, and isn't made
    // for it either.
    Staged more = unionOf({c, all, unionOf({b, c, a})});
    ASSERT_NE(more.Kept(), nullptr);
    EXPECT_EQ(more.Kept()->Leaves()->size(), 4u);
    EXPECT_FALSE(all.Kept()->Made());
    // Maps that are all the same one are that one.
    EXPECT_TRUE(unionOf({b, b, unionOf({b, b})}).SharesWith(b));
    // Read as a map, it is one: the first of the maps with a key gives it.
    EXPECT_EQ(all.size(), 3u + 4u + 2u);
    EXPECT_TRUE(all.Kept()->Made());
    EXPECT_EQ(all.Map(), over({files("a", 3), files("b", 4), files("a", 5, "other")}));
    EXPECT_EQ(all.at("a\ninclude/h0.h"), "a/h0");
    EXPECT_EQ(all.at("a\ninclude/h4.h"), "other/h4");
    EXPECT_EQ(more.Map(), over({files("c", 5), files("a", 3), files("b", 4), files("a", 5, "other")}));
    // A made one is a map like any other to a union above it.
    Staged above = unionOf({all, c});
    ASSERT_NE(above.Kept(), nullptr);
    EXPECT_EQ(above.Kept()->Leaves()->size(), 2u);
    EXPECT_EQ(above.size(), 9u + 5u);
}

TEST(SharedMap, ChangingAMapOfAUnionLeavesTheUnionAsItWas) {
    Staged a(files("a", 3)), b(files("b", 4));
    Staged all = unionOf({a, b});
    // The map it holds isn't the one that changes: a key added later is in
    // a map of its own.
    a.emplace("a\nlate.h", "a/late");
    b.erase("b\ninclude/h0.h");
    EXPECT_FALSE(all.contains("a\nlate.h"));
    EXPECT_TRUE(all.contains("b\ninclude/h0.h"));
    EXPECT_EQ(all.Map(), over({files("a", 3), files("b", 4)}));
    // And a union changed is a map of its own.
    Staged other = unionOf({a, b});
    Staged changed = other;
    changed["x"] = "y";
    EXPECT_FALSE(changed.SharesWith(other));
    EXPECT_EQ(changed.size(), other.size() + 1);
    EXPECT_FALSE(other.contains("x"));
}

// What a union says of a key or of a group of keys without being made is
// what the made map says, whatever keys its maps hold: maps of one task's
// files each, of several tasks' files, and of files among another's.
TEST(SharedMap, AUnionAnswersForAKeyAsItsMadeMapDoes) {
    std::uint32_t seed = 4321;
    auto next = [&] { return seed = seed * 1664525u + 1013904223u, seed >> 8; };
    for (int round = 0; round < 300; ++round) {
        std::vector<Map> maps(2 + next() % 8);
        for (std::size_t k = 0; k < maps.size(); ++k) {
            const int groups = 1 + next() % 3;
            for (int g = 0; g < groups; ++g) {
                const std::string group = "g" + std::to_string(next() % 12);
                const int n = 1 + next() % 5;
                for (int e = 0; e < n; ++e) maps[k].emplace(group + "\n" + "f" + std::to_string(next() % 8), "m" + std::to_string(k));
            }
        }
        std::vector<Staged> shared;
        for (const auto& m : maps) shared.emplace_back(m);
        Staged all = unionOf(shared);
        const Map made = over(maps);
        ASSERT_NE(all.Kept(), nullptr) << round;
        for (int g = 0; g < 14; ++g) {
            const std::string group = "g" + std::to_string(g);
            const bool has = made.lower_bound(group + "\n") != made.end() && made.lower_bound(group + "\n")->first.starts_with(group + "\n");
            EXPECT_EQ(all.MayHaveGroup(group), has) << round << " " << group;
            for (int f = 0; f < 9; ++f) {
                const std::string key = group + "\n" + "f" + std::to_string(f);
                EXPECT_EQ(all.contains(key), made.contains(key)) << round << " " << group << " f" << f;
                // Its value is the first map's that has the key.
                const std::string* value = all.Find(key);
                auto it = made.find(key);
                ASSERT_EQ(value != nullptr, it != made.end()) << round << " " << group << " f" << f;
                if (value) {
                    EXPECT_EQ(*value, it->second) << round << " " << group << " f" << f;
                }
            }
        }
        // Gone through, its entries are the made map's, in its order.
        std::vector<std::pair<std::string, std::string>> walked;
        for (const auto& [key, value] : all.Each()) walked.emplace_back(key, value);
        EXPECT_EQ(walked, (std::vector<std::pair<std::string, std::string>>(made.begin(), made.end()))) << round;
        EXPECT_EQ(all.Find("g1"), nullptr);
        EXPECT_FALSE(all.MayHaveGroup("g"));
        EXPECT_FALSE(all.contains("g1"));
        EXPECT_FALSE(all.contains(""));
        EXPECT_FALSE(all.contains("z"));
        EXPECT_FALSE(all.Kept()->Made()) << round;
        EXPECT_EQ(all.Map(), made) << round;
        // A made one answers the same.
        std::size_t count = 0;
        for (const auto& [key, value] : all.Each()) {
            ASSERT_NE(all.Find(key), nullptr);
            EXPECT_EQ(*all.Find(key), value);
            EXPECT_EQ(all.at(key), value);
            ++count;
        }
        EXPECT_EQ(count, made.size());
    }
    // A map that isn't a union, and none at all.
    Staged plain(files("a", 3));
    ASSERT_NE(plain.Find("a\ninclude/h1.h"), nullptr);
    EXPECT_EQ(*plain.Find("a\ninclude/h1.h"), "a/h1");
    EXPECT_EQ(plain.Find("a\ninclude/h3.h"), nullptr);
    std::size_t count = 0;
    for (const auto& entry : plain.Each()) count += entry.first.size() > 0;
    EXPECT_EQ(count, 3u);
    Staged none;
    EXPECT_EQ(none.Find("x"), nullptr);
    for (const auto& entry : none.Each()) ADD_FAILURE() << entry.first;
    EXPECT_THROW(plain.at("missing"), std::out_of_range);
}
