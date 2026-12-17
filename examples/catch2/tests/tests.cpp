// A few test cases for Catch2 to split into shards.
#include <catch_amalgamated.hpp>

#include <string>
#include <vector>

static int add(int a, int b) { return a + b; }

static std::string reverse(std::string s) { return {s.rbegin(), s.rend()}; }

// First, so that with --order decl it runs in shard 0.
TEST_CASE("this one fails on purpose", "[broken]") {
#ifdef ALL_PASS
    REQUIRE(add(1, 1) == 2);
#else
    REQUIRE(add(1, 1) == 3);
#endif
}

TEST_CASE("add adds", "[math]") {
    REQUIRE(add(2, 3) == 5);
    REQUIRE(add(-1, 1) == 0);
}

TEST_CASE("add is commutative", "[math]") {
    REQUIRE(add(4, 7) == add(7, 4));
}

TEST_CASE("reverse reverses", "[text]") {
    REQUIRE(reverse("jolt") == "tloj");
}

TEST_CASE("reverse of empty is empty", "[text]") {
    REQUIRE(reverse("").empty());
}

TEST_CASE("vectors grow", "[containers]") {
    std::vector<int> v;
    v.push_back(1);
    REQUIRE(v.size() == 1);
}
