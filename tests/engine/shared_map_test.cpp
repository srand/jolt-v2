// SharedMap: the map of where a task instance's dependencies' files are
// staged, which its jobs share (RunRequest::staged, CXX-001).
#include "engine/shared_map.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>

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
