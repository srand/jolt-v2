#include "rust/crates.hpp"
#include "files/paths.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/io/fs.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <array>
#include <format>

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

std::optional<std::string> FetchCrates(const std::vector<Crate>& crates, const std::string& dir, const std::string& tmp, const download::Options& o,
                                       const std::string& base_url) {
    std::size_t n = 0;
    for (const auto& c : crates) {
        const std::string what = std::format("the crate {} {}", c.name, c.version);
        download::Job j;
        j.method = "GET";
        j.url = std::format("{}/{}/{}-{}.crate", base_url, c.name, c.name, c.version);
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
    return std::nullopt;
}

}  // namespace jolt::rust
