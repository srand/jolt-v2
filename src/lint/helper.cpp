// Jolt's lint helper (LINT-001): this executable started as jolt-lint in a
// lint.run job's sandbox, in the root of the task's workspace.
//
//   jolt-lint --mode=check|format [--stdin] --suite=<name> --out=<dir>
//             --report=<file below out> (--file=<path> --name=<name>)...
//             -- <program> <args>...
//
// runs the program on the files: in mode check without --stdin once for
// all of them, otherwise once for each, with the file on its standard input
// with --stdin. An element of args that is exactly ${file} is replaced by
// the files the run checks, and ${file} inside a longer one by the one file
// it checks; with neither, and without --stdin, the files are appended. It
// prints the program's output, and in mode format the diff of each file
// whose formatted content differs, writes <out>/<name>.lint (check) or the
// formatted content at <out>/<name> (format) for each file and the JUnit
// report at <out>/<report>, and exits with 1 when a file failed (LINT-001
// rules 3 to 8).
#include "lint/lint.hpp"
#include "files/paths.hpp"

#include "ident/run.hpp"

#include <gopp/os.hpp>
#include <gopp/syscall.hpp>

#include <format>
#include <map>

namespace jolt::lint {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

struct File {
    std::string path;  // as the program gets it
    std::string name;  // in the artifact and the report
};

struct Options {
    std::string mode = "check";
    bool stdin_ = false;
    std::string suite, out, report;
    std::vector<File> files;
    std::vector<std::string> program;  // the program, then its args
};

struct Result {
    std::string message;  // of the failure; empty if the file passed
    std::string text;     // the failure's text
};

int exitCode(int status) {
    if (status == -1) return 127;
#if defined(_WIN32)
    return status;
#else
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
    if (ws.Exited()) return ws.ExitStatus();
    return 128 + (ws.Signaled() ? static_cast<int>(ws.Signal().value) : 0);
#endif
}

// The helper's findings, the diffs of format, on its stdout; its own
// errors on its stderr. The program's output goes to the stream it printed
// it to as it prints it (ENGINE-006 rules 7 and 28).
void print(const std::string& s) {
    if (!s.empty()) (void)gos::Stdout.WriteString(s);
}
void printErr(const std::string& s) {
    if (!s.empty()) (void)gos::Stderr.WriteString(s);
}

std::optional<std::string> readFile(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

bool writeFile(const std::string& p, const std::string& text) {
    (void)gos::MkdirAll(filepath::Dir(p).str(), 0777);
    return !gos::WriteFile(p, text, 0666);
}

std::string escape(const std::string& s, bool attribute) {
    std::string out;
    for (unsigned char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += attribute ? "&quot;" : "\""; break;
        case '\n': out += attribute ? "&#10;" : "\n"; break;
        case '\t': out += attribute ? "&#9;" : "\t"; break;
        case '\r': out += "&#13;"; break;
        default:
            // A control character XML 1.0 doesn't allow, as a terminal's
            // escape codes.
            if (c < 0x20) out += "\xef\xbf\xbd";
            else out += static_cast<char>(c);
        }
    }
    return out;
}

// The program's arguments for a run on files (rule 3).
std::vector<std::string> command(const Options& o, const std::vector<const File*>& files) {
    std::vector<std::string> argv{o.program.front()};
    bool placed = false;
    for (std::size_t k = 1; k < o.program.size(); ++k) {
        const std::string& a = o.program[k];
        if (a == FileText) {
            for (const File* f : files) argv.push_back(f->path);
            placed = true;
            continue;
        }
        std::size_t at = a.find(FileText);
        if (at == std::string::npos) {
            argv.push_back(a);
            continue;
        }
        std::string s = a;
        for (; at != std::string::npos; at = s.find(FileText, at + files.front()->path.size())) {
            s.replace(at, std::string_view(FileText).size(), files.front()->path);
        }
        argv.push_back(s);
        placed = true;
    }
    if (!placed && !o.stdin_) {
        for (const File* f : files) argv.push_back(f->path);
    }
    return argv;
}

int run(const Options& o) {
    std::vector<Result> results(o.files.size());
    const bool format = o.mode == "format";
    if (!format && !o.stdin_) {
        // One run for the batch (rule 3): its files whose path its output
        // names failed, or all of them when it names none (rule 5).
        std::vector<const File*> all;
        for (const auto& f : o.files) all.push_back(&f);
        int status = -1;
        std::string failed;
        ident::OutputOptions opts;
        opts.with_stderr = true;
        opts.pass_stdout = true;
        opts.pass_stderr = true;
        opts.wait_status = &status;
        opts.failed_output = &failed;
        auto out = ident::Output(command(o, all), opts);
        const std::string output = out ? *out : failed;
        if (status == -1) printErr(std::format("jolt-lint: can't start {}\n", o.program.front()));
        const int code = exitCode(status);
        if (code != 0) {
            bool named = false;
            for (const auto& f : o.files) named = named || output.find(f.path) != std::string::npos;
            for (std::size_t k = 0; k < o.files.size(); ++k) {
                if (named && output.find(o.files[k].path) == std::string::npos) continue;
                results[k] = Result{std::format("exit status {}", code), output};
            }
        }
    } else {
        // One run for each file, one after the other (rule 3).
        for (std::size_t k = 0; k < o.files.size(); ++k) {
            const File& f = o.files[k];
            int status = -1;
            std::string err, failed;
            ident::OutputOptions opts;
            opts.wait_status = &status;
            if (o.stdin_) opts.stdin_file = f.path;
            const std::string formatted = filepath::Join(o.out, f.name).str();
            if (format) {
                // Its standard output is the formatted content (rule 6).
                (void)gos::MkdirAll(filepath::Dir(formatted).str(), 0777);
                opts.stdout_file = formatted;
                opts.with_stderr = false;
                opts.stderr_text = &err;
            } else {
                opts.with_stderr = true;
                opts.pass_stdout = true;
                opts.failed_output = &failed;
            }
            opts.pass_stderr = true;
            auto out = ident::Output(command(o, {&f}), opts);
            const int code = exitCode(status);
            if (!format) {
                const std::string output = out ? *out : failed;
                if (status == -1) printErr(std::format("jolt-lint: can't start {}\n", o.program.front()));
                if (code != 0) results[k] = Result{std::format("exit status {}", code), output};
                continue;
            }
            const auto original = readFile(f.path);
            if (code != 0) {
                // Its output, as in check mode: its stderr went to the
                // helper's as it printed it, and what it printed to stdout
                // goes to the helper's now. The formatted file is the
                // file's own content, as nothing formatted it.
                const std::string printed = readFile(formatted).value_or("");
                std::string output = err + printed;
                print(printed);
                if (status == -1) {
                    const std::string why = std::format("jolt-lint: can't start {}\n", o.program.front());
                    printErr(why);
                    output += why;
                }
                (void)writeFile(formatted, original.value_or(""));
                results[k] = Result{std::format("exit status {}", code), output};
                continue;
            }
            if (!original) {
                const std::string why = std::format("jolt-lint: can't read {}\n", f.path);
                printErr(why);
                results[k] = Result{"not formatted", why};
                continue;
            }
            const std::string after = readFile(formatted).value_or("");
            const std::string diff = UnifiedDiff(f.name, *original, after);
            if (diff.empty()) continue;
            print(diff);
            results[k] = Result{"not formatted", diff};
        }
    }

    // The lint artifact's files (rule 7).
    if (!format) {
        for (const auto& f : o.files) {
            if (!writeFile(filepath::Join(o.out, f.name + ".lint").str(), "")) {
                printErr(std::format("jolt-lint: can't write {}.lint\n", f.name));
                return 1;
            }
        }
    }

    // The JUnit report: one testsuite, one testcase per file (rule 8).
    std::size_t failures = 0;
    for (const auto& r : results) failures += r.message.empty() ? 0 : 1;
    const std::string classname = format ? "lint.format" : "lint.check";
    std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<testsuites>\n";
    xml += std::format("  <testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" errors=\"0\">\n", escape(o.suite, true), o.files.size(), failures);
    for (std::size_t k = 0; k < o.files.size(); ++k) {
        const std::string head = std::format("    <testcase name=\"{}\" classname=\"{}\"", escape(o.files[k].name, true), classname);
        if (results[k].message.empty()) {
            xml += head + "/>\n";
            continue;
        }
        xml += head + ">\n";
        xml += std::format("      <failure message=\"{}\">{}</failure>\n", escape(results[k].message, true), escape(results[k].text, false));
        xml += "    </testcase>\n";
    }
    xml += "  </testsuite>\n</testsuites>\n";
    if (!writeFile(filepath::Join(o.out, o.report).str(), xml)) {
        printErr(std::format("jolt-lint: can't write {}\n", o.report));
        return 1;
    }
    return failures > 0 ? 1 : 0;
}

}  // namespace

std::optional<int> ProgramMain(int argc, char** argv) {
    if (argc < 1 || filepath::Base(argv[0]) != "jolt-lint") return std::nullopt;
    Options o;
    bool program = false;
    for (int k = 1; k < argc; ++k) {
        std::string a = argv[k];
        if (program) {
            o.program.push_back(a);
            continue;
        }
        if (a == "--") {
            program = true;
            continue;
        }
        if (a == "--stdin") {
            o.stdin_ = true;
            continue;
        }
        auto eq = a.find('=');
        std::string key = a.substr(0, eq), value = eq == std::string::npos ? std::string() : a.substr(eq + 1);
        if (key == "--mode") o.mode = value;
        else if (key == "--suite") o.suite = value;
        else if (key == "--out") o.out = value;
        else if (key == "--report") o.report = value;
        else if (key == "--file") o.files.push_back(File{value, value});
        else if (key == "--name" && !o.files.empty()) o.files.back().name = value;
        else {
            printErr(std::format("jolt-lint: unknown option {}\n", a));
            return 2;
        }
    }
    if (o.program.empty() || o.files.empty() || o.out.empty() || o.report.empty()) {
        printErr("jolt-lint: needs --out, --report, at least one --file and a program after --\n");
        return 2;
    }
    return run(o);
}

}  // namespace jolt::lint
