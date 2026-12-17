#include "engine/output_filter.hpp"

#include "cxx/primitives.hpp"

#include <algorithm>
#include <mutex>

namespace jolt::engine {

namespace {
constexpr std::string_view showIncludesNote = "Note: including file:";
}  // namespace

OutputFilter::OutputFilter(std::vector<std::string> secrets, bool msvc_compile, Emit emit, bool tidy_job)
    : msvc_(msvc_compile), tidy_(tidy_job), emit_(std::move(emit)) {
    for (auto& s : secrets) {
        if (!s.empty()) secrets_.push_back(std::move(s));
    }
    // Longest first, as Redact replaces them.
    std::sort(secrets_.begin(), secrets_.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
}

void OutputFilter::drain(bool final) {
    const std::string_view all = pending_;
    std::size_t cut = all.size();
    if (!final) {
        // From where a suffix could still become a secret.
        for (const auto& s : secrets_) {
            for (std::size_t n = std::min(s.size() - 1, all.size()); n > 0; --n) {
                if (all.size() - n < cut && all.substr(all.size() - n) == std::string_view(s).substr(0, n)) {
                    cut = all.size() - n;
                    break;
                }
            }
        }
        // Then until stable: not inside an occurrence of a secret, nor inside
        // a /showIncludes line (or the start of one that is still being written).
        for (bool moved = true; moved && cut > 0;) {
            moved = false;
            for (const auto& s : secrets_) {
                for (std::size_t a = all.find(s); a != std::string_view::npos && a < cut; a = all.find(s, a + 1)) {
                    if (a + s.size() > cut) {
                        cut = a;
                        moved = true;
                    }
                }
            }
            if (msvc_ && cut > 0 && all[cut - 1] != '\n') {
                std::size_t start = all.rfind('\n', cut - 1);
                start = start == std::string_view::npos ? 0 : start + 1;
                std::size_t nl = all.find('\n', start);
                std::string_view line = all.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
                if (line.starts_with(showIncludesNote) || (nl == std::string_view::npos && showIncludesNote.starts_with(line))) {
                    cut = start;
                    moved = true;
                }
            }
            // A cxx.tidy job's line is emitted once complete: only then is
            // it known whether it is a summary line.
            if (tidy_ && cut > 0 && all[cut - 1] != '\n') {
                std::size_t start = all.rfind('\n', cut - 1);
                cut = start == std::string_view::npos ? 0 : start + 1;
                moved = true;
            }
        }
    }
    if (cut == 0) return;
    std::string text = pending_.substr(0, cut);
    std::string tags = tags_.substr(0, cut);
    pending_.erase(0, cut);
    tags_.erase(0, cut);
    // Redact's masking, longest secret first, keeping each byte's stream.
    for (const auto& v : secrets_) {
        for (std::size_t at = 0; (at = text.find(v, at)) != std::string::npos;) {
            char tag = tags[at];
            text.replace(at, v.size(), "****");
            tags.replace(at, v.size(), 4, tag);
            at += 4;
        }
    }
    if (msvc_ || tidy_) {
        std::string kept, kept_tags;
        for (std::size_t at = 0; at < text.size();) {
            std::size_t nl = text.find('\n', at);
            std::size_t end = nl == std::string::npos ? text.size() : nl + 1;
            std::string line = text.substr(at, end - at);
            if (tidy_) {
                std::string_view bare = std::string_view(line).substr(0, line.size() - (nl == std::string::npos ? 0 : 1));
                if (!cxx::IsTidySummaryLine(bare)) {
                    kept += line;
                    kept_tags.append(tags, at, end - at);
                }
                at = end;
                continue;
            }
            auto taken = cxx::TakeShowIncludes(line);
            if (taken.empty() && !line.empty()) {
                kept += line;
                kept_tags.append(tags, at, end - at);
            } else {
                includes_.insert(includes_.end(), taken.begin(), taken.end());
            }
            at = end;
        }
        text = std::move(kept);
        tags = std::move(kept_tags);
    }
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = at;
        while (end < text.size() && tags[end] == tags[at]) ++end;
        std::string_view run = std::string_view(text).substr(at, end - at);
        bool err = tags[at] == '1';
        sandbox::AppendOutput(emitted_, run, err);
        emit_(run, err);
        at = end;
    }
}

void OutputFilter::Write(std::string_view data, bool to_stderr) {
    std::lock_guard lock(mu_);
    if (closed_) return;
    pending_.append(data);
    // clang-tidy writes its diagnostics to stdout: a cxx.tidy job's output
    // is all stderr (CXX-010 rule 6).
    tags_.append(data.size(), to_stderr || tidy_ ? '1' : '0');
    drain(false);
}

void OutputFilter::Close() {
    std::lock_guard lock(mu_);
    if (closed_) return;
    closed_ = true;
    drain(true);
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
