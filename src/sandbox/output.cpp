// A command's output, part by part on the stream it was written to
// (ENGINE-006 rules 7, 8 and 28).
#include "sandbox/sandbox.hpp"

namespace jolt::sandbox {

void AppendOutput(std::vector<OutputPart>& parts, std::string_view data, bool to_stderr) {
    if (data.empty()) return;
    if (!parts.empty() && parts.back().to_stderr == to_stderr) {
        parts.back().data.append(data);
        return;
    }
    parts.push_back(OutputPart{std::string(data), to_stderr});
}

std::string JoinOutput(const std::vector<OutputPart>& parts) {
    std::string s;
    for (const auto& p : parts) s += p.data;
    return s;
}

}  // namespace jolt::sandbox
