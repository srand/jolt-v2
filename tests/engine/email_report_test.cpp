// Unit tests of the email report (ENGINE-015): the email block's parsing
// and errors in client.conf and jolt.workspace (rules 1, 2, 13), the
// server's url, addresses and loopback hosts, the subject (rule 7), the
// body with the last 100 lines of output (rule 8), at most 50 failed tests
// (rule 9), coverage totals (rule 10), HTML escaping, and the message's
// headers, which never name the bcc addresses (rule 7).
#include "dsl/email.hpp"
#include "dsl/parser.hpp"
#include "dsl/workspace.hpp"
#include "engine/client_config.hpp"
#include "engine/email_report.hpp"
#include "sandbox/helper.hpp"

#include <gopp/encoding/base64.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <format>
#include <string>

using namespace jolt;
using namespace jolt::engine;
using namespace jolt::testing;

namespace {

bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

// client.conf's settings, or its error.
std::variant<ClientConfig, std::string> loadConf(const std::string& text) {
    std::string dir = Join(TempDir(), "jolt-email-conf-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(dir);
    std::string file = Join(dir, "client.conf");
    WriteFile(file, text);
    auto r = LoadClientConfig(file);
    RemoveAll(dir);
    return r;
}

std::string confError(const std::string& text) {
    auto r = loadConf(text);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    return {};
}

std::variant<dsl::WorkspaceSettings, dsl::Error> loadWorkspace(const std::string& text) {
    dsl::SourceFile src{"jolt.workspace", text, dsl::FileKind::workspace};
    auto parsed = dsl::Parse(src);
    if (parsed.error) return *parsed.error;
    return dsl::LoadWorkspaceSettings(*parsed.file);
}

// The decoded text of each base64 part of a message.
std::vector<std::string> parts(const std::string& message) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while ((pos = message.find("Content-Transfer-Encoding: base64\r\n\r\n", pos)) != std::string::npos) {
        pos += 37;
        auto end = message.find("--", pos);
        std::string b64;
        for (char c : message.substr(pos, end - pos)) {
            if (c != '\r' && c != '\n') b64 += c;
        }
        auto [b, err] = gopp::base64::StdEncoding.DecodeString(b64);
        out.emplace_back(gopp::asStringView(b));
        pos = end;
    }
    return out;
}

std::string headers(const std::string& message) { return message.substr(0, message.find("\r\n\r\n") + 2); }

}  // namespace

TEST(ENGINE015, Rule1_ClientConfEmailBlock) {
    auto r = loadConf(R"(email {
  server   = "smtps://mail.example.com"
  from     = "ci@example.com"
  to       = ["team@example.com", "other@example.com"]
  cc       = ["lead@example.com"]
  bcc      = ["audit@example.com"]
  username = "ci"
  when     = "failure"
}
)");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    const auto& e = std::get<ClientConfig>(r).email;
    ASSERT_TRUE(e);
    EXPECT_EQ(*e->server, "smtps://mail.example.com");
    EXPECT_EQ(*e->from, "ci@example.com");
    ASSERT_TRUE(e->to);
    EXPECT_EQ(e->to->addresses, (std::vector<std::string>{"team@example.com", "other@example.com"}));
    EXPECT_EQ(e->to->line, 4);
    EXPECT_EQ(e->cc->addresses, std::vector<std::string>{"lead@example.com"});
    EXPECT_EQ(e->bcc->addresses, std::vector<std::string>{"audit@example.com"});
    EXPECT_EQ(*e->username, "ci");
    EXPECT_EQ(e->when, dsl::EmailWhen::failure);
    // Defaults: no to, cc, bcc, username or when.
    r = loadConf("email {\n  server = \"smtp://127.0.0.1:25\"\n  from = \"ci@example.com\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    const auto& d = *std::get<ClientConfig>(r).email;
    EXPECT_FALSE(d.to);
    EXPECT_FALSE(d.cc);
    EXPECT_FALSE(d.bcc);
    EXPECT_FALSE(d.username);
    EXPECT_FALSE(d.when);
    // when = "never" (rule 6).
    r = loadConf("email {\n  server = \"smtp://127.0.0.1:25\"\n  from = \"ci@example.com\"\n  when = \"never\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<ClientConfig>(r).email->when, dsl::EmailWhen::never);
}

TEST(ENGINE015, Rule2_InvalidEmailSettingsAreErrorsNamingClientConfLineAndValue) {
    // S14: when = "sometimes" on line 5.
    std::string e = confError("email {\n  server = \"smtps://mail.example.com\"\n  from = \"ci@example.com\"\n  to = [\"team@example.com\"]\n  when = \"sometimes\"\n}\n");
    EXPECT_TRUE(contains(e, "client.conf:5:")) << e;
    EXPECT_TRUE(contains(e, "\"sometimes\"")) << e;
    EXPECT_TRUE(contains(e, "\"always\", \"failure\" or \"never\"")) << e;
    // Another scheme.
    e = confError("email {\n  server = \"https://mail.example.com\"\n  from = \"ci@example.com\"\n}\n");
    EXPECT_TRUE(contains(e, "client.conf:2:")) << e;
    EXPECT_TRUE(contains(e, "https://mail.example.com")) << e;
    // A missing host.
    e = confError("email {\n  server = \"smtps://\"\n  from = \"ci@example.com\"\n}\n");
    EXPECT_TRUE(contains(e, "client.conf:2:")) << e;
    EXPECT_TRUE(contains(e, "no host")) << e;
    // An address that isn't one, in from, to, cc and bcc.
    for (const char* field : {"from", "to", "cc", "bcc"}) {
        std::string f = field;
        std::string text = "email {\n  server = \"smtps://mail.example.com\"\n";
        text += f == "from" ? "  from = \"Team <team@example.com>\"\n" : "  from = \"ci@example.com\"\n  " + f + " = [\"a@b.c, d@e.f\"]\n";
        text += "}\n";
        e = confError(text);
        EXPECT_TRUE(contains(e, std::format("client.conf:{}:", f == "from" ? 3 : 4))) << f << ": " << e;
        EXPECT_TRUE(contains(e, f == "from" ? "Team <team@example.com>" : "a@b.c, d@e.f")) << e;
    }
    // An unknown setting, named.
    e = confError("email {\n  server = \"smtps://mail.example.com\"\n  from = \"ci@example.com\"\n  password = \"x\"\n}\n");
    EXPECT_TRUE(contains(e, "client.conf:4:")) << e;
    EXPECT_TRUE(contains(e, "\"password =\"") || contains(e, "\"password\"")) << e;
    EXPECT_FALSE(contains(e, "\"x\"")) << "never the value: " << e;
    // server and from are required.
    e = confError("email {\n  from = \"ci@example.com\"\n}\n");
    EXPECT_TRUE(contains(e, "client.conf:1:") && contains(e, "server")) << e;
    e = confError("email {\n  server = \"smtps://mail.example.com\"\n}\n");
    EXPECT_TRUE(contains(e, "client.conf:1:") && contains(e, "from")) << e;
}

TEST(ENGINE015, Rule2_ServerUrls) {
    auto s = std::get<dsl::MailServer>(dsl::ParseMailServer("smtps://mail.example.com"));
    EXPECT_TRUE(s.implicit_tls);
    EXPECT_EQ(s.host, "mail.example.com");
    EXPECT_EQ(s.port, 465);
    EXPECT_EQ(s.Address(), "mail.example.com:465");
    s = std::get<dsl::MailServer>(dsl::ParseMailServer("smtp://mail.example.com"));
    EXPECT_FALSE(s.implicit_tls);
    EXPECT_EQ(s.port, 587);
    s = std::get<dsl::MailServer>(dsl::ParseMailServer("smtp://127.0.0.1:25"));
    EXPECT_EQ(s.host, "127.0.0.1");
    EXPECT_EQ(s.port, 25);
    s = std::get<dsl::MailServer>(dsl::ParseMailServer("smtp://[::1]:2525"));
    EXPECT_EQ(s.host, "::1");
    EXPECT_EQ(s.Address(), "[::1]:2525");
    for (const char* bad : {"smtp://", "smtps://:465", "smtp://host:0", "smtp://host:x", "smtp://host/path", "mailto:x@y", "smtp://u@host"}) {
        EXPECT_TRUE(std::holds_alternative<std::string>(dsl::ParseMailServer(bad))) << bad;
    }
}

TEST(ENGINE015, Rule2_LoopbackHosts) {
    for (const char* h : {"127.0.0.1", "127.1.2.3", "127.255.255.255", "::1", "localhost"}) EXPECT_TRUE(dsl::IsLoopbackHost(h)) << h;
    for (const char* h : {"128.0.0.1", "127.0.0", "127.0.0.256", "mail.example.com", "localhost.example.com", "10.0.0.1", "::2"}) {
        EXPECT_FALSE(dsl::IsLoopbackHost(h)) << h;
    }
}

TEST(ENGINE015, Rule2_Addresses) {
    for (const char* a : {"team@example.com", "a.b+c@example.co.uk", "\"odd name\"@example.com", "x@[192.0.2.1]", "ci@localhost"}) {
        EXPECT_TRUE(dsl::IsMailAddress(a)) << a;
    }
    for (const char* a : {"", "team", "@example.com", "team@", "Team <team@example.com>", "a@b.c, d@e.f", "a b@example.com", "a..b@example.com",
                          ".a@example.com", "a@b@c", "a@example.com\r\nRCPT TO:<x@y>"}) {
        EXPECT_FALSE(dsl::IsMailAddress(a)) << a;
    }
}

TEST(ENGINE015, Rule13_WorkspaceEmailBlockHoldsRecipientsAndWhenOnly) {
    auto r = loadWorkspace("workspace {\n  email {\n    to = [\"dev-team@example.com\"]\n    cc = [\"lead@example.com\"]\n    when = \"failure\"\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<dsl::WorkspaceSettings>(r)) << std::get<dsl::Error>(r).String();
    const auto& e = std::get<dsl::WorkspaceSettings>(r).email;
    ASSERT_TRUE(e);
    EXPECT_EQ(e->to->addresses, std::vector<std::string>{"dev-team@example.com"});
    EXPECT_EQ(e->cc->addresses, std::vector<std::string>{"lead@example.com"});
    EXPECT_FALSE(e->bcc);
    EXPECT_EQ(e->when, dsl::EmailWhen::failure);
    // server, from or username there is an error naming jolt.workspace, its
    // line and the setting (S23).
    for (const char* setting : {"server = \"smtps://mail.example.com\"", "from = \"ci@example.com\"", "username = \"ci\"", "port = 25"}) {
        r = loadWorkspace(std::format("workspace {{\n  email {{\n    to = [\"dev-team@example.com\"]\n    {}\n  }}\n}}\n", setting));
        ASSERT_TRUE(std::holds_alternative<dsl::Error>(r)) << setting;
        std::string text = std::get<dsl::Error>(r).String();
        EXPECT_TRUE(contains(text, "jolt.workspace:4:")) << text;
        std::string name = std::string(setting).substr(0, std::string(setting).find(' '));
        EXPECT_TRUE(contains(text, "\"" + name + "\"")) << text;
    }
    r = loadWorkspace("workspace {\n  email {\n    to = [\"not an address\"]\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<dsl::Error>(r));
    EXPECT_TRUE(contains(std::get<dsl::Error>(r).String(), "jolt.workspace:3:")) << std::get<dsl::Error>(r).String();
}

TEST(ENGINE015, Rule7_Subject) {
    EXPECT_EQ(Subject(1, {"app"}, "ci-agent-1"), "Jolt build failed: app on ci-agent-1");
    EXPECT_EQ(Subject(0, {"app"}, "ci-agent-1"), "Jolt build succeeded: app on ci-agent-1");
    EXPECT_EQ(Subject(130, {"app"}, "ci-agent-1"), "Jolt build interrupted: app on ci-agent-1");
    EXPECT_EQ(Subject(0, {"app", "lib:debug=true@linux-amd64-gcc"}, "h"), "Jolt build succeeded: app lib:debug=true@linux-amd64-gcc on h");
    EXPECT_EQ(Subject(0, {}, "h"), "Jolt build succeeded: default on h");
}

TEST(ENGINE015, Rule8_LastHundredLinesWithTheLeftOutLine) {
    std::string out;
    for (int i = 1; i <= 250; i++) out += std::format("line {}\n", i);
    std::string last = LastLines(out);
    EXPECT_TRUE(last.starts_with("(150 earlier lines left out)\nline 151\n")) << last.substr(0, 80);
    EXPECT_TRUE(last.ends_with("line 250\n"));
    EXPECT_FALSE(contains(last, "line 150\n"));
    // 100 lines or fewer: all of them, no left-out line.
    std::string few = "a\nb\n";
    EXPECT_EQ(LastLines(few), few);
    std::string hundred;
    for (int i = 1; i <= 100; i++) hundred += std::format("l{}\n", i);
    EXPECT_EQ(LastLines(hundred), hundred);
    EXPECT_EQ(LastLines(hundred + "l101\n"), "(1 earlier line left out)\n" + hundred.substr(3) + "l101\n");
}

TEST(ENGINE015, Rule9_FailedTestsAtMostFiftyPerTaskInstance) {
    std::string dir = Join(TempDir(), "jolt-email-junit-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(dir);
    std::string xml = "<?xml version=\"1.0\"?>\n<testsuites>\n<testsuite name=\"Parser\" tests=\"60\" failures=\"55\">\n";
    for (int i = 0; i < 60; i++) {
        xml += i < 55 ? std::format("<testcase name=\"T{}\"><failure message=\"x\"/></testcase>\n", i) : std::format("<testcase name=\"T{}\"/>\n", i);
    }
    xml += "</testsuite>\n</testsuites>\n";
    WriteFile(Join(dir, "a.xml"), xml);
    WriteFile(Join(dir, "b.xml"),
              "<testsuites><testsuite name=\"Lexer\"><testcase name=\"Numbers\"><failure/></testcase><testcase name=\"Ok\"/></testsuite></testsuites>");
    auto f = FailedTestsOf({PlacedArtifact{"unittests@linux-amd64-gcc", "report", {Join(dir, "a.xml")}},
                            PlacedArtifact{"other@linux-amd64-gcc", "report", {Join(dir, "b.xml")}},
                            PlacedArtifact{"cov@linux-amd64-gcc", "coverage", {Join(dir, "a.xml")}}});
    ASSERT_EQ(f.size(), 2u);
    EXPECT_EQ(f[0].instance, "unittests@linux-amd64-gcc");
    EXPECT_EQ(f[0].tests.size(), 50u);
    EXPECT_EQ(f[0].tests.front(), "Parser.T0");
    EXPECT_EQ(f[0].left_out, 5u);
    EXPECT_EQ(f[1].tests, std::vector<std::string>{"Lexer.Numbers"});
    EXPECT_EQ(f[1].left_out, 0u);
    RemoveAll(dir);
}

TEST(ENGINE015, Rule9_FailedTestsOfJunitSessionArtifactsAreReadOnceWithTheReportAndAFailedJobs) {
    // ENGINE-016: the junit session artifact holds the same reports as the
    // report artifact, and a failed local job's report is also given by
    // the job; each report is read once.
    std::string dir = Join(TempDir(), "jolt-email-session-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(dir);
    const std::string xml = "<testsuites><testsuite name=\"Parser\"><testcase name=\"Nested\"><failure/></testcase></testsuite></testsuites>";
    WriteFile(Join(dir, "report", "lib.tests.xml"), xml);
    WriteFile(Join(dir, "junit", "lib.tests.xml"), xml);
    WriteFile(Join(dir, "junit", "other.xml"),
              "<testsuites><testsuite name=\"Lexer\"><testcase name=\"Numbers\"><failure/></testcase></testsuite></testsuites>");
    auto f = FailedTestsOf({PlacedArtifact{"unittests@linux-amd64-gcc", "report", {Join(dir, "report", "lib.tests.xml")}},
                            PlacedArtifact{"unittests@linux-amd64-gcc", "junit", {Join(dir, "junit", "lib.tests.xml"), Join(dir, "junit", "other.xml")}},
                            PlacedArtifact{"remote@linux-amd64-gcc", "junit", {Join(dir, "junit", "lib.tests.xml")}}},
                           {EmailData::FailedReport{"unittests@linux-amd64-gcc", xml}});
    ASSERT_EQ(f.size(), 2u);
    EXPECT_EQ(f[0].instance, "unittests@linux-amd64-gcc");
    EXPECT_EQ(f[0].tests, (std::vector<std::string>{"Parser.Nested", "Lexer.Numbers"}));
    EXPECT_EQ(f[1].instance, "remote@linux-amd64-gcc");
    EXPECT_EQ(f[1].tests, std::vector<std::string>{"Parser.Nested"});
    RemoveAll(dir);
}

TEST(ENGINE015, Rule10_CoverageTotalsFromTheReportsSummary) {
    // COVERAGE-001's index.html totals row.
    const std::string html =
        "<table class=\"cov\">\n<tr class=\"total\"><td>Total</td><td>812</td><td>1000</td><td class=\"pct medium\">81.2 %</td>"
        "<td class=\"meter\"><span><span style=\"width:81.2%\"></span></span></td><td>90</td><td>100</td><td class=\"pct high\">90.0 %</td>"
        "<td class=\"meter\"><span><span style=\"width:90.0%\"></span></span></td><td>300</td><td>500</td><td class=\"pct low\">60.0 %</td>"
        "<td class=\"meter\"><span><span style=\"width:60.0%\"></span></span></td></tr>\n";
    auto t = CoverageTotalsOfIndex(html);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->lines_hit, 812);
    EXPECT_EQ(t->lines, 1000);
    EXPECT_EQ(t->functions_hit, 90);
    EXPECT_EQ(t->functions, 100);
    EXPECT_EQ(t->branches_taken, 300);
    EXPECT_EQ(t->branches, 500);
    EXPECT_FALSE(CoverageTotalsOfIndex("<html></html>"));
}

TEST(ENGINE015, Rule7_BodyIsEscapedHTMLAndPlainText) {
    ReportInput in;
    in.exit_code = 1;
    in.requests = {"app"};
    in.host = "ci-agent-1";
    in.failed_jobs = 1;
    JobInfo j;
    j.name = "app@linux-amd64-gcc job <out>";
    j.error = "app@linux-amd64-gcc job <out>: exit code 1";
    in.failed.push_back(j);
    in.errors = {j.error, "app/jolt.build:3:1: <evaluation> & error"};
    in.data.mode = BuildMode::local;
    in.data.configs = {"linux-amd64-gcc"};
    in.data.workspace_root = "/ws";
    in.data.ran = 3;
    in.data.cached = 2;
    in.data.failed_output[j.name] = "a < b && c > \"d\"\n";
    auto b = ComposeReport(in);
    EXPECT_EQ(b.subject, "Jolt build failed: app on ci-agent-1");
    EXPECT_TRUE(contains(b.text, "Jolt build failed (exit code 1)")) << b.text;
    EXPECT_TRUE(contains(b.text, "3 ran, 2 cache hits, 1 failed, 0 cancelled")) << b.text;
    EXPECT_TRUE(contains(b.text, "local")) << b.text;
    EXPECT_TRUE(contains(b.text, "linux-amd64-gcc")) << b.text;
    EXPECT_TRUE(contains(b.text, "/ws")) << b.text;
    EXPECT_TRUE(contains(b.text, "a < b && c > \"d\"")) << b.text;
    // The build error that names no job, as printed, once.
    EXPECT_TRUE(contains(b.text, "app/jolt.build:3:1: <evaluation> & error")) << b.text;
    // HTML: every value escaped.
    EXPECT_TRUE(contains(b.html, "a &lt; b &amp;&amp; c &gt; &quot;d&quot;")) << b.html;
    EXPECT_TRUE(contains(b.html, "job &lt;out&gt;")) << b.html;
    EXPECT_TRUE(contains(b.html, "&lt;evaluation&gt; &amp; error")) << b.html;
    EXPECT_FALSE(contains(b.html, "<out>"));
    EXPECT_FALSE(contains(b.html, "<evaluation>"));
}

TEST(ENGINE015, Rule7_HeadersNameToAndCcButNeverBcc) {
    EmailPlan p;
    p.from = "ci@example.com";
    p.to = {"team@example.com"};
    p.cc = {"lead@example.com"};
    p.bcc = {"audit@example.com"};
    ReportBody body{"Jolt build succeeded: app on h", "plain ü", "<p>html</p>"};
    std::string m = Message(p, body, std::chrono::system_clock::now(), "h");
    std::string h = headers(m);
    EXPECT_TRUE(contains(h, "From: ci@example.com\r\n")) << h;
    EXPECT_TRUE(contains(h, "To: team@example.com\r\n")) << h;
    EXPECT_TRUE(contains(h, "Cc: lead@example.com\r\n")) << h;
    EXPECT_TRUE(contains(h, "Subject: Jolt build succeeded: app on h\r\n")) << h;
    EXPECT_TRUE(contains(h, "\r\nDate: ")) << h;
    EXPECT_TRUE(contains(h, "\r\nMessage-ID: <")) << h;
    EXPECT_TRUE(contains(h, "Content-Type: multipart/alternative; boundary=")) << h;
    EXPECT_FALSE(contains(m, "audit@example.com")) << m;
    EXPECT_FALSE(contains(m, "Content-Disposition")) << "no attachment";
    auto ps = parts(m);
    ASSERT_EQ(ps.size(), 2u);
    EXPECT_EQ(ps[0], "plain ü");
    EXPECT_EQ(ps[1], "<p>html</p>");
    EXPECT_TRUE(contains(m, "Content-Type: text/plain; charset=UTF-8")) << m;
    EXPECT_TRUE(contains(m, "Content-Type: text/html; charset=UTF-8")) << m;
    // Without to: undisclosed-recipients:;, and no Cc without cc.
    p.to.clear();
    p.cc.clear();
    h = headers(Message(p, body, std::chrono::system_clock::now(), "h"));
    EXPECT_TRUE(contains(h, "To: undisclosed-recipients:;\r\n")) << h;
    EXPECT_FALSE(contains(h, "Cc:")) << h;
}

TEST(ENGINE015, Rule7_NonAsciiSubjectIsEncoded) {
    EmailPlan p;
    p.from = "ci@example.com";
    p.to = {"team@example.com"};
    ReportBody body{"Jolt build failed: bygg\xc3\xa5 on h\r\nBcc: x@y", "t", "h"};
    std::string h = headers(Message(p, body, std::chrono::system_clock::now(), "h"));
    EXPECT_TRUE(contains(h, "Subject: =?UTF-8?B?")) << h;
    EXPECT_FALSE(contains(h, "\r\nBcc:")) << h;
}

TEST(ENGINE015, Rule3_UsernameWithoutPasswordSendsNothing) {
    EmailPlan p;
    p.server = "smtps://mail.example.com";
    p.mail_server = std::get<dsl::MailServer>(dsl::ParseMailServer(p.server));
    p.from = "ci@example.com";
    p.to = {"team@example.com"};
    p.username = "ci";
    bool dialled = false;
    SendOptions o;
    o.dial = [&](const std::string& a) {
        dialled = true;
        return a;
    };
    auto r = SendReport(p, "x", o);
    ASSERT_TRUE(r.error);
    EXPECT_FALSE(dialled);
    auto w = SendWarning(p, r);
    ASSERT_TRUE(w);
    EXPECT_TRUE(contains(*w, "JOLT_SMTP_PASSWORD")) << *w;
    EXPECT_TRUE(contains(*w, "smtps://mail.example.com")) << *w;
}
