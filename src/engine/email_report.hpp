// The email report of a build (ENGINE-015): composed from the build's
// result when jolt build has it, and sent by the client to the mail server
// of client.conf's email block over SMTP (go++'s net/smtp, ADR-0021).
#pragma once

#include "engine/build.hpp"
#include "engine/session.hpp"
#include "util/clock.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::engine {

// What the report is made of: the build's result and what EmailData adds.
struct ReportInput {
    int exit_code = 0;                    // 0, 1 or 130 (ENGINE-003)
    std::vector<std::string> requests;    // as given; none for a bare jolt build (ENGINE-013)
    std::string host;                     // the client machine's host name
    std::chrono::system_clock::time_point started;
    util::SteadyClock::duration duration{};
    std::size_t failed_jobs = 0, cancelled_jobs = 0;
    std::vector<JobInfo> failed;          // the failed jobs, in the order they were added
    std::vector<std::string> errors;      // the build's errors, as printed
    EmailData data;
};

// Rule 9: a requested task instance's failed tests, at most 50, and how
// many more there were.
struct FailedTests {
    std::string instance;
    std::vector<std::string> tests;  // as the report names them: Suite.Name
    std::size_t left_out = 0;
};

// Rule 10: a requested task instance's coverage totals, as its report's
// summary (html/index.html's totals row) gives them.
struct CoverageTotals {
    std::string instance;
    std::int64_t lines_hit = 0, lines = 0, functions_hit = 0, functions = 0, branches_taken = 0, branches = 0;
};

// The failed tests of the JUnit reports among the placed report artifacts
// and of those the failed test jobs wrote, by task instance, in the order
// placed or failed.
std::vector<FailedTests> FailedTestsOf(const std::vector<PlacedArtifact>& placed, const std::vector<EmailData::FailedReport>& failed = {});
// The failed tests of one JUnit XML report, as Suite.Name.
std::vector<std::string> FailedTestsOfReport(const std::string& xml);
// The coverage totals of the placed coverage artifacts.
std::vector<CoverageTotals> CoverageTotalsOf(const std::vector<PlacedArtifact>& placed);
// The totals row of a coverage report's index.html (COVERAGE-001 rule 12);
// nothing if it has none. A measure shown as "–" is 0 of 0.
std::optional<CoverageTotals> CoverageTotalsOfIndex(std::string_view html);

// The last max lines of output, preceded, when it has more, by a line
// saying how many were left out (rule 8).
std::string LastLines(std::string_view output, std::size_t max = 100);

// "Jolt build <succeeded|failed|interrupted>: <requests> on <host>" (rule 7).
std::string Subject(int exit_code, const std::vector<std::string>& requests, const std::string& host);

// text escaped for HTML: & < > " '.
std::string EscapeHTML(std::string_view text);

struct ReportBody {
    std::string subject;
    std::string text;  // plain text
    std::string html;
};

// The report's subject and bodies (rules 7 to 10).
ReportBody ComposeReport(const ReportInput& in);

// The whole message, headers and multipart/alternative UTF-8 body, with
// CRLF line ends (rule 7): From, To (or undisclosed-recipients:;), Cc if
// any, never the bcc addresses; Subject, Date, Message-ID.
std::string Message(const EmailPlan& plan, const ReportBody& body, std::chrono::system_clock::time_point date, const std::string& host);

struct SendOptions {
    // JOLT_SMTP_PASSWORD's value, if set (rule 3).
    std::optional<std::string> password;
    // The name the client greets the server with (EHLO).
    std::string hello = "localhost";
    // How long the whole exchange may take (rule 11).
    std::chrono::milliseconds timeout{30000};
    // The address dialled for the server's host:port; tests give their
    // server's. The server's host is still the one TLS verifies.
    std::function<std::string(const std::string&)> dial;
};

struct SendResult {
    // Why the report wasn't sent, if it wasn't (rule 11), never naming the
    // password.
    std::optional<std::string> error;
    // The recipients the server refused while it accepted another, each
    // with the server's reply.
    std::vector<std::string> refused;
};

// Sends message from plan.from to every address of to, cc and bcc.
SendResult SendReport(const EmailPlan& plan, const std::string& message, const SendOptions& opts);

// The warning jolt build prints for a result, naming the server; nothing
// if every recipient got the report.
std::optional<std::string> SendWarning(const EmailPlan& plan, const SendResult& r);

}  // namespace jolt::engine
