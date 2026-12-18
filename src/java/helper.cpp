// Jolt's Java helper (JAVA-003, JAVA-004): this executable started as
// jolt-java in a Java job's sandbox.
//
//   jolt-java compile --javac=<javac> --tmp=<dir> --jar=<jar> [--main=<class>]
//             [--cp=<jar>]... [--pp=<jar>]... [--resource=<entry> <file>]...
//             -- <javac arguments>
//   jolt-java bin --out=<dir> --launcher=<path> --os=<os> --main=<class>
//             [--flag=<jvm flag>]... [--lib=<name> <jar>]...
//   jolt-java list|test --java=<java> --tmp=<dir> --console=<jar>
//             (--listing=<file> | --report=<file> [--class=<class>])
//             [--flag=<jvm flag>]... [--scan=<jar>]... [--cp=<jar>]...
//             [--filter=<regex>] [--tags=<expression>]
//
// compile runs javac with -d into the temp directory and packs the
// classes and resources into the jar (JAVA-003 rule 2). bin lays out the
// program's lib/ and launcher (rule 5). list runs the console launcher's
// discover and writes the classes with tests, one per line; test runs its
// execute and writes one JUnit XML report of the reports it wrote
// (JAVA-004 rules 3 and 5).
#include "java/primitives.hpp"
#include "java/xml.hpp"
#include "files/paths.hpp"

#include "ident/run.hpp"

#include <gopp/archive/zip.hpp>
#include <gopp/fmt.hpp>
#include <gopp/io.hpp>
#include <gopp/io/fs.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace jolt::java {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

int exitCode(int status) {
    if (status == -1) return 127;
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
    if (ws.Exited()) return ws.ExitStatus();
    return 128 + (ws.Signaled() ? static_cast<int>(ws.Signal().value) : 0);
}

void print(const std::string& s) { (void)gos::Stdout.WriteString(s); }

#ifdef _WIN32
constexpr const char* listSeparator = ";";
#else
constexpr const char* listSeparator = ":";
#endif

std::string joined(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts) out += (out.empty() ? "" : listSeparator) + p;
    return out;
}

// Runs argv, printing what it prints; its exit code.
int runPrinting(const std::vector<std::string>& argv, std::string* printed = nullptr) {
    ident::OutputOptions opts;
    opts.with_stderr = true;
    int status = -1;
    std::string failed;
    opts.wait_status = &status;
    opts.failed_output = &failed;
    auto out = ident::Output(argv, opts);
    const std::string output = out ? *out : failed;
    print(output);
    if (printed) *printed = output;
    return exitCode(status);
}

struct Options {
    std::string mode;
    std::map<std::string, std::string> one;               // --name=value
    std::map<std::string, std::vector<std::string>> many;  // --cp, --pp, --flag, --scan
    std::vector<std::pair<std::string, std::string>> pairs;  // --resource=<entry> <file>, --lib=<name> <jar>
    std::vector<std::string> args;                         // after --
};

int compile(const Options& o) {
    const std::string tmp = o.one.contains("--tmp") ? o.one.at("--tmp") : std::string(".");
    const std::string classes = filepath::Join(tmp, "classes").str();
    (void)gos::RemoveAll(classes);
    (void)gos::MkdirAll(classes, 0777);
    std::vector<std::string> argv = {o.one.at("--javac"), "-d", classes};
    if (auto it = o.many.find("--cp"); it != o.many.end() && !it->second.empty()) {
        argv.push_back("-cp");
        argv.push_back(joined(it->second));
    }
    if (auto it = o.many.find("--pp"); it != o.many.end() && !it->second.empty()) {
        argv.push_back("--processor-path");
        argv.push_back(joined(it->second));
    }
    argv.insert(argv.end(), o.args.begin(), o.args.end());
    // A long command line goes in an argument file, which javac reads.
    std::size_t length = 0;
    for (const auto& a : argv) length += a.size() + 1;
    if (length > 30000) {
        std::string file;
        for (std::size_t k = 1; k < argv.size(); ++k) {
            std::string q = "\"";
            for (char c : argv[k]) q += c == '\\' || c == '"' ? std::string("\\") + c : std::string(1, c);
            file += q + "\"\n";
        }
        const std::string at = filepath::Join(tmp, "javac.args").str();
        (void)gos::WriteFile(at, file, 0666);
        argv = {argv[0], "@" + at};
    }
    if (int code = runPrinting(argv); code != 0) return code;
    const std::string main = o.one.contains("--main") ? o.one.at("--main") : std::string();
    if (auto e = WriteJar(o.one.at("--jar"), classes, o.pairs, main)) {
        print(*e + "\n");
        return 1;
    }
    return 0;
}

int bin(const Options& o) {
    const std::string out = o.one.at("--out");
    const std::string lib = filepath::Join(out, "lib").str();
    (void)gos::MkdirAll(lib, 0777);
    std::vector<std::string> jars;
    for (const auto& [name, from] : o.pairs) {
        auto [data, err] = gos::ReadFile(from);
        if (err) {
            print(std::format("can't read {}: {}\n", from, err.Error().str()));
            return 1;
        }
        if (auto werr = gos::WriteFile(filepath::Join(lib, name).str(), gopp::asStringView(data), 0644)) {
            print(std::format("can't write lib/{}: {}\n", name, werr.Error().str()));
            return 1;
        }
        jars.push_back(name);
    }
    std::vector<std::string> flags;
    if (auto it = o.many.find("--flag"); it != o.many.end()) flags = it->second;
    const std::string launcher = filepath::Join(out, o.one.at("--launcher")).str();
    (void)gos::MkdirAll(filepath::Dir(launcher).str(), 0777);
    if (auto err = gos::WriteFile(launcher, Launcher(o.one.at("--os"), flags, jars, o.one.at("--main")), 0755)) {
        print(std::format("can't write {}: {}\n", launcher, err.Error().str()));
        return 1;
    }
    (void)gos::Chmod(launcher, 0755);
    return 0;
}

// The console launcher's command: java, the JVM's flags, -jar on the
// launcher, then command and its options.
std::vector<std::string> console(const Options& o, const std::string& command) {
    std::vector<std::string> argv = {o.one.at("--java")};
    // The JVM resolves the host's name from a hosts file of its own, which
    // names it: the launcher's XML reports ask for it, and the sandbox
    // answers no name lookup (SANDBOX-002).
    const std::string tmp = o.one.contains("--tmp") ? o.one.at("--tmp") : std::string(".");
    const std::string hosts = filepath::Join(tmp, "jolt-hosts").str();
    std::string host = "localhost";
    if (auto [name, err] = gos::Hostname(); !err && !name.str().empty()) host = name.str();
    (void)gos::MkdirAll(tmp, 0777);
    if (!gos::WriteFile(hosts, std::format("127.0.0.1 localhost {}\n::1 localhost {}\n", host, host), 0666)) {
        argv.push_back("-Djdk.net.hosts.file=" + hosts);
    }
    if (auto it = o.many.find("--flag"); it != o.many.end()) argv.insert(argv.end(), it->second.begin(), it->second.end());
    argv.push_back("-jar");
    argv.push_back(o.one.at("--console"));
    argv.push_back(command);
    for (const char* a : {"--disable-banner", "--disable-ansi-colors"}) argv.push_back(a);
    if (auto it = o.many.find("--cp"); it != o.many.end() && !it->second.empty()) {
        argv.push_back("--class-path");
        argv.push_back(joined(it->second));
    }
    if (auto cls = o.one.find("--class"); cls != o.one.end()) {
        argv.push_back("--select-class");
        argv.push_back(cls->second);
    } else if (auto it = o.many.find("--scan"); it != o.many.end()) {
        argv.push_back("--scan-class-path");
        argv.push_back(joined(it->second));
    }
    if (auto f = o.one.find("--filter"); f != o.one.end() && !f->second.empty()) {
        argv.push_back("--include-classname");
        argv.push_back(f->second);
    }
    if (auto t = o.one.find("--tags"); t != o.one.end() && !t->second.empty()) {
        argv.push_back("--include-tag");
        argv.push_back(t->second);
    }
    return argv;
}

int list(const Options& o) {
    auto argv = console(o, "discover");
    argv.push_back("--details=flat");
    std::string printed;
    if (int code = runPrinting(argv, &printed); code != 0) return code;
    std::string listing;
    for (const auto& c : ListedClasses(printed)) listing += c + "\n";
    const std::string to = o.one.at("--listing");
    (void)gos::MkdirAll(filepath::Dir(to).str(), 0777);
    if (auto err = gos::WriteFile(to, listing, 0666)) {
        print(std::format("can't write {}: {}\n", to, err.Error().str()));
        return 1;
    }
    return 0;
}

int test(const Options& o) {
    const std::string tmp = o.one.contains("--tmp") ? o.one.at("--tmp") : std::string(".");
    const std::string reports = filepath::Join(tmp, "reports").str();
    (void)gos::RemoveAll(reports);
    (void)gos::MkdirAll(reports, 0777);
    auto argv = console(o, "execute");
    argv.push_back("--details=tree");
    argv.push_back("--reports-dir");
    argv.push_back(reports);
    const int code = runPrinting(argv);
    // The reports it wrote, as one; none if it ran no tests at all, as when
    // the JVM didn't start.
    std::vector<std::string> texts;
    auto [entries, err] = gos::ReadDir(reports);
    if (!err) {
        std::vector<std::string> names;
        for (const auto& e : entries) {
            std::string n = e->Name().str();
            if (n.starts_with("TEST-") && n.ends_with(".xml")) names.push_back(n);
        }
        std::sort(names.begin(), names.end());
        for (const auto& n : names) {
            auto [data, rerr] = gos::ReadFile(filepath::Join(reports, n).str());
            if (!rerr) texts.emplace_back(gopp::asStringView(data));
        }
    }
    if (texts.empty()) return code == 0 ? 1 : code;
    auto merged = ConvertReports(texts);
    if (merged.index() == 1) {
        print("the console launcher's report can't be read: " + std::get<1>(merged) + "\n");
        return code == 0 ? 1 : code;
    }
    const std::string to = o.one.at("--report");
    (void)gos::MkdirAll(filepath::Dir(to).str(), 0777);
    (void)gos::WriteFile(to, std::get<0>(merged), 0666);
    return code;
}

// 1980-01-01 00:00:00 as MS-DOS writes a date, as FILES-002's archives do.
constexpr gopp::uint16 dosDate1980 = (0 << 9) | (1 << 5) | 1;

}  // namespace

std::vector<std::string> ListedClasses(const std::string& output) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (std::size_t k = 0; k < output.size();) {
        std::size_t nl = output.find('\n', k);
        std::string line = output.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? output.size() : nl + 1;
        // <name> ([engine:...]/[class:<name>]/[method:...])
        std::size_t open = line.find("([engine:");
        if (open == std::string::npos) continue;
        std::string uid = line.substr(open + 1);
        if (auto close = uid.rfind(')'); close != std::string::npos) uid.resize(close);
        std::vector<std::string> segments;
        for (std::size_t at = 0; at < uid.size();) {
            if (uid[at] != '[') break;
            std::size_t end = uid.find(']', at);
            if (end == std::string::npos) break;
            segments.push_back(uid.substr(at + 1, end - at - 1));
            at = end + 1;
            if (at < uid.size() && uid[at] == '/') ++at;
        }
        for (std::size_t s = 0; s + 1 < segments.size(); ++s) {
            const std::string& seg = segments[s];
            std::string cls;
            if (seg.starts_with("class:")) cls = seg.substr(6);
            else if (seg.starts_with("runner:")) cls = seg.substr(7);
            if (cls.empty()) continue;
            // A test or a container below the class: the class has tests
            // only if a line below it is a test, which every line with a
            // method, test or test-template segment is.
            bool test = false;
            for (std::size_t t = s + 1; t < segments.size(); ++t) {
                const std::string& below = segments[t];
                if (below.starts_with("method:") || below.starts_with("test:") || below.starts_with("test-template:") ||
                    below.starts_with("test-factory:")) {
                    test = true;
                }
            }
            if (test && seen.insert(cls).second) out.push_back(cls);
            break;
        }
    }
    return out;
}

std::variant<std::string, std::string> ConvertReports(const std::vector<std::string>& reports) {
    using R = std::variant<std::string, std::string>;
    struct Case {
        std::string name, time, body;
        bool failed = false, skipped = false, error = false;
    };
    std::vector<std::string> order;
    std::map<std::string, std::vector<Case>> byClass;
    for (const auto& text : reports) {
        auto parsed = xml::Parse(text);
        if (parsed.index() == 1) return R(std::in_place_index<1>, std::get<1>(parsed));
        const xml::Element& root = *std::get<0>(parsed);
        std::vector<const xml::Element*> suites;
        if (root.name == "testsuite") suites.push_back(&root);
        else if (root.name == "testsuites") suites = root.Children("testsuite");
        else return R(std::in_place_index<1>, std::format("its root element is <{}>, not <testsuite>", root.name));
        for (const auto* s : suites) {
            for (const auto* tc : s->Children("testcase")) {
                Case c;
                std::string cls = tc->attributes.contains("classname") ? tc->attributes.at("classname") : std::string();
                std::string name = tc->attributes.contains("name") ? tc->attributes.at("name") : std::string();
                // The method's name, without its parameter list.
                if (auto paren = name.find('('); paren != std::string::npos && paren > 0) name.resize(paren);
                c.name = name;
                c.time = tc->attributes.contains("time") ? tc->attributes.at("time") : std::string("0");
                for (const char* kind : {"failure", "error"}) {
                    if (const xml::Element* f = tc->Child(kind)) {
                        c.failed = true;
                        c.error = std::string(kind) == "error";
                        std::string message = f->attributes.contains("message") ? f->attributes.at("message") : std::string();
                        std::string type = f->attributes.contains("type") ? f->attributes.at("type") : std::string();
                        c.body = std::format("      <failure message=\"{}\" type=\"{}\">{}</failure>\n", xml::Escape(message), xml::Escape(type),
                                             xml::Escape(f->text));
                        break;
                    }
                }
                if (const xml::Element* sk = tc->Child("skipped"); sk && !c.failed) {
                    c.skipped = true;
                    std::string message = sk->attributes.contains("message") ? sk->attributes.at("message") : std::string();
                    c.body = std::format("      <skipped message=\"{}\"/>\n", xml::Escape(message));
                }
                if (!byClass.contains(cls)) order.push_back(cls);
                byClass[cls].push_back(std::move(c));
            }
        }
    }
    std::sort(order.begin(), order.end());
    std::size_t tests = 0, failures = 0;
    std::string suites;
    for (const auto& cls : order) {
        const auto& cases = byClass.at(cls);
        std::size_t f = 0, sk = 0;
        double time = 0;
        std::string body;
        for (const auto& c : cases) {
            f += c.failed;
            sk += c.skipped;
            try {
                time += std::stod(c.time);
            } catch (const std::exception&) {
            }
            std::string head = std::format("    <testcase name=\"{}\" status=\"run\" result=\"{}\" time=\"{}\" classname=\"{}\"", xml::Escape(c.name),
                                           c.skipped ? "skipped" : "completed", xml::Escape(c.time), xml::Escape(cls));
            body += c.body.empty() ? head + " />\n" : head + ">\n" + c.body + "    </testcase>\n";
        }
        tests += cases.size();
        failures += f;
        suites += std::format("  <testsuite name=\"{}\" tests=\"{}\" failures=\"{}\" disabled=\"0\" skipped=\"{}\" errors=\"0\" time=\"{:.3f}\">\n{}  </testsuite>\n",
                              xml::Escape(cls), cases.size(), f, sk, time, body);
    }
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out += std::format("<testsuites tests=\"{}\" failures=\"{}\" disabled=\"0\" errors=\"0\" time=\"0\" name=\"AllTests\">\n", tests, failures);
    out += suites;
    out += "</testsuites>\n";
    return R(std::in_place_index<0>, out);
}

std::string Launcher(const std::string& os, const std::vector<std::string>& jvm_flags, const std::vector<std::string>& jars,
                     const std::string& main_class) {
    if (os == "windows") {
        std::string cp;
        for (const auto& j : jars) cp += (cp.empty() ? "" : ";") + std::string("%LIB%\\") + j;
        std::string flags;
        for (const auto& f : jvm_flags) flags += " \"" + f + "\"";
        return std::format("@echo off\r\nsetlocal\r\nset \"LIB=%~dp0lib\"\r\nif defined JAVA_HOME (set \"JAVA=%JAVA_HOME%\\bin\\java.exe\") else (set "
                           "\"JAVA=java\")\r\n\"%JAVA%\"{} -cp \"{}\" {} %*\r\n",
                           flags, cp, main_class);
    }
    auto quote = [](const std::string& s) {
        std::string q = "'";
        for (char c : s) q += c == '\'' ? std::string("'\\''") : std::string(1, c);
        return q + "'";
    };
    std::string cp;
    for (const auto& j : jars) cp += (cp.empty() ? "" : ":") + std::string("$lib/") + j;
    std::string flags;
    for (const auto& f : jvm_flags) flags += " " + quote(f);
    // Only the shell's own commands: the jars are found relative to the
    // launcher's location, without dirname or readlink.
    return std::format("#!/bin/sh\n"
                       "case \"$0\" in\n"
                       "  */*) here=\"${{0%/*}}\" ;;\n"
                       "  *) here=. ;;\n"
                       "esac\n"
                       "lib=\"$here/lib\"\n"
                       "if [ -n \"$JAVA_HOME\" ]; then java=\"$JAVA_HOME/bin/java\"; else java=java; fi\n"
                       "exec \"$java\"{} -cp \"{}\" {} \"$@\"\n",
                       flags, cp, quote(main_class));
}

std::optional<std::string> WriteJar(const std::string& to, const std::string& dir, const std::vector<std::pair<std::string, std::string>>& resources,
                                    const std::string& main_class) {
    namespace zip = gopp::zip;
    // The entries, by name: the classes below dir, then the resources.
    std::map<std::string, std::string> files;
    std::set<std::string> dirs;
    auto addDirs = [&](const std::string& name) {
        for (std::size_t at = name.find('/'); at != std::string::npos; at = name.find('/', at + 1)) dirs.insert(name.substr(0, at + 1));
    };
    auto err = gopp::filepath::WalkDir(dir, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error e) -> gopp::error {
        if (e) return e;
        if (d->IsDir()) return nullptr;
        auto [rel, rerr] = gopp::filepath::Rel(dir, p);
        if (rerr) return rerr;
        std::string name = gopp::filepath::ToSlash(rel).str();
        files[name] = std::string(p);
        return nullptr;
    });
    if (err) return std::format("the classes can't be read: {}", err.Error().str());
    if (!main_class.empty()) {
        std::string cls = main_class;
        std::replace(cls.begin(), cls.end(), '.', '/');
        if (!files.contains(cls + ".class")) {
            return std::format("the main class {} isn't in the jar: no {}.class was compiled", main_class, cls);
        }
    }
    for (const auto& [entry, file] : resources) {
        std::string name = entry;
        std::replace(name.begin(), name.end(), '\\', '/');
        files[name] = file;
    }
    for (const auto& [name, _] : files) addDirs(name);
    std::string manifest = "Manifest-Version: 1.0\r\nCreated-By: Jolt\r\n";
    if (!main_class.empty()) manifest += "Main-Class: " + main_class + "\r\n";
    manifest += "\r\n";
    files.erase("META-INF/MANIFEST.MF");
    dirs.erase("META-INF/");

    (void)gos::MkdirAll(filepath::Dir(to).str(), 0777);
    auto [f, cerr] = gos::Create(to);
    if (cerr) return std::format("{} can't be written: {}", to, cerr.Error().str());
    auto zw = zip::NewWriter(f);
    auto entry = [&](const std::string& name, const std::optional<std::string>& content) -> std::optional<std::string> {
        zip::FileHeader h;
        h.Name = gopp::string(name);
        h.ModifiedDate = dosDate1980;
        h.ModifiedTime = 0;
        h.Method = content ? zip::Deflate : zip::Store;
        gopp::fs::FileMode mode(content ? 0644 : 0755);
        if (!content) mode = mode | gopp::fs::ModeDir;
        h.SetMode(mode);
        auto [w, werr] = zw->CreateHeader(h);
        if (werr) return std::format("{} can't be packed: {}", name, werr.Error().str());
        if (content) {
            if (auto [n, e] = gopp::io::WriteString(*w, *content); e) return std::format("{} can't be packed: {}", name, e.Error().str());
        }
        return std::nullopt;
    };
    // The manifest first, as java -jar and JarInputStream find it; then
    // every other entry in sorted order, each directory before what it holds.
    if (auto e = entry("META-INF/", std::nullopt)) return e;
    if (auto e = entry("META-INF/MANIFEST.MF", manifest)) return e;
    std::map<std::string, std::optional<std::string>> all;
    for (const auto& d : dirs) all[d] = std::nullopt;
    for (const auto& [name, file] : files) {
        auto [data, rerr] = gos::ReadFile(file);
        if (rerr) return std::format("{} can't be read: {}", file, rerr.Error().str());
        all[name] = std::string(gopp::asStringView(data));
    }
    for (const auto& [name, content] : all) {
        if (auto e = entry(name, content)) return e;
    }
    if (auto e = zw->Close()) return std::format("{} can't be written: {}", to, e.Error().str());
    if (auto e = f->Close()) return std::format("{} can't be written: {}", to, e.Error().str());
    return std::nullopt;
}

std::optional<int> ProgramMain(int argc, char** argv) {
    if (argc < 2 || filepath::Base(argv[0]) != "jolt-java") return std::nullopt;
    Options o;
    o.mode = argv[1];
    bool rest = false;
    for (int k = 2; k < argc; ++k) {
        std::string a = argv[k];
        if (rest) {
            o.args.push_back(a);
            continue;
        }
        if (a == "--") {
            rest = true;
            continue;
        }
        auto eq = a.find('=');
        std::string key = a.substr(0, eq), value = eq == std::string::npos ? std::string() : a.substr(eq + 1);
        if (key == "--resource" || key == "--lib") {
            if (k + 1 >= argc) {
                (void)gopp::fmt::Print(gos::Stderr, "jolt-java: {} needs a file after it\n", a);
                return 2;
            }
            o.pairs.emplace_back(value, argv[++k]);
        } else if (key == "--cp" || key == "--pp" || key == "--flag" || key == "--scan") {
            o.many[key].push_back(value);
        } else if (key == "--javac" || key == "--tmp" || key == "--jar" || key == "--main" || key == "--out" || key == "--launcher" || key == "--os" ||
                   key == "--java" || key == "--console" || key == "--listing" || key == "--report" || key == "--class" || key == "--filter" ||
                   key == "--tags") {
            o.one[key] = value;
        } else {
            (void)gopp::fmt::Print(gos::Stderr, "jolt-java: unknown option {}\n", a);
            return 2;
        }
    }
    auto need = [&](std::initializer_list<const char*> keys) {
        for (const char* k : keys) {
            if (!o.one.contains(k)) {
                (void)gopp::fmt::Print(gos::Stderr, "jolt-java {}: {} is missing\n", o.mode, k);
                return false;
            }
        }
        return true;
    };
    if (o.mode == "compile") return need({"--javac", "--jar"}) ? compile(o) : 2;
    if (o.mode == "bin") return need({"--out", "--launcher", "--os", "--main"}) ? bin(o) : 2;
    if (o.mode == "list") return need({"--java", "--console", "--listing"}) ? list(o) : 2;
    if (o.mode == "test") return need({"--java", "--console", "--report"}) ? test(o) : 2;
    (void)gopp::fmt::Print(gos::Stderr, "jolt-java: unknown mode \"{}\"\n", o.mode);
    return 2;
}

}  // namespace jolt::java
