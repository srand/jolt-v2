// Unit tests of the java toolchain's Maven coordinates, versions and lock
// file (JAVA-001), the class path the Java rules take from the lock
// (JAVA-003, JAVA-004) and the parts of Jolt's Java helper that need no
// JDK: the jar it packs, the launcher it writes, and the listing and
// reports of the JUnit console launcher it reads.
#include "java/maven.hpp"
#include "java/primitives.hpp"
#include "sandbox/helper.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

using namespace jolt::java;
using namespace jolt::testing;

namespace {

std::string hex64(char c) { return std::string(64, c); }

Lock lockOf(const std::vector<std::tuple<std::string, std::vector<std::string>>>& entries) {
    Lock l;
    l.input_hash = hex64('0');
    for (const auto& [key, deps] : entries) {
        LockEntry e;
        e.coordinate = *ParseKey(key);
        e.sha256 = hex64('a');
        e.deps = deps;
        l.entries[key] = e;
    }
    return l;
}

}  // namespace

TEST(JAVA001, S08_SnapshotsRangesAndMalformedEntriesAreErrors) {
    EXPECT_FALSE(CheckEntries({"com.google.guava:guava:33.3.1-jre"}, {}, {}));
    auto e = CheckEntries({"com.example:util:1.0-SNAPSHOT"}, {}, {});
    ASSERT_TRUE(e);
    EXPECT_EQ(e->list, 0u);
    EXPECT_NE(e->message.find("com.example:util:1.0-SNAPSHOT"), std::string::npos) << e->message;
    EXPECT_TRUE(CheckEntries({"com.example:util:[1.0,2.0)"}, {}, {}));
    EXPECT_TRUE(CheckEntries({"com.example:util"}, {}, {}));  // no bom manages it
    EXPECT_FALSE(CheckEntries({"com.example:util"}, {"com.example:bom:1.0"}, {}));
    EXPECT_TRUE(CheckEntries({"com.example:util:1.0", "com.example:util:2.0"}, {}, {}));
    auto ex = CheckEntries({"com.example:util:1.0"}, {}, {"com.example:util"});
    ASSERT_TRUE(ex);
    EXPECT_EQ(ex->list, 2u);
    EXPECT_TRUE(CheckEntries({"not a coordinate"}, {}, {}));
}

TEST(JAVA001, VersionsCompareAsMavenDoes) {
    EXPECT_LT(CompareVersions("1.9", "1.10"), 0);
    EXPECT_EQ(CompareVersions("1.0", "1"), 0);
    EXPECT_LT(CompareVersions("2.0-rc1", "2.0"), 0);
    EXPECT_LT(CompareVersions("2.0-alpha", "2.0-beta"), 0);
    EXPECT_GT(CompareVersions("2.0-sp1", "2.0"), 0);
    EXPECT_LT(CompareVersions("33.3.1-jre", "33.4.0-jre"), 0);
    auto r = ParseRange("[1.0,2.0)");
    ASSERT_TRUE(r);
    EXPECT_TRUE(r->Contains("1.5"));
    EXPECT_FALSE(r->Contains("2.0"));
    EXPECT_TRUE(IsRange("[1.0,2.0)"));
    EXPECT_TRUE(IsSnapshot("1.0-SNAPSHOT"));
}

TEST(JAVA001, S01_JarPathsFollowTheMavenLayout) {
    auto c = ParseKey("com.google.guava:guava:33.3.1-jre");
    ASSERT_TRUE(c);
    EXPECT_EQ(c->JarPath(), "com/google/guava/guava/33.3.1-jre/guava-33.3.1-jre.jar");
    auto k = ParseKey("org.example:native:1.2:linux-x86_64");
    ASSERT_TRUE(k);
    EXPECT_EQ(k->JarPath(), "org/example/native/1.2/native-1.2-linux-x86_64.jar");
}

TEST(JAVA001, S04_TheLockIsCheckedAgainstTheDefinition) {
    Lock l = lockOf({{"com.google.guava:guava:33.3.1-jre", {"com.google.guava:failureaccess:1.0.2"}}, {"com.google.guava:failureaccess:1.0.2", {}}});
    l.input_hash = InputHash({"com.google.guava:guava:33.3.1-jre"}, {}, {});
    const std::string text = WriteLock(l);
    // Canonical: written again it is the same.
    auto parsed = ParseLock(text);
    ASSERT_TRUE(std::holds_alternative<Lock>(parsed)) << std::get<LockError>(parsed).String();
    EXPECT_EQ(WriteLock(std::get<Lock>(parsed)), text);
    // Up to date.
    EXPECT_TRUE(std::holds_alternative<Lock>(CheckLock(text, "jdk21", "rules/maven.lock", {"com.google.guava:guava:33.3.1-jre"}, {}, {})));
    // Stale.
    auto stale = CheckLock(text, "jdk21", "rules/maven.lock", {"com.google.guava:guava:33.4.0-jre"}, {}, {});
    ASSERT_TRUE(std::holds_alternative<std::string>(stale));
    for (const char* part : {"jdk21", "rules/maven.lock", "jolt generate maven.lock jdk21"}) {
        EXPECT_NE(std::get<std::string>(stale).find(part), std::string::npos) << std::get<std::string>(stale);
    }
    // Missing, invalid JSON (its line), a wrong version (the field), a
    // dangling dep.
    auto missing = CheckLock(std::nullopt, "jdk21", "rules/maven.lock", {"com.google.guava:guava:33.3.1-jre"}, {}, {});
    ASSERT_TRUE(std::holds_alternative<std::string>(missing));
    auto invalid = CheckLock("{\n  \"version\": 1,\n  oops\n}\n", "jdk21", "rules/maven.lock", {"a:b:1"}, {}, {});
    ASSERT_TRUE(std::holds_alternative<std::string>(invalid));
    EXPECT_NE(std::get<std::string>(invalid).find("line 3"), std::string::npos) << std::get<std::string>(invalid);
    std::string v2 = text;
    v2.replace(v2.find("\"version\": 1"), 12, "\"version\": 2");
    auto wrongVersion = CheckLock(v2, "jdk21", "rules/maven.lock", {"com.google.guava:guava:33.3.1-jre"}, {}, {});
    ASSERT_TRUE(std::holds_alternative<std::string>(wrongVersion));
    EXPECT_NE(std::get<std::string>(wrongVersion).find("version"), std::string::npos);
    Lock dangling = lockOf({{"a:b:1", {"a:c:1"}}});
    dangling.input_hash = InputHash({"a:b:1"}, {}, {});
    auto d = CheckLock(WriteLock(dangling), "jdk21", "rules/maven.lock", {"a:b:1"}, {}, {});
    ASSERT_TRUE(std::holds_alternative<std::string>(d));
    EXPECT_NE(std::get<std::string>(d).find("a:c:1"), std::string::npos) << std::get<std::string>(d);
}

TEST(JAVA003, S04_TheClassPathIsTheClosureOfTheLocksEntries) {
    Lock l = lockOf({{"com.google.guava:guava:33.3.1-jre", {"com.google.guava:failureaccess:1.0.2"}},
                     {"com.google.guava:failureaccess:1.0.2", {}},
                     {"org.other:thing:2.0", {}}});
    auto cp = ResolveClassPath(&l, "jdk21", "app", {"com.google.guava:guava"}, {}, {}, false, false);
    ASSERT_TRUE(std::holds_alternative<ClassPath>(cp)) << std::get<std::string>(cp);
    EXPECT_EQ(std::get<ClassPath>(cp).maven_jars, (std::vector<std::string>{"com.google.guava:failureaccess:1.0.2", "com.google.guava:guava:33.3.1-jre"}));
    EXPECT_EQ(std::get<ClassPath>(cp).maven_keys, (std::vector<std::string>{"com.google.guava:guava:33.3.1-jre"}));
    EXPECT_EQ(std::get<ClassPath>(cp).lib_names,
              (std::vector<std::string>{"com.google.guava_failureaccess-1.0.2.jar", "com.google.guava_guava-33.3.1-jre.jar"}));
    // A dependency's artifacts count too.
    auto dep = ResolveClassPath(&l, "jdk21", "app", {}, {}, {"org.other:thing:2.0"}, false, false);
    ASSERT_TRUE(std::holds_alternative<ClassPath>(dep));
    EXPECT_EQ(std::get<ClassPath>(dep).maven_jars, (std::vector<std::string>{"org.other:thing:2.0"}));
}

TEST(JAVA003, S06_AnEntryNotInTheLockIsAnError) {
    Lock l = lockOf({{"com.google.guava:guava:33.3.1-jre", {}}});
    auto cp = ResolveClassPath(&l, "jdk21", "app", {"org.slf4j:slf4j-api"}, {}, {}, false, false);
    ASSERT_TRUE(std::holds_alternative<std::string>(cp));
    for (const char* part : {"org.slf4j:slf4j-api", "jdk21", "artifacts", "jolt generate maven.lock"}) {
        EXPECT_NE(std::get<std::string>(cp).find(part), std::string::npos) << std::get<std::string>(cp);
    }
    // Without a lock at all: the toolchain sets no artifacts.
    EXPECT_TRUE(std::holds_alternative<std::string>(ResolveClassPath(nullptr, "jdk21", "app", {"org.slf4j:slf4j-api"}, {}, {}, false, false)));
}

TEST(JAVA004, S06_TheConsoleLauncherMustBeLockedAndRecent) {
    Lock none = lockOf({{"com.google.guava:guava:33.3.1-jre", {}}});
    auto missing = ResolveClassPath(&none, "jdk21", "tests", {}, {}, {}, true, true);
    ASSERT_TRUE(std::holds_alternative<std::string>(missing));
    EXPECT_NE(std::get<std::string>(missing).find("junit-platform-console-standalone"), std::string::npos) << std::get<std::string>(missing);
    Lock old = lockOf({{"org.junit.platform:junit-platform-console-standalone:1.9.3", {}}});
    auto tooOld = ResolveClassPath(&old, "jdk21", "tests", {}, {}, {}, true, true);
    ASSERT_TRUE(std::holds_alternative<std::string>(tooOld));
    EXPECT_NE(std::get<std::string>(tooOld).find("1.9.3"), std::string::npos) << std::get<std::string>(tooOld);
    Lock ok = lockOf({{"org.junit.platform:junit-platform-console-standalone:1.11.3", {}}});
    auto cp = ResolveClassPath(&ok, "jdk21", "tests", {}, {}, {}, true, true);
    ASSERT_TRUE(std::holds_alternative<ClassPath>(cp));
    EXPECT_EQ(std::get<ClassPath>(cp).console_jar,
              "org/junit/platform/junit-platform-console-standalone/1.11.3/junit-platform-console-standalone-1.11.3.jar");
    EXPECT_EQ(std::get<ClassPath>(cp).maven_jars.size(), 1u);  // compiled against it
}

TEST(JAVA003, S05_TheLauncherFindsItsJarsInLibBesideItsDirectory) {
    const std::string sh = Launcher("linux", {"-Xmx64m"}, {"greeter.jar", "com.google.guava_guava-33.3.1-jre.jar"}, "example.Main", "greeter");
    EXPECT_TRUE(sh.starts_with("#!/bin/sh\n"));
    EXPECT_NE(sh.find("$JAVA_HOME/bin/java"), std::string::npos) << sh;
    EXPECT_NE(sh.find("$lib/greeter.jar:$lib/com.google.guava_guava-33.3.1-jre.jar"), std::string::npos) << sh;
    EXPECT_NE(sh.find("'-Xmx64m'"), std::string::npos) << sh;
    EXPECT_NE(sh.find("'example.Main' \"$@\""), std::string::npos) << sh;
    // ../lib/<name>/ relative to the launcher (DSL-037 rule 10).
    EXPECT_NE(sh.find("lib=\"$here/../lib/greeter\""), std::string::npos) << sh;
    const std::string cmd = Launcher("windows", {}, {"greeter.jar"}, "example.Main", "greeter");
    EXPECT_NE(cmd.find("%JAVA_HOME%\\bin\\java.exe"), std::string::npos) << cmd;
    EXPECT_NE(cmd.find("%~dp0..\\lib\\greeter"), std::string::npos) << cmd;
}

TEST(JAVA003, S03_TheJarIsReproducible) {
    const std::string base = Join(TempDir(), "jolt-java-jar-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(base);
    WriteFile(Join(base, "classes/example/Main.class"), "not really a class");
    WriteFile(Join(base, "classes/example/util/Util.class"), "util");
    WriteFile(Join(base, "res/greeting.txt"), "hello");
    const std::vector<std::pair<std::string, std::string>> resources = {{"messages/greeting.txt", Join(base, "res/greeting.txt")}};
    ASSERT_FALSE(WriteJar(Join(base, "a.jar"), Join(base, "classes"), resources, "example.Main"));
    ASSERT_FALSE(WriteJar(Join(base, "b.jar"), Join(base, "classes"), resources, "example.Main"));
    EXPECT_EQ(ReadFile(Join(base, "a.jar")), ReadFile(Join(base, "b.jar")));
    auto [zr, err] = gopp::zip::OpenReader(Join(base, "a.jar"));
    ASSERT_FALSE(err);
    std::vector<std::string> names;
    for (const auto& f : zr->File) names.push_back(f->Name.str());
    EXPECT_EQ(names, (std::vector<std::string>{"META-INF/", "META-INF/MANIFEST.MF", "example/", "example/Main.class", "example/util/",
                                               "example/util/Util.class", "messages/", "messages/greeting.txt"}));
    zr->Close();
    // A main class that wasn't compiled.
    auto e = WriteJar(Join(base, "c.jar"), Join(base, "classes"), {}, "example.Missing");
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("example.Missing"), std::string::npos) << *e;
    RemoveAll(base);
}

TEST(JAVA004, S03_TheListingNamesEachClassWithTestsOnce) {
    const std::string out = "commas() ([engine:junit-jupiter]/[class:example.text.SplitTest]/[method:commas()])\n"
                            "spaces() ([engine:junit-jupiter]/[class:example.text.SplitTest]/[method:spaces()])\n"
                            "counts() ([engine:junit-jupiter]/[class:example.text.WordsTest]/[method:counts()])\n"
                            "nested ([engine:junit-jupiter]/[class:example.text.EmptyTest])\n";
    EXPECT_EQ(ListedClasses(out), (std::vector<std::string>{"example.text.SplitTest", "example.text.WordsTest"}));
}

TEST(JAVA004, S05_TheReportHasASuitePerClassAndACasePerMethod) {
    const std::string legacy = R"xml(<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="JUnit Jupiter" tests="3" skipped="0" failures="1" errors="0" time="0.1">
<properties><property name="java.version" value="21"/></properties>
<testcase name="commas()" classname="example.text.SplitTest" time="0.01"/>
<testcase name="spaces()" classname="example.text.SplitTest" time="0.02">
<failure message="expected: &lt;2&gt; but was: &lt;3&gt;" type="org.opentest4j.AssertionFailedError">trace</failure>
</testcase>
<testcase name="counts()" classname="example.text.WordsTest" time="0.01"/>
</testsuite>
)xml";
    auto r = ConvertReports({legacy});
    ASSERT_EQ(r.index(), 0u) << std::get<1>(r);
    const std::string& xml = std::get<0>(r);
    EXPECT_NE(xml.find("<testsuite name=\"example.text.SplitTest\" tests=\"2\" failures=\"1\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("<testsuite name=\"example.text.WordsTest\" tests=\"1\" failures=\"0\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("<testcase name=\"spaces\""), std::string::npos) << xml;
    EXPECT_EQ(xml.find("spaces()"), std::string::npos) << xml;
    EXPECT_NE(xml.find("expected: &lt;2&gt; but was: &lt;3&gt;"), std::string::npos) << xml;
}
