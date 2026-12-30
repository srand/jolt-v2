// Unit tests of a python toolchain's packages file, environment markers,
// wheel names and the simple repository API's pages (PYTHON-001), and of
// the node ids rule.pytest names failed tests by (PYTHON-002).
#include "python/packages.hpp"
#include "python/pytest.hpp"

#include <gtest/gtest.h>

using namespace jolt::python;

namespace {

const std::string hashA(64, 'a');
const std::string hashB(64, 'b');

RequirementError errorOf(const std::string& text) {
    auto r = ParseRequirements(text);
    EXPECT_TRUE(std::holds_alternative<RequirementError>(r)) << text;
    return std::holds_alternative<RequirementError>(r) ? std::get<RequirementError>(r) : RequirementError{};
}

}  // namespace

TEST(PythonPackages, PYTHON001_EntriesWithHashesContinuationLinesAndComments) {
    auto r = ParseRequirements("# a comment\n\nPyYAML[Extra_One]==6.0.2 ; python_version >= \"3.8\" \\\n    --hash=sha256:" + hashA +
                               " \\\n    --hash=sha256:" + hashB + "\nidna==3.10 --hash=sha256:" + hashA + "  # trailing\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<Requirement>>(r)) << std::get<RequirementError>(r).message;
    const auto& reqs = std::get<std::vector<Requirement>>(r);
    ASSERT_EQ(reqs.size(), 2u);
    EXPECT_EQ(reqs[0].name, "PyYAML");
    EXPECT_EQ(reqs[0].normalized, "pyyaml");
    EXPECT_EQ(reqs[0].extras, (std::vector<std::string>{"extra-one"}));
    EXPECT_EQ(reqs[0].version, "6.0.2");
    EXPECT_EQ(reqs[0].marker, "python_version >= \"3.8\"");
    EXPECT_EQ(reqs[0].hashes, (std::vector<std::string>{hashA, hashB}));
    EXPECT_EQ(reqs[0].line, 3);
    EXPECT_EQ(reqs[1].line, 6);
}

TEST(PythonPackages, PYTHON001_S05_EntriesThatArentAllowedNameTheirLineAndEntry) {
    auto e = errorOf("pyyaml>=6.0 --hash=sha256:" + hashA + "\n");
    EXPECT_EQ(e.line, 1);
    EXPECT_EQ(e.entry, "pyyaml>=6.0");
    EXPECT_EQ(errorOf("\npyyaml==6.0.2\n").line, 2);  // no hash
    EXPECT_NE(errorOf("pyyaml==6.0.2 --hash=sha256:ABC\n").message.find("64 lower-case"), std::string::npos);
    EXPECT_NE(errorOf("pyyaml==6.0.2 --hash=md5:" + hashA + "\n").message.find("sha256"), std::string::npos);
    EXPECT_NE(errorOf("-r other.txt\n").message.find("-r"), std::string::npos);
    EXPECT_NE(errorOf("--index-url https://x/simple\n").message.find("--index-url"), std::string::npos);
    EXPECT_NE(errorOf("-e .\n").message.find("-e"), std::string::npos);
    EXPECT_NE(errorOf("https://x/p-1.0-py3-none-any.whl --hash=sha256:" + hashA + "\n").message.find("URL or path"), std::string::npos);
    EXPECT_NE(errorOf("pkg @ https://x/p.whl --hash=sha256:" + hashA + "\n").message.find("URL or path"), std::string::npos);
    EXPECT_NE(errorOf("./local --hash=sha256:" + hashA + "\n").message.find("URL or path"), std::string::npos);
    auto twice = errorOf("a==1 --hash=sha256:" + hashA + "\nA_==2 --hash=sha256:" + hashB + "\n");
    EXPECT_EQ(twice.line, 2);
    EXPECT_NE(twice.message.find("line 1"), std::string::npos);
}

TEST(PythonPackages, PYTHON001_MarkersHoldForTheInterpretersEnvironment) {
    MarkerEnv env{{"python_version", "3.12"}, {"python_full_version", "3.12.4"}, {"sys_platform", "linux"}, {"platform_machine", "x86_64"},
                  {"implementation_name", "cpython"}, {"os_name", "posix"}};
    auto holds = [&](const std::string& m, const std::vector<std::string>& extras = {}) {
        auto r = EvaluateMarker(m, env, extras);
        EXPECT_TRUE(std::holds_alternative<bool>(r)) << m << ": " << std::get<std::string>(r);
        return std::holds_alternative<bool>(r) && std::get<bool>(r);
    };
    EXPECT_TRUE(holds(""));
    EXPECT_TRUE(holds("python_version >= \"3.8\""));
    EXPECT_FALSE(holds("python_version < \"3.10\""));
    EXPECT_FALSE(holds("sys_platform == \"win32\""));
    EXPECT_TRUE(holds("sys_platform == \"linux\" and (platform_machine == \"x86_64\" or platform_machine == \"aarch64\")"));
    EXPECT_FALSE(holds("extra == \"socks\""));
    EXPECT_TRUE(holds("extra == \"Socks\"", {"socks"}));
    EXPECT_TRUE(holds("python_full_version != \"3.12.0\""));
    EXPECT_TRUE(holds("\"linux\" in sys_platform"));
    EXPECT_EQ(CompareVersions("3.12.4", "3.12"), 1);
    EXPECT_EQ(CompareVersions("1.0", "1.0.0"), 0);
    EXPECT_EQ(CompareVersions("1.0rc1", "1.0"), -1);
    EXPECT_EQ(CompareVersions("1.0.post1", "1.0"), 1);
}

TEST(PythonPackages, PYTHON001_WheelNamesAndTheIndexsPages) {
    auto w = ParseWheelName("PyYAML-6.0.2-cp312-cp312-manylinux_2_17_x86_64.manylinux2014_x86_64.whl");
    ASSERT_TRUE(w);
    EXPECT_EQ(w->name, "pyyaml");
    EXPECT_EQ(w->version, "6.0.2");
    EXPECT_EQ(w->tags, (std::vector<std::string>{"cp312-cp312-manylinux_2_17_x86_64", "cp312-cp312-manylinux2014_x86_64"}));
    auto any = ParseWheelName("six-1.16.0-py2.py3-none-any.whl");
    ASSERT_TRUE(any);
    EXPECT_EQ(any->tags, (std::vector<std::string>{"py2-none-any", "py3-none-any"}));
    EXPECT_FALSE(ParseWheelName("PyYAML-6.0.2.tar.gz"));

    auto files = ParseSimpleIndex("<html><body><a href=\"../../files/p-1.0-py3-none-any.whl#sha256=" + hashA +
                                      "\" data-requires-python=\"&gt;=3.8\">p-1.0-py3-none-any.whl</a>\n"
                                      "<a href=\"https://cdn.example/p-1.0.tar.gz\">p-1.0.tar.gz</a></body></html>",
                                  "https://index.example/simple/p/");
    ASSERT_EQ(files.size(), 2u);
    EXPECT_EQ(files[0].filename, "p-1.0-py3-none-any.whl");
    EXPECT_EQ(files[0].url, "https://index.example/files/p-1.0-py3-none-any.whl");
    EXPECT_EQ(files[0].sha256, hashA);
    EXPECT_EQ(files[1].url, "https://cdn.example/p-1.0.tar.gz");
    EXPECT_TRUE(files[1].sha256.empty());

    EXPECT_EQ(RequiresDist("Name: requests\nRequires-Dist: idna<4,>=2.5\nRequires-Dist: PySocks!=1.5.7; extra == \"socks\"\n\nbody\n"),
              (std::vector<std::string>{"idna<4,>=2.5", "PySocks!=1.5.7; extra == \"socks\""}));
    auto d = ParseDependency("PySocks!=1.5.7,>=1.5.6; extra == \"socks\"");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->name, "pysocks");
    EXPECT_EQ(d->marker, "extra == \"socks\"");
}

TEST(PythonPackages, PYTHON001_S11_TheIndexIsHttpsOnly) {
    EXPECT_EQ(IndexOf(""), "https://pypi.org/simple");
    EXPECT_EQ(IndexOf("https://index.example/simple/"), "https://index.example/simple");
    EXPECT_FALSE(CheckIndex("https://index.example/simple"));
    auto e = CheckIndex("http://index.example/simple");
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("PIP_INDEX_URL"), std::string::npos) << *e;
    EXPECT_NE(e->find("http://index.example/simple"), std::string::npos) << *e;
}

TEST(PythonPackages, PYTHON001_TheInterpretersTagsAndEnvironment) {
    auto p = ParseProbe("tag cp312-cp312-manylinux_2_17_x86_64\ntag py3-none-any\nenv sys_platform linux\nenv python_version 3.12\n");
    ASSERT_TRUE(std::holds_alternative<Probe>(p)) << std::get<std::string>(p);
    EXPECT_EQ(std::get<Probe>(p).tags, (std::vector<std::string>{"cp312-cp312-manylinux_2_17_x86_64", "py3-none-any"}));
    EXPECT_EQ(std::get<Probe>(p).env.at("python_version"), "3.12");
    // As Python ends the lines on Windows.
    p = ParseProbe("tag cp312-cp312-win_amd64\r\ntag py3-none-any\r\nenv sys_platform win32\r\n");
    ASSERT_TRUE(std::holds_alternative<Probe>(p)) << std::get<std::string>(p);
    EXPECT_EQ(std::get<Probe>(p).tags, (std::vector<std::string>{"cp312-cp312-win_amd64", "py3-none-any"}));
    EXPECT_EQ(std::get<Probe>(p).env.at("sys_platform"), "win32");
}

TEST(PythonPytest, PYTHON002_FailedTestsAreNamedByTheirNodeIds) {
    const std::string report = R"(<?xml version="1.0" encoding="utf-8"?><testsuites><testsuite name="pytest" errors="0" failures="2" skipped="0" tests="3">
<testcase classname="tests.test_div" name="test_zero" file="tests/test_div.py" line="6" time="0.001"><failure message="assert 2.0 == 3">x</failure></testcase>
<testcase classname="tests.test_add.TestAdd" name="test_one" file="tests/test_add.py" line="3" time="0.001"><failure message="no">y</failure></testcase>
<testcase classname="tests.test_add" name="test_two" file="tests/test_add.py" line="9" time="0.001" />
</testsuite></testsuites>)";
    EXPECT_EQ(FailedNodeIds(report), (std::vector<std::string>{"tests/test_div.py::test_zero", "tests/test_add.py::TestAdd::test_one"}));
}
