#include "ident/java.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"
#include "ident/tree.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>

namespace jolt::ident {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace os = gopp::os;

namespace {

// What javac reads of the environment that changes what it prints.
bool javaVariable(std::string_view n) {
    const auto& v = JavaEnvironmentVariables();
    return std::find(v.begin(), v.end(), n) != v.end();
}

constexpr std::string_view javaHeader = "jolt java toolchain 1";

std::variant<std::string, std::string> queryJavac(const std::string& javac, const EnvOverlay& env) {
    using R = std::variant<std::string, std::string>;
    CountToolchainDiscovery();
    OutputOptions o;
    o.env = env;
    o.unset = JavaEnvironmentVariables();
    o.with_stderr = true;
    std::string failed;
    o.failed_output = &failed;
    auto out = Output({javac, "-version"}, o);
    if (!out) {
        std::string first = failed.substr(0, failed.find('\n'));
        return R(std::in_place_index<1>, std::format("{} -version failed{}", javac, first.empty() ? std::string() : ": " + first));
    }
    auto v = JavacVersion(*out);
    if (!v) return R(std::in_place_index<1>, std::format("{} -version printed \"{}\", not a version", javac, *out));
    return R(std::in_place_index<0>, *v);
}

// queryJavac, kept in dir between runs (IDENT-003), as zig's answer is.
std::variant<std::string, std::string> cachedQueryJavac(const std::string& javac, const EnvOverlay& env, const std::string& dir, bool probe, bool* ran) {
    auto query = [&] {
        if (ran) *ran = true;
        return queryJavac(javac, env);
    };
    const std::string program = ProgramStamp();
    if (dir.empty() || program.empty()) return query();
    const std::string key = std::format("{}\njava\n{}\n", program, javac) + DiscoveryEnvironmentKey(&env, javaVariable);
    const std::string file = filepath::Join(dir, "toolchain-specs", Hex(HashBytes(key))).str();
    std::optional<std::string> stamps;
    if (!InNixStore(javac) || !PathInStore(DiscoveryPath(&env))) stamps = DiscoveryFileStamp(javac);
    auto encode = [&](const std::string& version) {
        std::string out;
        for (std::string_view f : {javaHeader, std::string_view(Hex(HashBytes(key))), std::string_view(version)}) {
            out += f;
            out += '\0';
        }
        if (stamps) out += *stamps + '\0';
        return out;
    };
    if (!probe) {
        if (auto [data, err] = os::ReadFile(file); !err) {
            std::string_view text = gopp::asStringView(data);
            std::vector<std::string_view> fields;
            for (std::size_t k = 0; k < text.size();) {
                std::size_t end = text.find('\0', k);
                if (end == std::string_view::npos) break;
                fields.push_back(text.substr(k, end - k));
                k = end + 1;
            }
            if (fields.size() >= 3) {
                std::string v(fields[2]);
                if (!v.empty() && encode(v) == text && (stamps || !os::Stat(javac).second)) return std::variant<std::string, std::string>(std::in_place_index<0>, v);
            }
        }
    }
    auto q = query();
    if (q.index() == 0) WriteCacheFile(file, encode(std::get<0>(q)));
    return q;
}

}  // namespace

std::optional<std::string> JavacVersion(const std::string& output) {
    for (std::size_t k = 0; k < output.size();) {
        std::size_t nl = output.find('\n', k);
        std::string line = output.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? output.size() : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.starts_with("javac ")) continue;
        std::string v = line.substr(6);
        // javac 21.0.5, or javac 21.0.5-ea; never with a space.
        v = v.substr(0, v.find(' '));
        if (v.empty()) return std::nullopt;
        return v;
    }
    return std::nullopt;
}

const std::vector<std::string>& JavaEnvironmentVariables() {
    static const std::vector<std::string> v = {"JAVA_HOME", "CLASSPATH", "JAVA_TOOL_OPTIONS", "JDK_JAVA_OPTIONS", "_JAVA_OPTIONS"};
    return v;
}

std::variant<Digest, std::string> JavaIdentity(const std::string& version, const std::string& home, WorkspaceIndex& index,
                                               std::vector<std::string>* dirs) {
    return TreeIdentity(home, index, dirs, "the java toolchain", "its home", [&](Encoder& e) {
        e.Field("java-toolchain");
        e.String("java");
        e.String(version);
    });
}

Digest JavaNixIdentity(const std::string& version, const std::vector<std::string>& store_paths) {
    std::vector<std::string> names;
    for (const auto& p : store_paths) names.push_back(filepath::Base(p).str());
    std::sort(names.begin(), names.end());
    Hasher h;
    Encoder e(h);
    e.Field("nix-java-toolchain");
    e.String("java");
    e.String(version);
    e.List(names.size());
    for (const auto& n : names) e.String(n);
    return h.Final();
}

Digest JavaLockIdentity(const Digest& jdk, const std::string& lock) {
    Hasher h;
    Encoder e(h);
    e.Field("java-toolchain-lock");
    e.Bytes(jdk);
    e.String(lock);
    return h.Final();
}

std::variant<JavaToolchain, std::string> DiscoverJava(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir, const EnvOverlay& env,
                                                      const std::string& nix_store_path, bool probe, bool* discovered) {
    JavaToolchain t;
    auto [real, err] = CanonicalPath(exe);
    if (err) return std::format("{} can't be resolved: {}", exe, ErrorMessage(err));
    t.javac = real;
    // The home: the parent of the directory that holds javac (JAVA-001
    // rule 1).
    t.home = filepath::Dir(filepath::Dir(t.javac).str()).str();
    for (const char* p : {"java", "jar"}) {
        if (os::Stat(filepath::Join(t.home, "bin", p).str()).second) return std::format("the JDK {} has no bin/{} beside its javac", t.home, p);
    }
    auto q = cachedQueryJavac(t.javac, env, cache_dir, probe, discovered);
    if (q.index() == 1) return std::get<1>(q);
    t.version = std::get<0>(q);
    if (InNixStore(t.javac)) {
        auto closure = StoreClosureOf(t.javac, "the java toolchain", cache_dir, nix_store_path);
        if (auto* e = std::get_if<std::string>(&closure)) return *e;
        t.store_paths = std::get<std::vector<std::string>>(closure);
        t.identity = JavaNixIdentity(t.version, t.store_paths);
        t.dirs = {t.home};
        return t;
    }
    auto id = JavaIdentity(t.version, t.home, index, &t.dirs);
    if (auto* e = std::get_if<std::string>(&id)) return *e;
    t.identity = std::get<Digest>(id);
    // The shared libraries outside the home that its programs and the JVM
    // load: jobs read them, and they count in its identity, as a perl's
    // libraries do (PERL-001 rule 2).
    std::vector<std::string> objects = {filepath::Join(t.home, "bin", "java").str(), t.javac,
                                        filepath::Join(t.home, "lib", "server", "libjvm.so").str()};
    if (auto [entries, derr] = os::ReadDir(filepath::Join(t.home, "lib").str()); !derr) {
        for (const auto& e : entries) {
            std::string n = e->Name().str();
            if (n.ends_with(".so") && e->Type().IsRegular()) objects.push_back(filepath::Join(t.home, "lib", n).str());
        }
    }
    const std::string under = t.home + "/";
    std::vector<std::string> libs;
    for (const auto& o : objects) {
        for (const auto& lib : SharedLibraries(o, o.ends_with(".so") ? t.javac : std::string())) {
            auto [lreal, lerr] = CanonicalPath(lib);
            const std::string l = lerr ? lib : lreal;
            if (l.starts_with(under) || std::find(libs.begin(), libs.end(), l) != libs.end()) continue;
            libs.push_back(l);
            if (l != lib) t.dirs.push_back(lib);
        }
    }
    if (!libs.empty()) {
        std::sort(libs.begin(), libs.end());
        Hasher h;
        Encoder e(h);
        e.Field("java-toolchain-libraries");
        e.Bytes(t.identity);
        e.List(libs.size());
        for (const auto& l : libs) {
            auto hash = index.Hash(l);
            if (!hash) return std::format("the java toolchain's library {} can't be read", l);
            e.String(l);
            e.Bytes(*hash);
            t.dirs.push_back(l);
        }
        t.identity = h.Final();
    }
    return t;
}

}  // namespace jolt::ident
