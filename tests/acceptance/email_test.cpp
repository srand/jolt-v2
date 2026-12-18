// The email report of jolt build (ENGINE-015, S01 to S23): real builds of
// a workspace whose jobs run the test program in sandboxes, the report
// composed and sent as jolt build does (cli::SendEmailReport) to an SMTP
// server inside the test program (acceptance/smtp_server.hpp), which
// presents Go's test certificate for *.example.com; the client trusts it
// through client.conf's ca. The mail server's host:port is dialled at the
// test server's address: no real mail server, no network.
#include "acceptance/mailcert.hpp"
#include "acceptance/smtp_server.hpp"
#include "cli/build.hpp"
#include "cli/main.hpp"
#include "engine/email_report.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/chan.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

extern char** environ;

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

// A string for a recipe: quotes, backslashes and newlines escaped.
std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (c == '\n') {
            out += "\\n";
            continue;
        }
        out += c;
    }
    return out + "\"";
}

// A received message: its headers, and its plain-text and HTML parts.
struct Mail {
    std::map<std::string, std::string> headers;
    std::string head;  // the header lines as received
    std::string text, html;
};

Mail parse(const std::string& data) {
    Mail m;
    auto end = data.find("\n\n");
    m.head = data.substr(0, end + 1);
    std::size_t pos = 0;
    while (pos < m.head.size()) {
        auto nl = m.head.find('\n', pos);
        std::string line = m.head.substr(pos, nl - pos);
        pos = nl + 1;
        auto colon = line.find(": ");
        if (colon != std::string::npos) m.headers[line.substr(0, colon)] = line.substr(colon + 2);
    }
    std::vector<std::string> parts;
    std::size_t at = end;
    const std::string marker = "Content-Transfer-Encoding: base64\n\n";
    while ((at = data.find(marker, at)) != std::string::npos) {
        at += marker.size();
        auto stop = data.find("--", at);
        std::string b64;
        for (char c : data.substr(at, stop - at)) {
            if (c != '\n' && c != '\r') b64 += c;
        }
        auto [b, err] = gopp::base64::StdEncoding.DecodeString(b64);
        parts.emplace_back(gopp::asStringView(b));
        at = stop;
    }
    if (parts.size() > 0) m.text = parts[0];
    if (parts.size() > 1) m.html = parts[1];
    return m;
}

const char* defaultConf = R"(ca = "mail-ca.pem"
email {
  server = "smtps://mail.example.com"
  from   = "ci@example.com"
  to     = ["team@example.com"]
}
)";

class EmailTest : public ::testing::Test {
protected:
    std::string base, ws, cache, config;
    std::string printed;
    gopp::sync::Mutex printedMu;
    std::vector<std::pair<std::string, std::string>> env;
    std::unique_ptr<SmtpServer> smtp = std::make_unique<SmtpServer>();
    std::vector<std::string> dialled;
    std::optional<std::string> unreachable;  // dialled instead of the server, if set
    std::string host;
    std::function<void(SessionOptions&)> tweak;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        jolt::testing::HelperOnPath();
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "email-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        config = Join(base, "config");
        MkdirAll(ws);
        workspace("");
        write("rules/hosts.rules", "host jolttest\n");
        appJob({"write", "${out}/out", "ok"});
        write("app/jolt.build", "task app {\n  use rule.app\n}\n");
        WriteFile(Join(config, "mail-ca.pem"), mailcert::localhostCert);
        conf(defaultConf);
        for (char** e = environ; *e; ++e) {
            std::string kv = *e;
            auto eq = kv.find('=');
            if (eq == std::string::npos || kv.starts_with("JOLT_SECRET_")) continue;
            env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        }
        auto [h, herr] = gopp::os::Hostname();
        host = herr ? std::string("localhost") : std::string(h.view());
        ASSERT_FALSE(smtp->Start().empty());
        gopp::os::Unsetenv("JOLT_SMTP_PASSWORD");
    }
    void TearDown() override {
        smtp->Close();
        gopp::os::Unsetenv("JOLT_SMTP_PASSWORD");
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // jolt.workspace, with extra in its workspace block.
    void workspace(const std::string& extra) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n" + extra +
                                    "}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    }
    void conf(const std::string& text) { WriteFile(confPath(), text); }
    std::string confPath() const { return Join(config, "client.conf"); }
    // rule.app: one job that runs the test program's command with args.
    void appJob(const std::vector<std::string>& args, const std::string& extra = "") {
        std::string run = "[\"${host.jolttest}\", \"__jolt-test\"";
        for (const auto& a : args) run += ", " + quoted(a);
        write("rules/app.rules", "rule app {\n  use host.jolttest\n" + extra + "  job {\n    outputs = [\"out\"]\n    run     = " + run +
                                     "]\n  }\n  export out { files = outputs(\"\") }\n}\n");
    }

    struct Result {
        SessionResult r;
        std::optional<std::string> warning;
    };

    Result build(std::vector<std::string> requests, std::optional<EmailRequest> email = EmailRequest{}, int verbosity = 0,
                 std::function<int(const BuildStatus&)> interrupt = {}) {
        printed.clear();
        SessionOptions o;
        o.stage_after = std::chrono::hours(1);
        o.cwd = ws;
        o.requests = requests;
        o.cache_dir = cache;
        o.machine_file = Join(base, "machine.conf");
        o.device_locks_dir = Join(base, "locks");
        o.cpu_slots_dir = Join(base, "cpus");
        o.environment = env;
        o.verbosity = verbosity;
        o.client_config = confPath();
        o.email = email;  // jolt build without --no-email
        o.print = [this](const std::string& s) {
            std::lock_guard g(printedMu);
            printed += s;
        };
        auto c = gopp::make_chan<int>(16);
        o.interrupts = c;
        if (interrupt) {
            o.status = [c, interrupt](const BuildStatus& s) {
                for (int n = interrupt(s); n > 0; --n) c.trySend(1);
            };
        }
        if (tweak) tweak(o);
        const auto started = std::chrono::system_clock::now();
        const auto t0 = std::chrono::steady_clock::now();
        Result res{RunSession(o), std::nullopt};
        if (res.r.email) {
            // As jolt build does once it has printed the build's last line.
            jolt::cli::BuildOptions bo;
            bo.requests = requests;
            bo.email_dial = [this](const std::string& addr) {
                dialled.push_back(addr);
                if (unreachable) return *unreachable;
                // smtps's default port: the server's TLS port.
                return addr.ends_with(":465") ? smtp->TLSAddr() : smtp->Addr();
            };
            res.warning = jolt::cli::SendEmailReport(bo, res.r, started, std::chrono::steady_clock::now() - t0);
        }
        return res;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s + r.summary;
    }
    // The one message the server received.
    std::optional<std::pair<SmtpServer::Session, Mail>> one() {
        auto ms = smtp->Messages();
        EXPECT_EQ(ms.size(), 1u);
        if (ms.size() != 1) return std::nullopt;
        return std::pair{ms[0], parse(ms[0].data)};
    }
    // An address nothing listens on.
    static std::string closedPort() {
        auto [ln, err] = gopp::net::Listen("tcp", "127.0.0.1:0");
        std::string a(ln->Addr()->String().view());
        ln->Close();
        return a;
    }
};

const std::string appJobName = "app@linux-amd64-gcc job out";

}  // namespace

TEST_F(EmailTest, ENGINE015_S01_AFailedBuildIsReportedWithTheFailedJobAndItsOutput) {
    std::string output;
    // 250 lines: 249 on stdout, then the last on stderr; the job writes no
    // output, so it fails.
    for (int i = 1; i <= 249; i++) output += std::format("app/parser.cpp:{}: error: line {}\n", i, i);
    output.pop_back();
    appJob({"say", "out:" + output, "err:app/parser.cpp:250: error: line 250"});
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_FALSE(warning) << *warning;
    auto m = one();
    ASSERT_TRUE(m);
    auto& [s, mail] = *m;
    // Over TLS to port 465, from ci@example.com to team@example.com.
    EXPECT_EQ(dialled, std::vector<std::string>{"mail.example.com:465"});
    EXPECT_TRUE(s.tls);
    EXPECT_TRUE(s.from.starts_with("MAIL FROM:<ci@example.com>")) << s.from;
    EXPECT_EQ(s.rcpt, std::vector<std::string>{"team@example.com"});
    EXPECT_EQ(mail.headers["Subject"], "Jolt build failed: app on " + host);
    EXPECT_EQ(mail.headers["From"], "ci@example.com");
    EXPECT_EQ(mail.headers["To"], "team@example.com");
    EXPECT_TRUE(mail.headers.contains("Date"));
    EXPECT_TRUE(mail.headers.contains("Message-ID"));
    EXPECT_TRUE(contains(mail.headers["Content-Type"], "multipart/alternative")) << mail.head;
    for (const std::string* body : {&mail.text, &mail.html}) {
        // The failed job, the build's error for it, and its last 100 lines.
        EXPECT_TRUE(contains(*body, appJobName)) << *body;
        ASSERT_FALSE(r.report.failed.empty());
        const std::string& error = r.report.failed[0].error;
        EXPECT_TRUE(contains(*body, body == &mail.html ? jolt::engine::EscapeHTML(error) : error)) << *body;
        EXPECT_TRUE(contains(*body, "150 earlier lines left out")) << *body;
        EXPECT_TRUE(contains(*body, "app/parser.cpp:151: error: line 151")) << *body;
        EXPECT_TRUE(contains(*body, "app/parser.cpp:250: error: line 250")) << *body;
        EXPECT_FALSE(contains(*body, "app/parser.cpp:150:")) << *body;
        // The counts, the mode and the duration.
        EXPECT_TRUE(contains(*body, "0 ran") || contains(*body, "1 ran")) << *body;
        EXPECT_TRUE(contains(*body, "1 failed")) << *body;
        EXPECT_TRUE(contains(*body, "local")) << *body;
        EXPECT_TRUE(contains(*body, "Duration")) << *body;
        EXPECT_TRUE(contains(*body, "linux-amd64-gcc")) << *body;
        EXPECT_TRUE(contains(*body, ws)) << *body;
        EXPECT_TRUE(contains(*body, "exit code 1")) << *body;
    }
}

TEST_F(EmailTest, ENGINE015_S02_ASuccessfulBuildIsReportedByDefault) {
    auto [r, warning] = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(warning) << *warning;
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->second.headers["Subject"], "Jolt build succeeded: app on " + host);
    EXPECT_TRUE(contains(m->second.text, "1 ran")) << m->second.text;
}

TEST_F(EmailTest, ENGINE015_S03_WithWhenFailureASuccessfulBuildSendsNothing) {
    conf(R"(ca = "mail-ca.pem"
email {
  server = "smtps://mail.example.com"
  from   = "ci@example.com"
  to     = ["team@example.com"]
  when   = "failure"
}
)");
    auto [r, warning] = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(warning);
    EXPECT_TRUE(smtp->Sessions().empty());
    EXPECT_TRUE(dialled.empty());
}

TEST_F(EmailTest, ENGINE015_S04_AnInterruptedBuildIsReportedAsInterrupted) {
    conf(R"(ca = "mail-ca.pem"
email {
  server = "smtps://mail.example.com"
  from   = "ci@example.com"
  to     = ["team@example.com"]
  when   = "failure"
}
)");
    appJob({"print-sleep", "started", "30"});
    // Two interrupts while the job runs: the second cancels it.
    auto [r, warning] = build({"app"}, EmailRequest{}, 0, [](const BuildStatus& s) { return s.longest == appJobName ? 2 : 0; });
    EXPECT_EQ(r.exit_code, 130) << errors(r);
    EXPECT_FALSE(warning) << *warning;
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->second.headers["Subject"], "Jolt build interrupted: app on " + host);
    EXPECT_TRUE(contains(m->second.text, "exit code 130")) << m->second.text;
}

TEST_F(EmailTest, ENGINE015_S05_JoltBuildHasNoOptionThatSetsRecipients) {
    for (const char* option : {"--email-to", "--email-cc", "--email-bcc"}) {
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main({"build", option, "dev@example.com", "app"}, ws, out, err);
        std::string e = err.String().str();
        EXPECT_EQ(code, 2) << e;
        EXPECT_TRUE(contains(e, "unknown flag: " + std::string(option))) << e;
        EXPECT_FALSE(Exists(Join(ws, ".jolt", "log"))) << option;
    }
    EXPECT_TRUE(smtp->Sessions().empty());
}

TEST_F(EmailTest, ENGINE015_S06_NoEmailSendsNoReport) {
    // jolt build --no-email gives the session no email request.
    auto [r, warning] = build({"app"}, std::nullopt);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(r.email);
    EXPECT_FALSE(warning);
    EXPECT_TRUE(smtp->Sessions().empty());
}

TEST_F(EmailTest, ENGINE015_S07_AMailServerAndNoRecipientStopsTheBuildBeforeItStarts) {
    conf("ca = \"mail-ca.pem\"\nemail {\n  server = \"smtps://mail.example.com\"\n  from = \"ci@example.com\"\n}\n");
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 2);
    std::string e = errors(r);
    EXPECT_TRUE(contains(e, confPath() + ":2:")) << e;
    EXPECT_TRUE(contains(e, "email block of client.conf and jolt.workspace")) << e;
    EXPECT_TRUE(contains(e, "no recipient")) << e;
    // Before the build starts.
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "log")));
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "out")));
    EXPECT_TRUE(smtp->Sessions().empty());
    // --no-email: no report, so no error.
    auto [r2, w2] = build({"app"}, std::nullopt);
    EXPECT_EQ(r2.exit_code, 0) << errors(r2);
}

TEST_F(EmailTest, ENGINE015_S08_FailedTestsAreListedFromTheJUnitReports) {
    workspace("");
    write("rules/system.rules", "syslib googletest { libs = [\"gtest\"] }\n");
    write("lib/jolt.build", R"(task lib.tests {
  use rule.cxx.executable
  requires    = [syslib.googletest]
  cxx.sources = ["tests.cpp"]
}
)");
    write("lib/tests.cpp", R"(#include <gtest/gtest.h>
TEST(Parser, Empty) {}
TEST(Parser, Nested) { EXPECT_TRUE(false); }
TEST(Lexer, Numbers) { EXPECT_EQ(1, 2); }
int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
)");
    write("tests/jolt.build", "task unittests {\n  requires = [lib.tests]\n  use rule.googletest.run\n}\n");
    auto [r, warning] = build({"unittests"});
    ASSERT_EQ(r.exit_code, 1) << errors(r) << printed;
    EXPECT_FALSE(warning) << *warning;
    auto m = one();
    ASSERT_TRUE(m);
    const std::string& t = m->second.text;
    auto section = t.find("Failed tests");
    ASSERT_NE(section, std::string::npos) << t;
    std::string tests = t.substr(section);
    EXPECT_TRUE(contains(tests, "unittests@linux-amd64-gcc")) << tests;
    EXPECT_TRUE(contains(tests, "Parser.Nested")) << tests;
    EXPECT_TRUE(contains(tests, "Lexer.Numbers")) << tests;
    EXPECT_FALSE(contains(tests, "Parser.Empty")) << tests;
    EXPECT_TRUE(contains(m->second.html, "Parser.Nested")) << m->second.html;
}

TEST_F(EmailTest, ENGINE015_S08_FailedTestsOfAPlacedReport) {
    // A report artifact whose job succeeded, as a cache hit places it.
    const std::string xml =
        "<?xml version=\"1.0\"?>\n<testsuites>\n<testsuite name=\"Parser\" tests=\"2\" failures=\"1\">\n"
        "<testcase name=\"Nested\"><failure message=\"x\"/></testcase>\n<testcase name=\"Empty\"/>\n</testsuite>\n</testsuites>\n";
    write("rules/junit.rules", "rule junit {\n  use host.jolttest\n  job {\n    outputs = [\"unittests.xml\"]\n    run     = [\"${host.jolttest}\", "
                               "\"__jolt-test\", \"write\", \"${out}/unittests.xml\", " +
                                   quoted(xml) + "]\n  }\n  export report { files = outputs(\".xml\") }\n}\n");
    write("tests/jolt.build", "task unittests {\n  use rule.junit\n}\n");
    for (int round = 0; round < 2; round++) {
        smtp->Close();
        smtp = std::make_unique<SmtpServer>();
        ASSERT_FALSE(smtp->Start().empty());
        auto [r, warning] = build({"unittests"});
        ASSERT_EQ(r.exit_code, 0) << errors(r);
        auto m = one();
        ASSERT_TRUE(m);
        EXPECT_TRUE(contains(m->second.text, "Parser.Nested")) << round << m->second.text;
        EXPECT_FALSE(contains(m->second.text, "Parser.Empty")) << m->second.text;
        if (round == 1) {
            EXPECT_TRUE(contains(m->second.text, "1 cache hits")) << m->second.text;
        }
    }
}

TEST_F(EmailTest, ENGINE015_S09_CoverageTotalsAreReported) {
    const std::string index =
        "<table class=\"cov\">\n<tr class=\"total\"><td>Total</td><td>812</td><td>1000</td><td class=\"pct medium\">81.2 %</td>"
        "<td class=\"meter\"></td><td>90</td><td>100</td><td class=\"pct high\">90.0 %</td><td class=\"meter\"></td>"
        "<td>300</td><td>500</td><td class=\"pct low\">60.0 %</td><td class=\"meter\"></td></tr>\n</table>\n";
    write("rules/cov.rules", "rule cov {\n  use host.jolttest\n  job {\n    outputs = [\"html/\"]\n    run     = [\"${host.jolttest}\", "
                             "\"__jolt-test\", \"tree\", \"${out}\", " +
                                 quoted("html/index.html=" + index) + "]\n  }\n  export coverage { html = outputs(\"html/\")[0] }\n}\n");
    write("coverage/jolt.build", "task coverage {\n  use rule.cov\n}\n");
    auto [r, warning] = build({"coverage@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_TRUE(contains(m->second.text, "coverage@linux-amd64-gcc: lines 812/1000 (81.2 %), functions 90/100 (90.0 %), branches 300/500 (60.0 %)"))
        << m->second.text;
    EXPECT_TRUE(contains(m->second.html, "812/1000 (81.2 %)")) << m->second.html;
    // A build that requests none has no coverage section.
    smtp->Close();
    smtp = std::make_unique<SmtpServer>();
    ASSERT_FALSE(smtp->Start().empty());
    auto [r2, w2] = build({"app"});
    ASSERT_EQ(r2.exit_code, 0) << errors(r2);
    auto m2 = one();
    ASSERT_TRUE(m2);
    EXPECT_FALSE(contains(m2->second.text, "\nCoverage\n")) << m2->second.text;
    EXPECT_FALSE(contains(m2->second.text, "lines 812/1000")) << m2->second.text;
}

TEST_F(EmailTest, ENGINE015_S10_AReportThatCantBeSentIsAWarningAndTheExitCodeIsTheBuilds) {
    unreachable = closedPort();
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(warning);
    EXPECT_TRUE(contains(*warning, "smtps://mail.example.com")) << *warning;
    EXPECT_TRUE(contains(*warning, "refused") || contains(*warning, "connect")) << *warning;
}

TEST_F(EmailTest, ENGINE015_S10_AnUntrustedCertificateIsAWarning) {
    conf("email {\n  server = \"smtps://mail.example.com\"\n  from = \"ci@example.com\"\n  to = [\"team@example.com\"]\n}\n");
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(warning);
    EXPECT_TRUE(contains(*warning, "smtps://mail.example.com")) << *warning;
    EXPECT_TRUE(smtp->Messages().empty());
}

TEST_F(EmailTest, ENGINE015_S10_AnExchangeLongerThanTheLimitIsAWarning) {
    // A server that never greets: the 30 s limit ends the exchange. The
    // test shortens nothing: it waits for the limit.
    smtp->Close();
    smtp = std::make_unique<SmtpServer>();
    smtp->silent = true;
    ASSERT_FALSE(smtp->Start().empty());
    auto t0 = std::chrono::steady_clock::now();
    auto [r, warning] = build({"app"});
    auto took = std::chrono::steady_clock::now() - t0;
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(warning);
    EXPECT_TRUE(contains(*warning, "longer than 30 s")) << *warning;
    EXPECT_LT(took, std::chrono::seconds(60));
}

TEST_F(EmailTest, ENGINE015_S11_PlainSmtpToARemoteHostMustUpgradeWithStarttls) {
    smtp->starttls = false;
    conf("ca = \"mail-ca.pem\"\nemail {\n  server = \"smtp://mail.example.com\"\n  from = \"ci@example.com\"\n  to = [\"team@example.com\"]\n}\n");
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(dialled, std::vector<std::string>{"mail.example.com:587"});
    EXPECT_TRUE(smtp->Messages().empty());
    ASSERT_TRUE(warning);
    EXPECT_TRUE(contains(*warning, "smtp://mail.example.com")) << *warning;
    EXPECT_TRUE(contains(*warning, "STARTTLS")) << *warning;
    // Nothing but the greeting was sent before giving up.
    for (const auto& s : smtp->Sessions()) {
        for (const auto& c : s.commands) EXPECT_TRUE(c.starts_with("EHLO")) << c;
    }
}

TEST_F(EmailTest, ENGINE015_S11_StarttlsIsUsedWhenOffered) {
    conf("ca = \"mail-ca.pem\"\nemail {\n  server = \"smtp://mail.example.com\"\n  from = \"ci@example.com\"\n  to = [\"team@example.com\"]\n}\n");
    auto [r, warning] = build({"app"});
    EXPECT_FALSE(warning) << *warning;
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_TRUE(m->first.tls);
    EXPECT_EQ(m->first.commands[1], "STARTTLS");
}

TEST_F(EmailTest, ENGINE015_S12_ALocalRelayMayBeReachedWithoutTls) {
    smtp->starttls = false;
    conf("email {\n  server = \"smtp://127.0.0.1:25\"\n  from = \"ci@example.com\"\n  to = [\"team@example.com\"]\n}\n");
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(warning) << *warning;
    EXPECT_EQ(dialled, std::vector<std::string>{"127.0.0.1:25"});
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_FALSE(m->first.tls);
    EXPECT_EQ(m->second.headers["Subject"], "Jolt build succeeded: app on " + host);
}

TEST_F(EmailTest, ENGINE015_S13_AuthenticationTakesThePasswordFromJoltSmtpPasswordOnly) {
    conf(R"(ca = "mail-ca.pem"
email {
  server   = "smtps://mail.example.com"
  from     = "ci@example.com"
  to       = ["team@example.com"]
  username = "ci"
}
)");
    // Without JOLT_SMTP_PASSWORD: nothing is sent.
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(smtp->Sessions().empty());
    ASSERT_TRUE(warning);
    EXPECT_TRUE(contains(*warning, "JOLT_SMTP_PASSWORD")) << *warning;
    // With it: AUTH PLAIN over TLS, and the password nowhere.
    const std::string password = "secret";
    gopp::os::Setenv("JOLT_SMTP_PASSWORD", password);
    auto [r2, w2] = build({"app"});
    EXPECT_EQ(r2.exit_code, 0) << errors(r2);
    EXPECT_FALSE(w2) << *w2;
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_TRUE(m->first.tls);
    EXPECT_EQ(m->first.auth_user, std::optional<std::string>("ci"));
    EXPECT_EQ(m->first.auth_pass, std::optional<std::string>(password));
    EXPECT_FALSE(contains(m->first.data, password)) << "not in the report";
    EXPECT_FALSE(contains(printed, password)) << printed;
    EXPECT_FALSE(contains(errors(r2), password));
    for (const auto& rel : WalkTree(Join(ws, ".jolt"))) {
        if (IsRegular(Join(ws, ".jolt", rel))) {
            EXPECT_FALSE(contains(ReadFile(Join(ws, ".jolt", rel)), password)) << rel;
        }
    }
    // A refused password is a warning; the exit code is the build's.
    gopp::os::Setenv("JOLT_SMTP_PASSWORD", "wrong");
    auto [r3, w3] = build({"app"});
    EXPECT_EQ(r3.exit_code, 0);
    ASSERT_TRUE(w3);
    EXPECT_TRUE(contains(*w3, "authentication refused")) << *w3;
    EXPECT_FALSE(contains(*w3, "wrong")) << *w3;
}

TEST_F(EmailTest, ENGINE015_S13_NoAuthenticationOverPlainSmtp) {
    smtp->starttls = false;
    gopp::os::Setenv("JOLT_SMTP_PASSWORD", "secret");
    conf("email {\n  server = \"smtp://127.0.0.1:25\"\n  from = \"ci@example.com\"\n  to = [\"team@example.com\"]\n  username = \"ci\"\n}\n");
    auto [r, warning] = build({"app"});
    ASSERT_TRUE(warning);
    EXPECT_TRUE(contains(*warning, "TLS")) << *warning;
    for (const auto& s : smtp->Sessions()) EXPECT_FALSE(s.auth_pass);
}

TEST_F(EmailTest, ENGINE015_S14_AnInvalidEmailSettingStopsTheBuildBeforeItStarts) {
    conf(R"(ca = "mail-ca.pem"
email {
  server = "smtps://mail.example.com"
  from   = "ci@example.com"
  when   = "sometimes"
  to     = ["team@example.com"]
}
)");
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 2);
    std::string e = errors(r);
    EXPECT_TRUE(contains(e, confPath() + ":5:")) << e;
    EXPECT_TRUE(contains(e, "\"sometimes\"")) << e;
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "log")));
    EXPECT_FALSE(r.email);
    EXPECT_TRUE(smtp->Sessions().empty());
}

TEST_F(EmailTest, ENGINE015_S15_ACommandThatIsntABuildSendsNothing) {
    // jolt generate compdb, jolt inspect and jolt clean through the command line, with
    // client.conf naming this server: none of them connects to it.
    conf("email {\n  server = \"smtp://127.0.0.1:" + smtp->Addr().substr(smtp->Addr().rfind(':') + 1) +
         "\"\n  from = \"ci@example.com\"\n  to = [\"team@example.com\"]\n}\n");
    auto [saved, old] = gopp::os::LookupEnv("XDG_CONFIG_HOME");
    // $XDG_CONFIG_HOME/jolt/client.conf.
    WriteFile(Join(base, "xdg", "jolt", "client.conf"), ReadFile(confPath()));
    gopp::os::Setenv("XDG_CONFIG_HOME", Join(base, "xdg"));
    for (const auto& args : std::vector<std::vector<std::string>>{{"generate", "compdb", "app"}, {"inspect", "app"}, {"list"}}) {
        gopp::bytes::Buffer out, err;
        jolt::cli::Main(args, ws, out, err);
    }
    if (old) gopp::os::Setenv("XDG_CONFIG_HOME", saved);
    else gopp::os::Unsetenv("XDG_CONFIG_HOME");
    EXPECT_TRUE(smtp->Sessions().empty());
}

TEST_F(EmailTest, ENGINE015_S16_SecretsStayMaskedInTheReport) {
    const std::string value = "deploy-s3cr3t";
    env.emplace_back("JOLT_SECRET_DEPLOY_KEY", value);
    // The job prints its environment, the secret's included, and fails: it
    // doesn't write its output.
    appJob({"env"}, "  use caps.secret.deploy_key\n");
    auto [r, warning] = build({"app"});
    ASSERT_EQ(r.exit_code, 1) << errors(r) << printed;
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_TRUE(contains(m->second.text, "JOLT_SECRET_DEPLOY_KEY=****")) << m->second.text;
    EXPECT_TRUE(contains(m->second.html, "JOLT_SECRET_DEPLOY_KEY=****")) << m->second.html;
    EXPECT_FALSE(contains(m->first.data, value));
    EXPECT_FALSE(contains(m->second.text, value));
    EXPECT_FALSE(contains(m->second.html, value));
}

TEST_F(EmailTest, ENGINE015_S17_BccRecipientsGetTheReportWithoutAppearingInIt) {
    conf(R"(ca = "mail-ca.pem"
email {
  server = "smtps://mail.example.com"
  from   = "ci@example.com"
  to     = ["team@example.com"]
  bcc    = ["audit@example.com"]
}
)");
    auto [r, warning] = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->first.rcpt, (std::vector<std::string>{"team@example.com", "audit@example.com"}));
    EXPECT_EQ(m->second.headers["To"], "team@example.com");
    EXPECT_FALSE(contains(m->first.data, "audit@example.com")) << m->second.head;
}

TEST_F(EmailTest, ENGINE015_S18_BccAloneIsEnough) {
    conf("ca = \"mail-ca.pem\"\nemail {\n  server = \"smtps://mail.example.com\"\n  from = \"ci@example.com\"\n  bcc = [\"audit@example.com\"]\n}\n");
    auto [r, warning] = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->first.rcpt, std::vector<std::string>{"audit@example.com"});
    EXPECT_EQ(m->second.headers["To"], "undisclosed-recipients:;");
    EXPECT_FALSE(m->second.headers.contains("Cc"));
    EXPECT_FALSE(contains(m->first.data, "audit@example.com"));
}

TEST_F(EmailTest, ENGINE015_S19_CcRecipientsGetTheReportAndAreNamedInItsCcHeader) {
    conf(R"(ca = "mail-ca.pem"
email {
  server = "smtps://mail.example.com"
  from   = "ci@example.com"
  to     = ["team@example.com"]
  cc     = ["lead@example.com"]
}
)");
    auto [r, warning] = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->first.rcpt, (std::vector<std::string>{"team@example.com", "lead@example.com"}));
    EXPECT_EQ(m->second.headers["To"], "team@example.com");
    EXPECT_EQ(m->second.headers["Cc"], "lead@example.com");
}

TEST_F(EmailTest, ENGINE015_S20_JoltWorkspaceGivesTheRecipientsClientConfTheServer) {
    workspace("  email {\n    to = [\"dev-team@example.com\"]\n    cc = [\"lead@example.com\"]\n  }\n");
    conf("ca = \"mail-ca.pem\"\nemail {\n  server = \"smtps://mail.example.com\"\n  from = \"ci@example.com\"\n}\n");
    auto [r, warning] = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->first.rcpt, (std::vector<std::string>{"dev-team@example.com", "lead@example.com"}));
    EXPECT_EQ(m->second.headers["To"], "dev-team@example.com");
    EXPECT_EQ(m->second.headers["Cc"], "lead@example.com");
}

TEST_F(EmailTest, ENGINE015_S21_AMachineWithoutAMailServerSendsNothing) {
    workspace("  email {\n    to = [\"dev-team@example.com\"]\n  }\n");
    conf("");
    auto [r, warning] = build({"app"}, EmailRequest{}, 1);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(r.email);
    EXPECT_FALSE(warning);
    EXPECT_TRUE(smtp->Sessions().empty());
    EXPECT_TRUE(r.notes.empty());
    EXPECT_FALSE(contains(printed, "email")) << printed;
}

TEST_F(EmailTest, ENGINE015_S22_ClientConfReplacesAListOfJoltWorkspaceListByList) {
    workspace("  email {\n    to = [\"dev-team@example.com\"]\n    cc = [\"lead@example.com\"]\n  }\n");
    conf("ca = \"mail-ca.pem\"\nemail {\n  server = \"smtps://mail.example.com\"\n  from = \"ci@example.com\"\n  to = [\"ci-team@example.com\"]\n}\n");
    auto [r, warning] = build({"app"}, EmailRequest{}, 1);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->first.rcpt, (std::vector<std::string>{"ci-team@example.com", "lead@example.com"}));
    // -v names where each came from.
    EXPECT_TRUE(contains(printed, "email to ci-team@example.com from " + confPath() + " line 5\n")) << printed;
    EXPECT_TRUE(contains(printed, "email cc lead@example.com from jolt.workspace line 6\n")) << printed;
    EXPECT_TRUE(contains(printed, "email bcc (none) by default\n")) << printed;
    EXPECT_TRUE(contains(printed, "email when always by default\n")) << printed;
}

TEST_F(EmailTest, ENGINE015_S23_AServerInJoltWorkspaceIsAnErrorAndAnIncludedWorkspacesRecipientsAreIgnored) {
    workspace("  email {\n    server = \"smtps://mail.example.com\"\n  }\n");
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 2);
    std::string e = errors(r);
    EXPECT_TRUE(contains(e, "jolt.workspace:5:")) << e;
    EXPECT_TRUE(contains(e, "\"server\"")) << e;
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "log")));
    EXPECT_TRUE(smtp->Sessions().empty());
    // An included workspace's recipients receive nothing.
    workspace("  include        = [\"third_party/inc\"]\n");
    write("third_party/inc/jolt.workspace", "workspace {\n  email {\n    to  = [\"inc@example.com\"]\n    bcc = [\"inc-audit@example.com\"]\n  }\n}\n");
    write("third_party/inc/jolt.build", "task inc {\n}\n");
    auto [r2, w2] = build({"app"});
    ASSERT_EQ(r2.exit_code, 0) << errors(r2);
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->first.rcpt, std::vector<std::string>{"team@example.com"});
    // ...and it is checked as the root's.
    write("third_party/inc/jolt.workspace", "workspace {\n  email {\n    from = \"x@example.com\"\n  }\n}\n");
    auto [r3, w3] = build({"app"});
    EXPECT_EQ(r3.exit_code, 2);
    EXPECT_TRUE(contains(errors(r3), "\"from\"")) << errors(r3);
}

TEST_F(EmailTest, ENGINE015_Rule11_ARefusedRecipientIsNamedAndTheOthersGetTheReport) {
    smtp->refuse = {"qa@example.com"};
    conf(R"(ca = "mail-ca.pem"
email {
  server = "smtps://mail.example.com"
  from   = "ci@example.com"
  to     = ["team@example.com", "qa@example.com"]
  cc     = ["lead@example.com"]
}
)");
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->first.rcpt, (std::vector<std::string>{"team@example.com", "lead@example.com"}));
    ASSERT_TRUE(warning);
    EXPECT_TRUE(contains(*warning, "qa@example.com")) << *warning;
    EXPECT_TRUE(contains(*warning, "smtps://mail.example.com")) << *warning;
    // Every recipient refused: a warning, nothing delivered.
    smtp->Close();
    smtp = std::make_unique<SmtpServer>();
    smtp->refuse = {"team@example.com", "qa@example.com", "lead@example.com"};
    ASSERT_FALSE(smtp->Start().empty());
    auto [r2, w2] = build({"app"});
    EXPECT_EQ(r2.exit_code, 0);
    EXPECT_TRUE(smtp->Messages().empty());
    ASSERT_TRUE(w2);
    EXPECT_TRUE(contains(*w2, "team@example.com")) << *w2;
}

TEST_F(EmailTest, ENGINE015_S24_EmailWhenReplacesWhenForOneBuild) {
    conf(R"(ca = "mail-ca.pem"
email {
  server = "smtps://mail.example.com"
  from   = "ci@example.com"
  to     = ["team@example.com"]
  when   = "always"
}
)");
    EmailRequest req;
    req.when = jolt::dsl::EmailWhen::failure;
    auto [r, warning] = build({"app"}, req);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(warning);
    EXPECT_TRUE(smtp->Sessions().empty());
    appJob({"exit", "broken", "", "1"});
    auto [r2, w2] = build({"app"}, req, 1);
    EXPECT_EQ(r2.exit_code, 1);
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->second.headers["Subject"], "Jolt build failed: app on " + host);
    EXPECT_TRUE(contains(printed, "email when failure from --email-when\n")) << printed;
}

TEST_F(EmailTest, ENGINE015_S25_EmailWhenNeedsAMailServerAndAValidValue) {
    conf("");
    EmailRequest req;
    req.when = jolt::dsl::EmailWhen::failure;
    auto [r, warning] = build({"app"}, req);
    EXPECT_EQ(r.exit_code, 2);
    std::string e = errors(r);
    EXPECT_TRUE(contains(e, "--email-when")) << e;
    EXPECT_TRUE(contains(e, "email block of client.conf")) << e;
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "log")));
    // Through the command line: another value, and with --no-email.
    for (const auto& args : std::vector<std::vector<std::string>>{{"build", "--email-when=sometimes", "app"},
                                                                  {"build", "--email-when=failure", "--no-email", "app"}}) {
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main(args, ws, out, err);
        std::string text = err.String().str();
        EXPECT_EQ(code, 2) << text;
        EXPECT_TRUE(contains(text, "--email-when")) << text;
        if (args[1].ends_with("sometimes")) {
            EXPECT_TRUE(contains(text, "\"sometimes\"")) << text;
            EXPECT_TRUE(contains(text, "always, failure or never")) << text;
        } else {
            EXPECT_TRUE(contains(text, "--no-email")) << text;
        }
        EXPECT_FALSE(Exists(Join(ws, ".jolt", "log")));
    }
    EXPECT_TRUE(smtp->Sessions().empty());
}

TEST_F(EmailTest, ENGINE015_S26_WhenNeverInJoltWorkspaceTurnsReportsOff) {
    workspace("  email {\n    to   = [\"dev-team@example.com\"]\n    when = \"never\"\n  }\n");
    conf("ca = \"mail-ca.pem\"\nemail {\n  server = \"smtps://mail.example.com\"\n  from = \"ci@example.com\"\n}\n");
    appJob({"exit", "broken", "", "1"});
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_FALSE(warning);
    EXPECT_FALSE(r.email);
    EXPECT_TRUE(smtp->Sessions().empty());
    // No recipient isn't an error with never.
    workspace("  email {\n    when = \"never\"\n  }\n");
    auto [r2, w2] = build({"app"});
    EXPECT_EQ(r2.exit_code, 1) << errors(r2);
    EXPECT_TRUE(smtp->Sessions().empty());
}

TEST_F(EmailTest, ENGINE015_S27_ClientConfsWhenReplacesJoltWorkspacesNever) {
    workspace("  email {\n    to   = [\"dev-team@example.com\"]\n    when = \"never\"\n  }\n");
    conf("ca = \"mail-ca.pem\"\nemail {\n  server = \"smtps://mail.example.com\"\n  from = \"ci@example.com\"\n  when = \"failure\"\n}\n");
    appJob({"exit", "broken", "", "1"});
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_FALSE(warning) << *warning;
    auto m = one();
    ASSERT_TRUE(m);
    EXPECT_EQ(m->first.rcpt, std::vector<std::string>{"dev-team@example.com"});
}

// Rule 2: TLS 1.3 only, as every connection of Jolt.
TEST_F(EmailTest, ENGINE015_Rule2_AMailServerWithoutTls13IsAWarning) {
    smtp->Close();
    smtp = std::make_unique<SmtpServer>();
    smtp->tls12_only = true;
    ASSERT_FALSE(smtp->Start().empty());
    auto [r, warning] = build({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(warning);
    EXPECT_TRUE(contains(*warning, "smtps://mail.example.com")) << *warning;
    EXPECT_TRUE(smtp->Messages().empty());
}
