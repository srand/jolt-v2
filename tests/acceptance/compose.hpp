// Checks of builtin rules composing within one task (DSL-008, rule 35;
// DSL-008-S51): a later use line's job reads, as its input, a file or
// directory that a job of an earlier use line of the same task produces,
// and waits for that job.
#pragma once

#include "engine/session.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>

#include <format>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace jolt::testing {

// The jobs of a kind that the task instance declares, in the order its
// rules declare them.
inline std::vector<const dsl::DeclaredJob*> DeclaredJobs(const engine::SessionResult& r, const std::string& instance, const std::string& kind) {
    std::vector<const dsl::DeclaredJob*> out;
    for (const auto& i : r.instances) {
        if (i.name != instance) continue;
        for (const auto& j : i.jobs) {
            if (j.kind == kind) out.push_back(&j);
        }
    }
    return out;
}

// Whether a value names an output of the job with the id producer: a path
// it produces, a string with such a path, or a list holding one.
inline bool NamesOutputOf(const dsl::Value& v, const std::string& producer) {
    if (v.kind == dsl::Value::Kind::path && v.producer == producer) return true;
    for (const auto& seg : v.segments) {
        if (seg.kind == dsl::Segment::Kind::path && seg.producer == producer) return true;
    }
    for (const auto& item : v.items) {
        if (NamesOutputOf(item, producer)) return true;
    }
    return false;
}

// Whether consumer reads a file or directory that producer produces: as one
// of its inputs, in its command, or in a field of its primitive.
inline bool ReadsOutputOf(const dsl::DeclaredJob& consumer, const dsl::DeclaredJob& producer) {
    for (const auto& v : consumer.inputs) {
        if (NamesOutputOf(v, producer.id)) return true;
    }
    for (const auto& v : consumer.run) {
        if (NamesOutputOf(v, producer.id)) return true;
    }
    for (const auto& [name, v] : consumer.fields) {
        if (NamesOutputOf(v, producer.id)) return true;
    }
    return false;
}

// The jobs that ran in the build (not found in a cache) whose names, as
// the build prints them ("<instance> <kind> <output>"), start with prefix.
inline std::vector<const engine::JobInfo*> RanJobs(const engine::SessionResult& r, const std::string& prefix) {
    std::vector<const engine::JobInfo*> out;
    for (const auto& j : r.jobs) {
        if (j.kind == "job" && j.name.starts_with(prefix)) out.push_back(&j);
    }
    return out;
}

// Whether the job that ran under the name prefix first finished before the
// one under then started: then waited for first.
inline bool RanBefore(const engine::SessionResult& r, const std::string& first, const std::string& then) {
    auto a = RanJobs(r, first), b = RanJobs(r, then);
    if (a.size() != 1 || b.size() != 1) return false;
    return a[0]->finished != 0 && a[0]->finished < b[0]->started;
}

// Whether the job that ran under the name first finished before every job
// whose name starts with prefix started, and there is at least one.
inline bool RanBeforeAll(const engine::SessionResult& r, const std::string& first, const std::string& prefix) {
    auto a = RanJobs(r, first), b = RanJobs(r, prefix);
    if (a.size() != 1 || b.empty() || a[0]->finished == 0) return false;
    for (const auto* j : b) {
        if (a[0]->finished >= j->started) return false;
    }
    return true;
}

// Workspace rules that read what an earlier use line provides, through a
// path param (DSL-008-S51), with the test program as host jolttest (which a
// workspace defines once, with "host jolttest"): test.copy copies a file,
// and test.read reads a file or directory as its input and writes "seen".
inline const char* const readRules = R"(rule test.copy {
  param file: path
  use host.jolttest
  job {
    inputs  = [file]
    outputs = ["copy"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", file, "${out}/copy"]
  }
  export copied {
    file: path = outputs("copy")[0]
  }
}

rule test.read {
  param input: path
  use host.jolttest
  job {
    inputs  = [input]
    outputs = ["seen"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/seen", "seen"]
  }
  export seen {
    file: path = outputs("seen")[0]
  }
}
)";

// The SHA-256 of data, in lower-case hexadecimal, as http.sha256 takes it.
inline std::string Sha256Hex(const std::string& data) {
    auto sum = gopp::sha256::Sum256(data);
    std::string hex;
    for (auto c : sum) hex += std::format("{:02x}", c);
    return hex;
}

// A gzip-compressed tar of files, each by its path in the archive, with
// mode 0644, or 0755 for those in executable.
inline std::string TarGz(const std::map<std::string, std::string>& files, const std::set<std::string>& executable = {}) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    for (const auto& [name, text] : files) {
        tar::Header h;
        h.Name = gopp::string(name);
        h.Typeflag = tar::TypeReg;
        h.Mode = executable.contains(name) ? 0755 : 0644;
        h.Size = static_cast<gopp::int64>(text.size());
        (void)tw->WriteHeader(h);
        (void)gopp::io::WriteString(*tw, text);
    }
    (void)tw->Close();
    (void)zw->Close();
    return std::string(gopp::asStringView(buf->Bytes()));
}

}  // namespace jolt::testing
