// One jolt build: find the workspace, discover and parse its recipes, and
// instantiate the requested tasks and their dependencies (ENGINE-001,
// ENGINE-002, ENGINE-003).
#pragma once

#include "download/download.hpp"
#include "download/git.hpp"
#include "dsl/email.hpp"
#include "dsl/rules.hpp"
#include "ident/fingerprint.hpp"
#include "ident/msvc.hpp"
#include "engine/build.hpp"
#include "engine/build_mode.hpp"
#include "engine/terminal.hpp"
#include "sandbox/sandbox.hpp"
#include "util/clock.hpp"

#include <gopp/chan.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::engine {

// What a terminal's status line shows (ENGINE-006).
struct BuildStatus {
    std::size_t succeeded = 0;  // executed jobs that succeeded
    std::size_t cached = 0;     // lookups that hit
    std::size_t running = 0;
    std::size_t waiting = 0;    // pending, ready or staging
    std::size_t failed = 0;
    std::string longest;        // the job that has been running longest, if any
    double longest_seconds = 0;
    // The transfers of jobs that download or upload, in the order they
    // started, for the transfer lines (ENGINE-006 rule 26): none when the
    // build is --remote.
    std::vector<TransferStatus> transfers;
    // The output window (ENGINE-006 rule 29): the most recent lines the
    // running jobs wrote, at most 10, each "<job>: <text>", not cut to a
    // width; none unless SessionOptions::window, or with --mute.
    std::vector<std::string> window;
};

// The status line's text, cut to width columns.
std::string StatusText(const BuildStatus& s, std::size_t width);

// The line the first interrupt prints (ENGINE-006 rule 27), with running
// the jobs the build waits for: "interrupted: waiting for <n> running
// jobs; interrupt again to cancel them", or "interrupted" alone for none.
std::string InterruptedText(std::size_t running);

// What jolt build's command line asks of the email report (ENGINE-015 rule
// 4): --email-when=<when> replaces when, if given.
struct EmailRequest {
    std::optional<dsl::EmailWhen> when;
};

// The email report a build sends (ENGINE-015): client.conf's server, from,
// username and ca, and the recipients and when after jolt.workspace's,
// client.conf's and --email-when (rules 4 and 13); never with when =
// "never".
struct EmailPlan {
    std::string server;  // as written in client.conf
    dsl::MailServer mail_server;
    std::string from;
    std::vector<std::string> to, cc, bcc;
    std::optional<std::string> username;
    dsl::EmailWhen when = dsl::EmailWhen::always;
    std::optional<std::string> ca;  // client.conf's ca, absolute (SEC-001 rule 3)
};

// A requested task instance's report or coverage artifact as the build
// placed it in its output directory (ENGINE-004): the absolute paths of its
// files and directories.
struct PlacedArtifact {
    std::string instance;
    std::string artifact;  // report or coverage, or the session artifact junit (ENGINE-016)
    std::vector<std::string> paths;
};

// What the email report gives of a build that started (ENGINE-015 rules 8
// to 10), beyond the result's exit code, errors and failed jobs.
struct EmailData {
    EmailPlan plan;
    std::string workspace_root;
    BuildMode mode = BuildMode::local;
    std::vector<std::string> configs;  // of the requested task instances, sorted, each once
    std::size_t ran = 0;     // jobs that executed commands and ended, succeeded or failed
    std::size_t cached = 0;  // cache hits
    // The output of each failed job as it was shown (ENGINE-006 rule 7), by
    // the job's name.
    std::map<std::string, std::string> failed_output;
    std::vector<PlacedArtifact> placed;
    // The JUnit XML reports that the requested task instances' failed test
    // jobs wrote, by instance, in the order the jobs failed: a failed job's
    // report isn't placed (CXX-007 rule 7).
    struct FailedReport {
        std::string instance;
        std::string xml;
    };
    std::vector<FailedReport> failed_reports;
};

// The value sent on SessionOptions::interrupts that cancels the build at
// once (ENGINE-017 rule 5).
inline constexpr int CancelBuild = 2;

// A check that an evaluation for jolt lsp read (DSL-044 rule 11), and what
// is known of its answer.
struct CheckAnswer {
    // The check: its configuration and everything of its call. Two calls
    // with the same key are the same check job, as long as the toolchain
    // and the system libraries they name stay what they are.
    std::string key;
    std::string config;
    std::string call;  // as a line shows it: cc.has_header("sys/epoll.h")
    // Where the evaluation read it: a workspace path, or a builtin file.
    std::string file;
    int line = 0;
    int col = 0;
    enum class State {
        answered,  // result holds the answer
        failed,    // the check couldn't be performed: error says why (rule 6)
        missing,   // no answer: the local cache has none, and the job didn't run
    };
    State state = State::missing;
    std::string result;  // true, false, an int, little or big
    std::string error;
};

struct SessionOptions {
    std::string cwd;
    std::vector<std::string> requests;  // as on the command line: lib:debug=true@linux-amd64-gcc
    // jolt build -d <task>:<param>=<value>[,...]: each option as given, as
    // -d or --default with its argument, and the argument (DSL-004).
    std::vector<std::pair<std::string, std::string>> defaults;
    bool keep_going = false;
    bool force = false;  // jolt build --force: the requested task instances' jobs miss the cache (ENGINE-007)
    // jolt build --audit (true) and --no-audit (false): whether the
    // session's jobs are checked for sandbox violations (SANDBOX-011).
    // Unset, the workspace block's audit says, and without it they aren't.
    std::optional<bool> audit;
    std::string salt;    // jolt build --salt: in every job's fingerprint (ENGINE-008)
    // jolt build --probe-toolchains: discover every toolchain the build
    // uses again, ignoring the discoveries the local cache keeps (IDENT-003).
    bool probe_toolchains = false;
    // Keeps each task instance's evaluation in the local cache, and uses a
    // kept one while what it read is unchanged (ENGINE-020); evaluate:
    // jolt build --evaluate, which uses none and keeps the new ones.
    bool kept = false;
    bool evaluate = false;
    // What the search for an installed msvc reads of the machine (CXX-009),
    // instead of this one's: tests give fake trees.
    std::optional<ident::MsvcMachine> msvc_machine;
    // -v: 0 the default level, 1 verbose, 2 debug (ENGINE-006). The build's
    // jolt.log always has the debug level.
    int verbosity = 0;
    // Whether builds write .jolt/log (ENGINE-006); jolt inspect and list don't.
    bool logs = true;
    // The process exits once RunSession returns, as jolt build does: the
    // session writes what it keeps (the workspace index, the local cache's
    // records) as when it is destroyed, but its memory, and the result's
    // instances and jobs, aren't freed one allocation at a time; exiting
    // gives them back. The result has no instances or jobs then. InspectTask
    // leaves its session the same way.
    bool exits_after = false;
    // Called at least once per second while the build runs, at most 10
    // times, when a transfer line goes, and once at its end, for a
    // terminal's status line and transfer lines (ENGINE-006); one call at a
    // time; not called if empty.
    std::function<void(const BuildStatus&)> status;
    // Whether the status has the output window's lines (ENGINE-006 rule
    // 29): jolt build sets it when stdout is a terminal.
    bool window = false;
    // jolt build -m, --mute (ENGINE-006 rule 31): no output window, and a
    // succeeded job's line is printed without its output; jolt.log, the
    // job log files and the stored output are as without it.
    bool mute = false;
    // Whether a job silent for the running interval gets a "running <job>
    // (<time>)" line (ENGINE-006 rule 30): jolt build sets it when stdout
    // isn't a terminal.
    bool running_lines = false;
    // The interval of those lines: client.conf's running_interval, else 60
    // s, if unset; 0 turns them off. Tests set it.
    std::optional<std::chrono::milliseconds> running_interval;
    // How long staging a job takes before its stage line is printed at the
    // default level (ENGINE-006 rule 23): 1 s if unset; tests change it.
    std::optional<std::chrono::milliseconds> stage_after;
    // The user's interrupts of the build (ENGINE-003): each value received
    // is one, as jolt build relays SIGINT and SIGTERM; tests send their
    // own. The first stops scheduling, the second cancels the running jobs
    // too, and the build then exits with 130. CancelBuild is both at once,
    // without the first's line: jolt monitor's cancel of a build whose
    // inputs changed (ENGINE-017 rule 5). Never closed. None if unset.
    std::optional<gopp::chan<int>> interrupts;
    // Called before a recipe is parsed, with its workspace path; for tests.
    std::function<void(const std::string&)> before_parse;
    // Called before the workspace's walk lists a directory, with its
    // workspace path, empty for the workspace root; for tests.
    std::function<void(const std::string&)> before_discover;
    // Called before a task is resolved to its task instance, with the
    // task's name and the requiring task instance, empty for a build
    // request; for tests, which delay it.
    std::function<void(const std::string& task, const std::string& parent)> before_resolve;
    // Called before a lookup computes a declared job's fingerprint, with
    // the job's name; for tests, which delay it.
    std::function<void(const std::string&)> before_lookup;
    // Called when a job of a task instance's evaluation is declared with
    // what executing it needs, with the job's name: not for a job of a
    // task instance that uses its kept fingerprints, unless it is executed
    // after all (IDENT-005 rule 3); for tests, which count them.
    std::function<void(const std::string&)> declared;
    // Called when a task instance has failed and the jobs waiting for it
    // can see that, before its instantiate job returns, with the
    // instance's name; for tests, which delay it.
    std::function<void(const std::string&)> after_instance_failed;
    // Called before the client downloads what a remote job uploaded of
    // session artifacts (ENGINE-016 rule 5), with the job's name; for
    // tests, which restart the shared cache then (rule 6).
    std::function<void(const std::string&)> before_session_download;
    // Called when a job that executed on this machine has given back its
    // CPUs (ENGINE-005), with its name and whether the build had stopped
    // scheduling by then (ENGINE-003 rule 8); for tests.
    std::function<void(const std::string& job, bool stopped)> cpus_given_back;
    // Where ENGINE-006's lines and job output go; nowhere if empty. Called
    // from the build's fibers, one call at a time.
    std::function<void(const std::string&)> print;
    // Where the line of a job that executed commands goes (its newline
    // included), with its output after it, each part on the stream its
    // command wrote it to (ENGINE-006 rules 7, 8 and 28): one call, never
    // interleaved with another call of it or of print. To print, the
    // line and the output joined, if empty.
    std::function<void(const std::string& line, const std::vector<sandbox::OutputPart>& output)> print_job;
    // When jolt build started, which the build's total time counts from
    // (ENGINE-006); when RunSession is called if unset.
    std::optional<util::SteadyClock::time_point> started;
    // The local cache; its default location if empty (CACHE-001).
    std::string cache_dir;
    // Whether declared jobs are looked up and run; tests of evaluation turn
    // it off.
    bool run_jobs = true;
    // The CPU limit and where it is shared; the machine's and its default
    // place if unset (ENGINE-005).
    std::optional<int> cpus;
    std::string cpu_slots_dir;
    // The client's machine file (SANDBOX-006): its CPU limit, which cpus
    // overrides, its devices and its secrets directory (SANDBOX-007);
    // DefaultMachineFile if unset. Tests give their own, and where device
    // locks are shared and the KVM device's path (SANDBOX-005).
    std::optional<std::string> machine_file;
    // The user's client.conf (DSL-026), whose ca, cache and scheduler
    // replace jolt.workspace's; none is read if unset. jolt build and jolt
    // inspect give DefaultClientConfig(); tests give their own, never the
    // user's.
    std::optional<std::string> client_config;
    std::string device_locks_dir;
    std::optional<std::string> kvm_device;
    // What Dockerfile RUN steps need of the machine (DOCKER-004): the
    // subordinate id files, the binfmt_misc directory and the PATH
    // newuidmap and newgidmap are found on; the machine's if unset. Tests
    // give their own.
    std::optional<std::string> subuid_file, subgid_file, binfmt_dir, machine_path;
    // jolt build -j <n>: the build's jobs that execute commands on the
    // client's machine together take at most n CPUs, on top of the CPU
    // limit (ENGINE-005); only the CPU limit if unset. At least 1.
    std::optional<int> jobs;
    // jolt build --jobserver <path>: the external jobserver, a FIFO or a
    // character device, that the build's jobs take slots from and pass to
    // make inside them; without it, MAKEFLAGS's --jobserver-auth=fifo:<path>
    // of environment. Neither with -j (ENGINE-005).
    std::optional<std::string> jobserver;
    // Recipe texts that replace the files on disk, by workspace path: an
    // editor's unsaved contents (IDE-001).
    std::map<std::string, std::string> sources;
    // The answers jolt lsp has for the checks its diagnostics read, by
    // their keys (DSL-044 rule 11): CheckRecipe runs no job, and takes a
    // check's answer from here.
    std::shared_ptr<const std::map<std::string, CheckAnswer>> check_answers;
    // How http, oci.pull and oci.push jobs send their requests
    // (DOWNLOAD-001, DOCKER-002, DOCKER-003); tests give a transport that
    // trusts their server.
    download::Options http;
    // How git jobs run git (DOWNLOAD-002); tests give the environment that
    // trusts their server.
    git::Options git;
    // The value of GOPROXY that the client sets as the proxy of its
    // go.modules jobs (GO-003 rule 2); this process's environment's if
    // unset. Tests give their server's URL.
    std::optional<std::string> goproxy;
    // The value of npm_config_registry that the client sets as the
    // registry of its npm.packages jobs (NODE-001 rule 4); this process's
    // environment's if unset. Tests give their server's URL.
    std::optional<std::string> npm_registry;
    // The value of PIP_INDEX_URL that the client sets as the index of its
    // python.wheels jobs (PYTHON-001 rule 5); this process's environment's
    // if unset. Tests give their server's URL.
    std::optional<std::string> pip_index_url;
    // The value of CPAN_MIRROR that the client sets as the mirror of its
    // perl.fetch jobs (PERL-001 rule 5); this process's environment's if
    // unset. Tests give their server's URL.
    std::optional<std::string> cpan_mirror;
    // Where the shared cache's token comes from (SEC-001): JOLT_TOKEN's
    // value, if set, and the token file. From the environment if unset.
    struct TokenSource {
        std::optional<std::string> env;
        std::string file;
    };
    std::optional<TokenSource> token;
    // CACHE-002's timeout (10 s) and retry delay (30 s), and the renewal
    // interval of holds (30 s, domain/README.md); tests shorten them.
    std::optional<std::chrono::milliseconds> shared_timeout, shared_retry, shared_renew;
    // The build mode the command line selected (DIST-007), and the option
    // as given, as "-rr"; client.conf's mode, or local, if unset. In the
    // remote modes executing jobs run on the cluster of the scheduler
    // (DIST-001, ENGINE-005), with the build's priority (--priority, -10 to
    // 10); in remote-only the client takes none of them (DIST-001 rule 34);
    // local-only never connects to the shared cache.
    std::optional<BuildMode> mode;
    std::string mode_option;
    int priority = 0;
    // With --remote, the memory the client offers the cluster's jobs before
    // what they were assigned of it (DIST-001 rule 26): its available
    // memory above the memory threshold if unset; tests give their own.
    std::optional<std::uint64_t> offer_memory;
    // The waits between attempts to reach the scheduler (principles.md,
    // Resilience) and how long it may take to answer; tests shorten them.
    std::optional<std::vector<std::chrono::milliseconds>> remote_backoff;
    std::optional<std::chrono::milliseconds> remote_timeout;
    // How long a cxx.tidy job waits for the scheduler's choice of a
    // clang-tidy identity (CXX-010 rule 12); 60 s if unset. Tests shorten it.
    std::optional<std::chrono::milliseconds> remote_clang_tidy_wait;
    // Jolt's version, sent to the scheduler (DIST-001).
    std::string jolt_version = "0.0.0-dev";
    // The client's environment, whose PATH finds nix-instantiate, nix-shell
    // and nix-store, which run with it, when jolt.workspace names a Nix
    // shell (DIST-005), and whose MAKEFLAGS may name a jobserver
    // (ENGINE-005); this process's if unset. Tests give one.
    std::optional<std::vector<std::pair<std::string, std::string>>> environment;
    // With --remote and a Nix environment: of its store paths, by name,
    // those that a substituter of the client's Nix configuration offers
    // (DIST-005); asked of the substituters if unset. Tests give their own.
    std::function<std::set<std::string>(const std::vector<std::string>& names)> nix_substituted;
    // jolt compdb (IDE-002): instead of building the requests, write the
    // compilation database of their compiles, and of those of the task
    // instances they require, to this path: relative to cwd, as -o gives
    // it, or compile_commands.json at the workspace root if empty. A build
    // if unset.
    std::optional<std::string> compdb;
    // jolt build's email report (ENGINE-015): set by jolt build alone, and
    // not with --no-email. With client.conf's email block, the result has
    // its EmailData.
    std::optional<EmailRequest> email;
};

struct InstanceInfo {
    std::string name;                // lib:debug=false@linux-amd64-gcc
    std::string task;
    std::string config;
    std::vector<std::string> deps;   // names of the task instances it requires, in order
    // The jobs its rules declare (DSL-008), then those they created
    // (ADR-0004). Shared, until one is added, with what holds the jobs of
    // a task instance whose declarations are left for later (IDENT-005):
    // one copy of them, not two.
    dsl::CowVector<dsl::DeclaredJob> jobs;
    std::vector<std::string> env;        // environment variables passed into its jobs (DSL-003)
    std::vector<dsl::Value> header_sources;  // of its C/C++ rules, which jolt generate compdb indexes (CXX-012 rule 4)
    std::vector<std::string> fingerprints;  // of its jobs, in the order of jobs, once they ran or hit
};

struct SessionResult {
    // 0 succeeded, 1 failed, 2 an error before the build started, 130
    // interrupted (ENGINE-003).
    int exit_code = 0;
    // The build stopped for an error in the recipes, whatever its exit
    // code: in jolt.workspace or an included workspace's (DSL-011 rule 10,
    // DSL-022), a remote include that can't be fetched or unpacked or holds
    // no jolt.workspace (DSL-024), with exit code 2; a recipe, *.rules or
    // *.classes file that a job parsing or evaluating it failed on, with
    // exit code 1. Not an error of the command line, client.conf, the
    // local cache or the machine. jolt monitor keeps watching after one,
    // with the inputs of the last build whose evaluation succeeded
    // (ENGINE-017 rule 7).
    bool recipe_error = false;
    // Errors to show: the one that stopped the build from starting, or those
    // of the failed jobs, in the order the jobs were added.
    std::vector<std::string> errors;
    Report report;
    std::vector<JobInfo> jobs;
    std::vector<InstanceInfo> instances;  // sorted by name
    std::vector<std::string> notes;       // informational lines, such as the toolchain host chose
    // jolt compdb (IDE-002): the database's path and its number of
    // entries, once it has written it.
    std::string compdb_path;
    std::optional<std::size_t> compdb_entries;
    // The build's last line (ENGINE-006, ENGINE-003): "build succeeded in
    // <time>", "build failed in <time>: ..." or, if no job's command started,
    // "build failed: ..." or nothing; also the last line of its jolt.log.
    std::string summary;
    // The email report to send (ENGINE-015), for a build that started and
    // whose machine's client.conf has an email block.
    std::optional<EmailData> email;
};

SessionResult RunSession(const SessionOptions& opts);

// A build request from the command line (DSL-004, ENGINE-010):
// <task>[:<param>=<value>[,<param>=<value>...]][@<config>][:<output>].
struct Request {
    std::string text;
    std::string task;
    std::vector<dsl::Binding> bindings;  // as text, the quotes of a quoted value removed
    std::optional<std::string> config;
    std::optional<std::string> output;  // one job of the task instance, by its output (ENGINE-010), or a pattern (ENGINE-014)
};

// Whether a request's <output> is a glob pattern: it holds '*' or '?'
// (ENGINE-014 rule 1).
bool IsOutputPattern(std::string_view output);

// Whether a job's output, relative to its task instance's output directory
// with '/' (DSL-002 rule 10), matches a request's pattern as a whole:
// '*' is any number of characters but '/', '?' one character but '/', a
// path part '**' any number of directories (as the last part, any file
// below), and every other character itself (ENGINE-014 rule 2).
bool MatchesOutputPattern(std::string_view pattern, std::string_view output);

// Parses a build request, or says what is wrong with it, naming it. A value
// in single or double quotes holds "," ":" and "@"; an unquoted one ends at
// the first of them. The form with one colon per parameter is an error whose
// hint gives the form with commas.
std::variant<Request, std::string> ParseRequest(const std::string& s);

// What jolt inspect shows of one task (ENGINE-009).
struct Inspection {
    std::string task;
    std::string file;
    int line = 0;
    std::string doc;  // the comment lines directly above its task line

    struct Param {
        std::string name;
        std::string type;
        std::string doc;
        std::optional<dsl::Value> allowed;  // a list
        std::optional<dsl::IntRange> range;  // of an int param that declares one (DSL-043)
        std::optional<dsl::Value> default_value;
        std::optional<dsl::Value> value;    // as the request binds it
        bool is_default = false;
        std::string from_option;            // the -d option that gives its value, if one does (DSL-004)
    };
    std::vector<Param> params;
    std::vector<std::string> unbound;  // params without a default the request doesn't bind

    // The task instance, unless a param is unbound.
    bool has_instance = false;
    std::string instance;
    std::string config;
    std::string salt;
    std::string out_dir;  // its directory in .jolt/out (ENGINE-004)
    std::vector<std::pair<std::string, dsl::Value>> config_reads;
    struct Dep {
        std::string instance;
        bool private_ = false;
        std::string config;  // when it differs from the instance's
    };
    std::vector<Dep> deps;
    std::map<std::string, std::string> tools;  // name -> task instance
    std::map<std::string, std::vector<std::string>> syslibs;
    // Each check whose result its evaluation read (DSL-044 rule 10,
    // ENGINE-009 rule 17), in the order it first read them: the call with
    // the values of its arguments, and the result as a recipe writes it.
    struct Check {
        std::string call;    // cc.has_header("sys/epoll.h")
        std::string result;  // true, 8, "little"
    };
    std::vector<Check> checks;
    std::vector<std::string> rules;
    std::map<std::string, dsl::ArtifactFields> artifacts;
    std::map<std::string, dsl::ArtifactFields> session_artifacts;  // ENGINE-016 rule 8
    std::vector<dsl::RuleParams> rule_params;  // each rule's params, values and origins
    std::vector<dsl::PerFileValues> per_file;  // per-file values where they differ (DSL-012)

    // The scheduler, shared cache and ca the build uses, each with the file
    // that set it: the user's client.conf or jolt.workspace (DSL-026). Only
    // those that are set, in that order.
    struct ClusterSetting {
        std::string name;   // scheduler, cache or ca
        std::string value;  // a url, or the ca's path
        std::string file;   // the client.conf's path, or jolt.workspace
    };
    std::vector<ClusterSetting> cluster;

    struct Job {
        std::string kind;
        std::string name;
        std::vector<dsl::Value> inputs;
        std::vector<std::string> outputs;
        std::vector<dsl::Value> command;
        std::optional<std::string> fingerprint;
        std::vector<std::string> waits_for;  // compiles that must run first (IDENT-002)
        bool cached = false;
        std::optional<ident::JobInfluences> influences;
        std::optional<std::string> base;  // a compile's base fingerprint
        std::vector<ident::ReadHeader> include_record;
        std::map<std::string, std::string> producer_jobs;  // producer fingerprint (hex) -> job name
        // A job that a job of kind list created from its result in the
        // local cache: that list job's name; such jobs follow it (ENGINE-009
        // rule 16).
        std::optional<std::string> created_by;
        // A job of kind list whose result the local cache doesn't hold: the
        // jobs it creates are known only once it runs.
        bool creates_when_run = false;
        // When it runs (ENGINE-018 rule 10), shown when true.
        bool keep_going = false;
        bool after_failure = false;
    };
    std::vector<Job> jobs;
    // The outputs of the jobs the task instance declares, which a build
    // request may name (ENGINE-010), in the order of its jobs, at every
    // level; above the default level also those of the jobs created from a
    // creating job's artifact in the local cache (ENGINE-009 rule 16), for
    // shell completion (CLI-001 rule 9).
    std::vector<std::string> outputs;
};

struct ListResult {
    int exit_code = 0;
    std::vector<std::string> errors;
    std::vector<std::string> tasks;  // sorted by name
};

// jolt list (ENGINE-011): the name of every task in the workspace, from
// every recipe, without instantiating any task.
ListResult ListTasks(const SessionOptions& opts);

struct NugetLockResult {
    int exit_code = 0;
    std::vector<std::string> errors;
};

// jolt generate nuget.lock [<toolchain>...] (DOTNET-002): resolves the named dotnet
// toolchains of the workspace root's rules, or every one that sets
// packages, and writes their lock files; print gets each line of output.
NugetLockResult NugetLock(const SessionOptions& opts, const std::vector<std::string>& names, const std::function<void(const std::string&)>& print);

// jolt generate helm.lock [<dir>...] (K8S-005 rules 4 to 9): locks the
// dependencies of the charts in the named directories (relative to the
// working directory), or of every workspace chart a task of the workspace
// root's recipes renders with rule.helm.template; print gets each line of
// output. Exit code 1 for a chart that can't be locked, 2 for an error of
// the recipes or rules.
NugetLockResult HelmLock(const SessionOptions& opts, const std::vector<std::string>& dirs, const std::function<void(const std::string&)>& print);

// Whether a bare jolt builds the task named default (ENGINE-013): not outside
// a workspace, nor in one whose recipes parse and define no task named
// default, where it prints the help instead; otherwise it does, so that the
// build reports any errors. Like ListTasks, it changes nothing.
bool BareJoltBuilds(const SessionOptions& opts);

struct InspectResult {
    int exit_code = 0;
    std::vector<std::string> errors;
    std::optional<Inspection> inspection;
};

// How much of the task instance's jobs jolt inspect shows (ENGINE-009).
enum class InspectLevel {
    instance,  // no jobs, and no fingerprint computed
    jobs,      // each job's kind and name
    debug,     // also inputs, outputs, command, fingerprint, cache status and influences
};

// jolt inspect <request> (ENGINE-009): evaluates the request's task and what
// it requires, and, at the debug level, computes its jobs' fingerprints,
// without running any job or changing .jolt/out or the local cache.
// opts.requests is ignored.
InspectResult InspectTask(const SessionOptions& opts, const std::string& request, InspectLevel level);

// A rule, preset, host program or system library, as jolt inspect
// <kind>.<name> shows it (ENGINE-009).
struct Definition {
    std::string kind;       // rule, preset, host or syslib
    std::string name;
    bool builtin = false;
    std::string workspace;  // the included workspace's directory (DSL-022); "" for the root's
    std::string file;       // empty for a builtin one
    int line = 0;
    std::string doc;        // the # comment lines above it

    struct Param {  // a rule's
        std::string name;
        std::string type;                   // as written
        std::string allowed_text;           // as written, or empty
        std::string default_text;           // as written, or empty if it has none
        std::optional<dsl::Value> allowed;  // evaluated, if it can be without a task
        std::optional<dsl::IntRange> range;  // of an int param that declares one (DSL-043)
        std::optional<dsl::Value> default_value;
        bool has_default = false;
        bool per_file = false;
        std::string doc;
    };
    std::vector<Param> params;
    std::vector<std::string> provides;  // the names a rule provides (DSL-008)

    struct PresetValue {  // a preset's (DSL-020)
        std::string name;
        std::string op;  // = or +=
        std::string text;  // the value as written
        dsl::Value value;  // evaluated, or the text as a string if it can't be without a task
    };
    std::vector<PresetValue> values;
    std::vector<std::string> uses;  // the presets a preset uses
    std::vector<std::string> dirs;  // a host program's dirs, as written (DSL-015)
    std::vector<std::string> paths;  // a host program's path as written, one per switch case (DSL-046)
    std::vector<std::string> libs;  // a system library's (DSL-018)
    std::string pkgconfig;          // or its pkg-config module (PKGCONFIG-002)
};

struct DefinitionsResult {
    int exit_code = 0;
    std::vector<std::string> errors;
    std::vector<Definition> definitions;
};

// What a build does with a second definition of a task name, given whether
// each is of a remote include (DSL-024) or of the workspace root or a
// directory include of it (DSL-022): the first is kept, the second replaces
// it, or the two are an error.
enum class TaskClash { keep_first, use_second, error };
TaskClash ResolveTaskClash(bool first_remote, bool second_remote);

// Whether a jolt inspect request names a definition: rule.<name>,
// preset.<name>, host.<name> or syslib.<name> (ENGINE-009).
bool IsDefinitionRequest(const std::string& request);

// jolt inspect rule.|preset.|host.|syslib.<name> (ENGINE-009): every
// definition of the name, builtin, in the workspace root or in a workspace it
// includes (DSL-022), without evaluating any task; an error naming it, with
// exit code 2, if nothing defines it.
DefinitionsResult InspectDefinitions(const SessionOptions& opts, const std::string& request);

// What shell completion offers of a workspace's build requests (CLI-001):
// its tasks with their parameters, the configurations of the workspace
// root's jolt.workspace and the definitions jolt inspect shows, from every
// recipe parsed as jolt list parses them (ENGINE-011). No task instance is
// instantiated and no toolchain discovered.
struct CompletionData {
    int exit_code = 0;
    struct Param {
        std::string name;
        std::string type;  // as jolt inspect shows it: bool, list<string>
        bool is_bool = false;
        std::optional<std::string> default_text;  // its default, as jolt inspect shows it, if it has one
        std::optional<std::vector<std::string>> allowed;  // its allowed values as text, in the order declared, if it lists them
        std::string doc;
    };
    struct Task {
        std::string name;
        std::string doc;  // the comment lines above its task line (ENGINE-009 rule 2)
        std::vector<Param> params;
        bool params_error = false;  // its params can't be evaluated
    };
    std::vector<Task> tasks;  // sorted by name, as jolt list prints them: no abstract task
    struct Config {
        std::string name;
        std::string os, arch, toolchain;  // those it sets, or empty
    };
    std::vector<Config> configs;  // the workspace root's, sorted by name, and host
    struct Def {
        std::string name;  // rule.<name>, preset.<name>, host.<name> or syslib.<name>
        std::string doc;
    };
    std::vector<Def> definitions;  // builtin or of any workspace of the build, sorted, each once
};

CompletionData LoadCompletionData(const SessionOptions& opts);

// What jolt lsp completes, shows on hover and goes to (IDE-001).
struct SymbolParam {
    std::string name;
    std::string address;        // a rule's param: its task-scope address <family>.<name> (DSL-008)
    std::string type;           // as written: list<path>
    std::string allowed;        // as written, or empty; a range as 1..64 (DSL-043)
    std::string default_value;  // as written, or empty if it has none
    std::string doc;            // the # comment lines above it
    bool per_file = false;
};

// A task's assigned use, x = use rule.<rule> (DSL-008).
struct SymbolResult {
    std::string name;  // x
    std::string rule;  // its rule's name: gen.pp
};

struct Symbol {
    std::string name;
    std::string file;  // workspace path; a builtin rule's or preset's is its file's name, such as <builtin>/cxx.rules
    int line = 1;
    int col = 1;
    std::string doc;   // the # comment lines above it
    std::vector<SymbolParam> params;  // a task's, rule's or class's own
    std::vector<std::string> uses;    // a task's use lines: rule.cxx.library, class.x
    bool builtin = false;             // a builtin rule, in no workspace file
    std::vector<std::string> provides;  // a rule's provided names, by short name (DSL-008)
    std::vector<SymbolResult> results;  // a task's results, in the order of its use lines
    bool abstract_ = false;             // an abstract task, only a base (DSL-019)
    // A preset's statements as jolt fmt writes them, its use preset lines
    // and values (DSL-020, DSL-032).
    std::vector<std::string> statements;
};

struct Symbols {
    std::vector<Symbol> tasks, rules, classes, configs, hosts, syslibs;  // each sorted by name
    std::vector<Symbol> presets;  // the workspace's and the builtin ones (DSL-020, DSL-032), sorted by name
    // The override task <task> blocks (DSL-028): each as the task it
    // amends, at the override's location.
    std::vector<Symbol> overrides;
};

struct CheckResult {
    // Errors as file:line:col: message, or without a position; those of
    // every recipe the file's tasks depend on, not only its own.
    std::vector<std::string> errors;
    Symbols symbols;
    // The checks the evaluations read (DSL-044 rule 11), each once: those
    // that opts.check_answers answered, and, as missing, those it has no
    // answer for. A task instance that read a missing check, and those
    // that require it, have no errors in errors.
    std::vector<CheckAnswer> checks;
};

// The diagnostics of jolt lsp (IDE-001): parses every recipe, with
// opts.sources in place of the files on disk, and evaluates the tasks that
// the recipe at the workspace path file defines, with their defaults and the
// workspace's default configuration, as jolt build does. No job runs, no host
// program runs, and neither .jolt nor the local cache changes. A task with a
// param that has no default isn't evaluated. opts.requests is ignored.
CheckResult CheckRecipe(const SessionOptions& opts, const std::string& file);

// The answers of the checks that the tasks of the recipe at the workspace
// path file read (DSL-044 rule 11), evaluated as CheckRecipe evaluates
// them, for jolt lsp to run in the background. Each check job is looked up
// in the local cache; with run, one that isn't there runs on this machine,
// in the sandbox, and its artifact is added to the local cache. Nothing
// else runs: a check whose toolchain comes from a task (DSL-016) that the
// local cache doesn't have stays missing. Neither the shared cache nor a
// scheduler is asked, and .jolt doesn't change. Sending CancelBuild on
// opts.interrupts cancels it.
std::vector<CheckAnswer> RunRecipeChecks(const SessionOptions& opts, const std::string& file, bool run);

}  // namespace jolt::engine
