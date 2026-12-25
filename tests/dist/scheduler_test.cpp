// The scheduler's core (DIST-001, DIST-002, DIST-003, DIST-004,
// ENGINE-003) on a simulated clock, with clients and workers simulated by
// the messages of contracts/scheduler.proto.
#include "dist/scheduler.hpp"

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::dist;
using namespace std::chrono_literals;

namespace {

constexpr std::uint64_t GiB = 1ULL << 30;

gopp::slice<gopp::byte> bytes(std::string_view s) {
    gopp::slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}
std::string text(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }
std::string str(const gopp::string& s) { return std::string(std::string_view(s)); }

// A toolchain identity: 32 bytes of one letter.
std::string identity(char c) { return std::string(32, c); }
// A build id: 16 bytes of one letter.
std::string buildId(char c) { return std::string(16, c); }

const Caller ci{"t-ci", "ci"};
const Caller dev{"t-dev", "developer"};
const Caller workerToken{"t-w", "worker"};

struct Offered {
    std::string kind = "gcc", version = "13.2.0";
    char id = 'A';
    char tidy = 0;  // its clang-tidy's identity, 0 for none (CXX-010 rule 12)
    std::string triple = {};  // OfferedToolchain.triple (DIST-001 rule 10)
};

// A client's build and its job descriptions.
struct JobSpec {
    std::uint64_t id = 0;
    std::vector<std::uint64_t> deps = {};
    char toolchain = 'A';  // 0: a toolchain a task provides
    std::string os = "linux", arch = "amd64";
    std::uint32_t cpus = 1;
    std::optional<std::uint64_t> memory = {};
    bool inputs_ready = true;
    std::string name = {};
    bool nix = false;  // needs the build's Nix environment (DIST-005)
    bool nix_toolchain = false;  // its toolchain is the environment's Nix toolchain (DIST-005)
    std::vector<std::string> caps = {};  // its capabilities (SANDBOX-004 to SANDBOX-007)
    bool root = false;  // runs in an image (SANDBOX-008)
    // More identities of toolchains it uses, besides toolchain's: a go
    // job's go and a rust job's rust toolchain (JobDescription.toolchains,
    // DIST-001).
    std::vector<char> more = {};
    std::string kind = "cxx.compile";  // JobInfluences.kind
    char tidy = 0;  // a cxx.tidy job's clang-tidy identity (JobDescription.clang_tidy, CXX-010 rule 12)
    // Its task instance, keep_going and after_failure (JobDescription
    // task_instance, keep_going and after_failure, ENGINE-018 rule 11).
    std::string instance = "lib";
    bool keep_going = false;
    bool after_failure = false;
    bool failure_fails_nothing = false;  // a check job (JobDescription.failure_fails_nothing, DSL-044 rule 7)
    // The hosts whose credentials it needs (JobDescription.credential_hosts,
    // DOWNLOAD-003 rule 7).
    std::vector<std::string> credential_hosts = {};
};

// The identity of a build's Nix environment (DIST-005).
const std::string nixEnv(32, 'E');

struct Sim {
    Clock::time_point now = Clock::time_point{} + 1000h;
    std::vector<std::string> logs;
    Scheduler s;
    std::map<std::string, std::uint64_t> workerCalls;
    std::map<std::string, std::uint64_t> buildCalls;
    std::uint64_t seq = 0;

    explicit Sim(SchedulerConfig c = {}, bool verbose = false)
        : s(c, {}, [this](const std::string& l) { logs.push_back(l); }, verbose) {}

    void tick(Clock::duration d = 0s) {
        now += d;
        s.Tick(now);
    }

    // ---- workers

    pb::RegisterWorker reg(const std::string& id, std::vector<Offered> tcs = {Offered{}}, std::string os = "linux", std::uint32_t cpus = 8,
                           std::uint64_t memory = 32 * GiB) {
        pb::RegisterWorker r;
        r.WorkerId = id;
        r.Platform = gopp::make_ptr<pb::Platform>();
        r.Platform->Os = os;
        r.Platform->Arch = "amd64";
        r.LogicalCpus = cpus;
        r.CpuLimit = cpus;
        r.TotalMemory = memory;
        r.FingerprintFormatVersion = s.Config().fingerprint_format_version;
        r.JoltVersion = "0.1.0";
        for (const auto& t : tcs) {
            auto o = gopp::make_ptr<pb::OfferedToolchain>();
            o->Kind = t.kind;
            o->Version = t.version;
            o->Path = "/usr/bin/g++";
            o->Identity = bytes(identity(t.id));
            if (t.tidy) o->ClangTidy = bytes(identity(t.tidy));
            o->Triple = t.triple;
            r.Toolchains = gopp::append(std::move(r.Toolchains), o);
        }
        return r;
    }
    Scheduler::Registered connectWorker(pb::RegisterWorker r) {
        pb::WorkerEvent e;
        std::string id = str(r.WorkerId);
        e.Register = gopp::make_ptr<pb::RegisterWorker>(std::move(r));
        auto out = s.Connect(workerToken, e, now);
        if (out.status.ok()) workerCalls[id] = out.connection;
        return out;
    }
    void worker(const std::string& id, std::vector<Offered> tcs = {Offered{}}, std::string os = "linux", std::uint32_t cpus = 8,
                std::uint64_t memory = 32 * GiB) {
        auto r = connectWorker(reg(id, std::move(tcs), std::move(os), cpus, memory));
        ASSERT_TRUE(r.status.ok()) << r.status.message;
    }
    Status send(const std::string& w, pb::WorkerEvent e) { return s.FromWorker(w, workerCalls.at(w), e, now); }
    std::vector<pb::WorkerCommand> commands(const std::string& w) { return s.TakeCommands(w, workerCalls.at(w)); }
    // The attempts assigned to w since last asked.
    std::vector<pb::Assign> assigned(const std::string& w) {
        std::vector<pb::Assign> out;
        for (auto& c : commands(w)) {
            if (c.Assign) out.push_back(*c.Assign);
        }
        return out;
    }
    gopp::ptr<pb::AttemptId> attemptOf(const std::string& build, std::uint64_t job) {
        auto a = s.AttemptOf(build, job);
        auto id = gopp::make_ptr<pb::AttemptId>();
        id->BuildId = bytes(build);
        id->JobId = job;
        id->Attempt = a ? a->second : 0;
        return id;
    }
    void running(const std::string& w, const std::string& build, std::uint64_t job) {
        pb::WorkerEvent e;
        e.Running = gopp::make_ptr<pb::AttemptRunning>();
        e.Running->Attempt = attemptOf(build, job);
        ASSERT_TRUE(send(w, e).ok());
    }
    void commandSucceeded(const std::string& w, const std::string& build, std::uint64_t job) {
        pb::WorkerEvent e;
        e.CommandSucceeded = gopp::make_ptr<pb::AttemptCommandSucceeded>();
        e.CommandSucceeded->Attempt = attemptOf(build, job);
        ASSERT_TRUE(send(w, e).ok());
    }
    void result(const std::string& w, const std::string& build, std::uint64_t job, pb::JobState state, std::uint32_t attempt = 0,
                std::string error = {}) {
        pb::WorkerEvent e;
        e.Result = gopp::make_ptr<pb::AttemptResult>();
        e.Result->Attempt = attemptOf(build, job);
        if (attempt) e.Result->Attempt->Attempt = attempt;
        e.Result->State = state;
        e.Result->Fingerprint = bytes(std::string(32, 'F'));
        e.Result->Error = error;
        ASSERT_TRUE(send(w, e).ok());
    }
    // Runs an assigned job to success on w.
    void succeed(const std::string& w, const std::string& build, std::uint64_t job) {
        running(w, build, job);
        commandSucceeded(w, build, job);
        result(w, build, job, pb::JobState::SUCCEEDED);
    }
    void returned(const std::string& w, const std::string& build, std::uint64_t job, const std::string& cause) {
        pb::WorkerEvent e;
        e.Returned = gopp::make_ptr<pb::AttemptReturned>();
        e.Returned->Attempt = attemptOf(build, job);
        e.Returned->Cause = cause;
        ASSERT_TRUE(send(w, e).ok());
    }
    void heartbeat(const std::string& w) {
        pb::WorkerEvent e;
        e.Heartbeat = gopp::make_ptr<pb::Heartbeat>();
        ASSERT_TRUE(send(w, e).ok());
    }

    // ---- clients

    pb::OpenBuild openMsg(const std::string& build, int priority = 0, std::vector<std::string> configs = {"linux-amd64-gcc"}) {
        pb::OpenBuild o;
        o.BuildId = bytes(build);
        o.Priority = priority;
        o.FingerprintFormatVersion = s.Config().fingerprint_format_version;
        o.JoltVersion = "0.1.0";
        for (const auto& c : configs) {
            auto t = gopp::make_ptr<pb::ToolchainRequest>();
            t->Configuration = c;
            t->Platform = gopp::make_ptr<pb::Platform>();
            bool windows = c.starts_with("windows");
            t->Platform->Os = windows ? "windows" : "linux";
            t->Platform->Arch = "amd64";
            t->Kind = c.ends_with("msvc") ? "msvc" : c.ends_with("clang") ? "clang" : "gcc";
            o.Toolchains = gopp::append(std::move(o.Toolchains), t);
        }
        return o;
    }
    Scheduler::Connected open(const Caller& who, pb::OpenBuild o) {
        pb::ClientEvent e;
        e.Seq = ++seq;
        std::string id = text(o.BuildId);
        e.Open = gopp::make_ptr<pb::OpenBuild>(std::move(o));
        auto out = s.Connect(who, e, now);
        if (out.status.ok()) buildCalls[id] = out.connection;
        return out;
    }
    void open(const std::string& build, int priority = 0, bool keepGoing = false, const Caller& who = ci) {
        auto o = openMsg(build, priority);
        o.KeepGoing = keepGoing;
        auto r = open(who, o);
        ASSERT_TRUE(r.status.ok()) << r.status.message;
    }
    Scheduler::Connected attach(const Caller& who, const std::string& build, std::uint64_t lastEvent) {
        pb::ClientEvent e;
        e.Seq = ++seq;
        e.Attach = gopp::make_ptr<pb::AttachBuild>();
        e.Attach->BuildId = bytes(build);
        e.Attach->LastEventSeq = lastEvent;
        auto out = s.Connect(who, e, now);
        if (out.status.ok()) buildCalls[build] = out.connection;
        return out;
    }
    Status client(const std::string& build, pb::ClientEvent e) {
        e.Seq = ++seq;
        return s.FromClient(build, buildCalls.at(build), e, now);
    }
    pb::ClusterJob job(const JobSpec& j) {
        pb::ClusterJob c;
        c.JobId = j.id;
        for (auto d : j.deps) c.Deps = gopp::append(std::move(c.Deps), d);
        c.InputsReady = j.inputs_ready;
        auto d = gopp::make_ptr<pb::JobDescription>();
        d->Name = j.name.empty() ? "job " + std::to_string(j.id) : j.name;
        d->Configuration = j.os == "windows" ? "windows-amd64-msvc" : "linux-amd64-gcc";
        d->Platform = gopp::make_ptr<pb::Platform>();
        d->Platform->Os = j.os;
        d->Platform->Arch = j.arch;
        d->Influences = gopp::make_ptr<pb::JobInfluences>();
        d->Influences->Kind = j.kind;
        d->Influences->Task = "lib";
        d->Execution = gopp::make_ptr<pb::JobExecution>();
        d->Execution->Resources = gopp::make_ptr<pb::Resources>();
        d->Execution->Resources->Cpus = j.cpus;
        d->Execution->Resources->Memory = j.memory;
        if (j.nix) d->NixEnvironment = bytes(nixEnv);
        d->NixToolchain = j.nix_toolchain;
        if (j.root) {
            d->Root = gopp::make_ptr<pb::DependencyArtifact>();
            d->Root->Producer = bytes(std::string(32, 'I'));
            d->RootDigest = bytes(std::string(32, 'D'));
        }
        for (const auto& c : j.caps) d->Influences->Caps = gopp::append(std::move(d->Influences->Caps), gopp::string(c));
        if (j.toolchain) {
            d->Influences->Toolchain = bytes(identity(j.toolchain));
            // As the client lists it: not the environment's Nix toolchain,
            // nor one inside an image (DIST-001).
            if (!j.nix_toolchain && !j.root) d->Toolchains = gopp::append(std::move(d->Toolchains), bytes(identity(j.toolchain)));
        } else {
            d->Execution->TaskToolchain = gopp::make_ptr<pb::TaskToolchain>();
        }
        for (char m : j.more) d->Toolchains = gopp::append(std::move(d->Toolchains), bytes(identity(m)));
        if (j.tidy) d->ClangTidy = bytes(identity(j.tidy));
        d->TaskInstance = j.instance;
        d->KeepGoing = j.keep_going;
        d->AfterFailure = j.after_failure;
        d->FailureFailsNothing = j.failure_fails_nothing;
        for (const auto& h : j.credential_hosts) d->CredentialHosts = gopp::append(std::move(d->CredentialHosts), gopp::string(h));
        c.Description = d;
        return c;
    }
    Status submit(const std::string& build, std::vector<JobSpec> jobs) {
        pb::ClientEvent e;
        e.Jobs = gopp::make_ptr<pb::SubmitJobs>();
        for (const auto& j : jobs) e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), gopp::make_ptr<pb::ClusterJob>(job(j)));
        return client(build, e);
    }
    std::vector<pb::BuildEvent> events(const std::string& build) { return s.TakeEvents(build, buildCalls.at(build)); }
    std::optional<pb::JobState> state(const std::string& build, std::uint64_t job) { return s.StateOf(build, job); }

    // ---- the client as a worker of its build (DIST-001 rules 25 to 37)

    // An offer of the client's: what it has free, as of the event lastSeq
    // (0: every job assigned to it is subtracted), with the identities of
    // toolchains.
    Status offer(const std::string& build, std::uint32_t cpus, std::vector<char> tcs = {'A'}, std::uint64_t memory = 16 * GiB,
                 std::uint64_t lastSeq = 0, std::vector<char> tidies = {}) {
        pb::ClientEvent e;
        e.Offer = gopp::make_ptr<pb::ClientOffer>();
        e.Offer->Platform = gopp::make_ptr<pb::Platform>();
        e.Offer->Platform->Os = "linux";
        e.Offer->Platform->Arch = "amd64";
        e.Offer->FreeCpus = cpus;
        e.Offer->FreeMemory = memory;
        for (char c : tcs) e.Offer->Toolchains = gopp::append(std::move(e.Offer->Toolchains), bytes(identity(c)));
        for (char c : tidies) e.Offer->ClangTidies = gopp::append(std::move(e.Offer->ClangTidies), bytes(identity(c)));
        e.Offer->LastEventSeq = lastSeq;
        return client(build, e);
    }
    gopp::ptr<pb::ClientAttempt> clientAttempt(const std::string& build, std::uint64_t job) {
        auto a = gopp::make_ptr<pb::ClientAttempt>();
        a->JobId = job;
        a->Attempt = s.ClientAttemptOf(build, job).value_or(0);
        return a;
    }
    void clientSucceeded(const std::string& build, std::uint64_t job, bool localOnly = false, char fp = 'F') {
        pb::ClientEvent c;
        c.ClientCommandSucceeded = gopp::make_ptr<pb::ClientCommandSucceeded>();
        c.ClientCommandSucceeded->Attempt = clientAttempt(build, job);
        ASSERT_TRUE(client(build, c).ok());
        pb::ClientEvent e;
        e.ClientResult = gopp::make_ptr<pb::ClientJobResult>();
        e.ClientResult->Attempt = clientAttempt(build, job);
        e.ClientResult->State = pb::JobState::SUCCEEDED;
        e.ClientResult->Fingerprint = bytes(std::string(32, fp));
        e.ClientResult->LocalOnly = localOnly;
        ASSERT_TRUE(client(build, e).ok());
    }
    void clientFailed(const std::string& build, std::uint64_t job, const std::string& error) {
        pb::ClientEvent e;
        e.ClientResult = gopp::make_ptr<pb::ClientJobResult>();
        e.ClientResult->Attempt = clientAttempt(build, job);
        e.ClientResult->State = pb::JobState::FAILED;
        e.ClientResult->Error = error;
        ASSERT_TRUE(client(build, e).ok());
    }
    void clientReturned(const std::string& build, std::uint64_t job, const std::string& cause) {
        pb::ClientEvent e;
        e.ClientReturned = gopp::make_ptr<pb::ClientJobReturned>();
        e.ClientReturned->Attempt = clientAttempt(build, job);
        e.ClientReturned->Cause = cause;
        ASSERT_TRUE(client(build, e).ok());
    }
};

// The jobs assigned to the client in events, in order.
std::vector<std::uint64_t> clientAssigned(const std::vector<pb::BuildEvent>& events) {
    std::vector<std::uint64_t> out;
    for (const auto& e : events) {
        if (!e.ClientAssign) continue;
        for (std::size_t k = 0; k < e.ClientAssign->Attempts.size(); ++k) out.push_back(e.ClientAssign->Attempts[k]->JobId);
    }
    return out;
}

// Fills every CPU of a worker of 8 with jobs of another build.
void busy(Sim& sim, const std::string& w, char build = '9') {
    const auto other = buildId(build);
    sim.open(other);
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 8; ++k) jobs.push_back({.id = k});
    ASSERT_TRUE(sim.submit(other, jobs).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned(w).size(), 8u);
}

std::vector<pb::JobFinished> finished(const std::vector<pb::BuildEvent>& events) {
    std::vector<pb::JobFinished> out;
    for (const auto& e : events) {
        if (e.JobFinished) out.push_back(*e.JobFinished);
    }
    return out;
}

bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

}  // namespace

// ---- DIST-001

TEST(SchedulerDIST001, S06_JobsGoOnlyToWorkersWithTheBuildsToolchainIdentity) {
    Sim sim;
    sim.worker("a1", {{"gcc", "13.2.0", 'A'}});
    sim.worker("a2", {{"gcc", "13.2.0", 'A'}});
    sim.worker("a3", {{"gcc", "13.2.0", 'A'}});
    sim.worker("b1", {{"gcc", "13.2.0", 'B'}});
    const auto b = buildId('1');
    sim.open(b);
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].Opened);
    ASSERT_EQ(ev[0].Opened->Toolchains.size(), 1u);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->Identity), identity('A'));  // the most workers report it
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 40; ++k) jobs.push_back({.id = k});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("b1").empty());
    EXPECT_EQ(sim.assigned("a1").size() + sim.assigned("a2").size() + sim.assigned("a3").size(), 24u);  // 8 CPUs each
}

// A request of a configuration's go or rust toolchain (GO-001, RUST-001).
static gopp::ptr<pb::ToolchainRequest> requestOf(const std::string& kind) {
    auto t = gopp::make_ptr<pb::ToolchainRequest>();
    t->Configuration = "linux-amd64-gcc";
    t->Platform = gopp::make_ptr<pb::Platform>();
    t->Platform->Os = "linux";
    t->Platform->Arch = "amd64";
    t->Kind = kind;
    return t;
}

// Rule 10: the scheduler chooses an identity of a configuration's go
// toolchain as of its C/C++ toolchain, and a go job goes only to workers
// that report the chosen go identity (JobDescription.toolchains).
TEST(SchedulerDIST001, S26_AGoJobGoesOnlyToWorkersWithTheChosenGoToolchain) {
    Sim sim;
    sim.worker("w1", {{"gcc", "13.2.0", 'A'}, {"go", "1.23.4", 'G'}});
    sim.worker("w2", {{"gcc", "13.2.0", 'A'}});
    const auto b = buildId('1');
    auto o = sim.openMsg(b);
    o.Toolchains = gopp::append(std::move(o.Toolchains), requestOf("go"));
    ASSERT_TRUE(sim.open(ci, std::move(o)).status.ok());
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].Opened);
    ASSERT_EQ(ev[0].Opened->Toolchains.size(), 2u);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->Identity), identity('A'));
    EXPECT_EQ(text(ev[0].Opened->Toolchains[1]->Identity), identity('G'));  // the go that w1 reports
    // Go build jobs without cgo: only the go toolchain's identity.
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 4; ++k) jobs.push_back({.id = k, .toolchain = 0, .more = {'G'}});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w2").empty());
    EXPECT_EQ(sim.assigned("w1").size(), 4u);
}

// Rule 10 (PYTHON-001 rule 1): the scheduler chooses an identity of a
// configuration's python toolchain, its interpreter's, as of its go and
// rust toolchains, and the python.venv and pytest.test jobs, which list
// only that identity (JobDescription.toolchains), go only to workers that
// report it.
TEST(SchedulerDIST001, S42_APythonJobGoesOnlyToWorkersWithTheChosenPythonToolchain) {
    Sim sim;
    sim.worker("w1", {{"gcc", "13.2.0", 'A'}, {"python", "3.12.4", 'P'}});
    sim.worker("w2", {{"gcc", "13.2.0", 'A'}});
    const auto b = buildId('1');
    auto o = sim.openMsg(b);
    auto py = requestOf("python");
    py->Version = "3.12";  // the definition's, a prefix of 3.12.4 (DSL-023)
    o.Toolchains = gopp::append(std::move(o.Toolchains), py);
    ASSERT_TRUE(sim.open(ci, std::move(o)).status.ok());
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].Opened);
    ASSERT_EQ(ev[0].Opened->Toolchains.size(), 2u);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->Identity), identity('A'));
    EXPECT_EQ(text(ev[0].Opened->Toolchains[1]->Identity), identity('P'));  // the python that w1 reports
    // A python.venv job and two pytest.test jobs: only the interpreter's identity.
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 3; ++k) jobs.push_back({.id = k, .toolchain = 0, .more = {'P'}});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w2").empty());
    EXPECT_EQ(sim.assigned("w1").size(), 3u);
}

// Rule 10 (PERL-001-S12, PERL-001 rules 1 and 10): w1 reports perl 5.38.2
// and w2 no perl; the scheduler chooses the identity w1 reports for the
// configuration's perl toolchain of version 5.38, and the perl.lib job and
// the job of gen, which list that identity, go only to w1.
TEST(SchedulerDIST001, PERL001_S12_APerlJobGoesOnlyToWorkersWithTheChosenPerlToolchain) {
    Sim sim;
    sim.worker("w1", {{"gcc", "13.2.0", 'A'}, {"perl", "5.38.2", 'L'}});
    sim.worker("w2", {{"gcc", "13.2.0", 'A'}});
    const auto b = buildId('1');
    auto o = sim.openMsg(b);
    auto pl = requestOf("perl");
    pl->Version = "5.38";
    o.Toolchains = gopp::append(std::move(o.Toolchains), pl);
    ASSERT_TRUE(sim.open(ci, std::move(o)).status.ok());
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].Opened);
    ASSERT_EQ(ev[0].Opened->Toolchains.size(), 2u);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[1]->Identity), identity('L'));  // the perl that w1 reports
    // The perl.lib job (perl only) and the job of gen (gcc and perl).
    std::vector<JobSpec> jobs = {{.id = 1, .toolchain = 0, .more = {'L'}}, {.id = 2, .toolchain = 'A', .more = {'L'}}};
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w2").empty());
    EXPECT_EQ(sim.assigned("w1").size(), 2u);
}

// Rule 10 (ZIG-001-S09): two workers report zig 0.14.0 with the same
// identity; the scheduler chooses it for the configuration's zig toolchain
// of version 0.14, and a zig.build job, which lists only that identity,
// goes only to a worker that reports it.
TEST(SchedulerDIST001, ZIG001_S09_AZigJobGoesOnlyToWorkersWithTheChosenZigToolchain) {
    Sim sim;
    sim.worker("w1", {{"gcc", "13.2.0", 'A'}, {"zig", "0.14.0", 'Z'}});
    sim.worker("w2", {{"gcc", "13.2.0", 'A'}, {"zig", "0.14.0", 'Z'}});
    sim.worker("w3", {{"gcc", "13.2.0", 'A'}, {"zig", "0.13.0", 'Y'}});
    const auto b = buildId('1');
    auto o = sim.openMsg(b);
    auto z = requestOf("zig");
    z->Version = "0.14";  // the definition's (DSL-023)
    o.Toolchains = gopp::append(std::move(o.Toolchains), z);
    ASSERT_TRUE(sim.open(ci, std::move(o)).status.ok());
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].Opened);
    ASSERT_EQ(ev[0].Opened->Toolchains.size(), 2u);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[1]->Identity), identity('Z'));
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 4; ++k) jobs.push_back({.id = k, .toolchain = 0, .more = {'Z'}});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w3").empty());
    EXPECT_EQ(sim.assigned("w1").size() + sim.assigned("w2").size(), 4u);
}

// Rule 10: a rust job that links with the configuration's C/C++ toolchain
// needs a worker that reports both chosen identities, its rust toolchain's
// and its C/C++ toolchain's; a combination of them (influences.toolchain)
// isn't compared with what workers offer.
TEST(SchedulerDIST001, S27_ARustJobThatLinksWithTheCToolchainNeedsBothIdentities) {
    Sim sim;
    sim.worker("w1", {{"gcc", "13.2.0", 'A'}, {"rust", "1.83.0", 'R'}});
    sim.worker("w2", {{"rust", "1.83.0", 'R'}});
    sim.worker("w3", {{"gcc", "13.2.0", 'A'}});
    const auto b = buildId('1');
    auto o = sim.openMsg(b);
    o.Toolchains = gopp::append(std::move(o.Toolchains), requestOf("rust"));
    ASSERT_TRUE(sim.open(ci, std::move(o)).status.ok());
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].Opened);
    ASSERT_EQ(ev[0].Opened->Toolchains.size(), 2u);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[1]->Identity), identity('R'));
    // Its influences.toolchain combines them: 'C' is no worker's identity.
    JobSpec j{.id = 1, .toolchain = 'A', .more = {'R'}};
    auto cj = sim.job(j);
    cj.Description->Influences->Toolchain = bytes(identity('C'));
    pb::ClientEvent e;
    e.Jobs = gopp::make_ptr<pb::SubmitJobs>();
    e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), gopp::make_ptr<pb::ClusterJob>(cj));
    ASSERT_TRUE(sim.client(b, e).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w2").empty());
    EXPECT_TRUE(sim.assigned("w3").empty());
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
}

// Rule 10: a job whose toolchain identity no registered worker reports
// fails after the no-worker wait, naming each identity it needs with its kind.
TEST(SchedulerDIST001, AGoJobThatNoWorkerCanRunNamesItsToolchains) {
    Sim sim;
    sim.worker("w1", {{"gcc", "13.2.0", 'A'}});
    sim.worker("w2", {{"go", "1.23.4", 'G'}});
    const auto b = buildId('1');
    auto o = sim.openMsg(b);
    o.Toolchains = gopp::append(std::move(o.Toolchains), requestOf("go"));
    ASSERT_TRUE(sim.open(ci, std::move(o)).status.ok());
    sim.events(b);
    // A go job with cgo: both identities, which no worker has together.
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 'A', .more = {'G'}}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    EXPECT_TRUE(sim.assigned("w2").empty());
    sim.tick(30s);
    sim.heartbeat("w1");
    sim.heartbeat("w2");
    sim.tick(30s);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "gcc toolchain identity 4141414141414141")) << err;
    EXPECT_TRUE(contains(err, "go toolchain identity 4747474747474747")) << err;
}

TEST(SchedulerDIST001, S19_AToolchainVersionMatchesTheWorkerVersionsItIsAPrefixOf) {
    // The configuration's toolchain is defined with version "13" (DSL-023).
    Sim sim;
    sim.worker("a1", {{"gcc", "13.2.0", 'A'}});
    sim.worker("a2", {{"gcc", "13.2.0", 'A'}});
    sim.worker("b1", {{"gcc", "13", 'B'}});
    sim.worker("d1", {{"gcc", "130.1", 'D'}});
    sim.worker("d2", {{"gcc", "130.1", 'D'}});
    sim.worker("d3", {{"gcc", "130.1", 'D'}});
    const auto b = buildId('1');
    auto o = sim.openMsg(b);
    o.Toolchains[0]->Version = "13";
    ASSERT_TRUE(sim.open(ci, std::move(o)).status.ok());
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].Opened);
    ASSERT_EQ(ev[0].Opened->Toolchains.size(), 1u);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->Identity), identity('A'));
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 40; ++k) jobs.push_back({.id = k});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    for (const char* w : {"b1", "d1", "d2", "d3"}) EXPECT_TRUE(sim.assigned(w).empty()) << w;
    EXPECT_FALSE(sim.assigned("a1").empty());
}

// Rule 10: a C/C++ toolchain's reported triple is for the configuration's
// own arch (ToolchainRequest.target_arch) when its first part is x86_64
// for amd64, aarch64 or arm64 for arm64; an empty triple is for any arch.
TEST(SchedulerDIST001, ATriplesFirstPartIsForTheConfigurationsArch) {
    EXPECT_TRUE(TripleForArch("x86_64-pc-windows-msvc", "amd64"));
    EXPECT_FALSE(TripleForArch("x86_64-pc-windows-msvc", "arm64"));
    EXPECT_TRUE(TripleForArch("x86_64-linux-gnu", "amd64"));
    EXPECT_TRUE(TripleForArch("aarch64-pc-windows-msvc", "arm64"));
    EXPECT_FALSE(TripleForArch("aarch64-linux-gnu", "amd64"));
    EXPECT_TRUE(TripleForArch("arm64-apple-darwin", "arm64"));
    EXPECT_FALSE(TripleForArch("arm64-apple-darwin", "amd64"));
    EXPECT_TRUE(TripleForArch("", "amd64"));
    EXPECT_TRUE(TripleForArch("", "arm64"));
    // A request without target_arch (an older client) matches any.
    EXPECT_TRUE(TripleForArch("aarch64-linux-gnu", ""));
}

// Rule 10, CXX-009 S05: a worker of windows/amd64 reports msvc 19.42.34436
// for x64 and for arm64, and 19.29.30154 for x64. The configuration
// windows-arm64-msvc, which sets exec { os = "windows" arch = "amd64" },
// gets the identity of the arm64 toolchain, whatever the digests' order,
// and its compile is scheduled on that worker; windows-amd64-msvc gets
// the x64 one.
TEST(SchedulerDIST001, CXX009_S05_AnArm64ConfigurationGetsTheWorkersArm64Msvc) {
    for (auto [x64, arm64] : {std::pair{'A', 'B'}, std::pair{'B', 'A'}}) {
        Sim sim;
        sim.worker("win", {{"msvc", "19.42.34436", x64, 0, "x86_64-pc-windows-msvc"},
                           {"msvc", "19.42.34436", arm64, 0, "aarch64-pc-windows-msvc"},
                           {"msvc", "19.29.30154", 'C', 0, "x86_64-pc-windows-msvc"}},
                   "windows");
        const auto b = buildId('1');
        auto o = sim.openMsg(b, 0, {"windows-arm64-msvc", "windows-amd64-msvc"});
        o.Toolchains[0]->TargetArch = "arm64";
        o.Toolchains[1]->TargetArch = "amd64";
        ASSERT_TRUE(sim.open(ci, std::move(o)).status.ok());
        auto ev = sim.events(b);
        ASSERT_FALSE(ev.empty());
        ASSERT_TRUE(ev[0].Opened);
        ASSERT_EQ(ev[0].Opened->Toolchains.size(), 2u);
        EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->Identity), identity(arm64)) << "the arm64 toolchain, not the x64 one";
        EXPECT_EQ(str(ev[0].Opened->Toolchains[0]->Triple), "aarch64-pc-windows-msvc");
        EXPECT_EQ(text(ev[0].Opened->Toolchains[1]->Identity), identity(x64));
        // A compile of lib@windows-arm64-msvc, of execution platform
        // windows/amd64, goes to the worker.
        ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = arm64, .os = "windows"}}).ok());
        sim.tick();
        EXPECT_EQ(sim.assigned("win").size(), 1u);
    }
}

TEST(SchedulerDIST001, S07_AJobNoWorkerCanRunFailsAfter60Seconds) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    ASSERT_TRUE(sim.open(ci, sim.openMsg(b, 0, {"windows-amd64-msvc"})).status.ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 'M', .os = "windows", .name = "lib cxx.compile a.o"}}).ok());
    sim.events(b);
    sim.tick(59s);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    EXPECT_TRUE(finished(sim.events(b)).empty());
    sim.tick(1s);
    auto ev = sim.events(b);
    // The toolchain no worker reported is unavailable...
    bool unavailable = false;
    for (const auto& e : ev) unavailable = unavailable || (e.Toolchain && e.Toolchain->Unavailable);
    EXPECT_TRUE(unavailable);
    // ...and the job fails, naming the platform and the toolchain.
    auto f = finished(ev);
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "lib cxx.compile a.o")) << err;
    EXPECT_TRUE(contains(err, "windows/amd64")) << err;
    EXPECT_TRUE(contains(err, "msvc")) << err;
}

TEST(SchedulerDIST001, S08_AJobOnAnotherWorkerWaitsForItsDependencysUpload) {
    Sim sim;
    // The compile runs on w1, which has 1 CPU; the link needs 2, so it can
    // only run on w2.
    sim.worker("w1", {Offered{}}, "linux", 1);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.worker("w2");
    ASSERT_TRUE(sim.submit(b, {{.id = 2, .deps = {1}, .cpus = 2}}).ok());
    sim.running("w1", b, 1);
    sim.commandSucceeded("w1", b, 1);
    sim.tick();
    EXPECT_TRUE(sim.assigned("w2").empty()) << "staged before w1's upload finished";
    EXPECT_EQ(sim.state(b, 1), pb::JobState::RUNNING);  // until the upload has finished (DIST-001)
    EXPECT_EQ(sim.state(b, 2), pb::JobState::PENDING);
    sim.result("w1", b, 1, pb::JobState::SUCCEEDED);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::SUCCEEDED);
    sim.tick();
    auto link = sim.assigned("w2");
    ASSERT_EQ(link.size(), 1u);
    EXPECT_TRUE(link[0].LocalDeps.empty());
}

TEST(SchedulerDIST001, S09_HigherPriorityBuildsGoFirstEqualOnesTakeTurns) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 1);
    const auto ciB = buildId('c'), dev1 = buildId('1'), dev2 = buildId('2');
    sim.open(dev1, 0);
    sim.open(dev2, 0, false, dev);
    sim.open(ciB, 5);
    for (const auto& b : {dev1, dev2, ciB}) {
        std::vector<JobSpec> jobs;
        for (std::uint64_t k = 1; k <= 3; ++k) jobs.push_back({.id = k});
        ASSERT_TRUE(sim.submit(b, jobs).ok());
    }
    std::vector<std::string> ran;
    for (int k = 0; k < 7; ++k) {
        sim.tick();
        auto a = sim.assigned("w1");
        ASSERT_EQ(a.size(), 1u);
        std::string b = text(a[0].Attempt->BuildId);
        ran.push_back(b == ciB ? "ci" : b == dev1 ? "dev1" : "dev2");
        sim.succeed("w1", b, a[0].Attempt->JobId);
    }
    EXPECT_EQ(ran, (std::vector<std::string>{"ci", "ci", "ci", "dev1", "dev2", "dev1", "dev2"}));
}

TEST(SchedulerDIST001, S10_ADeveloperCantRaiseThePriorityOfABuild) {
    Sim sim;
    auto r = sim.open(dev, sim.openMsg(buildId('1'), 3));
    EXPECT_EQ(r.status.code, Code::permission_denied);
    EXPECT_TRUE(contains(r.status.message, "3")) << r.status.message;
    EXPECT_TRUE(contains(r.status.message, "at most 0")) << r.status.message;
    EXPECT_FALSE(sim.s.HasBuild(buildId('1')));
    // A ci token may, up to 10; outside -10 to 10 is invalid.
    EXPECT_TRUE(sim.open(ci, sim.openMsg(buildId('2'), 10)).status.ok());
    EXPECT_EQ(sim.open(ci, sim.openMsg(buildId('3'), 11)).status.code, Code::invalid_argument);
    EXPECT_EQ(sim.open(dev, sim.openMsg(buildId('4'), -11)).status.code, Code::invalid_argument);
    // A worker token may not submit builds (SEC-001).
    EXPECT_EQ(sim.open(workerToken, sim.openMsg(buildId('5'))).status.code, Code::permission_denied);
}

TEST(SchedulerDIST001, S13_AToolchainNoWorkerReportsYetIsChosenOnceAWorkerRegisters) {
    Sim sim;
    sim.worker("w1");  // gcc only
    const auto b = buildId('1');
    ASSERT_TRUE(sim.open(ci, sim.openMsg(b, 0, {"linux-amd64-clang"})).status.ok());
    auto ev = sim.events(b);
    ASSERT_TRUE(ev[0].Opened);
    EXPECT_TRUE(ev[0].Opened->Toolchains[0]->Identity.empty());
    EXPECT_FALSE(ev[0].Opened->Toolchains[0]->Unavailable);
    sim.tick(20s);
    sim.worker("w2", {{"clang", "18.1.8", 'C'}});
    ev = sim.events(b);
    ASSERT_EQ(ev.size(), 1u);
    ASSERT_TRUE(ev[0].Toolchain);
    EXPECT_EQ(text(ev[0].Toolchain->Identity), identity('C'));
    // The client fingerprints its jobs with it; they run on that worker.
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 'C'}}).ok());
    sim.tick();
    EXPECT_EQ(sim.assigned("w2").size(), 1u);
    sim.tick(60s);
    for (const auto& e : sim.events(b)) EXPECT_FALSE(e.Toolchain && e.Toolchain->Unavailable);
}

TEST(SchedulerDIST001, S14_AJobThatDeclaresMoreMemoryThanAnyWorkerHasFailsAfter60Seconds) {
    Sim sim;
    sim.worker("w1");
    sim.worker("w2");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .memory = 64 * GiB}}).ok());
    sim.events(b);
    sim.tick(30s);
    EXPECT_TRUE(sim.assigned("w1").empty());
    sim.heartbeat("w1");
    sim.heartbeat("w2");
    sim.tick(29s);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    sim.tick(1s);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "linux/amd64")) << err;
    EXPECT_TRUE(contains(err, "gcc toolchain identity 4141414141414141")) << err;  // in hex
    EXPECT_TRUE(contains(err, "memory")) << err;
}

TEST(SchedulerDIST001, S15_AWorkerThatCantUploadReturnsTheJobToReady) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 1);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.running("w1", b, 1);
    sim.commandSucceeded("w1", b, 1);
    sim.events(b);
    sim.returned("w1", b, 1, "can't upload the artifact to the shared cache: connection refused");
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].JobState);
    EXPECT_EQ(ev[0].JobState->State, pb::JobState::READY);
    EXPECT_TRUE(contains(str(ev[0].JobState->Cause), "upload")) << str(ev[0].JobState->Cause);
    sim.tick();
    auto again = sim.assigned("w1");
    ASSERT_EQ(again.size(), 1u);
    EXPECT_EQ(again[0].Attempt->Attempt, 2u);
    EXPECT_TRUE(finished(sim.events(b)).empty());
}

TEST(SchedulerDIST001, S18_AClientWithAnotherFingerprintFormatVersionIsRefusedWhenItOpensTheBuild) {
    SchedulerConfig c;
    c.fingerprint_format_version = 2;
    c.jolt_version = "0.2.0";
    Sim sim(c);
    auto o = sim.openMsg(buildId('1'));
    o.FingerprintFormatVersion = 1;
    o.JoltVersion = "0.1.0";
    auto r = sim.open(ci, o);
    EXPECT_EQ(r.status.code, Code::failed_precondition);
    for (const char* part : {"version 2", "version 1", "0.2.0", "0.1.0"}) EXPECT_TRUE(contains(r.status.message, part)) << r.status.message;
    EXPECT_FALSE(sim.s.HasBuild(buildId('1')));
    EXPECT_TRUE(std::any_of(sim.logs.begin(), sim.logs.end(), [](const std::string& l) { return contains(l, "refused"); }));
}

TEST(SchedulerDIST001, AJobIsAssignedOnlyOnceItsInputsArePushed) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .inputs_ready = false}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    pb::ClientEvent e;
    e.InputsReady = gopp::make_ptr<pb::InputsReady>();
    e.InputsReady->JobIds = gopp::append(std::move(e.InputsReady->JobIds), std::uint64_t{1});
    ASSERT_TRUE(sim.client(b, e).ok());
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
}

TEST(SchedulerDIST001, AJobWhoseToolchainATaskProvidesGoesToAnyWorkerOfItsPlatform) {
    Sim sim;
    sim.worker("w1", {{"gcc", "13.2.0", 'B'}});
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 0}}).ok());
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
}

TEST(SchedulerDIST001, AJobSucceedsOnlyOnceItsArtifactIsUploaded) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::STAGING);
    sim.running("w1", b, 1);
    sim.commandSucceeded("w1", b, 1);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::RUNNING);
    sim.events(b);
    sim.result("w1", b, 1, pb::JobState::SUCCEEDED);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::SUCCEEDED);
    EXPECT_EQ(text(f[0].Fingerprint), std::string(32, 'F'));
    EXPECT_EQ(str(f[0].WorkerId), "w1");
}

// ---- DIST-001: the client takes the build's jobs that would wait (rules 25 to 37)

TEST(SchedulerDIST001, S31_TheClientRunsJobsThatTheBusyClusterWouldMakeWait) {
    Sim sim;
    sim.worker("w1");
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 8; ++k) jobs.push_back({.id = k});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    ASSERT_TRUE(sim.offer(b, 4).ok());
    sim.tick();
    // 4 at once, in the order they became ready, none of them on the worker.
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{1, 2, 3, 4}));
    EXPECT_TRUE(sim.assigned("w1").empty());
    EXPECT_EQ(sim.state(b, 1), pb::JobState::STAGING);
    EXPECT_FALSE(sim.s.AttemptOf(b, 1).has_value());
    EXPECT_EQ(sim.s.ClientAttemptOf(b, 1), 1u);
    // Nothing more while they run; the next as each one succeeds.
    sim.tick(1s);
    EXPECT_TRUE(clientAssigned(sim.events(b)).empty());
    sim.clientSucceeded(b, 1);
    sim.tick();
    auto ev = sim.events(b);
    EXPECT_EQ(clientAssigned(ev), (std::vector<std::uint64_t>{5}));
    // No JobFinished for an attempt the client ran (contracts/scheduler.proto ClientAssign).
    EXPECT_TRUE(finished(ev).empty());
    EXPECT_EQ(sim.state(b, 1), pb::JobState::SUCCEEDED);
    for (std::uint64_t k = 2; k <= 5; ++k) sim.clientSucceeded(b, k);
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{6, 7, 8}));
    for (std::uint64_t k = 6; k <= 8; ++k) sim.clientSucceeded(b, k);
    for (std::uint64_t k = 1; k <= 8; ++k) EXPECT_EQ(sim.state(b, k), pb::JobState::SUCCEEDED) << k;
    EXPECT_TRUE(sim.assigned("w1").empty());
}

TEST(SchedulerDIST001, S32_AFreeWorkerGetsAJobBeforeTheClient) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.offer(b, 4).ok());
    // Their inputs aren't pushed yet: the free worker still gets them
    // once they are, not the client.
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 8; ++k) jobs.push_back({.id = k, .inputs_ready = false});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    EXPECT_TRUE(clientAssigned(sim.events(b)).empty());
    pb::ClientEvent e;
    e.InputsReady = gopp::make_ptr<pb::InputsReady>();
    for (std::uint64_t k = 1; k <= 8; ++k) e.InputsReady->JobIds = gopp::append(std::move(e.InputsReady->JobIds), k);
    ASSERT_TRUE(sim.client(b, e).ok());
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 8u);
    EXPECT_TRUE(clientAssigned(sim.events(b)).empty());
}

TEST(SchedulerDIST001, AJobWhoseInputsArentPushedGoesToTheClientWhenNoWorkerIsFree) {
    Sim sim;
    sim.worker("w1");
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.offer(b, 4).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .inputs_ready = false}}).ok());
    sim.tick();
    // The client stages it from its own workspace (rule 29).
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{1}));
}

TEST(SchedulerDIST001, S33_TheClientIsAssignedNoMoreThanItOffers) {
    Sim sim;
    sim.worker("w1");
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 10; ++k) jobs.push_back({.id = k});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    // -j 2: it offers 2 CPUs.
    ASSERT_TRUE(sim.offer(b, 2).ok());
    sim.tick();
    auto ev = sim.events(b);
    EXPECT_EQ(clientAssigned(ev), (std::vector<std::uint64_t>{1, 2}));
    // An offer as of an event before those assignments counts them still;
    // one as of the last event, which takes them into account, says 0.
    std::uint64_t before = ev.front().Seq, last = ev.back().Seq;
    ASSERT_TRUE(sim.offer(b, 2, {'A'}, 16 * GiB, before).ok());
    sim.tick();
    EXPECT_TRUE(clientAssigned(sim.events(b)).empty());
    ASSERT_TRUE(sim.offer(b, 0, {'A'}, 16 * GiB, last).ok());
    sim.tick();
    EXPECT_TRUE(clientAssigned(sim.events(b)).empty());
    // A job that declares more CPUs than offered isn't assigned.
    sim.clientSucceeded(b, 1);
    sim.clientSucceeded(b, 2);
    ASSERT_TRUE(sim.submit(b, {{.id = 11, .cpus = 3}}).ok());
    ASSERT_TRUE(sim.offer(b, 2, {'A'}, 16 * GiB, last).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{3, 4}));
}

TEST(SchedulerDIST001, S34_AClientWhoseToolchainDiffersFromTheClustersTakesNoJobThatUsesIt) {
    Sim sim;
    sim.worker("w1", {{"gcc", "13.2.0", 'A'}});
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    // Its gcc is B, which isn't the chosen identity: an offer of B names
    // nothing the scheduler chose (rule 37).
    ASSERT_TRUE(sim.offer(b, 4, {'B'}).ok());
    // A compile, which needs A, and a job whose toolchain a task provides,
    // which needs only the platform (rule 27).
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2, .toolchain = 0}}).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{2}));
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    // It waits for the worker, without failing for want of one.
    sim.tick(30s);
    sim.heartbeat("w1");
    sim.tick(31s);
    sim.heartbeat("w1");
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
}

TEST(SchedulerDIST001, S41_TheClientsOwnToolchainIsNeverChosenForTheCluster) {
    SchedulerConfig c;
    c.worker_timeout = 600s;
    Sim sim(c);
    sim.worker("w1", {{"gcc", "13.2.0", 'A'}});
    const auto b = buildId('1');
    ASSERT_TRUE(sim.open(ci, sim.openMsg(b, 0, {"linux-amd64-clang"})).status.ok());
    auto ev = sim.events(b);
    ASSERT_TRUE(ev[0].Opened);
    EXPECT_TRUE(ev[0].Opened->Toolchains[0]->Identity.size() == 0);  // no worker reports clang
    // The client has a clang, C, which it can't make the build's choice.
    ASSERT_TRUE(sim.offer(b, 4, {'C'}).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 'C'}}).ok());
    sim.tick();
    EXPECT_TRUE(clientAssigned(sim.events(b)).empty());
    sim.tick(60s);
    ev = sim.events(b);
    auto f = finished(ev);
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    EXPECT_TRUE(contains(str(f[0].Error), "linux/amd64")) << str(f[0].Error);
    bool unavailable = false;
    for (const auto& e : ev) unavailable = unavailable || (e.Toolchain && e.Toolchain->Unavailable);
    EXPECT_TRUE(unavailable);
}

TEST(SchedulerDIST001, S37_AJobThatOnlyTheClientCanRunDoesntFailAfter60Seconds) {
    Sim sim;
    sim.worker("w1");  // 32 GiB
    const auto b = buildId('1');
    sim.open(b);
    // The client's 128 GiB, less its threshold.
    ASSERT_TRUE(sim.offer(b, 8, {'A'}, 115 * GiB).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .memory = 64 * GiB}, {.id = 2, .memory = 64 * GiB}}).ok());
    sim.tick();
    // One at a time: the second doesn't fit beside the first.
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{1}));
    EXPECT_TRUE(sim.assigned("w1").empty());
    sim.tick(30s);
    sim.heartbeat("w1");
    sim.tick(31s);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
    sim.clientSucceeded(b, 1);
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{2}));
    sim.clientSucceeded(b, 2);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::SUCCEEDED);
}

TEST(SchedulerDIST001, S14_AJobThatDeclaresMoreMemoryThanTheWorkersAndTheClientHaveFails) {
    Sim sim;
    sim.worker("w1");  // 32 GiB
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.offer(b, 8, {'A'}, 28 * GiB).ok());  // the client's 32 GiB, less its threshold
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .memory = 64 * GiB}}).ok());
    sim.tick(30s);
    sim.heartbeat("w1");
    sim.tick(30s);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    EXPECT_TRUE(contains(str(f[0].Error), "memory")) << str(f[0].Error);
}

TEST(SchedulerDIST001, S38_WithAReadOnlyTokenAJobThatReadsWhatTheClientRanStaysOnTheClient) {
    Sim sim;
    sim.worker("w1");
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.offer(b, 4).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2}}).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{1, 2}));
    // Only in the client's local cache.
    sim.clientSucceeded(b, 1, true, 'X');
    sim.clientSucceeded(b, 2, true, 'Y');
    // The worker is free again.
    for (std::uint64_t k = 1; k <= 8; ++k) sim.succeed("w1", buildId('9'), k);
    // The link job reads X: it goes to the client, not the worker. A job
    // that reads neither goes to the worker.
    auto link = sim.job({.id = 3, .name = "link"});
    auto dep = gopp::make_ptr<pb::DependencyArtifact>();
    dep->Producer = bytes(std::string(32, 'X'));
    dep->Tree = bytes(std::string(32, 'T'));
    link.Description->Execution->Dependencies = gopp::append(std::move(link.Description->Execution->Dependencies), dep);
    pb::ClientEvent e;
    e.Jobs = gopp::make_ptr<pb::SubmitJobs>();
    e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), gopp::make_ptr<pb::ClusterJob>(link));
    e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), gopp::make_ptr<pb::ClusterJob>(sim.job({.id = 4})));
    // And one that depends on 2 by deps.
    e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), gopp::make_ptr<pb::ClusterJob>(sim.job({.id = 5, .deps = {2}})));
    ASSERT_TRUE(sim.client(b, e).ok());
    ASSERT_TRUE(sim.offer(b, 1).ok());  // room for one at a time
    sim.tick();
    auto assigned = sim.assigned("w1");
    ASSERT_EQ(assigned.size(), 1u);
    EXPECT_EQ(assigned[0].Attempt->JobId, 4u);
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{3}));
    // Job 5 waits for the client, and doesn't fail after the wait.
    sim.tick(30s);
    sim.heartbeat("w1");
    sim.tick(31s);
    sim.heartbeat("w1");
    EXPECT_EQ(sim.state(b, 5), pb::JobState::READY);
    sim.clientSucceeded(b, 3);
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{5}));
    EXPECT_TRUE(sim.assigned("w1").empty());
}

TEST(SchedulerDIST001, AJobThatReadsWhatTheClientRanMayStartThereBeforeItsUpload) {
    Sim sim;
    sim.worker("w1");
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.offer(b, 4).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2, .deps = {1}}}).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{1}));
    // Its command succeeded; the upload continues (rule 30).
    pb::ClientEvent c;
    c.ClientCommandSucceeded = gopp::make_ptr<pb::ClientCommandSucceeded>();
    c.ClientCommandSucceeded->Attempt = sim.clientAttempt(b, 1);
    ASSERT_TRUE(sim.client(b, c).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{2}));
}

TEST(SchedulerDIST001, AJobThatFailsOnTheClientFailsTheBuild) {
    Sim sim;
    sim.worker("w1");
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.offer(b, 1).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2}}).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{1}));
    sim.clientFailed(b, 1, "job 1: the command exited with code 3");
    EXPECT_EQ(sim.state(b, 1), pb::JobState::FAILED);
    // The failure policy (ENGINE-003): the rest is cancelled.
    EXPECT_EQ(sim.state(b, 2), pb::JobState::CANCELLED);
}

TEST(SchedulerDIST001, AJobTheClientCantStageReturnsToReadyAndMayGoToAWorker) {
    Sim sim;
    sim.worker("w1");
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.offer(b, 1).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{1}));
    ASSERT_TRUE(sim.offer(b, 0).ok());
    sim.clientReturned(b, 1, "job 1: a dependency artifact can't be fetched");
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    // A free worker takes it.
    sim.succeed("w1", buildId('9'), 1);
    sim.tick();
    auto a = sim.assigned("w1");
    ASSERT_EQ(a.size(), 1u);
    EXPECT_EQ(a[0].Attempt->Attempt, 2u);
}

TEST(SchedulerDIST001, AStopDoesntCancelTheJobsOnTheClient) {
    Sim sim;
    sim.worker("w1");
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.offer(b, 1).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2}}).ok());
    sim.tick();
    sim.events(b);
    pb::ClientEvent stop;
    stop.Stop = gopp::make_ptr<pb::StopBuild>();
    stop.Stop->CancelRunning = true;
    ASSERT_TRUE(sim.client(b, stop).ok());
    EXPECT_EQ(sim.state(b, 1), pb::JobState::STAGING);  // the client stops it itself (ENGINE-003)
    EXPECT_EQ(sim.state(b, 2), pb::JobState::CANCELLED);
    sim.clientSucceeded(b, 1);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::SUCCEEDED);
}

TEST(SchedulerDIST001, AResubmitKeepsTheJobsTheClientIsRunning) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    // As after a scheduler restart (DIST-004): job 1 still runs on the
    // client, as attempt 2, and job 2 reads an artifact only it holds.
    auto j1 = sim.job({.id = 1});
    j1.OnClient = true;
    j1.ClientAttempt = 2;
    auto j2 = sim.job({.id = 2});
    j2.ClientOnly = true;
    pb::ClientEvent e;
    e.Jobs = gopp::make_ptr<pb::SubmitJobs>();
    e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), gopp::make_ptr<pb::ClusterJob>(j1));
    e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), gopp::make_ptr<pb::ClusterJob>(j2));
    ASSERT_TRUE(sim.client(b, e).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    EXPECT_EQ(sim.state(b, 1), pb::JobState::STAGING);
    EXPECT_EQ(sim.s.ClientAttemptOf(b, 1), 2u);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
    sim.clientSucceeded(b, 1);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::SUCCEEDED);
    ASSERT_TRUE(sim.offer(b, 1).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{2}));
}

// ---- DIST-002

TEST(SchedulerDIST002, S11_AWorkerWithAnotherFingerprintFormatVersionIsRefused) {
    SchedulerConfig c;
    c.fingerprint_format_version = 2;
    c.jolt_version = "0.2.0";
    Sim sim(c);
    auto r = sim.reg("w1");
    r.FingerprintFormatVersion = 1;
    auto out = sim.connectWorker(r);
    EXPECT_EQ(out.status.code, Code::failed_precondition);
    EXPECT_TRUE(contains(out.status.message, "version 1")) << out.status.message;
    EXPECT_TRUE(contains(out.status.message, "version 2")) << out.status.message;
    EXPECT_FALSE(sim.s.HasWorker("w1"));
    // Only worker tokens register workers (SEC-001).
    pb::WorkerEvent e;
    e.Register = gopp::make_ptr<pb::RegisterWorker>(sim.reg("w2"));
    EXPECT_EQ(sim.s.Connect(ci, e, sim.now).status.code, Code::permission_denied);
}

TEST(SchedulerDIST002, AWorkerThatReconnectsKeepsTheAttemptsItStillHas) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 2u);
    sim.running("w1", b, 1);
    sim.running("w1", b, 2);
    sim.s.WorkerGone("w1", sim.workerCalls.at("w1"), sim.now);
    sim.tick(20s);
    // It reconnects, listing only job 1: job 2 returns to ready.
    auto r = sim.reg("w1");
    r.InFlight = gopp::append(std::move(r.InFlight), sim.attemptOf(b, 1));
    auto out = sim.connectWorker(r);
    ASSERT_TRUE(out.status.ok());
    auto cmds = sim.commands("w1");
    ASSERT_FALSE(cmds.empty());
    ASSERT_TRUE(cmds[0].Registered);
    ASSERT_EQ(cmds[0].Registered->Current.size(), 1u);
    EXPECT_EQ(cmds[0].Registered->Current[0]->JobId, 1u);
    EXPECT_EQ(cmds[0].Registered->HeartbeatIntervalMs, 10000u);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::RUNNING);
    EXPECT_NE(sim.state(b, 2), pb::JobState::RUNNING);
    sim.result("w1", b, 1, pb::JobState::SUCCEEDED);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::SUCCEEDED);
}

TEST(SchedulerDIST002, S07_ADrainingWorkerTakesNoNewJobs) {
    Sim sim;
    sim.worker("w1");
    pb::WorkerEvent e;
    e.Draining = gopp::make_ptr<pb::Draining>();
    ASSERT_TRUE(sim.send("w1", e).ok());
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    pb::WorkerEvent d;
    d.Deregister = gopp::make_ptr<pb::Deregister>();
    ASSERT_TRUE(sim.send("w1", d).ok());
    EXPECT_FALSE(sim.s.HasWorker("w1"));
}

TEST(SchedulerDIST002, S06_AJobWhoseToolchainChangedOnItsWorkerGoesElsewhere) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 1);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.worker("w2");
    // w1 registers again with gcc's new identity, and returns the job.
    pb::WorkerEvent e;
    e.Register = gopp::make_ptr<pb::RegisterWorker>(sim.reg("w1", {{"gcc", "13.3.0", 'N'}}, "linux", 1));
    e.Register->InFlight = gopp::append(std::move(e.Register->InFlight), sim.attemptOf(b, 1));
    ASSERT_TRUE(sim.send("w1", e).ok());
    sim.returned("w1", b, 1, "the toolchain gcc changed on worker w1");
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    EXPECT_EQ(sim.assigned("w2").size(), 1u);
}

// ---- DIST-003

TEST(SchedulerDIST003, S09_ADependentOnTheSameWorkerStartsBeforeTheUploadFinishes) {
    Sim sim;
    sim.worker("w1");
    sim.worker("w2");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .cpus = 8}}).ok());  // the archive job
    sim.tick();
    auto a1 = sim.assigned("w1"), a2 = sim.assigned("w2");
    ASSERT_EQ(a1.size() + a2.size(), 1u);
    const std::string on = a1.empty() ? "w2" : "w1", other = a1.empty() ? "w1" : "w2";
    ASSERT_TRUE(sim.submit(b, {{.id = 2, .deps = {1}}}).ok());  // the link job
    sim.running(on, b, 1);
    sim.commandSucceeded(on, b, 1);
    sim.tick();
    auto link = sim.assigned(on);
    ASSERT_EQ(link.size(), 1u);
    EXPECT_EQ(link[0].Attempt->JobId, 2u);
    ASSERT_EQ(link[0].LocalDeps.size(), 1u);
    EXPECT_EQ(link[0].LocalDeps[0], 1u);  // staged with the local copy
    EXPECT_TRUE(sim.assigned(other).empty());
    EXPECT_EQ(sim.state(b, 1), pb::JobState::RUNNING);  // its upload continues
}

TEST(SchedulerDIST003, ADependentReadyOnlyOnALostWorkerWaitsAgain) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 1);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2, .deps = {1}, .cpus = 1}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.running("w1", b, 1);
    sim.commandSucceeded("w1", b, 1);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
    sim.tick(61s);  // w1 sent nothing for 60 s: lost
    EXPECT_FALSE(sim.s.HasWorker("w1"));
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::PENDING);
}

// ---- DIST-004

TEST(SchedulerDIST004, S05_AttachToABuildTheSchedulerDoesntKnowIsNotFoundAndTheClientResubmits) {
    Sim sim;
    auto r = sim.attach(ci, buildId('1'), 7);
    EXPECT_EQ(r.status.code, Code::not_found);
    // The resubmit: open with the same build id and the jobs that aren't final.
    sim.open(buildId('1'));
    EXPECT_TRUE(sim.submit(buildId('1'), {{.id = 41}, {.id = 42}}).ok());
    EXPECT_EQ(sim.state(buildId('1'), 41), pb::JobState::READY);
}

TEST(SchedulerDIST004, S06_ALateResultForABuildTheSchedulerDoesntKnowIsIgnored) {
    Sim sim;  // a scheduler that just restarted
    auto r = sim.reg("w1");
    auto stale = gopp::make_ptr<pb::AttemptId>();
    stale->BuildId = bytes(buildId('9'));
    stale->JobId = 3;
    stale->Attempt = 1;
    r.InFlight = gopp::append(std::move(r.InFlight), stale);
    ASSERT_TRUE(sim.connectWorker(r).status.ok());
    auto cmds = sim.commands("w1");
    ASSERT_TRUE(cmds[0].Registered);
    EXPECT_TRUE(cmds[0].Registered->Current.empty());
    pb::WorkerEvent e;
    e.Result = gopp::make_ptr<pb::AttemptResult>();
    e.Result->Attempt = stale;
    e.Result->State = pb::JobState::SUCCEEDED;
    EXPECT_TRUE(sim.send("w1", e).ok());
    EXPECT_FALSE(sim.s.HasBuild(buildId('9')));
}

TEST(SchedulerDIST004, S07_AClientThatReconnectsWithinTheRetentionGetsWhatItMissed) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2}, {.id = 3}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 3u);
    auto seen = sim.events(b);
    const std::uint64_t last = seen.back().Seq;
    sim.s.ClientGone(b, sim.buildCalls.at(b), sim.now);
    for (std::uint64_t k = 1; k <= 3; ++k) sim.succeed("w1", b, k);
    sim.tick(30s);
    auto r = sim.attach(ci, b, last);
    ASSERT_TRUE(r.status.ok()) << r.status.message;
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].Attached);
    EXPECT_EQ(finished(ev).size(), 3u);
    for (std::size_t k = 1; k < ev.size(); ++k) EXPECT_GT(ev[k].Seq, last);
    // The build continues.
    EXPECT_TRUE(sim.submit(b, {{.id = 4}}).ok());
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
}

TEST(SchedulerDIST004, S08_ABuildWhoseClientStaysAwayLongerThanTheRetentionIsStopped) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 2);
    const auto b = buildId('1');
    sim.open(b);
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 12; ++k) jobs.push_back({.id = k});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    auto a = sim.assigned("w1");
    ASSERT_EQ(a.size(), 2u);
    for (const auto& x : a) sim.running("w1", b, x.Attempt->JobId);
    sim.s.ClientGone(b, sim.buildCalls.at(b), sim.now);
    for (int k = 0; k < 6; ++k) {  // 180 s, with the worker's heartbeats
        sim.now += 29s;
        sim.heartbeat("w1");
        sim.tick();
    }
    sim.now += 5s;
    sim.heartbeat("w1");
    sim.tick();  // 179 s
    EXPECT_TRUE(sim.s.HasBuild(b));
    sim.tick(1s);
    EXPECT_FALSE(sim.s.HasBuild(b));
    // The running jobs aren't cancelled on their worker; they finish and publish.
    for (const auto& c : sim.commands("w1")) EXPECT_FALSE(c.Cancel);
    EXPECT_EQ(sim.attach(ci, b, 0).status.code, Code::not_found);
    EXPECT_TRUE(std::any_of(sim.logs.begin(), sim.logs.end(), [](const std::string& l) { return contains(l, "10 cancelled"); }));
}

TEST(SchedulerDIST004, S12_OnlyTheTokenThatOpenedABuildMayAttachToIt) {
    Sim sim;
    const auto b = buildId('1');
    sim.open(b);
    sim.s.ClientGone(b, sim.buildCalls.at(b), sim.now);
    auto r = sim.attach(dev, b, 0);
    EXPECT_EQ(r.status.code, Code::permission_denied);
    EXPECT_TRUE(contains(r.status.message, "opened by another token")) << r.status.message;
    EXPECT_TRUE(sim.s.HasBuild(b));
    EXPECT_TRUE(sim.attach(ci, b, 0).status.ok());
}

TEST(SchedulerDIST004, S14_WithVerboseTheLogHasALinePerJobStateChange) {
    Sim sim({}, true);
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "lib/compile-a"}}).ok());
    sim.tick();
    sim.succeed("w1", b, 1);
    for (const char* state : {"staging", "running", "succeeded"}) {
        EXPECT_TRUE(std::any_of(sim.logs.begin(), sim.logs.end(), [&](const std::string& l) {
            return contains(l, "lib/compile-a") && contains(l, state) && contains(l, "w1") && contains(l, "31313131");
        })) << state;
    }
}

TEST(SchedulerDIST004, AJobIdSubmittedTwiceIsAnInvalidArgument) {
    Sim sim;
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    EXPECT_EQ(sim.submit(b, {{.id = 1}}).code, Code::invalid_argument);
}

TEST(SchedulerDIST004, OpeningABuildTheSchedulerKeepsIsAlreadyExists) {
    Sim sim;
    sim.open(buildId('1'));
    EXPECT_EQ(sim.open(ci, sim.openMsg(buildId('1'))).status.code, Code::already_exists);
    pb::ClientEvent e;
    e.Ack = gopp::make_ptr<pb::Ack>();
    EXPECT_EQ(sim.s.Connect(ci, e, sim.now).status.code, Code::invalid_argument);  // neither open nor attach
}

TEST(SchedulerDIST004, AcknowledgedEventsAreNotReplayed) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    auto ev = sim.events(b);
    pb::ClientEvent ack;
    ack.Ack = gopp::make_ptr<pb::Ack>();
    ack.Ack->Seq = ev.back().Seq;
    ASSERT_TRUE(sim.client(b, ack).ok());
    sim.s.ClientGone(b, sim.buildCalls.at(b), sim.now);
    ASSERT_TRUE(sim.attach(ci, b, 0).status.ok());
    auto again = sim.events(b);
    ASSERT_EQ(again.size(), 1u);  // attached only
    EXPECT_TRUE(again[0].Attached);
    EXPECT_GE(again[0].Attached->LastClientSeq, 3u);
}

TEST(SchedulerDIST004, FinishForgetsTheBuild) {
    Sim sim;
    const auto b = buildId('1');
    sim.open(b);
    pb::ClientEvent e;
    e.Finish = gopp::make_ptr<pb::FinishBuild>();
    ASSERT_TRUE(sim.client(b, e).ok());
    EXPECT_FALSE(sim.s.HasBuild(b));
    EXPECT_TRUE(sim.s.ClientCallEnded(b, 1));
}

// ---- ENGINE-003

TEST(SchedulerENGINE003, S02_AJobWaitsUntilItsDependenciesHaveSucceeded) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2, .deps = {1}}}).ok());
    EXPECT_EQ(sim.state(b, 2), pb::JobState::PENDING);
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.running("w1", b, 1);
    sim.result("w1", b, 1, pb::JobState::SUCCEEDED);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
}

TEST(SchedulerENGINE003, S04_AJobThatReturnsToReadyA4thTimeFails) {
    Sim sim;
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "tool/compile"}}).ok());
    for (int k = 0; k < 4; ++k) {
        sim.worker("w1");
        sim.tick();
        ASSERT_EQ(sim.assigned("w1").size(), 1u) << k;
        sim.tick(60s);  // lost while staging
    }
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "tool/compile")) << err;
    EXPECT_TRUE(contains(err, "worker w1 was lost")) << err;
}

TEST(SchedulerENGINE003, S13_TheSchedulersConfigurationSetsTheLimit) {
    SchedulerConfig c;
    c.max_returns = 1;
    Sim sim(c);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "tool/compile"}}).ok());
    for (int k = 0; k < 2; ++k) {
        sim.worker("w1");
        sim.tick();
        ASSERT_EQ(sim.assigned("w1").size(), 1u);
        sim.tick(60s);
    }
    EXPECT_EQ(sim.state(b, 1), pb::JobState::FAILED);
}

TEST(SchedulerENGINE003, S03_AnInfrastructureFailureDuringStagingReturnsTheJobToReady) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.returned("w1", b, 1, "fetching lib/a.cpp failed: connection reset");
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.succeed("w1", b, 1);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::SUCCEEDED);
}

TEST(SchedulerENGINE003, S05_ALateResultFromALostWorkerIsIgnored) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 1);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.running("w1", b, 1);
    sim.worker("w2");
    sim.tick(30s);
    sim.heartbeat("w2");
    sim.tick(30s);  // w1 lost; job 1 goes to w2
    ASSERT_EQ(sim.assigned("w2").size(), 1u);
    sim.running("w2", b, 1);
    // w1 comes back and reports its old attempt as failed.
    sim.worker("w1", {Offered{}}, "linux", 1);
    pb::WorkerEvent e;
    e.Result = gopp::make_ptr<pb::AttemptResult>();
    e.Result->Attempt = gopp::make_ptr<pb::AttemptId>();
    e.Result->Attempt->BuildId = bytes(b);
    e.Result->Attempt->JobId = 1;
    e.Result->Attempt->Attempt = 1;
    e.Result->State = pb::JobState::FAILED;
    ASSERT_TRUE(sim.send("w1", e).ok());
    EXPECT_EQ(sim.state(b, 1), pb::JobState::RUNNING);
    EXPECT_EQ(sim.s.AttemptOf(b, 1), (std::pair<std::string, std::uint32_t>("w2", 2)));
}

TEST(SchedulerENGINE003, S06_ByDefaultAFailureStopsSchedulingAndLetsRunningJobsFinish) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 2);
    const auto b = buildId('1');
    sim.open(b);
    // 1 fails, 2 is running, 3 depends on 1, 4 is ready.
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2}, {.id = 3, .deps = {1}}, {.id = 4}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 2u);
    sim.running("w1", b, 1);
    sim.running("w1", b, 2);
    sim.result("w1", b, 1, pb::JobState::FAILED, 0, "the command exited with code 1");
    EXPECT_EQ(sim.state(b, 1), pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::RUNNING);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::CANCELLED);
    EXPECT_EQ(sim.state(b, 4), pb::JobState::CANCELLED);
    sim.commandSucceeded("w1", b, 2);
    sim.result("w1", b, 2, pb::JobState::SUCCEEDED);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::SUCCEEDED);
}

// Rule 8: a worker's failed result frees the worker's CPU and stops the
// build in one step, so the job that waited for that CPU is cancelled
// before it can be assigned there.
TEST(SchedulerENGINE003, Rule8_AFailedResultStopsTheBuildBeforeTheWorkersCpusAreAssignedAgain) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 1);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2}}).ok());
    sim.tick();
    auto first = sim.assigned("w1");
    ASSERT_EQ(first.size(), 1u);
    const std::uint64_t ran = sim.state(b, 1) == pb::JobState::READY ? 2 : 1;
    const std::uint64_t waiting = ran == 1 ? 2 : 1;
    ASSERT_EQ(sim.state(b, waiting), pb::JobState::READY);
    sim.running("w1", b, ran);
    sim.result("w1", b, ran, pb::JobState::FAILED, 0, "the command exited with code 1");
    EXPECT_EQ(sim.state(b, waiting), pb::JobState::CANCELLED);
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
}

TEST(SchedulerENGINE003, S07_JobsCreatedAfterAFailureAreAddedAsCancelled) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    sim.running("w1", b, 1);
    sim.result("w1", b, 1, pb::JobState::FAILED);
    sim.events(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 2}}).ok());
    EXPECT_EQ(sim.state(b, 2), pb::JobState::CANCELLED);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::CANCELLED);
}

TEST(SchedulerENGINE003, S08_WithKeepGoingJobsThatDontDependOnAFailureStillRun) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 1);
    const auto b = buildId('1');
    sim.open(b, 0, true);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2, .deps = {1}}, {.id = 3, .deps = {2}}, {.id = 4}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.running("w1", b, 1);
    sim.result("w1", b, 1, pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::CANCELLED);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::CANCELLED);
    EXPECT_EQ(sim.state(b, 4), pb::JobState::READY);
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
}

// A check job's failure fails nothing by itself (DSL-044 rule 7): the
// scheduler doesn't stop the build for it, as it does for another job's
// failure, and the client fails the evaluations that read its result.
TEST(SchedulerDSL044, Rule7_AFailedCheckJobDoesntStopTheBuildsOtherJobs) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 1);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .kind = "cxx.check", .failure_fails_nothing = true}, {.id = 2, .kind = "cxx.check", .failure_fails_nothing = true},
                               {.id = 3}})
                    .ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.running("w1", b, 1);
    sim.result("w1", b, 1, pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::READY);
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);  // the next job, on the CPU the failed one left
    // A job submitted after it isn't cancelled either (ENGINE-003 scenario S07).
    ASSERT_TRUE(sim.submit(b, {{.id = 4}}).ok());
    EXPECT_NE(sim.state(b, 4), pb::JobState::CANCELLED);
}

TEST(SchedulerENGINE003, S10_AnInterruptLetsRunningJobsFinishAndCancelsTheRest) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 2);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2}, {.id = 3}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 2u);
    sim.running("w1", b, 1);  // 2 is still staging
    pb::ClientEvent e;
    e.Stop = gopp::make_ptr<pb::StopBuild>();
    ASSERT_TRUE(sim.client(b, e).ok());
    EXPECT_EQ(sim.state(b, 1), pb::JobState::RUNNING);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::CANCELLED);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::CANCELLED);
    auto cmds = sim.commands("w1");
    ASSERT_EQ(cmds.size(), 1u);
    ASSERT_TRUE(cmds[0].Cancel);
    EXPECT_EQ(cmds[0].Cancel->Attempt->JobId, 2u);  // staging: cancelled on its worker
}

TEST(SchedulerENGINE003, S11_ASecondInterruptCancelsTheRunningJobs) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick();
    sim.assigned("w1");
    sim.running("w1", b, 1);
    pb::ClientEvent e;
    e.Stop = gopp::make_ptr<pb::StopBuild>();
    e.Stop->CancelRunning = true;
    ASSERT_TRUE(sim.client(b, e).ok());
    EXPECT_EQ(sim.state(b, 1), pb::JobState::CANCELLED);
    auto cmds = sim.commands("w1");
    ASSERT_EQ(cmds.size(), 1u);
    EXPECT_TRUE(cmds[0].Cancel);
    // Its result, if the worker sends one, is ignored.
    pb::WorkerEvent r;
    r.Result = gopp::make_ptr<pb::AttemptResult>();
    r.Result->Attempt = gopp::make_ptr<pb::AttemptId>();
    r.Result->Attempt->BuildId = bytes(b);
    r.Result->Attempt->JobId = 1;
    r.Result->Attempt->Attempt = 1;
    r.Result->State = pb::JobState::SUCCEEDED;
    ASSERT_TRUE(sim.send("w1", r).ok());
    EXPECT_EQ(sim.state(b, 1), pb::JobState::CANCELLED);
}

TEST(SchedulerENGINE003, TheTimeSpentReadyAndStagingIsMeasuredSeparately) {
    Sim sim;
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.tick(5s);  // ready, no worker yet
    sim.worker("w1");
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.now += 2s;
    sim.running("w1", b, 1);
    sim.commandSucceeded("w1", b, 1);
    sim.events(b);
    pb::WorkerEvent e;
    e.Result = gopp::make_ptr<pb::AttemptResult>();
    e.Result->Attempt = sim.attemptOf(b, 1);
    e.Result->State = pb::JobState::SUCCEEDED;
    e.Result->RunMs = 1234;
    ASSERT_TRUE(sim.send("w1", e).ok());
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].ReadyMs, 5000u);
    EXPECT_EQ(f[0].StagingMs, 2000u);
    EXPECT_EQ(f[0].RunMs, 1234u);
}

// What an http.put or github.release job published goes from the
// worker's AttemptResult.detail to the client's JobFinished.detail
// (PUBLISH-001 rules 4 and 6).
TEST(SchedulerPUBLISH001, TheDetailOfAResultIsRelayedToTheClient) {
    Sim sim;
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}}).ok());
    sim.worker("w1");
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.running("w1", b, 1);
    sim.events(b);
    pb::WorkerEvent e;
    e.Result = gopp::make_ptr<pb::AttemptResult>();
    e.Result->Attempt = sim.attemptOf(b, 1);
    e.Result->State = pb::JobState::SUCCEEDED;
    e.Result->Detail = "https://files.example/app/1.0/app-1.0.zip 201";
    ASSERT_TRUE(sim.send("w1", e).ok());
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].Detail, "https://files.example/app/1.0/app-1.0.zip 201");
}

// ---- DIST-005

namespace {

// A worker with Nix (RegisterWorker.has_nix) that roots store paths.
void nixWorker(Sim& sim, const std::string& id, std::vector<Offered> tcs = {Offered{}}, std::uint32_t cpus = 8, std::vector<std::string> paths = {}) {
    auto r = sim.reg(id, std::move(tcs), "linux", cpus);
    r.HasNix = true;
    for (const auto& p : paths) r.StorePaths = gopp::append(std::move(r.StorePaths), gopp::string(p));
    auto out = sim.connectWorker(std::move(r));
    ASSERT_TRUE(out.status.ok()) << out.status.message;
}

// Opens a build whose client runs in a Nix shell: its environment, with a
// closure of two store paths (OpenBuild.nix_environment).
void openWithNix(Sim& sim, const std::string& build, std::vector<std::string> configs = {"linux-amd64-gcc"}) {
    auto o = sim.openMsg(build, 0, std::move(configs));
    o.NixEnvironment = gopp::make_ptr<pb::NixEnvironment>();
    o.NixEnvironment->Identity = bytes(nixEnv);
    for (const char* name : {"9w3fk2-cmake-3.30.5", "a1b2c3-ninja-1.12.1"}) {
        auto p = gopp::make_ptr<pb::StorePath>();
        p->Name = name;
        p->NarSize = 50 << 20;
        o.NixEnvironment->Closure = gopp::append(std::move(o.NixEnvironment->Closure), p);
    }
    auto v = gopp::make_ptr<pb::EnvVar>();
    v->Name = "PATH";
    v->Value = "/nix/store/9w3fk2-cmake-3.30.5/bin";
    o.NixEnvironment->Variables = gopp::append(std::move(o.NixEnvironment->Variables), v);
    auto r = sim.open(ci, o);
    ASSERT_TRUE(r.status.ok()) << r.status.message;
}

void unavailable(Sim& sim, const std::string& w, const std::string& build, std::uint64_t job, const std::string& path) {
    pb::WorkerEvent e;
    e.EnvironmentUnavailable = gopp::make_ptr<pb::EnvironmentUnavailable>();
    e.EnvironmentUnavailable->Attempt = sim.attemptOf(build, job);
    e.EnvironmentUnavailable->Environment = bytes(nixEnv);
    e.EnvironmentUnavailable->StorePath = path;
    e.EnvironmentUnavailable->Error = "error: some substitutes failed";
    ASSERT_TRUE(sim.send(w, e).ok());
}

}  // namespace

TEST(SchedulerDIST005, S11_AWorkerWithoutNixGetsOnlyJobsThatDontNeedTheEnvironment) {
    Sim sim;
    nixWorker(sim, "w1", {Offered{}}, 2);
    sim.worker("w3", {Offered{}}, "linux", 8);  // without Nix
    const auto b = buildId('1');
    openWithNix(sim, b);
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 4; ++k) jobs.push_back({.id = k, .name = "proj " + std::to_string(k), .nix = true});
    for (std::uint64_t k = 5; k <= 8; ++k) jobs.push_back({.id = k, .name = "docs " + std::to_string(k)});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    for (const auto& a : sim.assigned("w3")) {
        EXPECT_FALSE(str(a.Description->Name).starts_with("proj")) << str(a.Description->Name) << " needs the environment";
        EXPECT_EQ(a.Description->NixEnvironment.size(), 0u);
    }
    auto onW1 = sim.assigned("w1");
    ASSERT_EQ(onW1.size(), 2u);  // its 2 CPUs
    for (const auto& a : onW1) EXPECT_TRUE(str(a.Description->Name).starts_with("proj")) << "the docs jobs went to w3";
    for (std::uint64_t k = 5; k <= 8; ++k) EXPECT_EQ(sim.state(b, k), pb::JobState::STAGING) << "docs " << k << " may go to w3";
}

TEST(SchedulerDIST005, S04_AJobWhoseEnvironmentNoWorkerCanPrepareFailsAfterTheNoWorkerWait) {
    Sim sim;
    sim.worker("w1");  // without Nix
    const auto b = buildId('1');
    openWithNix(sim, b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "proj cmake proj", .nix = true}}).ok());
    sim.events(b);
    sim.tick(59s);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    EXPECT_TRUE(sim.assigned("w1").empty());
    sim.tick(1s);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "proj cmake proj")) << err;
    EXPECT_TRUE(contains(err, "linux/amd64")) << err;
    EXPECT_TRUE(contains(err, "Nix environment")) << err;
    EXPECT_TRUE(contains(err, "has Nix")) << err;
}

TEST(SchedulerDIST005, S05_AWorkerThatCantRealiseAStorePathDoesntTakeTheJob) {
    SchedulerConfig c;
    c.max_returns = 0;  // a return that counted would fail the job
    Sim sim(c);
    nixWorker(sim, "w1", {Offered{}}, 1);
    nixWorker(sim, "w2", {Offered{}}, 1);
    const auto b = buildId('1');
    openWithNix(sim, b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "proj cmake proj", .nix = true}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);  // by worker id, as both lack the same
    unavailable(sim, "w1", b, 1, "9w3fk2-cmake-3.30.5");
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY) << "it doesn't count toward the limit on returns to ready";
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    ASSERT_EQ(sim.assigned("w2").size(), 1u);
    sim.running("w2", b, 1);
    // No other job that needs the environment goes to w1, even while w2 is
    // busy; jobs that don't need it still do.
    ASSERT_TRUE(sim.submit(b, {{.id = 2, .nix = true}, {.id = 3}}).ok());
    sim.tick();
    auto onW1 = sim.assigned("w1");
    ASSERT_EQ(onW1.size(), 1u);
    EXPECT_EQ(onW1[0].Attempt->JobId, 3u);
    sim.succeed("w1", b, 3);
    sim.tick(10s);
    EXPECT_TRUE(sim.assigned("w1").empty());
    // Once it registers again, it is tried again.
    auto r = sim.reg("w1", {Offered{}}, "linux", 1);
    r.HasNix = true;
    pb::WorkerEvent e;
    e.Register = gopp::make_ptr<pb::RegisterWorker>(r);
    ASSERT_TRUE(sim.send("w1", e).ok());
    sim.commands("w1");
    sim.tick();
    auto again = sim.assigned("w1");
    ASSERT_EQ(again.size(), 1u);
    EXPECT_EQ(again[0].Attempt->JobId, 2u);
}

TEST(SchedulerDIST005, S06_AStorePathNoWorkerCanRealiseFailsTheJobNamingIt) {
    Sim sim;
    nixWorker(sim, "w1");
    const auto b = buildId('1');
    openWithNix(sim, b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "proj cmake proj", .nix = true}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    unavailable(sim, "w1", b, 1, "9w3fk2-cmake-3.30.5");
    sim.events(b);
    sim.tick(59s);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    sim.tick(1s);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "proj cmake proj")) << err;
    EXPECT_TRUE(contains(err, "linux/amd64")) << err;
    EXPECT_TRUE(contains(err, "Nix environment")) << err;
    EXPECT_TRUE(contains(err, "/nix/store/9w3fk2-cmake-3.30.5")) << err;
}

TEST(SchedulerDIST005, TheEnvironmentIsSentWithAWorkersFirstJobThatNeedsItSinceItRegistered) {
    Sim sim;
    nixWorker(sim, "w1", {Offered{}}, 1);
    const auto b = buildId('1');
    openWithNix(sim, b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .nix = true}, {.id = 2, .nix = true}, {.id = 3, .nix = true}}).ok());
    sim.tick();
    auto first = sim.assigned("w1");
    ASSERT_EQ(first.size(), 1u);
    ASSERT_TRUE(first[0].NixEnvironment);
    EXPECT_EQ(text(first[0].NixEnvironment->Identity), nixEnv);
    EXPECT_EQ(first[0].NixEnvironment->Closure.size(), 2u);
    EXPECT_EQ(text(first[0].Description->NixEnvironment), nixEnv);
    sim.succeed("w1", b, first[0].Attempt->JobId);
    sim.tick();
    auto second = sim.assigned("w1");
    ASSERT_EQ(second.size(), 1u);
    EXPECT_FALSE(second[0].NixEnvironment) << "later ones carry only the identity";
    EXPECT_EQ(text(second[0].Description->NixEnvironment), nixEnv);
    sim.succeed("w1", b, second[0].Attempt->JobId);
    // After it registers again, it is sent again.
    auto r = sim.reg("w1", {Offered{}}, "linux", 1);
    r.HasNix = true;
    pb::WorkerEvent e;
    e.Register = gopp::make_ptr<pb::RegisterWorker>(r);
    ASSERT_TRUE(sim.send("w1", e).ok());
    sim.commands("w1");
    sim.tick();
    auto third = sim.assigned("w1");
    ASSERT_EQ(third.size(), 1u);
    EXPECT_TRUE(third[0].NixEnvironment);
}

TEST(SchedulerDIST005, S12_ANixToolchainsJobsGoToWorkersWithNixNotToWorkersThatReportTheToolchain) {
    Sim sim;
    nixWorker(sim, "w1", {});         // no toolchain at all
    sim.worker("w2", {{"gcc", "16.2.0", 'N'}});  // reports it, without Nix
    const auto b = buildId('1');
    openWithNix(sim, b, {});  // the client asks for no identity
    auto ev = sim.events(b);
    ASSERT_FALSE(ev.empty());
    ASSERT_TRUE(ev[0].Opened);
    EXPECT_EQ(ev[0].Opened->Toolchains.size(), 0u);
    // Its jobs carry the Nix toolchain's identity, which the client computed.
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 'N', .nix = true, .nix_toolchain = true}}).ok());
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
    EXPECT_TRUE(sim.assigned("w2").empty());
}

TEST(SchedulerDIST005, S14_AJobFlaggedWithTheNixToolchainIsPlacedByHasNixNotByOfferedToolchains) {
    Sim sim;
    nixWorker(sim, "w1", {{"gcc", "16.2.0", 'B'}});  // with Nix, no gcc of that identity
    sim.worker("w2", {{"gcc", "16.2.0", 'N'}});        // reports that identity, without Nix
    const auto b = buildId('1');
    openWithNix(sim, b, {});
    sim.events(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 'N', .nix = true, .nix_toolchain = true}}).ok());
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
    EXPECT_TRUE(sim.assigned("w2").empty());
}

TEST(SchedulerDIST005, AJobWithoutTheFlagNeedsAWorkerThatReportsItsIdentityEvenWithTheEnvironment) {
    Sim sim;
    nixWorker(sim, "w1", {});  // with Nix, no toolchain
    const auto b = buildId('1');
    openWithNix(sim, b, {});
    sim.events(b);
    // The scheduler didn't choose N and no worker reports it: no longer
    // inferred to be a Nix toolchain because the job needs the environment.
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 'N', .nix = true}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    nixWorker(sim, "w2", {{"gcc", "16.2.0", 'N'}});
    sim.tick();
    EXPECT_EQ(sim.assigned("w2").size(), 1u);
}

TEST(SchedulerDIST005, ANixToolchainWithoutANixEnvironmentIsRefused) {
    Sim sim;
    nixWorker(sim, "w1", {});
    const auto b = buildId('1');
    openWithNix(sim, b, {});
    sim.events(b);
    auto st = sim.submit(b, {{.id = 1, .toolchain = 'N', .nix_toolchain = true}});
    EXPECT_FALSE(st.ok());
    EXPECT_NE(st.message.find("nix_toolchain"), std::string::npos) << st.message;
}

TEST(SchedulerDIST005, AJobWithAToolchainTheSchedulerChoseStillNeedsAWorkerThatReportsIt) {
    Sim sim;
    nixWorker(sim, "w1", {{"gcc", "13.2.0", 'B'}});
    nixWorker(sim, "w2", {{"gcc", "13.2.0", 'A'}});
    nixWorker(sim, "w3", {{"gcc", "13.2.0", 'A'}});
    const auto b = buildId('1');
    openWithNix(sim, b);  // the scheduler chooses A, which most report
    sim.events(b);
    // A job that needs the environment only for a host program.
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 'A', .nix = true}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    EXPECT_EQ(sim.assigned("w2").size() + sim.assigned("w3").size(), 1u);
}

TEST(SchedulerDIST005, WorkersReportTheStorePathsTheyRootForPlacement) {
    Sim sim;
    nixWorker(sim, "w1", {Offered{}}, 8);
    nixWorker(sim, "w2", {Offered{}}, 8, {"9w3fk2-cmake-3.30.5", "a1b2c3-ninja-1.12.1"});
    const auto b = buildId('1');
    openWithNix(sim, b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .nix = true}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    EXPECT_EQ(sim.assigned("w2").size(), 1u) << "w2 holds the environment";
    // w2 evicts them and w1 roots them: the next job goes to w1.
    pb::WorkerEvent h1;
    h1.Heartbeat = gopp::make_ptr<pb::Heartbeat>();
    h1.Heartbeat->StorePathsAdded = gopp::append(gopp::slice<gopp::string>{}, gopp::string("9w3fk2-cmake-3.30.5"), gopp::string("a1b2c3-ninja-1.12.1"));
    ASSERT_TRUE(sim.send("w1", h1).ok());
    pb::WorkerEvent h2;
    h2.Heartbeat = gopp::make_ptr<pb::Heartbeat>();
    h2.Heartbeat->StorePathsRemoved = gopp::append(gopp::slice<gopp::string>{}, gopp::string("9w3fk2-cmake-3.30.5"), gopp::string("a1b2c3-ninja-1.12.1"));
    ASSERT_TRUE(sim.send("w2", h2).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 2, .nix = true}}).ok());
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
}

// ---------------------------------------------------------------- capabilities
// A job with caps.kvm, caps.device.<name> or caps.secret.<name> is assigned
// only to workers that offer them in RegisterWorker.caps (SANDBOX-005,
// SANDBOX-006, SANDBOX-007, DIST-002); network every worker has
// (SANDBOX-004).

namespace {

void offeringWorker(Sim& sim, const std::string& id, std::vector<std::string> caps) {
    auto r = sim.reg(id);
    for (const auto& c : caps) r.Caps = gopp::append(std::move(r.Caps), gopp::string(c));
    auto out = sim.connectWorker(std::move(r));
    ASSERT_TRUE(out.status.ok()) << out.status.message;
}

// Opens a build with one job of the capabilities, and returns which of the
// workers it was assigned to, if any.
std::vector<std::string> placedOn(Sim& sim, std::vector<std::string> caps, const std::vector<std::string>& workers) {
    const auto b = buildId('1');
    sim.open(b);
    EXPECT_TRUE(sim.submit(b, {{.id = 1, .name = "img.test job boot.txt", .caps = std::move(caps)}}).ok());
    sim.tick();
    std::vector<std::string> out;
    for (const auto& w : workers) {
        if (!sim.assigned(w).empty()) out.push_back(w);
    }
    return out;
}

}  // namespace

TEST(SchedulerSANDBOX005, S03_AJobWithCapsKvmIsAssignedToTheWorkerWithKvm) {
    for (int round = 0; round < 4; ++round) {
        Sim sim;
        // Registered in either order: placement doesn't decide it by chance.
        if (round % 2) {
            offeringWorker(sim, "w2", {});
            offeringWorker(sim, "w1", {"kvm"});
        } else {
            offeringWorker(sim, "w1", {"kvm"});
            offeringWorker(sim, "w2", {});
        }
        EXPECT_EQ(placedOn(sim, {"kvm"}, {"w1", "w2"}), std::vector<std::string>{"w1"});
    }
}

TEST(SchedulerSANDBOX010, S08_AJobWithCapsEmulationIsAssignedToTheWorkerThatOffersIt) {
    for (int round = 0; round < 4; ++round) {
        Sim sim;
        // Registered in either order: placement doesn't decide it by chance.
        if (round % 2) {
            offeringWorker(sim, "w1", {});
            offeringWorker(sim, "w2", {"emulation"});
        } else {
            offeringWorker(sim, "w2", {"emulation"});
            offeringWorker(sim, "w1", {});
        }
        EXPECT_EQ(placedOn(sim, {"emulation"}, {"w1", "w2"}), std::vector<std::string>{"w2"});
    }
}

TEST(SchedulerSANDBOX006, S04_AJobWithADeviceIsAssignedToTheWorkerThatDeclaresIt) {
    Sim sim;
    offeringWorker(sim, "w2", {"device.board2", "kvm"});
    offeringWorker(sim, "w1", {"device.board1"});
    EXPECT_EQ(placedOn(sim, {"device.board1"}, {"w1", "w2"}), std::vector<std::string>{"w1"});
}

TEST(SchedulerSANDBOX007, S05_AJobWithASecretIsAssignedToTheWorkerThatHasIt) {
    Sim sim;
    offeringWorker(sim, "w2", {"secret.other"});
    offeringWorker(sim, "w1", {"secret.signing_key"});
    EXPECT_EQ(placedOn(sim, {"network", "secret.signing_key"}, {"w1", "w2"}), std::vector<std::string>{"w1"});
}

TEST(SchedulerDOWNLOAD003, S09_AWorkerWithoutTheCredentialIsntGivenTheJob) {
    for (int round = 0; round < 4; ++round) {
        Sim sim;
        // Registered in either order: placement doesn't decide it by chance.
        if (round % 2) {
            offeringWorker(sim, "w1", {"credential.other.example.com", "secret.npm_token"});
            offeringWorker(sim, "w2", {"credential.npm.example.com", "secret.npm_token"});
        } else {
            offeringWorker(sim, "w2", {"credential.npm.example.com", "secret.npm_token"});
            offeringWorker(sim, "w1", {"credential.other.example.com", "secret.npm_token"});
        }
        const auto b = buildId('1');
        sim.open(b);
        ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "web@linux-amd64-gcc npm.packages", .kind = "npm.packages", .credential_hosts = {"npm.example.com"}}}).ok());
        sim.tick();
        EXPECT_TRUE(sim.assigned("w1").empty());
        EXPECT_FALSE(sim.assigned("w2").empty());
    }
}

TEST(SchedulerDOWNLOAD003, Rule7_AJobNoWorkerHasTheCredentialForFailsNamingTheJobAndTheHost) {
    Sim sim;
    offeringWorker(sim, "w1", {"credential.other.example.com"});
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "files@linux-amd64-gcc http a.tgz", .kind = "http", .credential_hosts = {"files.example.com"}}}).ok());
    sim.events(b);
    sim.tick(59s);
    EXPECT_TRUE(sim.assigned("w1").empty());
    sim.tick(1s);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "files@linux-amd64-gcc http a.tgz")) << err;
    EXPECT_TRUE(contains(err, "credential.files.example.com")) << err;
}

TEST(SchedulerSANDBOX004, NetworkNeedsNoOfferedCapability) {
    Sim sim;
    offeringWorker(sim, "w1", {});
    EXPECT_EQ(placedOn(sim, {"network"}, {"w1"}), std::vector<std::string>{"w1"});
}

TEST(SchedulerSANDBOX009, SandboxNeedsNoOfferedCapability) {
    Sim sim;
    offeringWorker(sim, "w1", {});
    EXPECT_EQ(placedOn(sim, {"network", "sandbox"}, {"w1"}), std::vector<std::string>{"w1"});
}

TEST(SchedulerSANDBOX006, AJobNeedsEveryOneOfItsCapabilities) {
    Sim sim;
    offeringWorker(sim, "w1", {"kvm"});
    offeringWorker(sim, "w2", {"device.board1"});
    offeringWorker(sim, "w3", {"device.board1", "kvm"});
    EXPECT_EQ(placedOn(sim, {"device.board1", "kvm"}, {"w1", "w2", "w3"}), std::vector<std::string>{"w3"});
}

TEST(SchedulerSANDBOX005, AJobNoWorkerOffersTheCapabilityForFailsAfterTheNoWorkerWaitNamingIt) {
    Sim sim;
    offeringWorker(sim, "w1", {"device.board1"});
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "img.test job boot.txt", .caps = {"kvm"}}}).ok());
    sim.events(b);
    sim.tick(59s);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    EXPECT_TRUE(sim.assigned("w1").empty());
    sim.tick(1s);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "img.test job boot.txt")) << err;
    EXPECT_TRUE(contains(err, "caps.kvm")) << err;
    EXPECT_TRUE(contains(err, "no registered worker offers caps.kvm")) << err;
}

TEST(SchedulerSANDBOX007, AWorkerThatRegistersWithTheSecretLaterGetsTheJob) {
    Sim sim;
    offeringWorker(sim, "w2", {});
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .caps = {"secret.signing_key"}}}).ok());
    sim.tick(30s);
    EXPECT_TRUE(sim.assigned("w2").empty());
    offeringWorker(sim, "w1", {"secret.signing_key"});
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
}

TEST(SchedulerDIST002, TheRegistrationLogNamesTheCapabilitiesOffered) {
    Sim sim;
    offeringWorker(sim, "w1", {"device.board1", "kvm", "secret.signing_key"});
    bool logged = false;
    for (const auto& l : sim.logs) logged = logged || (contains(l, "worker w1 registered") && contains(l, "capabilities device.board1, kvm, secret.signing_key"));
    EXPECT_TRUE(logged);
}

// A worker whose capabilities changed registers again on the same call
// with the new list: the job it is running stays assigned to it and
// finishes, and a job that needs the capability it lost isn't placed on it
// (DIST-002 rule 13, DIST-002-S14).
TEST(SchedulerDIST002, S14_AWorkerWhoseCapabilitiesChangeRegistersAgainAndKeepsItsRunningJob) {
    Sim sim;
    offeringWorker(sim, "w1", {"kvm", "secret.deploy"});
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .caps = {"secret.deploy"}}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.running("w1", b, 1);
    // It registers again with kvm only, listing the job it runs.
    pb::WorkerEvent e;
    e.Register = gopp::make_ptr<pb::RegisterWorker>(sim.reg("w1"));
    e.Register->Caps = gopp::append(std::move(e.Register->Caps), gopp::string("kvm"));
    e.Register->InFlight = gopp::append(std::move(e.Register->InFlight), sim.attemptOf(b, 1));
    ASSERT_TRUE(sim.send("w1", e).ok());
    bool logged = false;
    for (const auto& l : sim.logs) logged = logged || (contains(l, "worker w1 re-registered") && contains(l, "capabilities kvm") && !contains(l, "secret"));
    EXPECT_TRUE(logged);
    sim.tick();
    EXPECT_EQ(sim.state(b, 1), pb::JobState::RUNNING);
    // New jobs are placed by the new list.
    ASSERT_TRUE(sim.submit(b, {{.id = 2, .caps = {"secret.deploy"}}, {.id = 3, .caps = {"kvm"}}}).ok());
    sim.tick();
    auto a = sim.assigned("w1");
    ASSERT_EQ(a.size(), 1u);
    EXPECT_EQ(a[0].Attempt->JobId, 3u);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
    sim.succeed("w1", b, 1);
    EXPECT_EQ(sim.state(b, 1), pb::JobState::SUCCEEDED);
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
}

// A job in an image needs no toolchain the worker offers: it is placed by
// its execution platform only, as a Nix toolchain's job by has_nix
// (SANDBOX-008 rule 6, DIST-005).
TEST(SchedulerSANDBOX008, AJobInAnImageIsPlacedByItsExecutionPlatformOnly) {
    Sim sim;
    sim.worker("w1", {});                                    // no toolchain at all
    sim.worker("w2", {{"gcc", "16.2.0", 'A'}}, "windows");  // another platform
    const auto b = buildId('1');
    sim.open(b);
    sim.events(b);
    // Its toolchain identity is the image's, which no worker reports.
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .toolchain = 'R', .root = true}}).ok());
    sim.tick();
    EXPECT_EQ(sim.assigned("w1").size(), 1u);
    EXPECT_TRUE(sim.assigned("w2").empty());
    // Without the image, the same identity needs a worker that reports it.
    ASSERT_TRUE(sim.submit(b, {{.id = 2, .toolchain = 'R'}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
}

// ---- DOCKER-004: oci.run jobs go only to workers that run Dockerfile RUN
// steps (RegisterWorker.oci_run), of the step's platform or emulating it
// (RegisterWorker.emulated_platforms); with none, the job fails after the
// no-worker wait, naming it.

namespace {

void runWorker(Sim& sim, const std::string& id, bool ociRun, std::vector<std::string> emulated = {}) {
    auto r = sim.reg(id);
    r.OciRun = ociRun;
    for (const auto& p : emulated) r.EmulatedPlatforms = gopp::append(std::move(r.EmulatedPlatforms), gopp::string(p));
    auto out = sim.connectWorker(std::move(r));
    ASSERT_TRUE(out.status.ok()) << out.status.message;
}

}  // namespace

TEST(SchedulerDOCKER004, ARunStepGoesOnlyToAWorkerThatRunsThem) {
    Sim sim;
    runWorker(sim, "w1", false);
    runWorker(sim, "w2", true);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "app.image oci.run 0 line 2", .kind = "oci.run"}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    auto on2 = sim.assigned("w2");
    ASSERT_EQ(on2.size(), 1u);
    EXPECT_EQ(str(on2[0].Description->Name), "app.image oci.run 0 line 2");
}

TEST(SchedulerDOCKER004, AForeignPlatformsStepGoesToAWorkerThatEmulatesIt) {
    Sim sim;
    runWorker(sim, "w1", true);
    runWorker(sim, "w2", true, {"linux/arm64"});
    runWorker(sim, "w3", false, {"linux/arm64"});
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .arch = "arm64", .name = "app.image oci.run 0 line 2", .kind = "oci.run"}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    EXPECT_TRUE(sim.assigned("w3").empty());
    EXPECT_EQ(sim.assigned("w2").size(), 1u);
}

TEST(SchedulerDOCKER004, ARunStepNoWorkerCanRunFailsNamingIt) {
    Sim sim;
    runWorker(sim, "w1", false);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "app.image oci.run 0 line 2", .kind = "oci.run"}}).ok());
    sim.events(b);
    sim.tick(60s);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "app.image oci.run 0 line 2")) << err;
    EXPECT_TRUE(contains(err, "subordinate uid range")) << err;
}

// ---- DIST-008: what jolt cluster ls shows of the scheduler (rule 19)

// SEC-001 rule 10, DIST-008 S24: an inspect token may neither open nor
// attach to a build nor register a worker, and the refusal names the role.
TEST(SchedulerDIST008, S24_AnInspectTokenMayNotSubmitBuildsOrRegisterAWorker) {
    const Caller inspect{"t-ops", "inspect"};
    Sim sim;
    auto r = sim.open(inspect, sim.openMsg(buildId('1')));
    EXPECT_EQ(r.status.code, Code::permission_denied);
    EXPECT_TRUE(contains(r.status.message, "an inspect token may not submit builds")) << r.status.message;
    EXPECT_FALSE(sim.s.HasBuild(buildId('1')));
    sim.open(buildId('2'));
    auto a = sim.attach(inspect, buildId('2'), 0);
    EXPECT_EQ(a.status.code, Code::permission_denied);
    EXPECT_TRUE(contains(a.status.message, "inspect")) << a.status.message;
    pb::WorkerEvent e;
    e.Register = gopp::make_ptr<pb::RegisterWorker>(sim.reg("w1", {Offered{}}, "linux", 8, 32 * GiB));
    auto w = sim.s.Connect(inspect, e, sim.now);
    EXPECT_EQ(w.status.code, Code::permission_denied);
    EXPECT_TRUE(contains(w.status.message, "an inspect token may not register a worker")) << w.status.message;
    EXPECT_TRUE(sim.s.Workers().empty());
}

TEST(SchedulerDIST008, S20_EachWorkerHasItsTokenPlatformCpusRunningJobsAndConnectionAndEachClientItsOpenBuilds) {
    Sim sim;
    sim.worker("w1");
    const auto b = buildId('1');
    sim.open(b, 0, false, dev);
    ASSERT_TRUE(sim.submit(b, {{.id = 1}, {.id = 2}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 2u);
    sim.running("w1", b, 1);
    sim.running("w1", b, 2);
    sim.worker("w2", {Offered{}}, "linux", 4);
    sim.worker("w3");
    pb::WorkerEvent drain;
    drain.Draining = gopp::make_ptr<pb::Draining>();
    ASSERT_TRUE(sim.send("w3", drain).ok());
    sim.s.WorkerGone("w2", sim.workerCalls.at("w2"), sim.now);
    // A ci build whose client went away isn't a connected client's.
    const auto b2 = buildId('2');
    sim.open(b2);
    sim.s.ClientGone(b2, sim.buildCalls.at(b2), sim.now);

    auto workers = sim.s.Workers();
    ASSERT_EQ(workers.size(), 3u);
    EXPECT_EQ(workers[0].id, "w1");
    EXPECT_EQ(workers[0].token_id, "t-w");
    EXPECT_EQ(workers[0].os, "linux");
    EXPECT_EQ(workers[0].arch, "amd64");
    EXPECT_EQ(workers[0].cpus, 8u);
    EXPECT_EQ(workers[0].running, 2u);
    EXPECT_EQ(workers[0].state, Scheduler::WorkerSummary::State::connected);
    EXPECT_EQ(workers[1].cpus, 4u);
    EXPECT_EQ(workers[1].running, 0u);
    EXPECT_EQ(workers[1].state, Scheduler::WorkerSummary::State::disconnected);
    EXPECT_EQ(workers[2].state, Scheduler::WorkerSummary::State::draining);
    auto clients = sim.s.Clients();
    ASSERT_EQ(clients.size(), 1u);
    EXPECT_EQ(clients[0].token_id, "t-dev");
    EXPECT_EQ(clients[0].role, "developer");
    EXPECT_EQ(clients[0].builds, 1u);
}

// ---- CXX-010 rule 12: clang-tidy's identity is chosen as a toolchain's

// Among the workers that report the chosen toolchain identity, the
// clang-tidy identity most of them report; the B workers' clang-tidy R,
// smaller than S and reported as often, isn't considered, as they don't
// report A.
TEST(SchedulerCXX010, ClangTidyIsChosenAmongTheWorkersThatReportTheChosenToolchainIdentity) {
    Sim sim;
    sim.worker("a1", {{.id = 'A', .tidy = 'T'}});
    sim.worker("a2", {{.id = 'A', .tidy = 'S'}});
    sim.worker("a3", {{.id = 'A', .tidy = 'S'}});
    sim.worker("b1", {{.id = 'B', .tidy = 'R'}});
    sim.worker("b2", {{.id = 'B', .tidy = 'R'}});
    const auto b = buildId('1');
    sim.open(b);
    auto ev = sim.events(b);
    ASSERT_TRUE(ev[0].Opened);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->Identity), identity('A'));
    EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->ClangTidy), identity('S'));
}

TEST(SchedulerCXX010, OfEquallyManyClangTidyIdentitiesTheSmallestIsChosen) {
    Sim sim;
    sim.worker("w1", {{.id = 'A', .tidy = 'T'}});
    sim.worker("w2", {{.id = 'A', .tidy = 'S'}});
    sim.worker("w3", {{.id = 'A'}});
    const auto b = buildId('1');
    sim.open(b);
    auto ev = sim.events(b);
    ASSERT_TRUE(ev[0].Opened);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->ClangTidy), identity('S'));
}

// A go toolchain has no clang-tidy: nothing is chosen for it.
TEST(SchedulerCXX010, OnlyAGccOrClangToolchainGetsAClangTidy) {
    Sim sim;
    sim.worker("w1", {{.id = 'A', .tidy = 'T'}, {.kind = "go", .version = "1.23.4", .id = 'G', .tidy = 'U'}});
    const auto b = buildId('1');
    auto o = sim.openMsg(b);
    o.Toolchains = gopp::append(std::move(o.Toolchains), requestOf("go"));
    ASSERT_TRUE(sim.open(ci, o).status.ok());
    auto ev = sim.events(b);
    ASSERT_TRUE(ev[0].Opened);
    ASSERT_EQ(ev[0].Opened->Toolchains.size(), 2u);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->ClangTidy), identity('T'));
    EXPECT_TRUE(ev[0].Opened->Toolchains[1]->ClangTidy.empty());
}

// While no worker that reports the chosen toolchain reports a clang-tidy,
// none is chosen; once one registers, the client is told, with the
// toolchain's identity, and the choice holds.
TEST(SchedulerCXX010, AClangTidyIsChosenOnceAWorkerThatReportsOneRegisters) {
    Sim sim;
    sim.worker("w1", {{.id = 'A'}});
    const auto b = buildId('1');
    sim.open(b);
    auto ev = sim.events(b);
    ASSERT_TRUE(ev[0].Opened);
    EXPECT_EQ(text(ev[0].Opened->Toolchains[0]->Identity), identity('A'));
    EXPECT_TRUE(ev[0].Opened->Toolchains[0]->ClangTidy.empty());
    EXPECT_FALSE(ev[0].Opened->Toolchains[0]->Unavailable);
    sim.tick(20s);
    sim.worker("w2", {{.id = 'A', .tidy = 'T'}});
    ev = sim.events(b);
    ASSERT_EQ(ev.size(), 1u);
    ASSERT_TRUE(ev[0].Toolchain);
    EXPECT_EQ(ev[0].Toolchain->RequestIndex, 0u);
    EXPECT_EQ(text(ev[0].Toolchain->Identity), identity('A'));
    EXPECT_EQ(text(ev[0].Toolchain->ClangTidy), identity('T'));
    EXPECT_FALSE(ev[0].Toolchain->Unavailable);
    // More workers with another clang-tidy don't change it.
    sim.worker("w3", {{.id = 'A', .tidy = 'S'}});
    sim.worker("w4", {{.id = 'A', .tidy = 'S'}});
    EXPECT_TRUE(sim.events(b).empty());
}

// S17: the worker without a clang-tidy gets no cxx.tidy job; the compiles
// go to either worker.
TEST(SchedulerCXX010, S17_AWorkerWithoutAClangTidyGetsNoCxxTidyJob) {
    Sim sim;
    sim.worker("w1", {{.id = 'A', .tidy = 'T'}});
    sim.worker("w2", {{.id = 'A'}});
    const auto b = buildId('1');
    sim.open(b);
    std::vector<JobSpec> jobs;
    for (std::uint64_t k = 1; k <= 12; ++k) jobs.push_back({.id = k, .kind = "cxx.tidy", .tidy = 'T'});
    for (std::uint64_t k = 13; k <= 16; ++k) jobs.push_back({.id = k});
    ASSERT_TRUE(sim.submit(b, jobs).ok());
    sim.tick();
    auto w1 = sim.assigned("w1"), w2 = sim.assigned("w2");
    EXPECT_EQ(w1.size(), 8u);  // its 8 CPUs
    std::size_t compiles = 0;
    for (const auto& a : w1) EXPECT_EQ(str(a.Description->Influences->Kind), "cxx.tidy");
    for (const auto& a : w2) {
        EXPECT_EQ(str(a.Description->Influences->Kind), "cxx.compile") << a.Attempt->JobId;
        ++compiles;
    }
    EXPECT_EQ(compiles, 4u);
    for (std::uint64_t k = 9; k <= 12; ++k) EXPECT_EQ(sim.state(b, k), pb::JobState::READY) << k;
}

// A cxx.tidy job whose clang-tidy no worker reports waits as a job whose
// toolchain no worker reports, and fails after 60 s naming it.
TEST(SchedulerCXX010, ACxxTidyJobWhoseClangTidyNoWorkerReportsFailsAfter60Seconds) {
    Sim sim;
    sim.worker("w1", {{.id = 'A', .tidy = 'T'}});
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .name = "lib cxx.tidy a.cpp", .kind = "cxx.tidy", .tidy = 'X'}}).ok());
    sim.tick();
    EXPECT_TRUE(sim.assigned("w1").empty());
    sim.tick(30s);
    sim.heartbeat("w1");
    EXPECT_EQ(sim.state(b, 1), pb::JobState::READY);
    sim.tick(31s);
    auto f = finished(sim.events(b));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].State, pb::JobState::FAILED);
    const std::string err = str(f[0].Error);
    EXPECT_TRUE(contains(err, "lib cxx.tidy a.cpp")) << err;
    EXPECT_TRUE(contains(err, "linux/amd64")) << err;
    EXPECT_TRUE(contains(err, "clang-tidy")) << err;
}

// DIST-001 rule 27: the client takes a cxx.tidy job only if its own
// clang-tidy has the chosen identity (ClientOffer.clang_tidies); a
// clang-tidy identity the scheduler didn't choose counts for nothing.
TEST(SchedulerCXX010, TheClientTakesACxxTidyJobOnlyIfItsClangTidyHasTheChosenIdentity) {
    Sim sim;
    sim.worker("w1", {{.id = 'A', .tidy = 'T'}});
    busy(sim, "w1");
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.offer(b, 4, {'A'}, 16 * GiB, 0, {'U'}).ok());
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .kind = "cxx.tidy", .tidy = 'T'}, {.id = 2}}).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{2}));
    ASSERT_TRUE(sim.offer(b, 4, {'A'}, 16 * GiB, 0, {'T'}).ok());
    sim.tick();
    EXPECT_EQ(clientAssigned(sim.events(b)), (std::vector<std::uint64_t>{1}));
}

// ---- ENGINE-018 rule 11: the failure policy per task instance

namespace {

// A worker of one CPU running job 1 of the build b, of the task instance
// u, and the jobs of jobs submitted after it, waiting for the CPU.
void oneRunning(Sim& sim, const std::string& b, JobSpec first, std::vector<JobSpec> jobs, bool keepGoing = false) {
    sim.worker("w1", {Offered{}}, "linux", 1);
    sim.open(b, 0, keepGoing);
    ASSERT_TRUE(sim.submit(b, {first}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 1u);
    sim.running("w1", b, first.id);
    ASSERT_TRUE(sim.submit(b, jobs).ok());
}

}  // namespace

TEST(SchedulerENGINE018, Rule11_AFailedKeepGoingJobSparesTheKeepGoingAndAfterFailureJobsOfItsTaskInstance) {
    Sim sim;
    const auto b = buildId('1');
    oneRunning(sim, b, {.id = 1, .instance = "u", .keep_going = true},
               {{.id = 2, .instance = "u", .keep_going = true},
                {.id = 3, .instance = "v", .keep_going = true},
                {.id = 4, .instance = "u"},
                {.id = 5, .deps = {1, 2}, .instance = "u", .after_failure = true}});
    sim.result("w1", b, 1, pb::JobState::FAILED, 0, "shard 1 failed");
    EXPECT_EQ(sim.state(b, 1), pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);      // spared
    EXPECT_EQ(sim.state(b, 3), pb::JobState::CANCELLED);  // of another task instance
    EXPECT_EQ(sim.state(b, 4), pb::JobState::CANCELLED);  // without keep_going
    EXPECT_EQ(sim.state(b, 5), pb::JobState::PENDING);    // waits for 2 to end
    sim.tick();
    auto a = sim.assigned("w1");
    ASSERT_EQ(a.size(), 1u);
    EXPECT_EQ(a[0].Attempt->JobId, 2u);
    sim.running("w1", b, 2);
    sim.result("w1", b, 2, pb::JobState::FAILED, 0, "shard 2 failed");
    // Its producers have ended, both failed: it is assigned.
    EXPECT_EQ(sim.state(b, 5), pb::JobState::READY);
    sim.tick();
    a = sim.assigned("w1");
    ASSERT_EQ(a.size(), 1u);
    EXPECT_EQ(a[0].Attempt->JobId, 5u);
    sim.succeed("w1", b, 5);
    EXPECT_EQ(sim.state(b, 5), pb::JobState::SUCCEEDED);
}

TEST(SchedulerENGINE018, Rule11_AFailureWithoutKeepGoingSparesOnlyTheAfterFailureJobsOfItsTaskInstance) {
    Sim sim;
    const auto b = buildId('1');
    oneRunning(sim, b, {.id = 1, .instance = "u"},
               {{.id = 2, .instance = "u", .keep_going = true}, {.id = 3, .deps = {1}, .instance = "u", .after_failure = true}});
    sim.result("w1", b, 1, pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::CANCELLED);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::READY);
    sim.tick();
    auto a = sim.assigned("w1");
    ASSERT_EQ(a.size(), 1u);
    EXPECT_EQ(a[0].Attempt->JobId, 3u);
}

TEST(SchedulerENGINE018, Rule11_AnAfterFailureJobWaitsForItsDependenciesToEndWhateverTheirEnd) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 2);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .instance = "u", .keep_going = true},
                               {.id = 2, .instance = "u", .keep_going = true},
                               {.id = 3, .deps = {1, 2}, .instance = "u", .after_failure = true}})
                    .ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 2u);
    sim.running("w1", b, 1);
    sim.running("w1", b, 2);
    sim.succeed("w1", b, 2);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::PENDING);
    sim.result("w1", b, 1, pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::READY);
    // An after_failure job whose dependency was cancelled runs too.
    const auto c = buildId('2');
    sim.open(c);
    ASSERT_TRUE(sim.submit(c, {{.id = 1, .instance = "u", .keep_going = true}, {.id = 2, .deps = {1}, .instance = "u", .after_failure = true}}).ok());
    pb::ClientEvent stop;
    stop.Stop = gopp::make_ptr<pb::StopBuild>();
    ASSERT_TRUE(sim.client(c, stop).ok());
    // A stop of the client's (an interrupt) spares nothing.
    EXPECT_EQ(sim.state(c, 1), pb::JobState::CANCELLED);
    EXPECT_EQ(sim.state(c, 2), pb::JobState::CANCELLED);
}

TEST(SchedulerENGINE018, Rule11_ALaterFailureOfAnotherTaskInstanceStopsWhatWasSpared) {
    Sim sim;
    sim.worker("w1", {Offered{}}, "linux", 2);
    const auto b = buildId('1');
    sim.open(b);
    ASSERT_TRUE(sim.submit(b, {{.id = 1, .instance = "u", .keep_going = true}, {.id = 2, .instance = "v"}}).ok());
    sim.tick();
    ASSERT_EQ(sim.assigned("w1").size(), 2u);
    sim.running("w1", b, 1);
    sim.running("w1", b, 2);
    ASSERT_TRUE(sim.submit(b, {{.id = 3, .instance = "u", .keep_going = true}, {.id = 4, .deps = {1, 3}, .instance = "u", .after_failure = true}}).ok());
    sim.result("w1", b, 1, pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::RUNNING);  // running jobs finish (ENGINE-003 rule 8)
    EXPECT_EQ(sim.state(b, 3), pb::JobState::READY);
    EXPECT_EQ(sim.state(b, 4), pb::JobState::PENDING);
    sim.result("w1", b, 2, pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::CANCELLED);
    EXPECT_EQ(sim.state(b, 4), pb::JobState::CANCELLED);
}

TEST(SchedulerENGINE018, Rule11_JobsOfTheTaskInstanceSubmittedAfterTheFailureAreSparedOthersCancelled) {
    Sim sim;
    const auto b = buildId('1');
    oneRunning(sim, b, {.id = 1, .instance = "u", .keep_going = true}, {});
    sim.result("w1", b, 1, pb::JobState::FAILED);
    ASSERT_TRUE(sim.submit(b, {{.id = 2, .instance = "u", .after_failure = true},
                               {.id = 3, .instance = "u", .keep_going = true},
                               {.id = 4, .instance = "u"},
                               {.id = 5, .instance = "v", .after_failure = true}})
                    .ok());
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::READY);
    EXPECT_EQ(sim.state(b, 4), pb::JobState::CANCELLED);
    EXPECT_EQ(sim.state(b, 5), pb::JobState::CANCELLED);
    // The free worker takes one, and the client, which offers CPUs, the
    // other (DIST-001 rule 25).
    ASSERT_TRUE(sim.offer(b, 4).ok());
    sim.tick();
    auto onWorker = sim.assigned("w1");
    auto onClient = clientAssigned(sim.events(b));
    ASSERT_EQ(onWorker.size(), 1u);
    ASSERT_EQ(onClient.size(), 1u);
    EXPECT_EQ((std::set<std::uint64_t>{onWorker[0].Attempt->JobId, onClient[0]}), (std::set<std::uint64_t>{2, 3}));
}

TEST(SchedulerENGINE018, Rule11_WithKeepGoingAnAfterFailureJobRunsAfterItsDependencyFailed) {
    Sim sim;
    const auto b = buildId('1');
    oneRunning(sim, b, {.id = 1, .instance = "u"}, {{.id = 2, .deps = {1}, .instance = "u", .after_failure = true}, {.id = 3, .deps = {1}, .instance = "u"}},
               true);
    sim.result("w1", b, 1, pb::JobState::FAILED);
    EXPECT_EQ(sim.state(b, 2), pb::JobState::READY);
    EXPECT_EQ(sim.state(b, 3), pb::JobState::CANCELLED);
}
