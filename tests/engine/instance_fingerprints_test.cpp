// A task instance's kept fingerprints in the local cache (IDENT-005 rules
// 2, 9 and 11): what is written is what is read, by the build of Jolt that
// wrote it, at most four records, and bytes that aren't a record read as
// nothing.
#include "engine/execute.hpp"
#include "keep/store.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt;
using namespace jolt::engine;

namespace {

std::string tempDir() {
    auto [dir, err] = gopp::os::MkdirTemp("", "jolt-instfp-");
    EXPECT_FALSE(err);
    return dir.str();
}

ident::Digest digest(const std::string& s) { return ident::HashBytes(s); }

InstanceFingerprints record(const std::string& of) {
    InstanceFingerprints f;
    f.evaluation = digest("evaluation " + of);
    f.reads.push_back(KeptRead{KeptRead::Kind::option, "--salt", digest("")});
    f.reads.push_back(KeptRead{KeptRead::Kind::variable, "MODE", NoAnswer});
    f.reads.push_back(KeptRead{KeptRead::Kind::toolchain, "linux-amd64-gcc", digest("gcc")});
    f.reads.push_back(KeptRead{KeptRead::Kind::syslib, "z", digest("libz")});
    f.reads.push_back(KeptRead{KeptRead::Kind::file, "lib/a.cpp", digest("a " + of)});
    f.reads.push_back(KeptRead{KeptRead::Kind::producer, std::string("dep@linux-amd64-gcc\ndep#1"), digest("dep")});
    InstanceJobFingerprint compile;
    compile.id = "lib#0";
    compile.name = "lib@linux-amd64-gcc cxx.compile a.cpp.o";
    compile.fingerprint = digest("fp a " + of);
    compile.candidates = digest("headers");
    KeptFingerprint from;
    from.base = digest("base");
    from.fingerprint = compile.fingerprint;
    from.record = digest("record");
    from.mark.ino = 42;
    from.mark.size = 4096;
    compile.record = from;
    f.jobs.push_back(compile);
    InstanceJobFingerprint archive;
    archive.id = "lib#1";
    archive.name = "lib@linux-amd64-gcc cxx.archive liblib.a";
    archive.fingerprint = digest("fp archive " + of);
    f.jobs.push_back(archive);
    InstanceJobFingerprint plain;  // a compile without candidate headers
    plain.id = "lib#2";
    plain.name = "lib@linux-amd64-gcc cxx.compile b.cpp.o";
    plain.fingerprint = digest("fp b " + of);
    f.jobs.push_back(plain);
    return f;
}

}  // namespace

TEST(IDENT005, Records_WhatIsWrittenIsRead) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", digest("build"));
    EXPECT_FALSE(ReadInstanceFingerprints(store, "lib@linux-amd64-gcc"));
    const std::vector<InstanceFingerprints> two{record("one"), record("two")};
    WriteInstanceFingerprints(store, "lib@linux-amd64-gcc", two);
    auto read = ReadInstanceFingerprints(store, "lib@linux-amd64-gcc");
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(*read, two);
    // Each task instance has its own, and none is that of its jobs' keys
    // (IDENT-004).
    EXPECT_FALSE(ReadInstanceFingerprints(store, "app@linux-amd64-gcc"));
    EXPECT_FALSE(ReadKeptFingerprints(store, "lib@linux-amd64-gcc"));
    EXPECT_NE(InstanceFingerprintsFile(store, "lib@linux-amd64-gcc"), KeptFingerprintsFile(store, "lib@linux-amd64-gcc"));
    (void)gopp::os::RemoveAll(cache);
}

// Rule 11: at most four records, the first ones.
TEST(IDENT005, Records_AtMostFourAreKept) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", digest("build"));
    std::vector<InstanceFingerprints> six;
    for (const char* of : {"1", "2", "3", "4", "5", "6"}) six.push_back(record(of));
    WriteInstanceFingerprints(store, "lib", six);
    auto read = ReadInstanceFingerprints(store, "lib");
    ASSERT_TRUE(read.has_value());
    ASSERT_EQ(read->size(), MostInstanceFingerprints);
    for (std::size_t k = 0; k < read->size(); ++k) EXPECT_EQ((*read)[k], six[k]) << k;
    (void)gopp::os::RemoveAll(cache);
}

// Rules 9 and 11: another build of Jolt's, or bytes that aren't a record,
// read as nothing.
TEST(IDENT005, Records_WhatCantBeReadIsNothing) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", digest("build"));
    WriteInstanceFingerprints(store, "lib", {record("one")});
    EXPECT_FALSE(ReadInstanceFingerprints(keep::Store(cache, "/ws", digest("another build")), "lib"));
    ASSERT_TRUE(ReadInstanceFingerprints(store, "lib").has_value());
    const std::string file = InstanceFingerprintsFile(store, "lib");
    auto [bytes, err] = gopp::os::ReadFile(file);
    ASSERT_FALSE(err);
    // Cut short.
    std::string all(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    ASSERT_FALSE(gopp::os::WriteFile(file, all.substr(0, all.size() - 9), 0666));
    EXPECT_FALSE(ReadInstanceFingerprints(store, "lib"));
    ASSERT_FALSE(gopp::os::WriteFile(file, "other bytes", 0666));
    EXPECT_FALSE(ReadInstanceFingerprints(store, "lib"));
    // Written whole by this build, but not a record.
    store.Write(std::string("instance fingerprints\0", 22) + "lib", ident::Digest{}, "other bytes");
    EXPECT_FALSE(ReadInstanceFingerprints(store, "lib"));
    WriteInstanceFingerprints(store, "lib", {record("two")});
    auto read = ReadInstanceFingerprints(store, "lib");
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read->front(), record("two"));
    (void)gopp::os::RemoveAll(cache);
}
