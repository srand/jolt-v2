#include "rust/crates.hpp"
#include "files/paths.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/io/fs.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <array>
#include <format>
#include <map>
#include <set>

namespace jolt::rust {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
using dsl::Value;

namespace {

std::string hexOf(const std::array<gopp::byte, 32>& sum) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto b : sum) {
        auto c = static_cast<unsigned char>(b);
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

}  // namespace

std::variant<CratesJob, FieldError> CheckCrates(const cxx::FieldValues& f, const std::string& task,
                                                const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    auto it = f.find("workspace");
    if (it == f.end()) return FieldError{"workspace", std::format("the task \"{}\": {} isn't set", task, n("workspace"))};
    const Value& v = it->second.kind == Value::Kind::list && it->second.items.size() == 1 ? it->second.items.front() : it->second;
    if (!v.producer.empty()) {
        return FieldError{"workspace", std::format("the task \"{}\": {} names a directory of another job's output; it must be a directory of the workspace",
                                                   task, n("workspace"))};
    }
    CratesJob j;
    j.workspace = v.text == "." ? std::string() : v.text;
    while (j.workspace.ends_with("/")) j.workspace.pop_back();
    return j;
}

std::string CratesInput(const CratesJob& j) { return j.workspace.empty() ? std::string("Cargo.lock") : j.workspace + "/Cargo.lock"; }

std::vector<std::string> CratesOutputs() { return {"crates/"}; }

namespace {

// The dl of an alternative registry's config.json (DOWNLOAD-003 rule 4),
// fetched with the credential of its host; an error names the registry.
std::variant<std::string, std::string> registryDl(const std::string& source, const std::string& tmp, const download::Options& o, std::size_t n) {
    using R = std::variant<std::string, std::string>;
    std::string index = source.substr(std::string("sparse+").size());
    if (!index.ends_with("/")) index += "/";
    download::Job j;
    j.method = "GET";
    j.url = index + "config.json";
    j.redirect = "follow";
    j.extract = false;
    j.filename = "config.json";
    const std::string file = filepath::Join(tmp, std::format("registry-{}.json", n)).str();
    if (auto e = download::Fetch(j, file, o)) return R(std::in_place_index<1>, std::format("the registry {}: {}", source, *e));
    auto [data, err] = gos::ReadFile(file);
    (void)gos::Remove(file);
    gopp::json::Value v;
    if (err || gopp::json::Unmarshal(gopp::asStringView(data), &v) || !v.IsObject()) {
        return R(std::in_place_index<1>, std::format("the registry {}: {} isn't a JSON object", source, j.url));
    }
    const gopp::json::Value& dl = v["dl"];
    if (!dl.IsString() || dl.AsString().str().empty()) {
        return R(std::in_place_index<1>, std::format("the registry {}: {} has no dl, the URL of its crates", source, j.url));
    }
    return R(std::in_place_index<0>, dl.AsString().str());
}

}  // namespace

std::optional<std::string> FetchCrates(const std::vector<Crate>& crates, const std::string& dir, const std::string& tmp, const download::Options& o,
                                       const std::string& base_url) {
    std::size_t n = 0;
    std::map<std::string, std::string> dls;  // by source
    std::set<std::string> registries;
    for (const auto& c : crates) {
        const std::string what = std::format("the crate {} {}", c.name, c.version);
        download::Job j;
        j.method = "GET";
        if (c.registry.empty()) {
            j.url = std::format("{}/{}/{}-{}.crate", base_url, c.name, c.name, c.version);
        } else {
            if (!dls.contains(c.registry)) {
                auto dl = registryDl(c.registry, tmp, o, dls.size());
                if (auto* e = std::get_if<1>(&dl)) return std::format("{}: {}", what, *e);
                dls[c.registry] = std::get<0>(dl);
            }
            registries.insert(c.registry);
            j.url = AlternativeCrateURL(dls.at(c.registry), c);
        }
        j.redirect = "follow";
        j.sha256 = c.checksum;
        j.extract = true;
        j.strip = 1;
        // A .crate file is a gzip-compressed tar archive of <name>-<version>/.
        j.filename = std::format("{}-{}.tar.gz", c.name, c.version);
        const std::string file = filepath::Join(tmp, std::format("crate-{}.tar.gz", n++)).str();
        if (auto e = download::Fetch(j, file, o)) {
            // download's error names both checksums for a mismatch.
            return std::format("{}: {} (the checksum of Cargo.lock is {})", what, *e, c.checksum);
        }
        const std::string to = filepath::Join(dir, VendorDir(c)).str();
        if (auto e = download::Unpack(j, file, to)) return std::format("{}: {} can't be unpacked: {}", what, j.url, *e);
        (void)gos::Remove(file);
        // .cargo-checksum.json: each file's SHA-256 and the crate's checksum.
        std::vector<std::pair<std::string, std::string>> sums;
        std::optional<std::string> failed;
        auto werr = filepath::WalkDir(to, [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err) return err;
            if (d->IsDir() || !d->Type().IsRegular()) return nullptr;
            auto [data, rerr] = gos::ReadFile(path);
            if (rerr) {
                failed = std::format("can't read {}", path);
                return rerr;
            }
            auto sum = gopp::sha256::Sum256(std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
            sums.emplace_back(filepath::Rel(to, path).first.str(), hexOf(sum));
            return nullptr;
        });
        if (failed || werr) return std::format("{}: {}", what, failed.value_or(werr ? werr.Error().str() : std::string()));
        if (gos::WriteFile(filepath::Join(to, ".cargo-checksum.json").str(), CargoChecksumJson(sums, c.checksum), 0666)) {
            return std::format("{}: can't write its .cargo-checksum.json", what);
        }
    }
    // The alternative registries cargo jobs replace with the crates.
    if (!registries.empty()) {
        std::string list;
        for (const auto& r : registries) list += r + "\n";
        if (gos::WriteFile(filepath::Join(dir, RegistriesFile).str(), list, 0666)) return std::format("can't write {}", RegistriesFile);
    }
    return std::nullopt;
}

}  // namespace jolt::rust
