#include "engine/output_filter.hpp"

#include "cxx/primitives.hpp"
#include "engine/machine.hpp"

#include <algorithm>
#include <mutex>

namespace jolt::engine {

namespace {
constexpr std::string_view showIncludesNote = "Note: including file:";
}  // namespace

OutputFilter::OutputFilter(std::vector<std::string> secrets, bool msvc_compile, Emit emit)
    : msvc_(msvc_compile), emit_(std::move(emit)) {
    for (auto& s : secrets) {
        if (!s.empty()) secrets_.push_back(std::move(s));
    }
}

void OutputFilter::drain(std::string& pending, bool stderr, bool final) {
    std::size_t cut = pending.size();
    if (!final) {
        // From where a suffix could still become a secret.
        for (const auto& s : secrets_) {
            std::size_t longest = std::min(s.size() - 1, pending.size());
            for (std::size_t n = longest; n > 0; --n) {
                if (pending.size() - n >= cut) break;
                if (std::string_view(pending).substr(pending.size() - n) == std::string_view(s).substr(0, n)) {
                    cut = pending.size() - n;
                    break;
                }
            }
        }
        // Or an unterminated line that is, or could still become, a /showIncludes line.
        if (msvc_) {
            std::size_t nl = pending.rfind('\n');
            std::size_t start = nl == std::string::npos ? 0 : nl + 1;
            std::string_view line = std::string_view(pending).substr(start);
            if (line.starts_with(showIncludesNote) || showIncludesNote.starts_with(line)) cut = std::min(cut, start);
        }
    }
    if (cut == 0) return;
    std::string text = Redact(pending.substr(0, cut), secrets_);
    pending.erase(0, cut);
    if (msvc_) {
        auto taken = cxx::TakeShowIncludes(text);
        includes_.insert(includes_.end(), taken.begin(), taken.end());
    }
    if (text.empty()) return;
    sandbox::AppendOutput(emitted_, text, stderr);
    emit_(text, stderr);
}

void OutputFilter::Write(std::string_view data, bool stderr) {
    std::lock_guard lock(mu_);
    if (closed_) return;
    auto& pending = pending_[stderr ? 1 : 0];
    pending.append(data);
    drain(pending, stderr, false);
}

void OutputFilter::Close() {
    std::lock_guard lock(mu_);
    if (closed_) return;
    closed_ = true;
    drain(pending_[0], false, true);
    drain(pending_[1], true, true);
}

std::vector<sandbox::OutputPart> OutputFilter::Emitted() const {
    std::lock_guard lock(mu_);
    return emitted_;
}

std::vector<std::string> OutputFilter::ShownIncludes() const {
    std::lock_guard lock(mu_);
    return includes_;
}

}  // namespace jolt::engine
