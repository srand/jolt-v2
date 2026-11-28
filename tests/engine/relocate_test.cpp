// Tests of relocating a job of an included workspace's task (DSL-022): its
// workspace paths become relative to that workspace's root, as IDENT-001
// fingerprints them, so that it matches the job built in that workspace on
// its own.
#include "engine/execute.hpp"

#include <gtest/gtest.h>

using namespace jolt::engine;
using jolt::dsl::Segment;
using jolt::dsl::Value;

namespace {

Value arg(std::vector<Segment> segments) {
    Value v = Value::String("");
    v.segments = std::move(segments);
    return v;
}

}  // namespace

TEST(DSL022, RelocateMakesWorkspacePathsRelativeToTheIncludedWorkspace) {
    jolt::dsl::DeclaredJob job;
    job.kind = "cxx.compile";
    job.inputs = {Value::Path("third_party/lib/src/a.cpp"), Value::Path("third_party/lib/include/a.h"), Value::Generated("gen#1", "g.h")};
    job.run = {arg({Segment(Segment::Kind::text, "-I"), Segment(Segment::Kind::path, "third_party/lib/include")}),
               arg({Segment(Segment::Kind::path, "app/x.h")}), arg({Segment(Segment::Kind::path, "out.h", "gen#1")})};
    job.fields["source"] = Value::Path("third_party/lib/src/a.cpp");
    job.fields["incpaths"] = Value::List({Value::Path("third_party/lib/include"), Value::Path("")});
    RunRequest req;
    req.job = &job;
    req.workspace = "third_party/lib";
    req.task_dir = "third_party/lib";
    req.params = {{"cxx.sources", Value::List({Value::Path("third_party/lib/src/a.cpp")})}};
    req.staged = {{StagedKey("", "third_party/lib/include/a.h"), "x/lib/headers/a.h"}, {StagedKey("gen#1", "g.h"), "x/gen/g.h"}};

    auto r = Relocate(req);
    ASSERT_EQ(r->req.job, &r->job);
    EXPECT_EQ(r->job.inputs[0].text, "src/a.cpp");
    EXPECT_EQ(r->job.inputs[1].text, "include/a.h");
    EXPECT_EQ(r->job.inputs[2].text, "g.h");  // a generated file's path is relative to its producer's ${out}
    EXPECT_EQ(r->job.run[0].segments[1].text, "include");
    EXPECT_EQ(r->job.run[1].segments[0].text, "../../app/x.h");  // outside it
    EXPECT_EQ(r->job.run[2].segments[0].text, "out.h");
    EXPECT_EQ(r->job.fields.at("source").text, "src/a.cpp");
    EXPECT_EQ(r->job.fields.at("incpaths").items[0].text, "include");
    EXPECT_EQ(r->job.fields.at("incpaths").items[1].text, "../..");  // the workspace root
    EXPECT_EQ(r->req.task_dir, "");
    EXPECT_EQ(r->req.params[0].second.items[0].text, "src/a.cpp");
    EXPECT_TRUE(r->req.staged.contains(StagedKey("", "include/a.h")));
    EXPECT_TRUE(r->req.staged.contains(StagedKey("gen#1", "g.h")));
    // The original is unchanged.
    EXPECT_EQ(job.inputs[0].text, "third_party/lib/src/a.cpp");
}
