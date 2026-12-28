#include "ident/kept.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"
#include "ident/nix.hpp"

#include <gopp/os.hpp>

#include <algorithm>
#include <format>

namespace jolt::ident {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace os = gopp::os;

KeptAnswer::KeptAnswer(const std::string& kind, std::vector<std::string> programs, const EnvOverlay& env, const std::string& dir,
                       const std::function<bool(std::string_view)>& also)
    : programs_(std::move(programs)), header_(std::format("jolt {} toolchain 1", kind)) {
    const std::string program = ProgramStamp();
    if (dir.empty() || program.empty()) return;
    std::string key = std::format("{}\n{}\n", program, kind);
    for (const auto& p : programs_) key += p + "\n";
    key_ = Hex(HashBytes(key + DiscoveryEnvironmentKey(&env, also)));
    file_ = filepath::Join(dir, "toolchain-specs", key_).str();
    if (std::all_of(programs_.begin(), programs_.end(), InNixStore) && PathInStore(DiscoveryPath(&env))) return;
    stamps_.emplace();
    for (const auto& p : programs_) *stamps_ += (stamps_->empty() ? "" : "\n") + DiscoveryFileStamp(p);
}

std::string KeptAnswer::encode(const std::vector<std::string>& answer) const {
    std::string out;
    auto add = [&](std::string_view field) {
        out += field;
        out += '\0';
    };
    add(header_);
    add(key_);
    for (const auto& f : answer) add(f);
    if (stamps_) add(*stamps_);
    return out;
}

std::optional<std::vector<std::string>> KeptAnswer::Read(std::size_t count) const {
    if (file_.empty()) return std::nullopt;
    auto [data, err] = os::ReadFile(file_);
    if (err) return std::nullopt;
    std::string_view text = gopp::asStringView(data);
    std::vector<std::string> fields;
    for (std::size_t k = 0; k < text.size();) {
        std::size_t end = text.find('\0', k);
        if (end == std::string_view::npos) break;
        fields.emplace_back(text.substr(k, end - k));
        k = end + 1;
    }
    if (fields.size() < count + 2) return std::nullopt;
    std::vector<std::string> answer(fields.begin() + 2, fields.begin() + 2 + static_cast<std::ptrdiff_t>(count));
    if (encode(answer) != text) return std::nullopt;
    if (!stamps_ && !std::all_of(programs_.begin(), programs_.end(), [](const std::string& p) { return !os::Stat(p).second; })) return std::nullopt;
    return answer;
}

void KeptAnswer::Write(const std::vector<std::string>& answer) const {
    if (!file_.empty()) WriteCacheFile(file_, encode(answer));
}

}  // namespace jolt::ident
