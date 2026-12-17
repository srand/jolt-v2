#include "engine/email_report.hpp"

#include "coverage/coverage.hpp"
#include "cxx/googletest.hpp"
#include "engine/terminal.hpp"
#include "sec/client.hpp"

#include <gopp/crypto/rand.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/errors.hpp>
#include <gopp/net.hpp>
#include <gopp/net/smtp.hpp>
#include <gopp/net/textproto.hpp>
#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace jolt::engine {

namespace os = gopp::os;

namespace {

std::string readFile(const std::string& path) {
    auto [data, err] = os::ReadFile(path);
    if (err) return {};
    return std::string(gopp::asStringView(data));
}

bool isDir(const std::string& path) {
    auto [fi, err] = os::Stat(path);
    return !err && fi->IsDir();
}

std::string pct(std::int64_t covered, std::int64_t total) {
    if (total <= 0) return "–";
    return coverage::Percent(covered, total) + " %";
}

std::string measure(std::int64_t covered, std::int64_t total) {
    if (total <= 0) return "–";
    return std::format("{}/{} ({})", covered, total, pct(covered, total));
}

std::string resultWord(int exit_code) {
    if (exit_code == 0) return "succeeded";
    if (exit_code == 130) return "interrupted";
    return "failed";
}

std::string requestsText(const std::vector<std::string>& requests) {
    std::string r;
    for (const auto& q : requests) r += (r.empty() ? "" : " ") + q;
    return r.empty() ? std::string("default") : r;
}

std::string joined(const std::vector<std::string>& v, std::string_view sep) {
    std::string r;
    for (const auto& s : v) r += (r.empty() ? "" : std::string(sep)) + s;
    return r;
}

std::string utcText(std::chrono::system_clock::time_point t) {
    return std::format("{:%Y-%m-%d %H:%M:%S} UTC", std::chrono::floor<std::chrono::seconds>(t));
}

// A header's value: CR and LF as spaces, so that nothing from the build can
// add a header; RFC 2047's UTF-8 base64 encoded-words if it isn't ASCII.
std::string headerText(std::string_view v) {
    std::string s(v);
    for (char& c : s) {
        if (c == '\r' || c == '\n') c = ' ';
    }
    bool ascii = std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
    if (ascii) return s;
    // Encoded-words of at most 75 characters, each whole UTF-8 sequences.
    std::string out;
    std::size_t i = 0;
    while (i < s.size()) {
        std::size_t n = 0;
        while (i + n < s.size() && n < 45) {
            std::size_t len = 1;
            auto c = static_cast<unsigned char>(s[i + n]);
            if (c >= 0xf0) len = 4;
            else if (c >= 0xe0) len = 3;
            else if (c >= 0xc0) len = 2;
            if (n + len > 45 && n > 0) break;
            n += len;
        }
        if (!out.empty()) out += "\r\n ";
        out += "=?UTF-8?B?" + std::string(gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(s).substr(i, n))).view()) +
               "?=";
        i += n;
    }
    return out;
}

// A part's body in base64, in lines of 76 characters.
std::string base64Lines(std::string_view data) {
    std::string b(gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(data)).view());
    std::string out;
    for (std::size_t i = 0; i < b.size(); i += 76) out += b.substr(i, 76) + "\r\n";
    return out;
}

std::string randomHex(std::size_t bytes) {
    std::vector<gopp::byte> b(bytes);
    gopp::rand::Read(b);
    std::string out;
    for (auto c : b) out += std::format("{:02x}", static_cast<unsigned>(c));
    return out;
}

std::string errText(const gopp::error& err) { return std::string(err.Error().view()); }

// Why the exchange failed, as the warning says it: a deadline that passed
// is the 30 s limit (rule 11).
std::string why(const gopp::error& err, std::chrono::milliseconds timeout) {
    if (gopp::errors::Is(err, os::ErrDeadlineExceeded)) {
        return std::format("the exchange took longer than {} s", std::chrono::duration_cast<std::chrono::seconds>(timeout).count());
    }
    return errText(err);
}

}  // namespace

std::vector<std::string> FailedTestsOfReport(const std::string& xml) {
    std::vector<std::string> out;
    auto parsed = cxx::googletest::ParseReport(xml);
    auto* suites = std::get_if<std::vector<cxx::googletest::Suite>>(&parsed);
    if (!suites) return out;
    for (const auto& s : *suites) {
        for (const auto& c : s.cases) {
            if (c.failed) out.push_back(cxx::googletest::FullName(c));
        }
    }
    return out;
}

std::vector<FailedTests> FailedTestsOf(const std::vector<PlacedArtifact>& placed, const std::vector<EmailData::FailedReport>& failed) {
    std::vector<std::pair<std::string, std::vector<std::string>>> byInstance;
    // A failed test named by two reports of an instance, as a test job's
    // report and the merged report that holds it in its junit session
    // artifact (ENGINE-018), is listed once.
    auto add = [&](const std::string& instance, std::vector<std::string> tests) {
        if (tests.empty()) return;
        auto it = std::find_if(byInstance.begin(), byInstance.end(), [&](const auto& p) { return p.first == instance; });
        if (it == byInstance.end()) it = byInstance.insert(byInstance.end(), {instance, {}});
        for (auto& t : tests) {
            if (std::find(it->second.begin(), it->second.end(), t) == it->second.end()) it->second.push_back(std::move(t));
        }
    };
    // The reports of the report artifacts and the junit session artifacts
    // (ENGINE-016), and those of failed test jobs: a report found more than
    // once, as a successful run's in both artifacts, is read once
    // (ENGINE-015 rule 9).
    std::set<std::pair<std::string, std::string>> read;  // instance, report
    auto addReport = [&](const std::string& instance, std::string xml) {
        if (!read.emplace(instance, xml).second) return;
        add(instance, FailedTestsOfReport(xml));
    };
    for (const auto& p : placed) {
        if (p.artifact != "report" && p.artifact != "junit") continue;
        for (const auto& path : p.paths) {
            if (path.ends_with(".xml")) addReport(p.instance, readFile(path));
        }
    }
    for (const auto& f : failed) addReport(f.instance, f.xml);
    std::vector<FailedTests> out;
    for (auto& [instance, tests] : byInstance) {
        FailedTests f;
        f.instance = instance;
        const std::size_t keep = std::min<std::size_t>(tests.size(), 50);
        f.tests.assign(tests.begin(), tests.begin() + static_cast<std::ptrdiff_t>(keep));
        f.left_out = tests.size() - keep;
        out.push_back(std::move(f));
    }
    return out;
}

std::optional<CoverageTotals> CoverageTotalsOfIndex(std::string_view html) {
    auto row = html.find("<tr class=\"total\">");
    if (row == std::string_view::npos) return std::nullopt;
    auto end = html.find("</tr>", row);
    if (end == std::string_view::npos) return std::nullopt;
    std::string_view r = html.substr(row, end - row);
    std::vector<std::string> cells;
    std::size_t pos = 0;
    while ((pos = r.find("<td", pos)) != std::string_view::npos) {
        auto open = r.find('>', pos);
        auto close = r.find("</td>", open);
        if (open == std::string_view::npos || close == std::string_view::npos) break;
        cells.emplace_back(r.substr(open + 1, close - open - 1));
        pos = close + 5;
    }
    // Total, then covered, total, percentage and meter of lines, functions
    // and branches.
    if (cells.size() < 13) return std::nullopt;
    auto num = [](const std::string& s) -> std::int64_t {
        std::int64_t v = 0;
        for (char c : s) {
            if (c < '0' || c > '9') return 0;  // "–"
            v = v * 10 + (c - '0');
        }
        return v;
    };
    CoverageTotals t;
    t.lines_hit = num(cells[1]);
    t.lines = num(cells[2]);
    t.functions_hit = num(cells[5]);
    t.functions = num(cells[6]);
    t.branches_taken = num(cells[9]);
    t.branches = num(cells[10]);
    return t;
}

std::vector<CoverageTotals> CoverageTotalsOf(const std::vector<PlacedArtifact>& placed) {
    std::vector<CoverageTotals> out;
    for (const auto& p : placed) {
        if (p.artifact != "coverage") continue;
        for (const auto& path : p.paths) {
            std::string dir = path;
            while (dir.ends_with('/')) dir.pop_back();
            if (!dir.ends_with("/html") || !isDir(dir)) continue;
            if (auto t = CoverageTotalsOfIndex(readFile(dir + "/index.html"))) {
                t->instance = p.instance;
                out.push_back(*t);
            }
            break;
        }
    }
    return out;
}

std::string LastLines(std::string_view output, std::size_t max) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start < output.size()) {
        auto nl = output.find('\n', start);
        if (nl == std::string_view::npos) nl = output.size();
        lines.push_back(output.substr(start, nl - start));
        start = nl + 1;
    }
    std::string out;
    std::size_t from = 0;
    if (lines.size() > max) {
        from = lines.size() - max;
        out = std::format("({} earlier {} left out)\n", from, from == 1 ? "line" : "lines");
    }
    for (std::size_t i = from; i < lines.size(); i++) {
        out += lines[i];
        out += '\n';
    }
    return out;
}

std::string Subject(int exit_code, const std::vector<std::string>& requests, const std::string& host) {
    return std::format("Jolt build {}: {} on {}", resultWord(exit_code), requestsText(requests), host);
}

std::string EscapeHTML(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out += c;
        }
    }
    return out;
}

ReportBody ComposeReport(const ReportInput& in) {
    ReportBody b;
    b.subject = Subject(in.exit_code, in.requests, in.host);
    const EmailData& d = in.data;
    const std::string result = std::format("Jolt build {} (exit code {})", resultWord(in.exit_code), in.exit_code);
    const std::vector<std::pair<std::string, std::string>> facts = {
        {"Requests", requestsText(in.requests)},
        {"Configurations", d.configs.empty() ? std::string("–") : joined(d.configs, ", ")},
        {"Mode", std::string(BuildModeName(d.mode))},
        {"Started", utcText(in.started)},
        {"Duration", TotalTimeText(in.duration)},
        {"Jobs", std::format("{} ran, {} cache hits, {} failed, {} cancelled", d.ran, d.cached, in.failed_jobs, in.cancelled_jobs)},
        {"Host", in.host},
        {"Workspace", d.workspace_root},
    };
    // Failed jobs (rule 8): name, error, the end of their output as shown.
    struct Job {
        std::string name, error, output;
    };
    std::vector<Job> jobs;
    std::set<std::string> jobErrors;
    for (const auto& j : in.failed) {
        Job job{j.name, j.error, {}};
        if (auto it = d.failed_output.find(j.name); it != d.failed_output.end() && !it->second.empty()) job.output = LastLines(it->second);
        jobErrors.insert(j.error);
        jobs.push_back(std::move(job));
    }
    // The build's errors that are no failed job's, as printed.
    std::vector<std::string> errors;
    for (const auto& e : in.errors) {
        if (!jobErrors.contains(e)) errors.push_back(e);
    }
    auto tests = FailedTestsOf(d.placed, d.failed_reports);
    auto cov = CoverageTotalsOf(d.placed);

    // Plain text.
    std::string& t = b.text;
    t = result + "\n\n";
    for (const auto& [k, v] : facts) t += std::format("{:<16}{}\n", k + ":", v);
    if (!jobs.empty()) {
        t += "\nFailed jobs\n";
        for (const auto& j : jobs) {
            t += "\n" + j.name + "\n";
            if (!j.error.empty()) t += "error: " + j.error + "\n";
            if (!j.output.empty()) t += "output:\n" + j.output;
        }
    }
    if (!errors.empty()) {
        t += "\nErrors\n\n";
        for (const auto& e : errors) t += e + "\n";
    }
    if (!tests.empty()) {
        t += "\nFailed tests\n";
        for (const auto& f : tests) {
            t += "\n" + f.instance + "\n";
            for (const auto& n : f.tests) t += "  " + n + "\n";
            if (f.left_out) t += std::format("  and {} more failed {}\n", f.left_out, f.left_out == 1 ? "test" : "tests");
        }
    }
    if (!cov.empty()) {
        t += "\nCoverage\n\n";
        for (const auto& c : cov) {
            t += std::format("{}: lines {}, functions {}, branches {}\n", c.instance, measure(c.lines_hit, c.lines), measure(c.functions_hit, c.functions),
                             measure(c.branches_taken, c.branches));
        }
    }

    // HTML, every value from the build escaped.
    std::string& h = b.html;
    h = "<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\"><title>" + EscapeHTML(b.subject) +
        "</title></head>\n<body style=\"font-family: sans-serif\">\n";
    h += "<h1>" + EscapeHTML(result) + "</h1>\n<table>\n";
    for (const auto& [k, v] : facts) h += "<tr><th align=\"left\">" + EscapeHTML(k) + "</th><td>" + EscapeHTML(v) + "</td></tr>\n";
    h += "</table>\n";
    if (!jobs.empty()) {
        h += "<h2>Failed jobs</h2>\n";
        for (const auto& j : jobs) {
            h += "<h3>" + EscapeHTML(j.name) + "</h3>\n";
            if (!j.error.empty()) h += "<p>error: " + EscapeHTML(j.error) + "</p>\n";
            if (!j.output.empty()) h += "<pre>" + EscapeHTML(j.output) + "</pre>\n";
        }
    }
    if (!errors.empty()) {
        h += "<h2>Errors</h2>\n<pre>";
        for (const auto& e : errors) h += EscapeHTML(e) + "\n";
        h += "</pre>\n";
    }
    if (!tests.empty()) {
        h += "<h2>Failed tests</h2>\n";
        for (const auto& f : tests) {
            h += "<h3>" + EscapeHTML(f.instance) + "</h3>\n<ul>\n";
            for (const auto& n : f.tests) h += "<li>" + EscapeHTML(n) + "</li>\n";
            if (f.left_out) h += std::format("<li>and {} more failed {}</li>\n", f.left_out, f.left_out == 1 ? "test" : "tests");
            h += "</ul>\n";
        }
    }
    if (!cov.empty()) {
        h += "<h2>Coverage</h2>\n<table>\n<tr><th align=\"left\">Task instance</th><th>Lines</th><th>Functions</th><th>Branches</th></tr>\n";
        for (const auto& c : cov) {
            h += "<tr><td>" + EscapeHTML(c.instance) + "</td><td>" + EscapeHTML(measure(c.lines_hit, c.lines)) + "</td><td>" +
                 EscapeHTML(measure(c.functions_hit, c.functions)) + "</td><td>" + EscapeHTML(measure(c.branches_taken, c.branches)) + "</td></tr>\n";
        }
        h += "</table>\n";
    }
    h += "</body></html>\n";
    return b;
}

std::string Message(const EmailPlan& plan, const ReportBody& body, std::chrono::system_clock::time_point date, const std::string& host) {
    const std::string boundary = "jolt-" + randomHex(12);
    std::string m;
    m += "From: " + plan.from + "\r\n";
    // The bcc addresses appear in no header (rule 7).
    m += "To: " + (plan.to.empty() ? std::string("undisclosed-recipients:;") : joined(plan.to, ", ")) + "\r\n";
    if (!plan.cc.empty()) m += "Cc: " + joined(plan.cc, ", ") + "\r\n";
    m += "Subject: " + headerText(body.subject) + "\r\n";
    m += std::format("Date: {:%a, %d %b %Y %H:%M:%S} +0000\r\n", std::chrono::floor<std::chrono::seconds>(date));
    std::string idHost = headerText(host);
    for (char& c : idHost) {
        if (c == ' ' || c == '<' || c == '>' || c == '@') c = '-';
    }
    m += "Message-ID: <" + randomHex(16) + "@" + (idHost.empty() ? std::string("jolt") : idHost) + ">\r\n";
    m += "MIME-Version: 1.0\r\n";
    m += "Content-Type: multipart/alternative; boundary=\"" + boundary + "\"\r\n";
    m += "\r\n";
    auto part = [&](const char* type, const std::string& content) {
        m += "--" + boundary + "\r\n";
        m += std::format("Content-Type: {}; charset=UTF-8\r\n", type);
        m += "Content-Transfer-Encoding: base64\r\n\r\n";
        m += base64Lines(content);
    };
    part("text/plain", body.text);
    part("text/html", body.html);
    m += "--" + boundary + "--\r\n";
    return m;
}

SendResult SendReport(const EmailPlan& plan, const std::string& message, const SendOptions& opts) {
    SendResult r;
    const dsl::MailServer& srv = plan.mail_server;
    // AUTH PLAIN only with JOLT_SMTP_PASSWORD (rule 3): nothing is sent
    // without it.
    if (plan.username && !opts.password) {
        r.error = std::format("the email block has username \"{}\" but JOLT_SMTP_PASSWORD isn't set", *plan.username);
        return r;
    }
    // TLS as SEC-001 rule 3 verifies Jolt's servers: the OS's roots and
    // client.conf's ca.
    std::string caPem;
    if (plan.ca) {
        caPem = readFile(*plan.ca);
        if (caPem.empty()) {
            r.error = std::format("can't read the ca {}", *plan.ca);
            return r;
        }
    }
    auto tc = sec::ClientTLS(caPem);
    if (auto* e = std::get_if<std::string>(&tc)) {
        r.error = std::format("the ca {}: {}", plan.ca.value_or(""), *e);
        return r;
    }
    // TLS 1.3 only, as every connection of Jolt (rule 2, SEC-INV-001):
    // ClientTLS's versions are kept.
    gopp::tls::Config cfg = std::get<gopp::tls::Config>(tc);
    cfg.ServerName = srv.host;

    const std::string addr = srv.Address();
    const std::string dialled = opts.dial ? opts.dial(addr) : addr;
    const gopp::time::Duration ms = opts.timeout;
    const gopp::time::Time deadline = gopp::time::Now().Add(ms);
    auto [conn, derr] = gopp::net::DialTimeout("tcp", dialled, ms);
    if (derr) {
        r.error = why(derr, opts.timeout);
        return r;
    }
    // The whole exchange within the limit (rule 11).
    conn->SetDeadline(deadline);
    gopp::ptr<gopp::net::Conn> c = conn;
    if (srv.implicit_tls) {
        auto t = gopp::tls::Client(conn, cfg);
        if (auto err = t->Handshake()) {
            conn->Close();
            r.error = "TLS: " + why(err, opts.timeout);
            return r;
        }
        c = t;
    }
    auto [client, cerr] = gopp::smtp::NewClient(c, srv.host);
    if (cerr) {
        c->Close();
        r.error = why(cerr, opts.timeout);
        return r;
    }
    auto fail = [&](std::string text) {
        client->Close();
        r.error = std::move(text);
        return r;
    };
    if (auto err = client->Hello(opts.hello)) return fail(why(err, opts.timeout));
    bool secure = srv.implicit_tls;
    if (!srv.implicit_tls) {
        // smtp:// upgrades with STARTTLS before anything else is sent,
        // unless the host is a loopback relay (rule 2).
        auto [ok, param] = client->Extension("STARTTLS");
        if (ok) {
            if (auto err = client->StartTLS(cfg)) return fail("STARTTLS: " + why(err, opts.timeout));
            secure = true;
        } else if (!dsl::IsLoopbackHost(srv.host)) {
            return fail("the server offers no STARTTLS, which smtp:// to a host that isn't a loopback address needs");
        }
    }
    if (plan.username) {
        // Only over TLS (rule 3).
        if (!secure) return fail("authentication needs TLS, and the relay offers no STARTTLS");
        if (auto err = client->Auth(gopp::smtp::PlainAuth("", *plan.username, *opts.password, srv.host))) {
            return fail("authentication refused: " + why(err, opts.timeout));
        }
    }
    if (auto err = client->Mail(plan.from)) return fail(why(err, opts.timeout));
    std::size_t accepted = 0;
    std::vector<std::string> all = plan.to;
    all.insert(all.end(), plan.cc.begin(), plan.cc.end());
    all.insert(all.end(), plan.bcc.begin(), plan.bcc.end());
    std::set<std::string> seen;
    for (const auto& a : all) {
        if (!seen.insert(a).second) continue;
        if (auto err = client->Rcpt(a)) {
            if (!gopp::errors::As<gopp::textproto::Error>(err)) return fail(why(err, opts.timeout));
            r.refused.push_back(std::format("{} ({})", a, errText(err)));
            continue;
        }
        accepted++;
    }
    if (accepted == 0) return fail(std::format("the server refused every recipient: {}", joined(r.refused, ", ")));
    auto [w, werr] = client->Data();
    if (werr) return fail(why(werr, opts.timeout));
    if (auto [n, err] = w->Write(gopp::as_bytes(message)); err) return fail(why(err, opts.timeout));
    if (auto err = w->Close()) return fail(why(err, opts.timeout));
    if (auto err = client->Quit()) {
        // The server has the message; a failed QUIT doesn't unsend it.
        client->Close();
    }
    return r;
}

std::optional<std::string> SendWarning(const EmailPlan& plan, const SendResult& r) {
    if (r.error) return std::format("warning: the email report wasn't sent through {}: {}", plan.server, *r.error);
    if (!r.refused.empty()) {
        return std::format("warning: the email report through {}: the server refused {}; the other recipients got it", plan.server,
                           joined(r.refused, ", "));
    }
    return std::nullopt;
}

}  // namespace jolt::engine
