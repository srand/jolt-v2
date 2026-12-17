#include "cli/complete.hpp"

#include "engine/build_mode.hpp"
#include "engine/session.hpp"

#include <algorithm>
#include <set>

namespace jolt::cli {

namespace {

constexpr auto npos = std::string::npos;

std::string firstLine(const std::string& s) { return s.substr(0, s.find('\n')); }

std::string described(const std::string& candidate, const std::string& description) {
    return description.empty() ? candidate : candidate + "\t" + description;
}

// A value as a request writes it (DSL-004 rule 8): quoted if it holds ',',
// ':', '@', a quote or white space; with single quotes, or with double
// quotes if it holds a single quote.
std::string quoted(const std::string& v) {
    if (v.find_first_of(",:@'\" \t\n\r\v\f") == npos) return v;
    if (v.find('\'') == npos) return "'" + v + "'";
    return "\"" + v + "\"";
}

// A parameter's description (rule 13): its type, its default if it has one,
// and the first line of its documentation.
std::string paramDescription(const engine::CompletionData::Param& p) {
    std::string d = p.type;
    if (p.default_text) d += " = " + *p.default_text;
    if (auto doc = firstLine(p.doc); !doc.empty()) d += "  " + doc;
    return d;
}

// The values a parameter offers (rule 7): its allowed values in the order
// declared, true and false for a bool that lists none, otherwise none.
std::vector<std::string> valuesOf(const engine::CompletionData::Param& p) {
    if (p.allowed) return *p.allowed;
    if (p.is_bool) return {"true", "false"};
    return {};
}

// Whether a value typed in full is one the parameter takes (rule 14).
bool valueTaken(const engine::CompletionData::Param& p, const std::string& v) {
    if (p.allowed) return std::find(p.allowed->begin(), p.allowed->end(), v) != p.allowed->end();
    if (p.is_bool) return v == "true" || v == "false";
    return true;
}

class Completer {
public:
    Completer(CompleteFor what, const std::string& word, const std::string& cwd, const std::vector<std::pair<std::string, std::string>>& defaults)
        : what_(what), word_(word), defaults_(defaults) {
        opts_.cwd = cwd;
        opts_.logs = false;
        // Never the shared cache or the scheduler (rule 15).
        opts_.mode = engine::BuildMode::local_only;
    }

    CompleteResult Run() {
        // Not inside a workspace, or a recipe with an error: nothing (rule 14).
        data_ = engine::LoadCompletionData(opts_);
        if (data_.exit_code != 0) return {};
        const std::size_t sep = word_.find_first_of(":@");
        if (sep == npos) {
            names();
            return std::move(res_);
        }
        const std::string task = word_.substr(0, sep);
        auto it = std::find_if(data_.tasks.begin(), data_.tasks.end(), [&](const auto& t) { return t.name == task; });
        if (it == data_.tasks.end() || it->params_error) return {};
        task_ = &*it;
        if (word_[sep] == '@') afterAt(sep);
        else afterColon(sep);
        return std::move(res_);
    }

private:
    // Task names, and for jolt inspect the definitions (rules 4 and 5).
    void names() {
        const bool dflt = what_ == CompleteFor::default_option;
        for (const auto& t : data_.tasks) {
            if (!t.name.starts_with(word_)) continue;
            // -d binds a parameter: the task's name with its colon.
            res_.candidates.push_back(described(t.name + (dflt ? ":" : ""), firstLine(t.doc)));
            res_.no_space = true;
        }
        if (what_ != CompleteFor::inspect) return;
        for (const auto& d : data_.definitions) {
            if (d.name.starts_with(word_)) res_.candidates.push_back(described(d.name, firstLine(d.doc)));
        }
    }

    const engine::CompletionData::Param* param(const std::string& name) const {
        for (const auto& p : task_->params) {
            if (p.name == name) return &p;
        }
        return nullptr;
    }

    // After the task's colon or a binding's comma: the parameters not yet
    // bound, then values, configurations or outputs (rules 6 to 9).
    void afterColon(std::size_t sep) {
        std::set<std::string> bound;
        std::size_t q = sep + 1;
        for (bool first = true;; first = false) {
            const std::size_t e = word_.find_first_of(",@:=", q);
            if (e == npos) {
                const std::string typed = word_.substr(q);
                for (const auto& p : task_->params) {
                    if (bound.contains(p.name) || !p.name.starts_with(typed)) continue;
                    res_.candidates.push_back(described(word_.substr(0, q) + p.name + "=", paramDescription(p)));
                    res_.no_space = true;
                }
                // After the task's colon, a job's output when no parameter
                // starts with the typed text (rule 9).
                if (first && res_.candidates.empty()) outputs(sep);
                return;
            }
            if (word_[e] != '=') {
                // Not a binding: after the task's colon, an output.
                if (first) outputs(sep);
                return;
            }
            const std::string name = word_.substr(q, e - q);
            const auto* p = param(name);
            if (!p || bound.contains(name)) return;
            const std::size_t v = e + 1;
            std::string raw;
            std::size_t end = npos;
            if (v < word_.size() && (word_[v] == '\'' || word_[v] == '"')) {
                const std::size_t close = word_.find(word_[v], v + 1);
                if (close == npos || close + 1 == word_.size()) return values(*p, v);
                raw = word_.substr(v + 1, close - v - 1);
                end = close + 1;
                if (word_[end] != ',' && word_[end] != '@' && word_[end] != ':') return;
            } else {
                end = word_.find_first_of(",@:", v);
                if (end == npos) return values(*p, v);
                raw = word_.substr(v, end - v);
            }
            if (!valueTaken(*p, raw)) return;
            bound.insert(name);
            if (word_[end] == ',') {
                q = end + 1;
                continue;
            }
            if (word_[end] == '@') return afterAt(end);
            return outputs(end);  // after a second colon
        }
    }

    // A parameter's values whose text starts with what follows v (rule 7).
    void values(const engine::CompletionData::Param& p, std::size_t v) {
        const std::string typed = word_.substr(v);
        for (const auto& value : valuesOf(p)) {
            const std::string text = quoted(value);
            if (!text.starts_with(typed)) continue;
            res_.candidates.push_back(word_.substr(0, v) + text);
            res_.no_space = true;
            res_.keep_order = true;
        }
    }

    // After the '@' at: the configurations, or the outputs after the
    // configuration's colon (rules 8 and 9). The value of -d completes no
    // configuration.
    void afterAt(std::size_t at) {
        if (what_ == CompleteFor::default_option) return;
        const std::string typed = word_.substr(at + 1);
        if (auto colon = typed.find(':'); colon != npos) return outputs(at + 1 + colon);
        for (const auto& c : data_.configs) {
            if (!c.name.starts_with(typed)) continue;
            std::string d;
            for (const auto* part : {&c.os, &c.arch, &c.toolchain}) {
                if (!part->empty()) d += (d.empty() ? "" : " ") + *part;
            }
            res_.candidates.push_back(described(word_.substr(0, at + 1) + c.name, d));
            res_.no_space = true;
        }
    }

    // The outputs of the jobs of the task instance the word names before
    // the colon at, one directory level at a time; jolt build only (rules
    // 9 and 10). Those of the jobs jolt inspect -v shows: the jobs created
    // from a creating job's artifact in the local cache too.
    void outputs(std::size_t colon) {
        if (what_ != CompleteFor::build) return;
        const std::string request = word_.substr(0, colon);
        const std::string typed = word_.substr(colon + 1);
        engine::SessionOptions o = opts_;
        o.defaults = defaults_;
        engine::InspectResult r = engine::InspectTask(o, request, engine::InspectLevel::jobs);
        if (r.exit_code != 0 || !r.inspection || !r.inspection->has_instance || !r.inspection->unbound.empty()) return;
        std::set<std::string> seen;
        for (const auto& out : r.inspection->outputs) {
            if (!out.starts_with(typed)) continue;
            const std::size_t slash = out.find('/', typed.size());
            const std::string c = slash == npos ? out : out.substr(0, slash + 1);
            if (!seen.insert(c).second) continue;
            res_.candidates.push_back(word_.substr(0, colon + 1) + c);
            // A directory: the request goes on (rule 11).
            if (slash != npos) res_.no_space = true;
        }
    }

    CompleteFor what_;
    std::string word_;
    std::vector<std::pair<std::string, std::string>> defaults_;
    engine::SessionOptions opts_;
    engine::CompletionData data_;
    const engine::CompletionData::Task* task_ = nullptr;
    CompleteResult res_;
};

}  // namespace

CompleteResult CompleteRequest(CompleteFor what, const std::string& word, const std::string& cwd,
                               const std::vector<std::pair<std::string, std::string>>& defaults) {
    return Completer(what, word, cwd, defaults).Run();
}

std::string FixBashScript(std::string script) {
    auto replace = [&](const std::string& from, const std::string& to) {
        for (std::size_t at = script.find(from); at != npos; at = script.find(from, at + to.size())) script.replace(at, from.size(), to);
    };
    replace("_init_completion -n =: || return", "_init_completion -n =:@ || return");
    replace("    __jolt_handle_special_char \"$cur\" :\n    __jolt_handle_special_char \"$cur\" =\n", "    __jolt_handle_wordbreaks \"$cur\"\n");
    // A candidate matches the typed word as the program wrote it, not only
    // as printf %q escapes it: %q escapes the ',' between bindings, which
    // the typed word holds as typed.
    replace("        [[ $comp == \"$cur\"* ]] || continue\n", "        [[ ${compline%%$tab*} == \"$cur\"* || $comp == \"$cur\"* ]] || continue\n");
    replace("__jolt_handle_special_char()\n",
            "# Cuts from each candidate what precedes bash's word: the typed word up to\n"
            "# and including its last character that COMP_WORDBREAKS holds.\n"
            "__jolt_handle_wordbreaks()\n"
            "{\n"
            "    local comp=\"$1\" word=\"\" i\n"
            "    for ((i = ${#comp} - 1; i >= 0; i--)); do\n"
            "        if [[ \"$COMP_WORDBREAKS\" == *\"${comp:i:1}\"* ]]; then\n"
            "            word=${comp:0:i+1}\n"
            "            break\n"
            "        fi\n"
            "    done\n"
            "    [[ -z $word ]] && return\n"
            "    local idx=${#COMPREPLY[*]}\n"
            "    while ((--idx >= 0)); do\n"
            "        COMPREPLY[idx]=${COMPREPLY[idx]#\"$word\"}\n"
            "    done\n"
            "}\n"
            "\n"
            "__jolt_handle_special_char()\n");
    return script;
}

}  // namespace jolt::cli
