// contracts/scheduler.proto, as generated at build time by protoc and
// protoc-gen-gopp (ADR-0010): its services exist under the names of the
// contract, and its messages keep their fields through the wire format.
#include "dist/wire.hpp"
#include "ident/nix.hpp"

#include "scheduler.pb.hpp"
#include "scheduler_grpc.pb.hpp"

#include <gopp/proto.hpp>

#include <gtest/gtest.h>

#include <format>
#include <set>

namespace pb = jolt::scheduler::v1;

namespace {

gopp::slice<gopp::byte> bytes(std::string_view s) {
    gopp::slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}

std::string str(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }

}  // namespace

TEST(ContractDIST001, TheSchedulerServicesHaveTheContractsNames) {
    EXPECT_EQ(pb::Builds_Build_FullMethodName, "/jolt.scheduler.v1.Builds/Build");
    EXPECT_EQ(pb::Workers_Work_FullMethodName, "/jolt.scheduler.v1.Workers/Work");
    EXPECT_EQ(std::string(pb::Builds_ServiceDesc.ServiceName), "jolt.scheduler.v1.Builds");
    EXPECT_EQ(std::string(pb::Workers_ServiceDesc.ServiceName), "jolt.scheduler.v1.Workers");
    // Both are bidirectional streams.
    ASSERT_EQ(pb::Builds_ServiceDesc.Streams.size(), 1u);
    EXPECT_TRUE(pb::Builds_ServiceDesc.Streams[0].ServerStreams);
    EXPECT_TRUE(pb::Builds_ServiceDesc.Streams[0].ClientStreams);
    ASSERT_EQ(pb::Workers_ServiceDesc.Streams.size(), 1u);
    EXPECT_TRUE(pb::Workers_ServiceDesc.Streams[0].ServerStreams);
    EXPECT_TRUE(pb::Workers_ServiceDesc.Streams[0].ClientStreams);
}

TEST(ContractDIST001, AJobDescriptionSurvivesTheWireFormat) {
    pb::JobDescription d;
    d.Name = "lib cxx.compile lib/a.o";
    d.TaskInstance = "lib";
    d.Configuration = "linux-amd64-gcc";
    d.Platform = gopp::make_ptr<pb::Platform>();
    d.Platform->Os = "linux";
    d.Platform->Arch = "amd64";
    d.Fingerprint = bytes(std::string(32, '\x7f'));
    d.IsCompile = true;
    d.Influences = gopp::make_ptr<pb::JobInfluences>();
    d.Influences->FormatVersion = 1;
    d.Influences->Kind = "cxx.compile";
    auto in = gopp::make_ptr<pb::FileId>();
    in->Path = "lib/a.cpp";
    in->Content = bytes(std::string(32, '\x01'));
    in->LinkTarget = gopp::string("b.cpp");
    d.Influences->Inputs = gopp::append(std::move(d.Influences->Inputs), in);
    d.Execution = gopp::make_ptr<pb::JobExecution>();
    auto dep = gopp::make_ptr<pb::DependencyArtifact>();
    dep->StagedAt = "linux-amd64-gcc/net/headers";
    dep->JobId = 0;  // set, though zero: optional keeps presence
    d.Execution->Dependencies = gopp::append(std::move(d.Execution->Dependencies), dep);
    d.Execution->Resources = gopp::make_ptr<pb::Resources>();
    d.Execution->Resources->Memory = 64ULL << 30;

    auto [wire, err] = gopp::proto::Marshal(d);
    ASSERT_TRUE(err == nullptr);
    pb::JobDescription back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    EXPECT_EQ(std::string(back.Name), "lib cxx.compile lib/a.o");
    EXPECT_EQ(std::string(back.Platform->Os), "linux");
    EXPECT_EQ(str(back.Fingerprint), std::string(32, '\x7f'));
    EXPECT_TRUE(back.IsCompile);
    ASSERT_EQ(back.Influences->Inputs.size(), 1u);
    EXPECT_EQ(std::string(back.Influences->Inputs[0]->Path), "lib/a.cpp");
    ASSERT_TRUE(back.Influences->Inputs[0]->LinkTarget.has_value());
    EXPECT_EQ(std::string(*back.Influences->Inputs[0]->LinkTarget), "b.cpp");
    ASSERT_EQ(back.Execution->Dependencies.size(), 1u);
    ASSERT_TRUE(back.Execution->Dependencies[0]->JobId.has_value());
    EXPECT_EQ(*back.Execution->Dependencies[0]->JobId, 0u);
    ASSERT_TRUE(back.Execution->Resources->Memory.has_value());
    EXPECT_EQ(*back.Execution->Resources->Memory, 64ULL << 30);
}

TEST(ContractDIST001, OpenBuildCarriesTheClientsVersions) {
    // DIST-001-S18: the open names the client's fingerprint format version
    // and Jolt version, so that the scheduler can refuse it naming both.
    pb::ClientEvent e;
    e.Seq = 1;
    e.Open = gopp::make_ptr<pb::OpenBuild>();
    e.Open->FingerprintFormatVersion = 1;
    e.Open->JoltVersion = "0.1.0";
    e.Open->Priority = -3;
    auto [wire, err] = gopp::proto::Marshal(e);
    ASSERT_TRUE(err == nullptr);
    pb::ClientEvent back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_TRUE(back.Open);
    EXPECT_EQ(back.Open->FingerprintFormatVersion, 1u);
    EXPECT_EQ(std::string(back.Open->JoltVersion), "0.1.0");
    EXPECT_EQ(back.Open->Priority, -3);
}

namespace {

template <class M>
M throughTheWire(const M& m) {
    auto [wire, err] = gopp::proto::Marshal(m);
    EXPECT_TRUE(err == nullptr);
    M back;
    EXPECT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    return back;
}

}  // namespace

TEST(ContractDIST005, TheNixEnvironmentSurvivesTheWireFormat) {
    // OpenBuild.nix_environment and Assign.nix_environment (DIST-005).
    pb::ClientEvent e;
    e.Open = gopp::make_ptr<pb::OpenBuild>();
    auto& n = e.Open->NixEnvironment = gopp::make_ptr<pb::NixEnvironment>();
    n->Identity = bytes(std::string(32, 'E'));
    auto v = gopp::make_ptr<pb::EnvVar>();
    v->Name = "PATH";
    v->Value = "/nix/store/9w3fk2-cmake-3.30.5/bin";
    n->Variables = gopp::append(std::move(n->Variables), v);
    auto p = gopp::make_ptr<pb::StorePath>();
    p->Name = "9w3fk2-cmake-3.30.5";
    p->NarSize = 4ULL << 30;
    n->Closure = gopp::append(std::move(n->Closure), p);
    n->Platform = gopp::make_ptr<pb::Platform>();
    n->Platform->Os = "linux";
    n->Platform->Arch = "amd64";
    auto back = throughTheWire(e);
    ASSERT_TRUE(back.Open && back.Open->NixEnvironment);
    const auto& b = *back.Open->NixEnvironment;
    EXPECT_EQ(str(b.Identity), std::string(32, 'E'));
    ASSERT_EQ(b.Variables.size(), 1u);
    EXPECT_EQ(std::string(b.Variables[0]->Name), "PATH");
    ASSERT_EQ(b.Closure.size(), 1u);
    EXPECT_EQ(std::string(b.Closure[0]->Name), "9w3fk2-cmake-3.30.5");
    EXPECT_EQ(b.Closure[0]->NarSize, 4ULL << 30);
    EXPECT_EQ(std::string(b.Platform->Arch), "amd64");
    // Without it, an open has none.
    pb::ClientEvent plain;
    plain.Open = gopp::make_ptr<pb::OpenBuild>();
    EXPECT_FALSE(throughTheWire(plain).Open->NixEnvironment);
}

TEST(ContractDIST005, S18_S20_LocalStorePathsTheirDeriversAndDerivationsSurviveTheWireFormat) {
    // StorePath.local = 3, StorePath.deriver = 4, NixEnvironment.derivations
    // = 5, NixDerivation.name = 1 and content = 2.
    auto tag = [](const auto& m) {
        auto [w, err] = gopp::proto::Marshal(m);
        EXPECT_TRUE(err == nullptr);
        return w.size() ? static_cast<unsigned>(w[0]) : 0u;
    };
    pb::StorePath l;
    l.Local = true;
    EXPECT_EQ(tag(l), (3u << 3) | 0u);
    pb::StorePath d;
    d.Deriver = "4a8k2-joltpkgs-host-tools.drv";
    EXPECT_EQ(tag(d), (4u << 3) | 2u);
    pb::NixEnvironment e;
    e.Derivations = gopp::append(std::move(e.Derivations), gopp::make_ptr<pb::NixDerivation>());
    EXPECT_EQ(tag(e), (5u << 3) | 2u);
    pb::NixDerivation n;
    n.Name = "x.drv";
    EXPECT_EQ(tag(n), (1u << 3) | 2u);
    pb::NixDerivation c;
    c.Content = bytes("Derive(");
    EXPECT_EQ(tag(c), (2u << 3) | 2u);

    // The client's environment through the wire and back (dist::ToWire,
    // FromWire): local marks, derivers and derivations, sorted by name.
    jolt::ident::NixEnvironment env;
    env.closure = {{"9w3fk2-cmake-3.30.5", 10, false, ""},
                   {"abc123-joltpkgs-host-tools", 20, true, "4a8k2-joltpkgs-host-tools.drv"},
                   {"bcd234-uploaded", 30, true, ""}};
    env.derivations = {{"5b9l3-source.drv", "Derive(b)"}, {"4a8k2-joltpkgs-host-tools.drv", "Derive(a)"}};
    env.os = "linux";
    env.arch = "amd64";
    env.identity = jolt::ident::NixEnvironmentIdentity(env);
    auto back = jolt::dist::FromWire(throughTheWire(jolt::dist::ToWire(env)));
    ASSERT_TRUE(std::holds_alternative<jolt::ident::NixEnvironment>(back));
    const auto& b = std::get<jolt::ident::NixEnvironment>(back);
    EXPECT_EQ(b.closure, env.closure);
    ASSERT_EQ(b.derivations.size(), 2u);
    EXPECT_EQ(b.derivations[0], (jolt::ident::NixDerivation{"4a8k2-joltpkgs-host-tools.drv", "Derive(a)"}));
    EXPECT_EQ(b.derivations[1], (jolt::ident::NixDerivation{"5b9l3-source.drv", "Derive(b)"}));
    // Neither is part of the environment's identity.
    jolt::ident::NixEnvironment plain = env;
    for (auto& p : plain.closure) {
        p.local = false;
        p.deriver.clear();
    }
    plain.derivations.clear();
    EXPECT_EQ(jolt::ident::NixEnvironmentIdentity(plain), env.identity);
}

TEST(ContractDIST005, S23_S24_TheBatchesOfDerivationsAndTheInputSourcesHaveTheContractsFieldNumbers) {
    // ClientEvent.nix_derivations = 9, NixEnvironment.sources = 6,
    // NixDerivations.derivations = 1 and sources = 2, NixSource.name = 1 to
    // references = 5, WorkerCommand.nix_derivations = 4 and
    // WorkerNixDerivations.environment = 1 and batch = 2.
    auto tag = [](const auto& m) {
        auto [w, err] = gopp::proto::Marshal(m);
        EXPECT_TRUE(err == nullptr);
        return w.size() ? static_cast<unsigned>(w[0]) : 0u;
    };
    pb::ClientEvent e;
    e.NixDerivations = gopp::make_ptr<pb::NixDerivations>();
    EXPECT_EQ(tag(e), (9u << 3) | 2u);
    pb::NixEnvironment env;
    env.Sources = gopp::append(std::move(env.Sources), gopp::make_ptr<pb::NixSource>());
    EXPECT_EQ(tag(env), (6u << 3) | 2u);
    pb::NixDerivations d;
    d.Derivations = gopp::append(std::move(d.Derivations), gopp::make_ptr<pb::NixDerivation>());
    EXPECT_EQ(tag(d), (1u << 3) | 2u);
    pb::NixDerivations s;
    s.Sources = gopp::append(std::move(s.Sources), gopp::make_ptr<pb::NixSource>());
    EXPECT_EQ(tag(s), (2u << 3) | 2u);
    pb::NixSource n1;
    n1.Name = "7f2kq-tools";
    EXPECT_EQ(tag(n1), (1u << 3) | 2u);
    pb::NixSource n2;
    n2.NarObject = bytes(std::string(32, 'o'));
    EXPECT_EQ(tag(n2), (2u << 3) | 2u);
    pb::NixSource n3;
    n3.NarHash = "sha256:x";
    EXPECT_EQ(tag(n3), (3u << 3) | 2u);
    pb::NixSource n4;
    n4.NarSize = 8;
    EXPECT_EQ(tag(n4), (4u << 3) | 0u);
    pb::NixSource n5;
    n5.References = gopp::append(std::move(n5.References), gopp::string("7f2kq-tools"));
    EXPECT_EQ(tag(n5), (5u << 3) | 2u);
    pb::WorkerCommand c;
    c.NixDerivations = gopp::make_ptr<pb::WorkerNixDerivations>();
    EXPECT_EQ(tag(c), (4u << 3) | 2u);
    pb::WorkerNixDerivations w1;
    w1.Environment = bytes(std::string(32, 'E'));
    EXPECT_EQ(tag(w1), (1u << 3) | 2u);
    pb::WorkerNixDerivations w2;
    w2.Batch = gopp::make_ptr<pb::NixDerivations>();
    EXPECT_EQ(tag(w2), (2u << 3) | 2u);

    // A batch of a ClientEvent and of a WorkerCommand through the wire.
    pb::ClientEvent ce;
    ce.Seq = 3;
    ce.NixDerivations = gopp::make_ptr<pb::NixDerivations>();
    auto drv = gopp::make_ptr<pb::NixDerivation>();
    drv->Name = "4a8k2-joltpkgs-host-tools.drv";
    drv->Content = bytes("Derive(a)");
    ce.NixDerivations->Derivations = gopp::append(std::move(ce.NixDerivations->Derivations), drv);
    auto src = gopp::make_ptr<pb::NixSource>();
    src->Name = "7f2kq-tools";
    src->NarObject = bytes(std::string(32, 'o'));
    src->NarHash = "sha256:x";
    src->NarSize = 8;
    src->References = gopp::append(std::move(src->References), gopp::string("7f2kq-tools"));
    ce.NixDerivations->Sources = gopp::append(std::move(ce.NixDerivations->Sources), src);
    auto cb = throughTheWire(ce);
    ASSERT_TRUE(cb.NixDerivations);
    ASSERT_EQ(cb.NixDerivations->Derivations.size(), 1u);
    EXPECT_EQ(std::string(cb.NixDerivations->Derivations[0]->Name), "4a8k2-joltpkgs-host-tools.drv");
    EXPECT_EQ(str(cb.NixDerivations->Derivations[0]->Content), "Derive(a)");
    ASSERT_EQ(cb.NixDerivations->Sources.size(), 1u);
    const auto& bs = *cb.NixDerivations->Sources[0];
    EXPECT_EQ(std::string(bs.Name), "7f2kq-tools");
    EXPECT_EQ(str(bs.NarObject), std::string(32, 'o'));
    EXPECT_EQ(std::string(bs.NarHash), "sha256:x");
    EXPECT_EQ(bs.NarSize, 8u);
    ASSERT_EQ(bs.References.size(), 1u);
    pb::WorkerCommand wc;
    wc.NixDerivations = gopp::make_ptr<pb::WorkerNixDerivations>();
    wc.NixDerivations->Environment = bytes(std::string(32, 'E'));
    wc.NixDerivations->Batch = ce.NixDerivations;
    auto wb = throughTheWire(wc);
    ASSERT_TRUE(wb.NixDerivations && wb.NixDerivations->Batch);
    EXPECT_EQ(str(wb.NixDerivations->Environment), std::string(32, 'E'));
    EXPECT_EQ(wb.NixDerivations->Batch->Derivations.size(), 1u);
    EXPECT_EQ(wb.NixDerivations->Batch->Sources.size(), 1u);
}

TEST(ContractDIST005, S24_InputSourcesSurviveTheWireFormatFieldByField) {
    // The client's environment through the wire and back (dist::ToWire,
    // FromWire): each source's name, NAR object, NAR hash, NAR size and
    // references, sorted by name, and not part of the identity.
    jolt::ident::NixEnvironment env;
    env.closure = {{"abc123-joltpkgs-host-tools", 20, true, "4a8k2-joltpkgs-host-tools.drv"}};
    env.derivations = {{"4a8k2-joltpkgs-host-tools.drv", "Derive(a)"}};
    jolt::ident::Digest o1{}, o2{};
    o1.fill(1);
    o2.fill(2);
    env.sources = {{"9z-other", o2, "sha256:2", 16, {}}, {"7f2kq-tools", o1, "sha256:1", 8, {"7f2kq-tools", "9z-other"}}};
    env.os = "linux";
    env.arch = "amd64";
    env.identity = jolt::ident::NixEnvironmentIdentity(env);
    auto wire = throughTheWire(jolt::dist::ToWire(env));
    ASSERT_EQ(wire.Sources.size(), 2u);
    auto back = jolt::dist::FromWire(wire);
    ASSERT_TRUE(std::holds_alternative<jolt::ident::NixEnvironment>(back));
    const auto& b = std::get<jolt::ident::NixEnvironment>(back);
    ASSERT_EQ(b.sources.size(), 2u);
    EXPECT_EQ(b.sources[0], env.sources[1]);
    EXPECT_EQ(b.sources[1], env.sources[0]);
    jolt::ident::NixEnvironment plain = env;
    plain.sources.clear();
    EXPECT_EQ(jolt::ident::NixEnvironmentIdentity(plain), env.identity);
    // A NAR object that isn't a digest is refused.
    wire.Sources[0]->NarObject = bytes("short");
    EXPECT_TRUE(std::holds_alternative<std::string>(jolt::dist::FromWire(wire)));
}

TEST(ContractDIST005, S23_DerivationsAreSplitInBatchesBelowTheLimitInTheirOrder) {
    // 40 MiB of derivations and a source: batches below the message limit
    // each, as a ClientEvent or a WorkerCommand, which hold all of them in
    // order; the environment without them.
    pb::NixEnvironment env;
    env.Identity = bytes(std::string(32, 'E'));
    for (int k = 0; k < 10; ++k) {
        auto d = gopp::make_ptr<pb::NixDerivation>();
        d->Name = std::format("{:02}-x.drv", k);
        d->Content = gopp::slice<gopp::byte>::make(4u << 20);
        env.Derivations = gopp::append(std::move(env.Derivations), d);
    }
    auto src = gopp::make_ptr<pb::NixSource>();
    src->Name = "7f2kq-tools";
    env.Sources = gopp::append(std::move(env.Sources), src);
    auto split = jolt::dist::SplitNixDerivations(env, jolt::dist::NixBatchLimit);
    ASSERT_TRUE((std::holds_alternative<std::vector<pb::NixDerivations>>(split))) << std::get<std::string>(split);
    const auto& batches = std::get<std::vector<pb::NixDerivations>>(split);
    EXPECT_GE(batches.size(), 3u);
    pb::NixEnvironment joined;
    for (const auto& b : batches) {
        pb::ClientEvent e;
        e.Seq = ~0ULL;
        e.NixDerivations = gopp::make_ptr<pb::NixDerivations>(b);
        EXPECT_LT(static_cast<std::size_t>(gopp::proto::Size(e)), jolt::dist::MaxMessageBytes);
        pb::WorkerCommand c;
        c.NixDerivations = gopp::make_ptr<pb::WorkerNixDerivations>();
        c.NixDerivations->Environment = env.Identity;
        c.NixDerivations->Batch = gopp::make_ptr<pb::NixDerivations>(b);
        EXPECT_LT(static_cast<std::size_t>(gopp::proto::Size(c)), jolt::dist::MaxMessageBytes);
        jolt::dist::AddNixDerivations(joined, b);
    }
    ASSERT_EQ(joined.Derivations.size(), 10u);
    for (int k = 0; k < 10; ++k) EXPECT_EQ(std::string(joined.Derivations[k]->Name), std::format("{:02}-x.drv", k));
    ASSERT_EQ(joined.Sources.size(), 1u);
    auto without = jolt::dist::WithoutNixDerivations(env);
    EXPECT_EQ(without->Derivations.size(), 0u);
    EXPECT_EQ(without->Sources.size(), 0u);
    EXPECT_EQ(str(without->Identity), std::string(32, 'E'));
    // One derivation larger than a batch can't be sent.
    auto big = gopp::make_ptr<pb::NixDerivation>();
    big->Name = "big.drv";
    big->Content = gopp::slice<gopp::byte>::make(jolt::dist::MaxMessageBytes);
    pb::NixEnvironment tooBig;
    tooBig.Derivations = gopp::append(std::move(tooBig.Derivations), big);
    auto err = jolt::dist::SplitNixDerivations(tooBig, jolt::dist::NixBatchLimit);
    ASSERT_TRUE(std::holds_alternative<std::string>(err));
    EXPECT_NE(std::get<std::string>(err).find("big.drv"), std::string::npos);
}

// DOCKER-004: workers report whether they run Dockerfile RUN steps and the
// platforms they emulate (RegisterWorker fields 15 and 16).
TEST(ContractDOCKER004, WorkersReportRunStepsAndEmulatedPlatforms) {
    pb::WorkerEvent r;
    r.Register = gopp::make_ptr<pb::RegisterWorker>();
    r.Register->OciRun = true;
    r.Register->EmulatedPlatforms = gopp::append(gopp::slice<gopp::string>{}, gopp::string("linux/arm64"));
    auto rb = throughTheWire(r);
    EXPECT_TRUE(rb.Register->OciRun);
    ASSERT_EQ(rb.Register->EmulatedPlatforms.size(), 1u);
    EXPECT_EQ(std::string(rb.Register->EmulatedPlatforms[0]), "linux/arm64");
}

TEST(ContractDIST005, WorkersReportNixAndTheirStorePathsAndWhatTheyCouldntRealise) {
    pb::WorkerEvent r;
    r.Register = gopp::make_ptr<pb::RegisterWorker>();
    r.Register->HasNix = true;
    r.Register->StorePaths = gopp::append(gopp::slice<gopp::string>{}, gopp::string("9w3fk2-cmake-3.30.5"));
    auto rb = throughTheWire(r);
    EXPECT_TRUE(rb.Register->HasNix);
    ASSERT_EQ(rb.Register->StorePaths.size(), 1u);

    pb::WorkerEvent h;
    h.Heartbeat = gopp::make_ptr<pb::Heartbeat>();
    h.Heartbeat->StorePathsAdded = gopp::append(gopp::slice<gopp::string>{}, gopp::string("a"));
    h.Heartbeat->StorePathsRemoved = gopp::append(gopp::slice<gopp::string>{}, gopp::string("b"));
    auto hb = throughTheWire(h);
    EXPECT_EQ(std::string(hb.Heartbeat->StorePathsAdded[0]), "a");
    EXPECT_EQ(std::string(hb.Heartbeat->StorePathsRemoved[0]), "b");

    pb::WorkerEvent u;
    u.EnvironmentUnavailable = gopp::make_ptr<pb::EnvironmentUnavailable>();
    u.EnvironmentUnavailable->Environment = bytes(std::string(32, 'E'));
    u.EnvironmentUnavailable->StorePath = "9w3fk2-cmake-3.30.5";
    u.EnvironmentUnavailable->Error = "error: some substitutes failed";
    auto ub = throughTheWire(u);
    ASSERT_TRUE(ub.EnvironmentUnavailable);
    EXPECT_EQ(std::string(ub.EnvironmentUnavailable->StorePath), "9w3fk2-cmake-3.30.5");

    pb::WorkerEvent run;
    run.Running = gopp::make_ptr<pb::AttemptRunning>();
    run.Running->Realised = gopp::make_ptr<pb::FetchStats>();
    run.Running->Realised->Bytes = 1000;
    EXPECT_EQ(throughTheWire(run).Running->Realised->Bytes, 1000u);
}

TEST(ContractDIST005, AJobsIdentitiesInsideTheEnvironmentGoByStorePath) {
    pb::JobDescription d;
    d.NixEnvironment = bytes(std::string(32, 'E'));
    d.Influences = gopp::make_ptr<pb::JobInfluences>();
    auto h = gopp::make_ptr<pb::ResolvedIdentity>();
    h->Name = "cmake";
    h->StorePath = gopp::make_ptr<pb::StorePathFile>();
    h->StorePath->StorePath = "9w3fk2-cmake-3.30.5";
    h->StorePath->Path = "bin/cmake";
    d.Influences->Hosts = gopp::append(std::move(d.Influences->Hosts), h);
    auto back = throughTheWire(d);
    EXPECT_EQ(str(back.NixEnvironment), std::string(32, 'E'));
    ASSERT_EQ(back.Influences->Hosts.size(), 1u);
    ASSERT_TRUE(back.Influences->Hosts[0]->StorePath);
    EXPECT_FALSE(back.Influences->Hosts[0]->Digest);
    EXPECT_EQ(std::string(back.Influences->Hosts[0]->StorePath->Path), "bin/cmake");
}

TEST(ContractDIST005, S14_NixToolchainIsField11OfTheJobDescription) {
    // JobDescription.nix_toolchain = 11 (DIST-005).
    pb::JobDescription d;
    d.NixEnvironment = bytes(std::string(32, 'E'));
    d.NixToolchain = true;
    auto [wire, err] = gopp::proto::Marshal(d);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    EXPECT_NE(w.find(std::string("\x58\x01", 2)), std::string::npos) << "field 11, varint 1";
    EXPECT_TRUE(throughTheWire(d).NixToolchain);
    // Unset, the field isn't on the wire and reads as false.
    pb::JobDescription plain;
    plain.NixEnvironment = bytes(std::string(32, 'E'));
    EXPECT_FALSE(throughTheWire(plain).NixToolchain);
}

TEST(ContractSANDBOX008, RootAndRootDigestAreFields12And13OfTheJobDescription) {
    // JobDescription.root = 12, an optional DependencyArtifact, and
    // root_digest = 13, bytes (SANDBOX-008).
    pb::JobDescription d;
    d.Root = gopp::make_ptr<pb::DependencyArtifact>();
    d.Root->Producer = bytes(std::string(32, 'P'));
    d.Root->Tree = bytes(std::string(32, 'T'));
    d.Root->StagedAt = "host/py.env/image";
    d.RootDigest = bytes(std::string(32, 'D'));
    auto [wire, err] = gopp::proto::Marshal(d);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    EXPECT_NE(w.find(std::string("\x62", 1)), std::string::npos) << "field 12, length-delimited";
    EXPECT_NE(w.find(std::string("\x6a\x20", 2) + std::string(32, 'D')), std::string::npos) << "field 13, 32 bytes";
    auto back = throughTheWire(d);
    ASSERT_TRUE(back.Root);
    EXPECT_EQ(str(back.Root->Producer), std::string(32, 'P'));
    EXPECT_EQ(str(back.Root->Tree), std::string(32, 'T'));
    EXPECT_EQ(std::string(back.Root->StagedAt), "host/py.env/image");
    EXPECT_EQ(str(back.RootDigest), std::string(32, 'D'));
    // Unset, a job has no root.
    pb::JobDescription plain;
    EXPECT_FALSE(throughTheWire(plain).Root);
    EXPECT_EQ(throughTheWire(plain).RootDigest.size(), 0u);
}

TEST(ContractSANDBOX008, RootToolchainIsField14OfTheJobDescription) {
    // JobDescription.root_toolchain = 14, an optional RootToolchain of
    // kind = 1, cc = 2, cxx = 3 and ar = 4, strings (SANDBOX-008, DSL-023).
    pb::JobDescription d;
    d.RootToolchain = gopp::make_ptr<pb::RootToolchain>();
    d.RootToolchain->Kind = "gcc";
    d.RootToolchain->Cc = "/opt/gcc/bin/gcc";
    d.RootToolchain->Cxx = "/opt/gcc/bin/g++";
    d.RootToolchain->Ar = "/usr/bin/ar";
    auto [wire, err] = gopp::proto::Marshal(d);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    // Field 14, length-delimited: 2 + 3 + 2 + 16 + 2 + 16 + 2 + 11 = 54 bytes.
    EXPECT_NE(w.find(std::string("\x72\x36\x0a\x03gcc\x12\x10/opt/gcc/bin/gcc\x1a\x10/opt/gcc/bin/g++\x22\x0b/usr/bin/ar", 56)), std::string::npos)
        << "field 14 with fields 1 to 4";
    auto back = throughTheWire(d);
    ASSERT_TRUE(back.RootToolchain);
    EXPECT_EQ(std::string(back.RootToolchain->Kind), "gcc");
    EXPECT_EQ(std::string(back.RootToolchain->Cc), "/opt/gcc/bin/gcc");
    EXPECT_EQ(std::string(back.RootToolchain->Cxx), "/opt/gcc/bin/g++");
    EXPECT_EQ(std::string(back.RootToolchain->Ar), "/usr/bin/ar");
    // Unset, a job in an image has no C/C++ toolchain.
    pb::JobDescription plain;
    EXPECT_FALSE(throughTheWire(plain).RootToolchain);
}

TEST(ContractDIST001, ToolchainsIsField15OfTheJobDescription) {
    // JobDescription.toolchains = 15, repeated bytes: the identities the
    // scheduler chose of the toolchains the job uses, one per toolchain
    // (DIST-001 rule 10, GO-001, RUST-001).
    pb::JobDescription d;
    d.Toolchains = gopp::append(std::move(d.Toolchains), bytes(std::string(32, 'R')));
    d.Toolchains = gopp::append(std::move(d.Toolchains), bytes(std::string(32, 'G')));
    auto [wire, err] = gopp::proto::Marshal(d);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    // Field 15, length-delimited, once per identity, in order.
    EXPECT_EQ(w, std::string("\x7a\x20", 2) + std::string(32, 'R') + std::string("\x7a\x20", 2) + std::string(32, 'G'));
    auto back = throughTheWire(d);
    ASSERT_EQ(back.Toolchains.size(), 2u);
    EXPECT_EQ(str(back.Toolchains[0]), std::string(32, 'R'));
    EXPECT_EQ(str(back.Toolchains[1]), std::string(32, 'G'));
    // Unset, a job needs no toolchain a worker offers.
    pb::JobDescription plain;
    EXPECT_EQ(throughTheWire(plain).Toolchains.size(), 0u);
}

TEST(ContractDSL034, RuntimeLibpathsIsField14AndARunToolchainHasFields1To5) {
    // TaskToolchain.runtime_libpaths = 14; RunToolchain.executable = 1,
    // task = 2, cxx = 3, sysroot = 4 and runtime_libpaths = 5, which
    // JobExecution carries in run_toolchains = 16 (DSL-034 rule 11).
    auto path = [](const std::string& p) {
        pb::Value v;
        v.Kind = pb::Value_Kind::PATH;
        v.Text = gopp::string(p);
        v.Producer = "ab";
        return v;
    };
    // Each Value: kind = 1 (PATH = 5), text = 3, producer = 4; 10 bytes.
    auto field = [](char tag, const std::string& text) { return std::string(1, tag) + std::string("\x0a\x08\x05\x1a\x02", 5) + text + "\x22\x02" "ab"; };
    pb::TaskToolchain t;
    t.Kind = "gcc";
    t.RuntimeLibpaths = gopp::append(std::move(t.RuntimeLibpaths), gopp::make_ptr<pb::Value>(path("r1")));
    {
        auto [wire, err] = gopp::proto::Marshal(t);
        ASSERT_TRUE(err == nullptr);
        std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
        EXPECT_EQ(w, std::string("\x0a\x03gcc", 5) + field('\x72', "r1"));
        EXPECT_EQ(throughTheWire(t).RuntimeLibpaths.size(), 1u);
    }
    pb::RunToolchain r;
    r.Executable = "ef";
    r.Task = "sdk";
    r.Cxx = gopp::make_ptr<pb::Value>(path("cx"));
    r.Sysroot = gopp::make_ptr<pb::Value>(path("sr"));
    r.RuntimeLibpaths = gopp::append(std::move(r.RuntimeLibpaths), gopp::make_ptr<pb::Value>(path("r1")));
    const std::string run = std::string("\x0a\x02" "ef" "\x12\x03sdk", 9) + field('\x1a', "cx") + field('\x22', "sr") + field('\x2a', "r1");
    {
        auto [wire, err] = gopp::proto::Marshal(r);
        ASSERT_TRUE(err == nullptr);
        EXPECT_EQ(std::string(reinterpret_cast<const char*>(wire.data()), wire.size()), run);
        auto back = throughTheWire(r);
        EXPECT_EQ(std::string(back.Executable), "ef");
        ASSERT_TRUE(back.Sysroot);
        EXPECT_EQ(std::string(back.Sysroot->Text), "sr");
    }
    pb::JobExecution e;
    e.RunToolchains = gopp::append(std::move(e.RunToolchains), gopp::make_ptr<pb::RunToolchain>(r));
    auto [wire, err] = gopp::proto::Marshal(e);
    ASSERT_TRUE(err == nullptr);
    const std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    const std::string tagged = std::string("\x82\x01", 2) + std::string(1, static_cast<char>(run.size())) + run;
    EXPECT_NE(w.find(tagged), std::string::npos);
}

TEST(ContractDSL016, AnMsvcTaskToolchainsClLinkLibIncpathsAndLibpathsAreFields8To12) {
    // TaskToolchain.cl = 8, link = 9, lib = 10, incpaths = 11 and
    // libpaths = 12, Values: an msvc toolchain from a task, which a job
    // carries to a worker (DSL-016 rule 12).
    auto path = [](const std::string& p) {
        pb::Value v;
        v.Kind = pb::Value_Kind::PATH;
        v.Text = gopp::string(p);
        v.Producer = "ab";
        return v;
    };
    pb::TaskToolchain t;
    t.Kind = "msvc";
    t.Cl = gopp::make_ptr<pb::Value>(path("cl"));
    t.Link = gopp::make_ptr<pb::Value>(path("ln"));
    t.Lib = gopp::make_ptr<pb::Value>(path("lb"));
    t.Incpaths = gopp::append(std::move(t.Incpaths), gopp::make_ptr<pb::Value>(path("i1")));
    t.Incpaths = gopp::append(std::move(t.Incpaths), gopp::make_ptr<pb::Value>(path("i2")));
    t.Libpaths = gopp::append(std::move(t.Libpaths), gopp::make_ptr<pb::Value>(path("l1")));
    auto [wire, err] = gopp::proto::Marshal(t);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    // Each Value: kind = 1 (PATH = 5), text = 3, producer = 4; 10 bytes.
    auto field = [](char tag, const std::string& text) { return std::string(1, tag) + std::string("\x0a\x08\x05\x1a\x02", 5) + text + "\x22\x02" "ab"; };
    EXPECT_EQ(w, std::string("\x0a\x04msvc", 6) + field('\x42', "cl") + field('\x4a', "ln") + field('\x52', "lb") + field('\x5a', "i1") + field('\x5a', "i2") +
                     field('\x62', "l1"));
    auto back = throughTheWire(t);
    ASSERT_TRUE(back.Cl);
    ASSERT_TRUE(back.Link);
    ASSERT_TRUE(back.Lib);
    EXPECT_EQ(std::string(back.Cl->Text), "cl");
    EXPECT_EQ(std::string(back.Link->Text), "ln");
    EXPECT_EQ(std::string(back.Lib->Text), "lb");
    ASSERT_EQ(back.Incpaths.size(), 2u);
    EXPECT_EQ(std::string(back.Incpaths[1]->Text), "i2");
    ASSERT_EQ(back.Libpaths.size(), 1u);
    EXPECT_EQ(std::string(back.Libpaths[0]->Producer), "ab");
    // A gcc or clang toolchain has none of them.
    pb::TaskToolchain gcc;
    gcc.Kind = "gcc";
    gcc.Cc = gopp::make_ptr<pb::Value>(path("cc"));
    auto g = throughTheWire(gcc);
    EXPECT_FALSE(g.Cl);
    EXPECT_FALSE(g.Link);
    EXPECT_EQ(g.Incpaths.size(), 0u);
}

TEST(ContractCXX015, ATaskToolchainsObjcopyDsymutilAndStripAreFields15To17) {
    // TaskToolchain.objcopy = 15, dsymutil = 16 and strip = 17, Values: the
    // programs of a gcc or clang toolchain from a task that split debug
    // information, which a job carries to a worker (CXX-015, DSL-016 rule
    // 12).
    auto path = [](const std::string& p) {
        pb::Value v;
        v.Kind = pb::Value_Kind::PATH;
        v.Text = gopp::string(p);
        v.Producer = "ab";
        return v;
    };
    pb::TaskToolchain t;
    t.Kind = "clang";
    t.Objcopy = gopp::make_ptr<pb::Value>(path("oc"));
    t.Dsymutil = gopp::make_ptr<pb::Value>(path("ds"));
    t.Strip = gopp::make_ptr<pb::Value>(path("st"));
    auto [wire, err] = gopp::proto::Marshal(t);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    // Each Value: kind = 1 (PATH = 5), text = 3, producer = 4; 10 bytes.
    auto field = [](const std::string& tag, const std::string& text) { return tag + std::string("\x0a\x08\x05\x1a\x02", 5) + text + "\x22\x02" "ab"; };
    EXPECT_EQ(w, std::string("\x0a\x05" "clang", 7) + field("\x7a", "oc") + field(std::string("\x82\x01", 2), "ds") + field(std::string("\x8a\x01", 2), "st"));
    auto back = throughTheWire(t);
    ASSERT_TRUE(back.Objcopy);
    ASSERT_TRUE(back.Dsymutil);
    ASSERT_TRUE(back.Strip);
    EXPECT_EQ(std::string(back.Objcopy->Text), "oc");
    EXPECT_EQ(std::string(back.Dsymutil->Text), "ds");
    EXPECT_EQ(std::string(back.Strip->Producer), "ab");
    // Unset, they are absent.
    pb::TaskToolchain gcc;
    gcc.Kind = "gcc";
    auto g = throughTheWire(gcc);
    EXPECT_FALSE(g.Objcopy);
    EXPECT_FALSE(g.Dsymutil);
    EXPECT_FALSE(g.Strip);
}

TEST(ContractDIST002, AWorkerReportsGoAndRustToolchainsAsCToolchains) {
    // RegisterWorker.toolchains = 7, OfferedToolchain of kind = 1, version
    // = 2, path = 3 and identity = 4: go and rust ones as C/C++ ones
    // (DIST-002 rule 7).
    pb::RegisterWorker r;
    for (auto [kind, version, path, id] : {std::tuple{"gcc", "13.2.0", "/usr/bin/gcc", 'A'}, std::tuple{"go", "1.23.4", "/usr/local/go/bin/go", 'G'},
                                           std::tuple{"rust", "1.83.0", "/usr/bin/rustc", 'R'}}) {
        auto t = gopp::make_ptr<pb::OfferedToolchain>();
        t->Kind = kind;
        t->Version = version;
        t->Path = path;
        t->Identity = bytes(std::string(32, id));
        r.Toolchains = gopp::append(std::move(r.Toolchains), t);
    }
    auto [wire, err] = gopp::proto::Marshal(r);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    // Field 7 holding kind "go" (field 1) and version "1.23.4" (field 2).
    EXPECT_NE(w.find(std::string("\x0a\x02go\x12\x06" "1.23.4")), std::string::npos) << "a go toolchain";
    EXPECT_NE(w.find(std::string("\x0a\x04rust\x12\x06" "1.83.0")), std::string::npos) << "a rust toolchain";
    pb::RegisterWorker back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_EQ(back.Toolchains.size(), 3u);
    EXPECT_EQ(std::string(back.Toolchains[1]->Kind), "go");
    EXPECT_EQ(std::string(back.Toolchains[1]->Path), "/usr/local/go/bin/go");
    EXPECT_EQ(str(back.Toolchains[1]->Identity), std::string(32, 'G'));
    EXPECT_EQ(std::string(back.Toolchains[2]->Kind), "rust");
    EXPECT_EQ(std::string(back.Toolchains[2]->Version), "1.83.0");
    EXPECT_EQ(str(back.Toolchains[2]->Identity), std::string(32, 'R'));
}

TEST(ContractSANDBOX004, CapsIsField20OfJobInfluences) {
    // JobInfluences.caps = 20, repeated string (SANDBOX-004).
    pb::JobInfluences j;
    j.Caps = gopp::append(std::move(j.Caps), gopp::string("network"));
    auto [wire, err] = gopp::proto::Marshal(j);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    EXPECT_NE(w.find(std::string("\xa2\x01\x07network", 10)), std::string::npos) << "field 20, length-delimited";
    pb::JobInfluences back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_EQ(back.Caps.size(), 1u);
    EXPECT_EQ(std::string(std::string_view(back.Caps[0])), "network");
    // Unset, the field is not on the wire at all.
    auto [empty, err2] = gopp::proto::Marshal(pb::JobInfluences{});
    ASSERT_TRUE(err2 == nullptr);
    EXPECT_EQ(empty.size(), 0u);
}

namespace {

// RegisterWorker.caps = 14, repeated string: a worker's offered
// capabilities by name (SANDBOX-005, SANDBOX-006, SANDBOX-007, DIST-002).
void expectRegisterWorkerCaps(const std::string& cap) {
    pb::RegisterWorker r;
    r.WorkerId = "w1";
    r.Caps = gopp::append(std::move(r.Caps), gopp::string(cap));
    auto [wire, err] = gopp::proto::Marshal(r);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    std::string field = std::string("\x72", 1) + static_cast<char>(cap.size()) + cap;
    EXPECT_NE(w.find(field), std::string::npos) << "field 14, length-delimited";
    pb::RegisterWorker back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_EQ(back.Caps.size(), 1u);
    EXPECT_EQ(std::string(std::string_view(back.Caps[0])), cap);
}

}  // namespace

TEST(ContractSANDBOX005, AWorkerOffersKvmInField14OfRegisterWorker) { expectRegisterWorkerCaps("kvm"); }

TEST(ContractSANDBOX006, AWorkerOffersADeviceByNameInRegisterWorkerCaps) { expectRegisterWorkerCaps("device.board1"); }

TEST(ContractSANDBOX007, AWorkerOffersASecretByNameInRegisterWorkerCaps) {
    expectRegisterWorkerCaps("secret.signing_key");
    // A job's description carries the capability's name, never a value.
    pb::JobInfluences j;
    j.Caps = gopp::append(std::move(j.Caps), gopp::string("secret.signing_key"));
    auto [wire, err] = gopp::proto::Marshal(j);
    ASSERT_TRUE(err == nullptr);
    std::string w(reinterpret_cast<const char*>(wire.data()), wire.size());
    EXPECT_EQ(w, std::string("\xa2\x01\x12secret.signing_key", 21));
}

// DIST-008: the Cluster service of jolt cluster serve, enrollment and what
// jolt cluster ls shows.
TEST(ContractDIST008, TheClusterServiceHasTheContractsNamesAndUnaryCalls) {
    EXPECT_EQ(pb::Cluster_Enroll_FullMethodName, "/jolt.scheduler.v1.Cluster/Enroll");
    EXPECT_EQ(pb::Cluster_List_FullMethodName, "/jolt.scheduler.v1.Cluster/List");
    EXPECT_EQ(std::string(pb::Cluster_ServiceDesc.ServiceName), "jolt.scheduler.v1.Cluster");
    EXPECT_EQ(pb::Cluster_ServiceDesc.Streams.size(), 0u);
    std::set<std::string> methods;
    for (const auto& m : pb::Cluster_ServiceDesc.Methods) methods.insert(std::string(m.MethodName));
    EXPECT_EQ(methods, (std::set<std::string>{"Enroll", "List"}));
}

TEST(ContractDIST008, EnrollmentAndTheClusterListSurviveTheWireFormat) {
    pb::EnrollRequest req;
    req.JoinSecret = bytes(std::string(32, '\x05'));
    req.Machine = "w1";
    auto [w1, e1] = gopp::proto::Marshal(req);
    ASSERT_FALSE(e1);
    pb::EnrollRequest req2;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(w1.data(), w1.size()), req2) == nullptr);
    EXPECT_EQ(str(req2.JoinSecret), std::string(32, '\x05'));
    EXPECT_EQ(std::string(req2.Machine.view()), "w1");

    pb::EnrollResponse res;
    res.Token = "jolt_x";
    res.TokenId = "t-4";
    res.Role = "worker";
    res.CaCertificate = bytes("der");
    auto [w2, e2] = gopp::proto::Marshal(res);
    ASSERT_FALSE(e2);
    pb::EnrollResponse res2;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(w2.data(), w2.size()), res2) == nullptr);
    EXPECT_EQ(std::string(res2.TokenId.view()), "t-4");
    EXPECT_EQ(std::string(res2.Role.view()), "worker");
    EXPECT_EQ(str(res2.CaCertificate), "der");

    pb::ListResponse l;
    l.Cache = gopp::make_ptr<pb::ServerState>();
    l.Cache->Address = "10.0.0.5:9090";
    l.Cache->Ready = true;
    l.Cache->UsedSize = 100;
    l.Cache->SizeLimit = 1000;
    auto w = gopp::make_ptr<pb::WorkerState>();
    w->WorkerId = "w1";
    w->TokenId = "t-2";
    w->Machine = "w1";
    w->Os = "linux";
    w->Arch = "amd64";
    w->Cpus = 8;
    w->Running = 2;
    w->Connection = pb::WorkerState_Connection::DRAINING;
    l.Workers = gopp::append(std::move(l.Workers), w);
    auto c = gopp::make_ptr<pb::ClientState>();
    c->TokenId = "t-4";
    c->Machine = "laptop";
    c->Role = "developer";
    c->Builds = 1;
    l.Clients = gopp::append(std::move(l.Clients), c);
    auto [w3, e3] = gopp::proto::Marshal(l);
    ASSERT_FALSE(e3);
    pb::ListResponse l2;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(w3.data(), w3.size()), l2) == nullptr);
    ASSERT_TRUE(l2.Cache);
    EXPECT_EQ(l2.Cache->SizeLimit, 1000u);
    ASSERT_EQ(l2.Workers.size(), 1u);
    EXPECT_EQ(l2.Workers[0]->Running, 2u);
    EXPECT_EQ(l2.Workers[0]->Connection, pb::WorkerState_Connection::DRAINING);
    ASSERT_EQ(l2.Clients.size(), 1u);
    EXPECT_EQ(std::string(l2.Clients[0]->Machine.view()), "laptop");
    EXPECT_EQ(l2.Clients[0]->Builds, 1u);
}

// JobDescription.audit = 22 (SANDBOX-011 rule 6), which the client sets for
// the jobs of a build that audits and a worker reads.
TEST(ContractSANDBOX011, Rule6_AuditHasTheContractsFieldNumber) {
    pb::JobDescription m;
    m.Audit = true;
    auto [w, err] = gopp::proto::Marshal(m);
    ASSERT_TRUE(err == nullptr);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(w.data()), w.size()), std::string("\xb0\x01\x01", 3));  // (22 << 3) | 0, as a varint, then true

    jolt::dist::Description d;
    d.name = "gen@linux-amd64-gcc job out.txt";
    auto back = jolt::dist::FromWire(throughTheWire(jolt::dist::ToWire(d)));
    ASSERT_TRUE(std::holds_alternative<jolt::dist::Description>(back)) << std::get<std::string>(back);
    EXPECT_FALSE(std::get<jolt::dist::Description>(back).audit);
    d.audit = true;
    back = jolt::dist::FromWire(throughTheWire(jolt::dist::ToWire(d)));
    ASSERT_TRUE(std::holds_alternative<jolt::dist::Description>(back)) << std::get<std::string>(back);
    EXPECT_TRUE(std::get<jolt::dist::Description>(back).audit);
}

// JobDescription.failure_fails_nothing = 21 (DSL-044 rule 7), which the
// client sets for a check job and the scheduler reads back.
TEST(ContractDSL044, Rule7_FailureFailsNothingHasTheContractsFieldNumber) {
    pb::JobDescription m;
    m.FailureFailsNothing = true;
    auto [w, err] = gopp::proto::Marshal(m);
    ASSERT_TRUE(err == nullptr);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(w.data()), w.size()), std::string("\xa8\x01\x01", 3));  // (21 << 3) | 0, as a varint, then true

    jolt::dist::Description d;
    d.name = "net@linux-amd64-gcc cxx.check cc.has_header(\"sys/epoll.h\")";
    auto back = jolt::dist::FromWire(throughTheWire(jolt::dist::ToWire(d)));
    ASSERT_TRUE(std::holds_alternative<jolt::dist::Description>(back)) << std::get<std::string>(back);
    EXPECT_FALSE(std::get<jolt::dist::Description>(back).failure_fails_nothing);
    d.failure_fails_nothing = true;
    back = jolt::dist::FromWire(throughTheWire(jolt::dist::ToWire(d)));
    ASSERT_TRUE(std::holds_alternative<jolt::dist::Description>(back)) << std::get<std::string>(back);
    EXPECT_TRUE(std::get<jolt::dist::Description>(back).failure_fails_nothing);
}

// JobDescription.keep_going = 19 and after_failure = 20 (ENGINE-018 rule
// 11), with the task instance in task_instance = 2, which the client fills
// from each job and the scheduler reads back (dist::ToWire, FromWire).
TEST(ContractENGINE018, Rule11_KeepGoingAndAfterFailureHaveTheContractsFieldNumbers) {
    auto wire = [](const pb::JobDescription& m) {
        auto [w, err] = gopp::proto::Marshal(m);
        EXPECT_TRUE(err == nullptr);
        return std::string(reinterpret_cast<const char*>(w.data()), w.size());
    };
    pb::JobDescription k;
    k.KeepGoing = true;
    EXPECT_EQ(wire(k), std::string("\x98\x01\x01", 3));  // (19 << 3) | 0, as a varint, then true
    pb::JobDescription a;
    a.AfterFailure = true;
    EXPECT_EQ(wire(a), std::string("\xa0\x01\x01", 3));  // (20 << 3) | 0
    pb::JobDescription t;
    t.TaskInstance = "u";
    EXPECT_EQ(wire(t), std::string("\x12\x01u", 3));  // (2 << 3) | 2

    jolt::dist::Description d;
    d.name = "unittests job merged.xml";
    d.task_instance = "unittests@linux-amd64-gcc";
    d.after_failure = true;
    auto back = jolt::dist::FromWire(throughTheWire(jolt::dist::ToWire(d)));
    ASSERT_TRUE(std::holds_alternative<jolt::dist::Description>(back)) << std::get<std::string>(back);
    EXPECT_EQ(std::get<jolt::dist::Description>(back).task_instance, "unittests@linux-amd64-gcc");
    EXPECT_TRUE(std::get<jolt::dist::Description>(back).after_failure);
    EXPECT_FALSE(std::get<jolt::dist::Description>(back).keep_going);
    d.keep_going = true;
    d.after_failure = false;
    back = jolt::dist::FromWire(throughTheWire(jolt::dist::ToWire(d)));
    ASSERT_TRUE(std::holds_alternative<jolt::dist::Description>(back)) << std::get<std::string>(back);
    EXPECT_TRUE(std::get<jolt::dist::Description>(back).keep_going);
    EXPECT_FALSE(std::get<jolt::dist::Description>(back).after_failure);
}

// JobDescription.credential_hosts (field 18) and the credential.<host>
// capabilities of RegisterWorker.caps (DOWNLOAD-003 rule 7).
TEST(ContractDOWNLOAD003, CredentialHostsAndCredentialCapsSurviveTheWireFormat) {
    pb::JobDescription d;
    d.Name = "web npm.packages";
    d.CredentialHosts = gopp::append(gopp::slice<gopp::string>{}, gopp::string("npm.example.com"), gopp::string("registry.example.com:8443"));
    auto [wire, err] = gopp::proto::Marshal(d);
    ASSERT_TRUE(err == nullptr);
    // Field 18, length-delimited: the tag 18 << 3 | 2 is the varint 0x92 0x01.
    EXPECT_NE(str(wire).find(std::string("\x92\x01\x0f", 3) + "npm.example.com"), std::string::npos);
    pb::JobDescription back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    ASSERT_EQ(back.CredentialHosts.size(), 2u);
    EXPECT_EQ(std::string(back.CredentialHosts[0]), "npm.example.com");
    EXPECT_EQ(std::string(back.CredentialHosts[1]), "registry.example.com:8443");
    pb::WorkerEvent r;
    r.Register = gopp::make_ptr<pb::RegisterWorker>();
    r.Register->Caps = gopp::append(gopp::slice<gopp::string>{}, gopp::string("credential.npm.example.com"));
    auto rb = throughTheWire(r);
    ASSERT_EQ(rb.Register->Caps.size(), 1u);
    EXPECT_EQ(std::string(rb.Register->Caps[0]), "credential.npm.example.com");
}

// AttemptResult.detail (field 8) and JobFinished.detail (field 10): what an
// http.put or github.release job published, which a worker reports and the
// scheduler relays to the client for its job line (PUBLISH-001 rules 4 and
// 6).
TEST(ContractPUBLISH001, DetailIsField8OfAttemptResultAndField10OfJobFinished) {
    auto wire = [](const auto& m) {
        auto [w, err] = gopp::proto::Marshal(m);
        EXPECT_TRUE(err == nullptr);
        return std::string(reinterpret_cast<const char*>(w.data()), w.size());
    };
    pb::AttemptResult r;
    r.Detail = "u 201";
    EXPECT_EQ(wire(r), std::string("\x42\x05u 201", 7));  // (8 << 3) | 2
    pb::JobFinished f;
    f.Detail = "u 201";
    EXPECT_EQ(wire(f), std::string("\x52\x05u 201", 7));  // (10 << 3) | 2
    pb::JobFinished back;
    const std::string w = wire(f);
    EXPECT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(reinterpret_cast<const gopp::byte*>(w.data()), w.size()), back) == nullptr);
    EXPECT_EQ(back.Detail, "u 201");
}
