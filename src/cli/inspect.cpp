#include "cli/inspect.hpp"

#include "engine/client_config.hpp"
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "util/text.hpp"

#include <gopp/fmt.hpp>

#include <format>
#include <map>
#include <optional>
#include <string>

namespace jolt::cli {

using namespace gopp;
using engine::Inspection;

namespace {

// ---- text

// Documentation, each of its lines after indent, but for an empty one: a
// line indented in the comment keeps its indentation after it (ENGINE-009
// rule 2).
std::string docText(const std::string& doc, const std::string& indent) {
    std::string o;
    for (std::size_t at = 0; at <= doc.size();) {
        auto nl = doc.find('\n', at);
        if (nl == std::string::npos) nl = doc.size();
        const std::string line = doc.substr(at, nl - at);
        o += (line.empty() ? std::string() : indent) + line + "\n";
        at = nl + 1;
    }
    return o;
}

// A value as recipes write it, with placeholders as ${name}.
std::string text(const dsl::Value& v) {
    switch (v.kind) {
    case dsl::Value::Kind::string: {
        std::string s;
        for (const auto& seg : v.segments) {
            if (seg.kind == dsl::Segment::Kind::text) s += seg.text;
            else if (seg.kind == dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
            else s += seg.text;
        }
        return s;
    }
    case dsl::Value::Kind::path: return v.producer.empty() ? v.text : v.text + " (from " + v.producer + ")";
    case dsl::Value::Kind::placeholder: return "${" + v.text + "}";
    case dsl::Value::Kind::tool: return v.String();  // host.protoc, task protoc@exec (DSL-008)
    case dsl::Value::Kind::list: {
        std::string s = "[";
        for (std::size_t k = 0; k < v.items.size(); ++k) s += (k ? ", " : "") + text(v.items[k]);
        return s + "]";
    }
    case dsl::Value::Kind::map: {
        std::string s = "{";
        for (std::size_t k = 0; k < v.entries.size(); ++k) s += (k ? ", " : "") + v.entries[k].first + " = " + text(v.entries[k].second);
        return s + "}";
    }
    default: return v.String();
    }
}

std::string command(const std::vector<dsl::Value>& args) {
    std::string s;
    for (const auto& a : args) {
        std::string t = text(a);
        if (t.find(' ') != std::string::npos || t.empty()) t = "\"" + t + "\"";
        s += (s.empty() ? "" : " ") + t;
    }
    return s;
}

std::string argText(const ident::Arg& arg, const std::map<std::string, std::string>& producers) {
    std::string s;
    for (const auto& p : arg) {
        switch (p.kind) {
        case ident::ArgPart::Kind::text: s += p.text; break;
        case ident::ArgPart::Kind::placeholder: s += "${" + p.text + "}"; break;
        case ident::ArgPart::Kind::path: s += p.text; break;
        case ident::ArgPart::Kind::generated: {
            auto it = producers.find(ident::Hex(p.producer));
            s += p.text + " (from " + (it == producers.end() ? ident::Hex(p.producer) : it->second) + ")";
            break;
        }
        }
    }
    return s;
}

void influencesText(std::string& o, const Inspection::Job& j) {
    const auto& f = *j.influences;
    o += "      influences\n";
    o += std::format("        format version  {}\n", f.format_version);
    o += std::format("        kind            {}\n        task            {}\n", f.kind, f.task);
    for (const auto& [k, v] : f.params) o += std::format("        param           {} = {}\n", k, text(v));
    for (const auto& [k, v] : f.config_reads) o += std::format("        config          {} = {}\n", k, text(v));
    o += std::format("        target          {}/{}\n        toolchain       {}\n", f.target_os, f.target_arch, ident::Hex(f.toolchain));
    for (const auto& in : f.inputs) o += std::format("        input           {} {}\n", in.path, ident::Hex(in.content));
    for (const auto& g : f.generated) {
        auto it = j.producer_jobs.find(ident::Hex(g.producer));
        o += std::format("        generated       {} from {} {}\n", g.path, it == j.producer_jobs.end() ? "" : it->second, ident::Hex(g.producer));
    }
    for (const auto& h : f.candidate_headers) o += std::format("        candidate       {}\n", h);
    // The command's arguments, then the pseudo-arguments the executor
    // fingerprints after them, each under its own label: steps, the files
    // written before the job runs with their lines, links and a depfile.
    for (std::size_t k = 0; k < f.run.size(); ++k) {
        const auto& a = f.run[k];
        const bool plain = a.size() == 1 && a[0].kind == ident::ArgPart::Kind::text;
        auto after = [&](const std::string& marker) -> std::optional<std::string> {
            if (!plain || !a[0].text.starts_with(marker)) return std::nullopt;
            return a[0].text.substr(marker.size());
        };
        if (!a.empty() && a[0].kind == ident::ArgPart::Kind::text && a[0].text.starts_with(engine::CheckMarker)) {
            // A check's reading version, language and function, then its
            // arguments (CXX-019 rule 14).
            std::string text = a[0].text.substr(engine::CheckMarker.size());
            for (std::size_t n = 1; n < a.size(); ++n) text += " " + a[n].text;
            o += std::format("        check           {}\n", text);
        } else if (auto rest = after(engine::StepMarker)) {
            o += std::format("        step            {}\n", *rest);
        } else if (auto rest = after(engine::LinkMarker)) {
            o += std::format("        link            {}\n", *rest);
        } else if (auto rest = after(engine::DepfileMarker)) {
            o += std::format("        depfile         {}\n", *rest);
        } else if (auto rest = after(engine::FileMarker)) {
            // <name> <line count>, then that many lines.
            const auto space = rest->rfind(' ');
            std::size_t lines = 0;
            if (space != std::string::npos) {
                for (char c : rest->substr(space + 1)) lines = c >= '0' && c <= '9' ? lines * 10 + static_cast<std::size_t>(c - '0') : lines;
            }
            o += std::format("        file            {} ({} lines)\n", space == std::string::npos ? *rest : rest->substr(0, space), lines);
            for (std::size_t n = 0; n < lines && k + 1 < f.run.size(); ++n) {
                o += std::format("          line          {}\n", argText(f.run[++k], j.producer_jobs));
            }
        } else {
            o += std::format("        argument        {}\n", argText(a, j.producer_jobs));
        }
    }
    for (const auto& out : f.outputs) o += std::format("        output          {}\n", out);
    for (const auto& [k, v] : f.env) o += std::format("        env             {}={}\n", k, v);
    for (const auto& [k, d] : f.hosts) o += std::format("        host            {} {}\n", k, ident::Hex(d));
    for (const auto& [k, sp] : f.store_hosts) o += std::format("        host            {} /nix/store/{}/{}\n", k, sp.store_path, sp.path);
    for (const auto& t : f.tools) o += std::format("        tool            {} {}\n", t.name, t.program);
    if (!f.root.empty()) o += std::format("        root            {}\n", f.root);  // SANDBOX-008
    if (!f.salt.empty()) o += std::format("        salt            {}\n", f.salt);
    if (j.base) o += std::format("        base            {}\n", *j.base);
    for (const auto& h : j.include_record) o += std::format("        read            {} {}\n", h.path, ident::Hex(h.hash));
}

// Where a rule param's value came from (ENGINE-009).
std::string originText(const dsl::ValueOrigin& o) {
    static const std::map<std::string, std::string> what = {{"task", "the task"},           {"preset", "the preset"},
                                                            {"class", "the class"},         {"component", "the component"},
                                                            {"base_task", "the base task"}};
    std::string s;
    if (o.kind == "default") s = "the param's default";
    else if (o.kind == "use_block") s = "the use block";
    else if (o.kind == "override") s = std::format("the override of the task \"{}\"", o.name);  // DSL-028
    else if (o.kind == "provided") s = "the value provided by rule." + o.name;
    else s = std::format("{} \"{}\"", what.at(o.kind), o.name);
    s += std::format(" at {} line {}", o.file, o.pos.line);
    if (o.others) s += ", and other contributions";
    return s;
}

std::string render(const Inspection& in, engine::InspectLevel level) {
    std::string o;
    o += std::format("{}  ({} line {})\n", in.task, in.file, in.line);
    if (!in.doc.empty()) o += docText(in.doc, "  ");
    o += "\nParameters\n";
    if (in.params.empty()) o += "  none\n";
    for (const auto& p : in.params) {
        std::string decl = p.name + ": " + p.type;
        if (p.allowed && !p.type.starts_with("enum ")) decl += " in " + text(*p.allowed);  // an enum type lists them itself (DSL-041)
        if (p.range) decl += " in " + p.range->Text();  // DSL-043
        if (p.default_value) decl += " = " + text(*p.default_value);
        o += "  " + decl;
        if (p.value) {
            o += std::format("    {}{}", text(*p.value), !p.from_option.empty() ? " (from " + p.from_option + ")" : p.is_default ? std::string(" (default)") : std::string());
        }
        o += "\n";
        if (!p.doc.empty()) o += docText(p.doc, "      ");
    }
    if (!in.unbound.empty()) {
        std::string names;
        for (const auto& u : in.unbound) names += (names.empty() ? "" : ", ") + u;
        o += std::format("\nSet {} to show the task instance, its dependencies and its jobs.\n", names);
        return o;
    }
    if (!in.has_instance) return o;
    o += std::format("\nInstance\n  {}\n\nConfiguration\n  {}\n", in.instance, in.config);
    for (const auto& [k, v] : in.config_reads) o += std::format("  reads {} = {}\n", k, text(v));
    if (!in.salt.empty()) o += std::format("\nSalt\n  {}\n", in.salt);
    o += "\nDependencies\n";
    if (in.deps.empty()) o += "  none\n";
    for (const auto& d : in.deps) {
        o += "  " + d.instance;
        if (d.private_) o += " (private)";
        if (!d.config.empty()) o += " @" + d.config;
        o += "\n";
    }
    if (!in.tools.empty()) {
        o += "\nTools\n";
        for (const auto& [n, i] : in.tools) o += std::format("  {} = {}\n", n, i);
    }
    if (!in.syslibs.empty()) {
        o += "\nSystem libraries\n";
        for (const auto& [n, libs] : in.syslibs) {
            std::string ls;
            for (const auto& l : libs) ls += (ls.empty() ? "" : ", ") + l;
            o += std::format("  {} ({})\n", n, ls);
        }
    }
    // The checks its evaluation read (ENGINE-009 rule 17).
    if (!in.checks.empty()) {
        o += "\nChecks\n";
        for (const auto& c : in.checks) o += std::format("  {} = {}\n", c.call, c.result);
    }
    // Each rule with its params' values and where they came from.
    o += "\nRules\n";
    if (in.rule_params.empty()) o += "  none\n";
    for (const auto& r : in.rule_params) {
        o += "  " + r.rule + "\n";
        for (const auto& p : r.params) {
            std::string v = text(p.value);
            if (v.empty() && p.value.kind == dsl::Value::Kind::string) v = "\"\"";  // visibly empty
            o += std::format("    {} = {}  from {}\n", p.name, v, originText(p.origin));
        }
    }
    if (!in.per_file.empty()) {
        o += "\nPer-file values\n";
        for (const auto& f : in.per_file) {
            o += "  " + text(f.source) + "\n";
            for (const auto& p : f.params) o += std::format("    {} = {}  from the file block at {} line {}\n", p.name, text(p.value), p.file, p.pos.line);
        }
    }
    o += "\nArtifacts\n";
    if (in.artifacts.empty() && in.session_artifacts.empty()) o += "  none\n";
    // Its named artifacts and its session artifacts, marked session
    // (ENGINE-016 rule 8), by name.
    std::map<std::string, std::pair<const dsl::ArtifactFields*, bool>> all;
    for (const auto& [a, fields] : in.artifacts) all.emplace(a, std::pair{&fields, false});
    for (const auto& [a, fields] : in.session_artifacts) all.emplace(a, std::pair{&fields, true});
    for (const auto& [a, entry] : all) {
        o += "  " + a + (entry.second ? "  (session)" : "") + "\n";
        for (const auto& [f, v] : *entry.first) o += std::format("    {} = {}\n", f, text(v));
    }
    // Jobs from the verbose level on, everything about them at the debug level.
    if (level == engine::InspectLevel::instance) return o;
    // The cluster's settings and the file that set each (DSL-026).
    if (!in.cluster.empty()) {
        o += "\nCluster\n";
        for (const auto& c : in.cluster) o += std::format("  {:<9}  {}  from {}\n", c.name, c.value, c.file);
    }
    o += "\nJobs\n";
    if (in.jobs.empty()) o += "  none\n";
    for (const auto& j : in.jobs) {
        o += "  " + j.name + (j.created_by ? "  (created by " + *j.created_by + ")" : std::string()) + "\n";
        // A job of kind list whose result isn't in the local cache: the jobs
        // it creates are known once it runs (ENGINE-009 rule 16).
        const std::string later = j.creates_when_run ? "  (created when " + j.name + " runs)\n" : std::string();
        if (level == engine::InspectLevel::jobs) {
            o += later;
            continue;
        }
        if (j.fingerprint) {
            o += std::format("      fingerprint  {} ({})\n", *j.fingerprint, j.cached ? "in the local cache" : "not in the local cache");
        } else {
            std::string w;
            for (const auto& x : j.waits_for) w += (w.empty() ? "" : ", ") + x;
            o += std::format("      fingerprint  known only once {} has run\n", w);
        }
        std::vector<std::string> ins;
        for (const auto& i : j.inputs) ins.push_back(text(i));
        std::string is;
        for (const auto& i : ins) is += (is.empty() ? "" : ", ") + i;
        o += "      inputs       " + is + "\n";
        std::string os;
        for (const auto& x : j.outputs) os += (os.empty() ? "" : ", ") + x;
        o += "      outputs      " + os + "\n";
        o += "      command      " + command(j.command) + "\n";
        // When it runs, when that isn't the default (ENGINE-018 rule 10).
        if (j.keep_going) o += "      keep_going   true\n";
        if (j.after_failure) o += "      after_failure true\n";
        if (j.influences) influencesText(o, j);
        o += later;
    }
    return o;
}

// ---- JSON (contracts/inspect.schema.json)

std::string json(const dsl::Value& v) {
    switch (v.kind) {
    case dsl::Value::Kind::boolean: return v.b ? "true" : "false";
    case dsl::Value::Kind::integer:
    case dsl::Value::Kind::size:
    case dsl::Value::Kind::duration: return std::to_string(v.i);
    case dsl::Value::Kind::none: return "null";  // DSL-033
    case dsl::Value::Kind::path:
        return v.producer.empty() ? "{\"path\":" + util::JsonQuote(v.text) + "}" : "{\"path\":" + util::JsonQuote(v.text) + ",\"producer\":" + util::JsonQuote(v.producer) + "}";
    case dsl::Value::Kind::list: {
        std::string s = "[";
        for (std::size_t k = 0; k < v.items.size(); ++k) s += (k ? "," : "") + json(v.items[k]);
        return s + "]";
    }
    case dsl::Value::Kind::map: {
        std::string s = "{";
        for (std::size_t k = 0; k < v.entries.size(); ++k) s += (k ? "," : "") + util::JsonQuote(v.entries[k].first) + ":" + json(v.entries[k].second);
        return s + "}";
    }
    default: return util::JsonQuote(text(v));
    }
}

template <typename Range, typename F>
std::string array(const Range& r, F f) {
    std::string s = "[";
    bool first = true;
    for (const auto& x : r) {
        s += (first ? "" : ",") + f(x);
        first = false;
    }
    return s + "]";
}

std::string influencesJson(const Inspection::Job& j) {
    const auto& f = *j.influences;
    std::string o = "{";
    o += std::format("\"format_version\":{},\"kind\":{},\"task\":{}", f.format_version, util::JsonQuote(f.kind), util::JsonQuote(f.task));
    o += ",\"params\":{" + [&] {
        std::string s;
        for (const auto& [k, v] : f.params) s += (s.empty() ? "" : ",") + util::JsonQuote(k) + ":" + json(v);
        return s;
    }() + "}";
    o += ",\"config_reads\":{" + [&] {
        std::string s;
        for (const auto& [k, v] : f.config_reads) s += (s.empty() ? "" : ",") + util::JsonQuote(k) + ":" + json(v);
        return s;
    }() + "}";
    o += std::format(",\"target_os\":{},\"target_arch\":{},\"toolchain\":{}", util::JsonQuote(f.target_os), util::JsonQuote(f.target_arch), util::JsonQuote(ident::Hex(f.toolchain)));
    o += ",\"inputs\":" + array(f.inputs, [](const ident::FileId& i) { return "{\"path\":" + util::JsonQuote(i.path) + ",\"hash\":" + util::JsonQuote(ident::Hex(i.content)) + "}"; });
    o += ",\"generated\":" + array(f.generated, [&](const ident::GeneratedInput& g) {
        auto it = j.producer_jobs.find(ident::Hex(g.producer));
        return "{\"path\":" + util::JsonQuote(g.path) + ",\"producer\":" + util::JsonQuote(it == j.producer_jobs.end() ? "" : it->second) +
               ",\"producer_fingerprint\":" + util::JsonQuote(ident::Hex(g.producer)) + "}";
    });
    o += ",\"command\":" + array(f.run, [&](const ident::Arg& a) { return util::JsonQuote(argText(a, j.producer_jobs)); });
    o += ",\"outputs\":" + array(f.outputs, [](const std::string& s) { return util::JsonQuote(s); });
    o += ",\"env\":{" + [&] {
        std::string s;
        for (const auto& [k, v] : f.env) s += (s.empty() ? "" : ",") + util::JsonQuote(k) + ":" + util::JsonQuote(v);
        return s;
    }() + "}";
    o += ",\"hosts\":" + array(f.hosts, [](const auto& h) { return "{\"path\":" + util::JsonQuote(h.first) + ",\"hash\":" + util::JsonQuote(ident::Hex(h.second)) + "}"; });
    o += ",\"tools\":{" + [&] {
        std::string s;
        for (const auto& t : f.tools) {
            std::vector<std::string> files;
            for (const auto& g : t.generated) files.push_back(g.path);
            for (const auto& w : t.files) files.push_back(w.path);
            s += (s.empty() ? "" : ",") + util::JsonQuote(t.name) + ":" + array(files, [](const std::string& x) { return util::JsonQuote(x); });
        }
        return s;
    }() + "}";
    if (!f.salt.empty()) o += ",\"salt\":" + util::JsonQuote(f.salt);
    if (!f.candidate_headers.empty()) o += ",\"candidate_headers\":" + array(f.candidate_headers, [](const std::string& s) { return util::JsonQuote(s); });
    if (!j.include_record.empty()) {
        o += ",\"include_record\":" + array(j.include_record, [](const ident::ReadHeader& h) {
            return "{\"path\":" + util::JsonQuote(h.path) + ",\"hash\":" + util::JsonQuote(ident::Hex(h.hash)) + "}";
        });
    }
    if (j.base) o += ",\"base_fingerprint\":" + util::JsonQuote(*j.base);
    return o + "}";
}

std::string originJson(const dsl::ValueOrigin& o) {
    std::string s = "{\"kind\":" + util::JsonQuote(o.kind);
    if (!o.name.empty()) s += ",\"name\":" + util::JsonQuote(o.name);
    if (!o.file.empty()) s += ",\"file\":" + util::JsonQuote(o.file);
    if (o.pos.line > 0) s += ",\"line\":" + std::to_string(o.pos.line);
    return s + ",\"others\":" + (o.others ? "true" : "false") + "}";
}

std::string renderJson(const Inspection& in);

// ---- definitions (jolt inspect rule.|preset.|host.|syslib.<name>)

std::string renderDefinitions(const std::vector<engine::Definition>& defs) {
    std::string o;
    for (const auto& d : defs) {
        if (!o.empty()) o += "\n";
        o += d.kind + "." + d.name;
        if (d.builtin) o += "  (builtin)\n";
        else o += std::format("  ({} line {}{})\n", d.file, d.line, d.workspace.empty() ? "" : ", in the included workspace " + d.workspace);
        if (!d.doc.empty()) o += docText(d.doc, "  ");
        if (d.kind == "rule") {
            o += "\nParameters\n";
            if (d.params.empty()) o += "  none\n";
            for (const auto& p : d.params) {
                std::string decl = p.name + ": " + p.type;
                if (!p.allowed_text.empty()) decl += " in " + p.allowed_text;
                if (p.range) decl += " in " + p.range->Text();  // DSL-043
                if (p.has_default) decl += " = " + p.default_text;
                if (p.per_file) decl += " per_file";
                o += "  " + decl + "\n";
                if (!p.doc.empty()) o += docText(p.doc, "      ");
            }
            if (!d.provides.empty()) {
                o += "\nProvides\n";
                for (const auto& n : d.provides) o += "  " + n + "\n";
            }
        } else if (d.kind == "preset") {
            if (!d.uses.empty()) {
                o += "\nUses\n";
                for (const auto& u : d.uses) o += "  preset." + u + "\n";
            }
            o += "\nValues\n";
            if (d.values.empty()) o += "  none\n";
            for (const auto& v : d.values) o += std::format("  {} {} {}\n", v.name, v.op, v.text);
        } else if (d.kind == "host") {
            if (!d.paths.empty()) {  // DSL-046
                o += "\nPath\n";
                for (const auto& x : d.paths) o += "  " + x + "\n";
            }
            o += "\nDirs\n";
            if (d.dirs.empty()) o += "  none\n";
            for (const auto& x : d.dirs) o += "  " + x + "\n";
        } else if (d.kind == "syslib") {
            if (!d.pkgconfig.empty()) {
                o += "\npkg-config module\n  " + d.pkgconfig + "\n";
            } else {
                o += "\nLibs\n";
                for (const auto& l : d.libs) o += "  " + l + "\n";
            }
        }
    }
    return o;
}

// The bounds of a param's range, as the fields min and max of its JSON
// object (DSL-043 rule 10, contracts/inspect.schema.json); empty without one.
std::string bounds(const std::optional<dsl::IntRange>& range) {
    std::string s;
    if (range && range->min) s += ",\"min\":" + std::to_string(*range->min);
    if (range && range->max) s += ",\"max\":" + std::to_string(*range->max);
    return s;
}

std::string renderDefinitionsJson(const std::vector<engine::Definition>& defs) {
    auto strings = [](const std::vector<std::string>& v) { return array(v, [](const std::string& x) { return util::JsonQuote(x); }); };
    return "{\"definitions\":" + array(defs, [&](const engine::Definition& d) {
               std::string s = "{\"kind\":" + util::JsonQuote(d.kind) + ",\"name\":" + util::JsonQuote(d.name) + ",\"builtin\":" + (d.builtin ? "true" : "false");
               if (!d.workspace.empty()) s += ",\"workspace\":" + util::JsonQuote(d.workspace);
               if (!d.builtin) s += ",\"file\":" + util::JsonQuote(d.file) + ",\"line\":" + std::to_string(d.line);
               s += ",\"doc\":" + util::JsonQuote(d.doc);
               if (d.kind == "rule") {
                   s += ",\"params\":" + array(d.params, [](const engine::Definition::Param& p) {
                            std::string x = "{\"name\":" + util::JsonQuote(p.name) + ",\"type\":" + util::JsonQuote(p.type);
                            if (!p.allowed_text.empty() || p.allowed) x += ",\"allowed\":" + (p.allowed ? json(*p.allowed) : "[" + util::JsonQuote(p.allowed_text) + "]");
                            x += bounds(p.range);
                            if (p.has_default) x += ",\"default\":" + (p.default_value ? json(*p.default_value) : util::JsonQuote(p.default_text));
                            return x + ",\"per_file\":" + (p.per_file ? "true" : "false") + ",\"doc\":" + util::JsonQuote(p.doc) + "}";
                        });
                   s += ",\"provides\":" + strings(d.provides);
               } else if (d.kind == "preset") {
                   s += ",\"values\":" + array(d.values, [](const engine::Definition::PresetValue& v) {
                            return "{\"name\":" + util::JsonQuote(v.name) + ",\"op\":" + util::JsonQuote(v.op) + ",\"value\":" + json(v.value) + "}";
                        });
                   s += ",\"uses\":" + strings(d.uses);
               } else if (d.kind == "host") {
                   s += ",\"dirs\":" + strings(d.dirs);
               } else if (d.kind == "syslib") {
                   if (!d.pkgconfig.empty()) s += ",\"pkgconfig\":" + util::JsonQuote(d.pkgconfig);
                   else s += ",\"libs\":" + strings(d.libs);
               }
               return s + "}";
           }) + "}";
}

std::string renderJson(const Inspection& in) {
    std::string o = "{";
    o += std::format("\"task\":{},\"file\":{},\"line\":{},\"doc\":{}", util::JsonQuote(in.task), util::JsonQuote(in.file), in.line, util::JsonQuote(in.doc));
    o += ",\"parameters\":" + array(in.params, [](const Inspection::Param& p) {
        std::string s = "{\"name\":" + util::JsonQuote(p.name) + ",\"type\":" + util::JsonQuote(p.type) + ",\"doc\":" + util::JsonQuote(p.doc);
        if (p.allowed) s += ",\"allowed\":" + json(*p.allowed);
        s += bounds(p.range);
        if (p.default_value) s += ",\"default\":" + json(*p.default_value);
        if (p.value) s += ",\"value\":" + json(*p.value) + ",\"is_default\":" + (p.is_default ? "true" : "false");
        // A value that -d gives carries the origin of the option (DSL-004 rule 25).
        if (!p.from_option.empty()) s += ",\"origin\":{\"kind\":\"option\",\"name\":" + util::JsonQuote(p.from_option) + ",\"others\":false}";
        return s + "}";
    });
    if (!in.unbound.empty()) o += ",\"unbound\":" + array(in.unbound, [](const std::string& s) { return util::JsonQuote(s); });
    if (in.has_instance) {
        o += ",\"instance\":{";
        o += std::format("\"name\":{},\"config\":{}", util::JsonQuote(in.instance), util::JsonQuote(in.config));
        if (!in.salt.empty()) o += ",\"salt\":" + util::JsonQuote(in.salt);
        o += ",\"config_reads\":{" + [&] {
            std::string s;
            for (const auto& [k, v] : in.config_reads) s += (s.empty() ? "" : ",") + util::JsonQuote(k) + ":" + json(v);
            return s;
        }() + "}";
        o += ",\"dependencies\":" + array(in.deps, [](const Inspection::Dep& d) {
            std::string s = "{\"instance\":" + util::JsonQuote(d.instance) + ",\"private\":" + (d.private_ ? "true" : "false");
            if (!d.config.empty()) s += ",\"config\":" + util::JsonQuote(d.config);
            return s + "}";
        });
        o += ",\"tools\":{" + [&] {
            std::string s;
            for (const auto& [k, v] : in.tools) s += (s.empty() ? "" : ",") + util::JsonQuote(k) + ":" + util::JsonQuote(v);
            return s;
        }() + "}";
        o += ",\"syslibs\":{" + [&] {
            std::string s;
            for (const auto& [k, v] : in.syslibs) s += (s.empty() ? "" : ",") + util::JsonQuote(k) + ":" + array(v, [](const std::string& x) { return util::JsonQuote(x); });
            return s;
        }() + "}";
        // The checks its evaluation read (ENGINE-009 rule 17); absent when
        // it read none.
        if (!in.checks.empty()) {
            o += ",\"checks\":" + array(in.checks, [](const engine::Inspection::Check& c) {
                return "{\"call\":" + util::JsonQuote(c.call) + ",\"result\":" + util::JsonQuote(c.result) + "}";
            });
        }
        o += ",\"rules\":" + array(in.rules, [](const std::string& s) { return util::JsonQuote(s); });
        o += ",\"artifacts\":{" + [&] {
            std::string s;
            // Its named artifacts and its session artifacts, by name
            // (ENGINE-016 rule 8).
            std::map<std::string, const dsl::ArtifactFields*> all;
            for (const auto& [a, fields] : in.artifacts) all.emplace(a, &fields);
            for (const auto& [a, fields] : in.session_artifacts) all.emplace(a, &fields);
            for (const auto& [a, fields] : all) {
                std::string fs;
                for (const auto& [f, v] : *fields) fs += (fs.empty() ? "" : ",") + util::JsonQuote(f) + ":" + json(v);
                s += (s.empty() ? "" : ",") + util::JsonQuote(a) + ":{" + fs + "}";
            }
            return s;
        }() + "}";
        // The names of its session artifacts, absent when it has none
        // (ENGINE-016 rule 8).
        if (!in.session_artifacts.empty()) {
            std::vector<std::string> names;
            for (const auto& [a, _] : in.session_artifacts) names.push_back(a);
            o += ",\"session_artifacts\":" + array(names, [](const std::string& x) { return util::JsonQuote(x); });
        }
        o += ",\"jobs\":" + array(in.jobs, [&](const Inspection::Job& j) {
            std::string s = "{\"kind\":" + util::JsonQuote(j.kind) + ",\"name\":" + util::JsonQuote(j.name);
            s += ",\"inputs\":" + array(j.inputs, [](const dsl::Value& v) { return json(v); });
            s += ",\"outputs\":" + array(j.outputs, [](const std::string& x) { return util::JsonQuote(x); });
            s += ",\"command\":" + array(j.command, [](const dsl::Value& v) { return util::JsonQuote(text(v)); });
            if (j.fingerprint) s += ",\"fingerprint\":" + util::JsonQuote(*j.fingerprint);
            else s += ",\"waits_for\":" + array(j.waits_for, [](const std::string& x) { return util::JsonQuote(x); });
            s += std::string(",\"cached\":") + (j.cached ? "true" : "false");
            if (j.influences) s += ",\"influences\":" + influencesJson(j);
            if (j.created_by) s += ",\"created_by\":" + util::JsonQuote(*j.created_by);  // ENGINE-009 rule 16
            if (j.creates_when_run) s += ",\"creates_when_run\":true";
            // When it runs, absent when false (ENGINE-018 rule 10).
            if (j.keep_going) s += ",\"keep_going\":true";
            if (j.after_failure) s += ",\"after_failure\":true";
            return s + "}";
        });
        o += ",\"rule_params\":" + array(in.rule_params, [](const dsl::RuleParams& r) {
            return "{\"rule\":" + util::JsonQuote(r.rule) + ",\"params\":" + array(r.params, [](const dsl::RuleParamValue& p) {
                       return "{\"name\":" + util::JsonQuote(p.name) + ",\"value\":" + json(p.value) + ",\"origin\":" + originJson(p.origin) + "}";
                   }) + "}";
        });
        o += ",\"per_file\":" + array(in.per_file, [](const dsl::PerFileValues& f) {
            return "{\"source\":" + util::JsonQuote(text(f.source)) + ",\"params\":" + array(f.params, [](const dsl::PerFileValue& p) {
                       return "{\"name\":" + util::JsonQuote(p.name) + ",\"value\":" + json(p.value) + ",\"file\":" + util::JsonQuote(p.file) +
                              ",\"line\":" + std::to_string(p.pos.line) + "}";
                   }) + "}";
        });
        o += "}";
    }
    return o + "}";
}

}  // namespace

int Inspect(const InspectOptions& io, const std::string& cwd, gopp::io::Writer& out, gopp::io::Writer& err) {
    engine::SessionOptions opts;
    opts.cwd = cwd;
    opts.salt = io.salt;
    opts.defaults = io.defaults;                          // DSL-004
    opts.client_config = engine::DefaultClientConfig();  // DSL-026
    // rule.|preset.|host.|syslib.<name> always names a definition.
    if (engine::IsDefinitionRequest(io.request)) {
        engine::DefinitionsResult d = engine::InspectDefinitions(opts, io.request);
        for (const auto& e : d.errors) fmt::Println(err, "{}", e);
        if (d.exit_code != 0) return d.exit_code;
        if (io.json) fmt::Println(out, "{}", renderDefinitionsJson(d.definitions));
        else fmt::Print(out, "{}", renderDefinitions(d.definitions));
        return 0;
    }
    // --salt changes only fingerprints, and --json holds everything: both
    // select the debug level (ENGINE-009).
    auto level = io.verbosity >= 2 || !io.salt.empty() || io.json ? engine::InspectLevel::debug
                 : io.verbosity == 1                              ? engine::InspectLevel::jobs
                                                                  : engine::InspectLevel::instance;
    opts.exits_after = io.exits_after;
    engine::InspectResult r = engine::InspectTask(opts, io.request, level);
    for (const auto& e : r.errors) fmt::Println(err, "{}", e);
    if (r.exit_code != 0) return r.exit_code;
    if (!r.inspection) return 1;
    if (io.json) fmt::Println(out, "{}", renderJson(*r.inspection));
    else fmt::Print(out, "{}", render(*r.inspection, level));
    return 0;
}

}  // namespace jolt::cli
