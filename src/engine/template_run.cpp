// The cmake.template job (CMAKE-004), which Jolt performs itself, as it
// performs a tree job (FILES-001 rule 8): it reads only its template,
// runs no command and no host program, needs no toolchain and takes no
// CPUs of the limit (ENGINE-005).
#include "cmake/template.hpp"
#include "engine/execute.hpp"
#include "engine/job_attempt.hpp"
#include "engine/terminal.hpp"
#include "files/paths.hpp"

#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <map>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;

namespace {

}  // namespace

RunResult Executor::runCMakeTemplate(const RunRequest& req, const std::string& root) {
    RunResult res;
    const dsl::DeclaredJob& job = *req.job;
    auto failNow = [&](const std::string& why) {
        res.error = std::format("{}: {}", req.name, why);
        return res;
    };
    auto t = job.fields.find("template");
    if (t == job.fields.end() || t->second.kind != dsl::Value::Kind::path) return failNow("it has no template");
    const dsl::Value& tmpl = t->second;
    if (job.outputs.size() != 1) return failNow("it writes one file");
    std::map<std::string, std::string> values;
    if (auto v = job.fields.find("values"); v != job.fields.end()) {
        for (const auto& [name, value] : v->second.entries) values[name] = value.Plain();
    }
    // The template as its errors name it: a workspace file by its path
    // relative to the task's recipe directory, a file of a job's output by
    // its path there (rule 5).
    std::string shown = tmpl.text;
    if (tmpl.producer.empty() && !req.task_dir.empty() && shown.starts_with(req.task_dir + "/")) shown = shown.substr(req.task_dir.size() + 1);

    // ---- the fingerprint: its format version and kind, its output path,
    // every entry of values, sorted by name, and its template: a workspace
    // file by its content and executable flag, a file of a job's output by
    // that job's fingerprint and the file's path there. Not the
    // configuration (CMAKE-004 rule 12, IDENT-001).
    ident::JobInfluences inf;
    inf.kind = job.kind;
    auto text1 = [&](std::vector<std::string> parts) {
        ident::Arg arg;
        for (auto& p : parts) arg.push_back({ident::ArgPart::Kind::text, std::move(p), {}});
        inf.run.push_back(std::move(arg));
    };
    for (const auto& [name, value] : values) text1({"value", name, value});
    bool executable = false;
    if (!tmpl.producer.empty()) {
        auto it = req.producers.find(tmpl.producer);
        if (it == req.producers.end()) return failNow(std::format("the template {} isn't another job's output", tmpl.text));
        inf.generated.push_back(ident::GeneratedInput{it->second, tmpl.text});
        text1({"template", ident::Hex(it->second), tmpl.text});
    } else {
        auto id = ident::IdentifyFile(root, tmpl.text, &index_);
        if (auto* err = std::get_if<std::string>(&id)) return failNow(std::format("the template {}", *err));
        ident::FileId fid = std::get<ident::FileId>(id);
        if (fid.link_target || fid.directory) return failNow(std::format("the template {} isn't a file", shown));
        executable = fid.executable;
        // By content and executable flag, not by its path.
        fid.path.clear();
        inf.inputs.push_back(std::move(fid));
        text1({"template"});
    }
    if (lookedUp(req, inf, res)) return res;
    const std::string fp = ident::Hex(res.fingerprint);
    // Once per fingerprint in a build: the same template and values of a
    // task in two configurations are expanded once.
    const auto once = buildingOnce(fp);
    std::lock_guard building(*once);
    if (cache_.Has(fp)) {
        res.hit = true;
        return res;
    }

    // ---- the expansion, outside any sandbox and without a command or
    // CPUs, below the job's own stage.
    JobAttempt attempt(cache_, print_, req, res);
    if (!attempt.Stage(fp, {"out", "tmp"})) return res;
    const std::string& stage = attempt.Dir();
    debug(std::format("run {}", req.name));
    std::string from = Slash(root, tmpl.text);
    if (!tmpl.producer.empty()) {
        from = Slash(Slash(stage, "tmp"), "template");
        if (auto err = cache_.ExtractFile(ident::Hex(req.producers.at(tmpl.producer)), tmpl.text, from)) {
            return attempt.Failed(std::format("the template {} isn't a file of its job's output: {}", tmpl.String(), *err));
        }
        auto [info, serr] = os::Stat(from);
        if (serr) return attempt.Failed(std::format("the template {} can't be read: {}", tmpl.String(), serr.Error().str()));
        if (!info->Mode().IsRegular()) return attempt.Failed(std::format("the template {} isn't a file", tmpl.String()));
        executable = (info->Mode().Perm() & 0111) != 0;
    }
    auto [data, rerr] = os::ReadFile(from);
    if (rerr) return attempt.Failed(std::format("the template {} can't be read: {}", shown, rerr.Error().str()));
    cmake::tmpl::Expanded out = cmake::tmpl::Expand(gopp::asStringView(data), values);
    // A reference without a value fails the job, without its output
    // (rule 5): each by the template's line and its name.
    if (!out.missing.empty()) {
        std::string why;
        for (const auto& m : out.missing) {
            if (!why.empty()) why += "\n";
            why += std::format("{}:{}: no value for {}", shown, m.line, m.name);
        }
        return attempt.Failed(why);
    }
    const std::string& rel = job.outputs.front();
    const std::string at = Slash(Slash(stage, "out"), rel);
    os::MkdirAll(filepath::Dir(at).str(), 0777);
    if (auto werr = os::WriteFile(at, std::string_view(out.text), executable ? 0777 : 0666)) {
        return attempt.Failed(std::format("{} can't be written: {}", rel, werr.Error().str()));
    }
    // Written with the template's executable flag, as configure_file
    // copies the template's permissions, whatever the umask leaves.
    if (executable) os::Chmod(at, 0755);
    return attempt.Store({rel});
}

}  // namespace jolt::engine
