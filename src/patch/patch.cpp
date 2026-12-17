#include "patch/patch.hpp"
#include "files/paths.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <deque>
#include <format>
#include <system_error>

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

namespace jolt::patch {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
using cxx::FieldDecl;
using dsl::Value;
using dsl::ValueType;

namespace {

FieldDecl field(std::string name, ValueType type, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    return d;
}

const std::vector<FieldDecl> fields = {
    field("dir", ValueType::Of(ValueType::Kind::path), true),
    field("patches", ValueType::ListOf(ValueType::Of(ValueType::Kind::path)), true),
    field("strip", ValueType::Of(ValueType::Kind::integer)),
};

// ---- parsing

// A header line without the CR of a CRLF line ending.
std::string_view header(std::string_view l) {
    if (l.ends_with('\r')) l.remove_suffix(1);
    return l;
}

std::string_view trimRight(std::string_view s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

// A name git wrote in C quotes, as "a/caf\303\251.c": its text and the rest
// after the closing quote; nothing if it isn't one.
std::optional<std::pair<std::string, std::string_view>> unquote(std::string_view s) {
    if (!s.starts_with('"')) return std::nullopt;
    std::string out;
    for (std::size_t k = 1; k < s.size(); ++k) {
        char c = s[k];
        if (c == '"') return std::pair{out, s.substr(k + 1)};
        if (c != '\\') {
            out += c;
            continue;
        }
        if (++k >= s.size()) return std::nullopt;
        char e = s[k];
        switch (e) {
        case 'a': out += '\a'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'v': out += '\v'; break;
        case '\\': out += '\\'; break;
        case '"': out += '"'; break;
        default:
            if (e >= '0' && e <= '7') {
                int v = 0, n = 0;
                while (n < 3 && k < s.size() && s[k] >= '0' && s[k] <= '7') {
                    v = v * 8 + (s[k] - '0');
                    ++k;
                    ++n;
                }
                --k;
                out += static_cast<char>(v);
            } else {
                return std::nullopt;
            }
        }
    }
    return std::nullopt;
}

// The name of a ---/+++ line (after "--- "), without its timestamp; epoch
// is set if the timestamp is the epoch, as diff -N writes for a file that
// doesn't exist. /dev/null gives "".
std::optional<std::string> headerName(std::string_view rest, bool* epoch) {
    rest = header(rest);
    std::string name;
    std::string_view stamp;
    if (auto q = unquote(rest)) {
        name = q->first;
        stamp = q->second;
    } else {
        auto tab = rest.find('\t');
        name = std::string(trimRight(rest.substr(0, tab)));
        stamp = tab == std::string_view::npos ? std::string_view() : rest.substr(tab);
    }
    while (!stamp.empty() && (stamp.front() == '\t' || stamp.front() == ' ')) stamp.remove_prefix(1);
    if (epoch) *epoch = stamp.starts_with("1970-01-01 00:00:00") || stamp.starts_with("1969-12-31 ");
    if (name.empty()) return std::nullopt;
    if (name == "/dev/null") return std::string();
    return name;
}

// The two names of a diff --git line (after "diff --git "), if they can be
// told apart: quoted, or the same name after their first parts.
std::optional<std::pair<std::string, std::string>> gitNames(std::string_view rest) {
    rest = header(rest);
    if (auto a = unquote(rest)) {
        std::string_view r = a->second;
        if (!r.starts_with(' ')) return std::nullopt;
        r.remove_prefix(1);
        if (auto b = unquote(r)) return std::pair{a->first, b->first};
        return std::pair{a->first, std::string(r)};
    }
    if (auto q = rest.find(" \""); q != std::string_view::npos) {
        if (auto b = unquote(rest.substr(q + 1))) return std::pair{std::string(rest.substr(0, q)), b->first};
    }
    // a/<name> b/<name>: the halves around the middle space.
    if (rest.size() % 2 == 1) {
        std::size_t mid = rest.size() / 2;
        std::string_view a = rest.substr(0, mid), b = rest.substr(mid + 1);
        if (rest[mid] == ' ') {
            auto sa = a.find('/'), sb = b.find('/');
            if (sa != std::string_view::npos && sb != std::string_view::npos && a.substr(sa) == b.substr(sb)) return std::pair{std::string(a), std::string(b)};
            if (a == b) return std::pair{std::string(a), std::string(b)};
        }
    }
    if (std::count(rest.begin(), rest.end(), ' ') == 1) {
        auto sp = rest.find(' ');
        return std::pair{std::string(rest.substr(0, sp)), std::string(rest.substr(sp + 1))};
    }
    return std::nullopt;
}

std::optional<std::int64_t> number(std::string_view s, int base = 10) {
    std::int64_t v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, base);
    if (ec != std::errc() || p != s.data() + s.size()) return std::nullopt;
    return v;
}

// "a[,b]" of a hunk header.
bool range(std::string_view s, std::int64_t& start, std::int64_t& count) {
    auto comma = s.find(',');
    auto a = number(s.substr(0, comma));
    if (!a || *a < 0) return false;
    start = *a;
    count = 1;
    if (comma != std::string_view::npos) {
        auto b = number(s.substr(comma + 1));
        if (!b || *b < 0) return false;
        count = *b;
    }
    return true;
}

// "@@ -a,b +c,d @@ ...".
bool hunkHeader(std::string_view l, Hunk& h) {
    l = header(l);
    if (!l.starts_with("@@ -")) return false;
    l.remove_prefix(4);
    auto sp = l.find(' ');
    if (sp == std::string_view::npos || !range(l.substr(0, sp), h.old_start, h.old_count)) return false;
    l.remove_prefix(sp + 1);
    if (!l.starts_with('+')) return false;
    l.remove_prefix(1);
    sp = l.find(' ');
    if (sp == std::string_view::npos || !range(l.substr(0, sp), h.new_start, h.new_count)) return false;
    return l.substr(sp + 1).starts_with("@@");
}

class Parser {
public:
    explicit Parser(std::string_view text) {
        std::size_t k = 0;
        while (k < text.size()) {
            auto nl = text.find('\n', k);
            if (nl == std::string_view::npos) {
                lines_.push_back(text.substr(k));
                break;
            }
            lines_.push_back(text.substr(k, nl - k));
            k = nl + 1;
        }
    }

    std::variant<std::vector<FilePatch>, ParseError> Run() {
        std::vector<FilePatch> out;
        while (i_ < lines_.size()) {
            std::string_view l = header(lines_[i_]);
            if (l.starts_with("diff --git ")) {
                FilePatch f;
                if (auto e = git(f)) return *e;
                out.push_back(std::move(f));
                continue;
            }
            if (l.starts_with("--- ") && i_ + 1 < lines_.size() && header(lines_[i_ + 1]).starts_with("+++ ")) {
                FilePatch f;
                f.line = i_ + 1;
                if (auto e = names(f, false)) return *e;
                if (auto e = hunks(f)) return *e;
                out.push_back(std::move(f));
                continue;
            }
            if (l.starts_with("GIT binary patch") || (l.starts_with("Binary files ") && l.ends_with(" differ"))) return binary();
            if ((l.starts_with("*** ") && i_ + 1 < lines_.size() && header(lines_[i_ + 1]).starts_with("--- ")) || l == "***************") {
                return ParseError{i_ + 1, "this is a context diff; only unified diffs (diff -u, git diff) can be applied"};
            }
            if (l.starts_with("@@ -")) return ParseError{i_ + 1, "a hunk before the --- and +++ lines that name its file"};
            ++i_;  // text around the diffs
        }
        if (out.empty()) return ParseError{1, "this isn't a unified diff: it changes no file"};
        return out;
    }

private:
    std::vector<std::string_view> lines_;
    std::size_t i_ = 0;

    ParseError binary() const { return ParseError{i_ + 1, "a binary patch can't be applied; only text changes in unified diffs can"}; }

    // The --- and +++ lines at i_.
    std::optional<ParseError> names(FilePatch& f, bool git) {
        bool oldEpoch = false, newEpoch = false;
        auto o = headerName(lines_[i_].substr(4), &oldEpoch);
        auto n = headerName(lines_[i_ + 1].substr(4), &newEpoch);
        if (!o) return ParseError{i_ + 1, "the --- line names no file"};
        if (!n) return ParseError{i_ + 2, "the +++ line names no file"};
        f.old_name = *o;
        f.new_name = *n;
        f.unprefixed = false;
        if (!git) {
            // diff -N names a file that doesn't exist with the epoch.
            if (oldEpoch && !newEpoch) f.old_name.clear();
            if (newEpoch && !oldEpoch) f.new_name.clear();
            if (f.old_name.empty() && f.new_name.empty()) return ParseError{i_ + 1, "both the --- and the +++ line name /dev/null"};
            f.created = f.old_name.empty();
            f.deleted = f.new_name.empty();
        }
        i_ += 2;
        return std::nullopt;
    }

    std::optional<ParseError> hunks(FilePatch& f) {
        while (i_ < lines_.size()) {
            Hunk h;
            if (!header(lines_[i_]).starts_with("@@")) break;
            if (!hunkHeader(lines_[i_], h)) return ParseError{i_ + 1, "the hunk header isn't @@ -<line>,<count> +<line>,<count> @@"};
            h.line = i_ + 1;
            ++i_;
            std::int64_t olds = 0, news = 0;
            auto marker = [&]() -> std::optional<ParseError> {
                if (h.lines.empty()) return ParseError{i_ + 1, "\"\\ No newline at end of file\" follows no line"};
                Line& prev = h.lines.back();
                prev.eol = false;
                return std::nullopt;
            };
            while (olds < h.old_count || news < h.new_count) {
                if (i_ >= lines_.size()) return ParseError{h.line, std::format("the hunk ends before its {} old and {} new lines", h.old_count, h.new_count)};
                std::string_view l = lines_[i_];
                char op = l.empty() ? ' ' : l[0];  // an empty line: an empty context line whose space was lost
                if (op == '\\') {
                    if (auto e = marker()) return e;
                    ++i_;
                    continue;
                }
                if (op != ' ' && op != '-' && op != '+') return ParseError{i_ + 1, std::format("the hunk at line {} has {} old and {} new lines, but this isn't one of them", h.line, h.old_count, h.new_count)};
                if (op != '+' && ++olds > h.old_count) return ParseError{i_ + 1, std::format("the hunk at line {} has more old lines than its {}", h.line, h.old_count)};
                if (op != '-' && ++news > h.new_count) return ParseError{i_ + 1, std::format("the hunk at line {} has more new lines than its {}", h.line, h.new_count)};
                h.lines.push_back(Line{op, std::string(l.empty() ? l : l.substr(1)), true});
                ++i_;
            }
            if (i_ < lines_.size() && lines_[i_].starts_with('\\')) {
                if (auto e = marker()) return e;
                ++i_;
            }
            // Only the last line of a side may lack its newline.
            bool oldEnded = false, newEnded = false;
            for (const auto& x : h.lines) {
                bool inOld = x.op != '+', inNew = x.op != '-';
                if ((inOld && oldEnded) || (inNew && newEnded)) return ParseError{h.line, "a line without a newline isn't the last line of the hunk"};
                if (!x.eol) {
                    oldEnded = oldEnded || inOld;
                    newEnded = newEnded || inNew;
                }
            }
            f.hunks.push_back(std::move(h));
        }
        return std::nullopt;
    }

    std::optional<ParseError> mode(std::string_view s, std::size_t line, std::optional<bool>& executable) {
        auto m = number(trimRight(s), 8);
        if (!m) return ParseError{line, std::format("\"{}\" isn't a file mode", trimRight(s))};
        int type = static_cast<int>(*m & 0170000);
        if (type == 0120000) return ParseError{line, "a change to a symbolic link can't be applied"};
        if (type == 0160000) return ParseError{line, "a change to a submodule can't be applied"};
        if (type != 0100000) return ParseError{line, std::format("the mode {} isn't a file's", trimRight(s))};
        executable = (*m & 0111) != 0;
        return std::nullopt;
    }

    // A section that starts with diff --git, at i_.
    std::optional<ParseError> git(FilePatch& f) {
        f.git = true;
        f.line = i_ + 1;
        auto fromLine = gitNames(header(lines_[i_]).substr(11));
        ++i_;
        std::optional<std::string> renameFrom, renameTo;
        std::optional<bool> oldExec;
        for (; i_ < lines_.size(); ++i_) {
            std::string_view l = header(lines_[i_]);
            std::size_t at = i_ + 1;
            auto value = [&](std::size_t n) { return l.substr(n); };
            auto quotedOr = [&](std::string_view v) {
                if (auto q = unquote(v)) return q->first;
                return std::string(v);
            };
            if (l.starts_with("old mode ")) {
                if (auto e = mode(value(9), at, oldExec)) return e;
            } else if (l.starts_with("new mode ")) {
                if (auto e = mode(value(9), at, f.executable)) return e;
            } else if (l.starts_with("deleted file mode ")) {
                f.deleted = true;
                if (auto e = mode(value(18), at, oldExec)) return e;
            } else if (l.starts_with("new file mode ")) {
                f.created = true;
                if (auto e = mode(value(14), at, f.executable)) return e;
            } else if (l.starts_with("similarity index ") || l.starts_with("dissimilarity index ") || l.starts_with("index ")) {
                continue;
            } else if (l.starts_with("rename from ")) {
                renameFrom = quotedOr(value(12));
            } else if (l.starts_with("rename old ")) {
                renameFrom = quotedOr(value(11));
            } else if (l.starts_with("rename to ")) {
                renameTo = quotedOr(value(10));
            } else if (l.starts_with("rename new ")) {
                renameTo = quotedOr(value(11));
            } else if (l.starts_with("copy from ") || l.starts_with("copy to ")) {
                return ParseError{at, "a copy can't be applied; only new, deleted, renamed and changed files can"};
            } else if (l.starts_with("GIT binary patch") || l.starts_with("Binary files ")) {
                return binary();
            } else {
                break;
            }
        }
        if (renameFrom.has_value() != renameTo.has_value()) return ParseError{f.line, "a rename needs both rename from and rename to"};
        f.renamed = renameFrom.has_value();
        if (f.created && f.deleted) return ParseError{f.line, "a file can't be both new and deleted"};
        if ((f.created || f.deleted) && f.renamed) return ParseError{f.line, "a renamed file can't be new or deleted"};
        if (i_ + 1 < lines_.size() && header(lines_[i_]).starts_with("--- ") && header(lines_[i_ + 1]).starts_with("+++ ")) {
            std::size_t at = i_ + 1;
            if (auto e = names(f, true)) return e;
            if (f.created != f.old_name.empty()) return ParseError{at, f.created ? "a new file's --- line must name /dev/null" : "the --- line names /dev/null, but the file isn't new"};
            if (f.deleted != f.new_name.empty()) return ParseError{at + 1, f.deleted ? "a deleted file's +++ line must name /dev/null" : "the +++ line names /dev/null, but the file isn't deleted"};
            if (auto e = hunks(f)) return e;
            if (f.hunks.empty()) return ParseError{at, "the --- and +++ lines aren't followed by a hunk"};
        } else if (renameFrom) {
            f.old_name = *renameFrom;
            f.new_name = *renameTo;
            f.unprefixed = true;
        } else if (fromLine) {
            f.old_name = f.created ? std::string() : fromLine->first;
            f.new_name = f.deleted ? std::string() : fromLine->second;
        } else {
            return ParseError{f.line, "the file names of the diff --git line can't be told apart"};
        }
        // A new mode that keeps the executable flag changes nothing.
        if (f.executable && oldExec && *f.executable == *oldExec && !f.created) f.executable = std::nullopt;
        return std::nullopt;
    }
};

// ---- the file contents

struct FileLine {
    std::string text;
    bool eol = true;
};

std::vector<FileLine> split(std::string_view s) {
    std::vector<FileLine> out;
    std::size_t k = 0;
    while (k < s.size()) {
        auto nl = s.find('\n', k);
        if (nl == std::string_view::npos) {
            out.push_back(FileLine{std::string(s.substr(k)), false});
            break;
        }
        out.push_back(FileLine{std::string(s.substr(k, nl - k)), true});
        k = nl + 1;
    }
    return out;
}

std::string join(const std::vector<FileLine>& lines) {
    std::string out;
    for (const auto& l : lines) {
        out += l.text;
        if (l.eol) out += '\n';
    }
    return out;
}

// An error's text as std::error_code's message gives it for a system
// call's errno ("Permission denied"), or as the error gives it.
std::string errorText(const gopp::error& err) {
    if (const auto* n = gopp::errors::As<gopp::syscall::Errno>(err)) return std::generic_category().message(n->Code);
    return err.Error().str();
}

std::optional<std::string> readFile(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
}

bool writeFile(const std::string& p, const std::string& text) { return !gos::WriteFile(p, text, 0666); }

// Whether something is at p, not following a symbolic link there.
bool exists(const std::string& p) { return !gos::Lstat(p).second; }

std::vector<std::string> parts(std::string_view s) {
    std::vector<std::string> out;
    std::size_t k = 0;
    while (k <= s.size()) {
        auto slash = s.find('/', k);
        std::string_view p = s.substr(k, slash == std::string_view::npos ? std::string_view::npos : slash - k);
        out.emplace_back(p);
        if (slash == std::string_view::npos) break;
        k = slash + 1;
    }
    return out;
}

void setExecutable(const std::string& p, bool on) {
#if !defined(_WIN32)
    auto [fi, err] = gos::Stat(p);
    if (err) return;
    constexpr gos::FileMode x = 0111;
    gos::FileMode mode = fi->Mode() & (gos::ModePerm | gos::ModeSetuid | gos::ModeSetgid | gos::ModeSticky);
    (void)gos::Chmod(p, on ? mode | x : mode & ~x);
#else
    (void)p;
    (void)on;
#endif
}

bool isExecutable(const std::string& p) {
#if !defined(_WIN32)
    // Permissions that can't be read are unknown, all bits set, as
    // std::filesystem::status gives them.
    auto [fi, err] = gos::Stat(p);
    return err || static_cast<bool>(fi->Mode() & gos::FileMode(0100));
#else
    (void)p;
    return false;
#endif
}

// The tree's directory that holds rel's last part, with every symbolic link
// on the way followed inside the tree, and rel's last part: an error if a
// link leads outside it (an absolute target or one that climbs above it) or
// a part on the way isn't a directory.
std::variant<std::string, std::string> place(const std::string& tree, const std::string& rel) {
    auto fail = [](std::string why) { return std::variant<std::string, std::string>(std::in_place_index<1>, std::move(why)); };
    std::vector<std::string> ps = parts(rel);
    std::string last = ps.back();
    std::deque<std::string> todo(ps.begin(), ps.end() - 1);
    std::vector<std::string> cur;
    int links = 0;
    auto at = [&](const std::vector<std::string>& v) {
        std::string p = tree;
        for (const auto& x : v) p = filepath::Join(p, x).str();
        return p;
    };
    auto shown = [&](const std::vector<std::string>& v, const std::string& next) {
        std::string s;
        for (const auto& x : v) s += x + "/";
        return s + next;
    };
    while (!todo.empty()) {
        std::string p = todo.front();
        todo.pop_front();
        if (p.empty() || p == ".") continue;
        if (p == "..") {
            if (cur.empty()) return fail(std::format("\"{}\" leads through a symbolic link outside the tree", rel));
            cur.pop_back();
            continue;
        }
        std::string here = filepath::Join(at(cur), p).str();
        auto [fi, serr] = gos::Lstat(here);
        if (!serr && (fi->Mode() & gos::ModeSymlink)) {
            if (++links > 40) return fail(std::format("\"{}\" leads through too many symbolic links", rel));
            auto [target, rerr] = filepath::Readlink(here);
            if (rerr) return fail(std::format("the symbolic link \"{}\" can't be read: {}", shown(cur, p), errorText(rerr)));
            std::string t = target.str();
            if (filepath::IsAbs(t) || t.starts_with('/') || t.starts_with('\\')) {
                return fail(std::format("\"{}\" leads through the symbolic link \"{}\" outside the tree", rel, shown(cur, p)));
            }
            auto tp = parts(t);
            for (auto it = tp.rbegin(); it != tp.rend(); ++it) todo.push_front(*it);
            // A target that climbs above the tree is caught at its "..".
            continue;
        }
        if (!serr && !fi->IsDir()) return fail(std::format("\"{}\" isn't a directory", shown(cur, p)));
        cur.push_back(p);
    }
    return std::variant<std::string, std::string>(std::in_place_index<0>, filepath::Join(at(cur), last).str());
}

// Removes the directories that removing a file at p left empty, up to tree.
void removeEmptyParents(const std::string& tree, std::string p) {
    const std::string top = filepath::Clean(tree).str();
    for (p = filepath::Dir(p).str(); p != top && p.size() > top.size(); p = filepath::Dir(p).str()) {
        auto [fi, err] = gos::Lstat(p);
        if (err || !fi->IsDir()) break;
        auto [entries, rerr] = gos::ReadDir(p);
        if (rerr || !entries.empty()) break;
        if (gos::Remove(p)) break;
    }
}

}  // namespace

const std::vector<FieldDecl>& Fields() { return fields; }

std::variant<Job, FieldError> Check(const cxx::FieldValues& f, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    auto in = [&](std::string what) { return std::format("the task \"{}\": {}", task, what); };
    Job j;
    if (auto it = f.find("dir"); it != f.end()) j.dir = it->second;
    if (auto it = f.find("patches"); it != f.end()) j.patches = it->second.items;
    if (auto it = f.find("strip"); it != f.end()) j.strip = it->second.i;
    if (j.patches.empty()) return FieldError{"patches", in(std::format("{} is empty; it lists the patch files to apply", n("patches")))};
    if (j.strip < 0) return FieldError{"strip", in(std::format("{} can't be negative ({})", n("strip"), j.strip))};
    return j;
}

std::vector<std::string> Outputs() { return {"tree/"}; }

std::variant<std::vector<FilePatch>, ParseError> Parse(std::string_view text) { return Parser(text).Run(); }

std::variant<std::string, std::string> StripName(const std::string& name, std::int64_t strip) {
    std::string_view s = name;
    for (std::int64_t k = 0; k < strip; ++k) {
        auto slash = s.find('/');
        if (slash == std::string_view::npos) {
            return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("the file name \"{}\" has fewer than {} leading parts to strip", name, strip));
        }
        s.remove_prefix(slash + 1);
        while (s.starts_with('/')) s.remove_prefix(1);
    }
    auto bad = [&](std::string why) { return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("the file name \"{}\" {}", std::string(s), why)); };
    if (s.empty()) return bad("names no file");
    if (s.starts_with('/') || s.starts_with('\\') || (s.size() >= 2 && s[1] == ':' && std::isalpha(static_cast<unsigned char>(s[0])))) return bad("is absolute");
    std::string out;
    for (const auto& p : parts(s)) {
        // A backslash separates parts on Windows: its parts are checked too.
        for (const auto& q : parts([&] {
                 std::string t = p;
                 std::replace(t.begin(), t.end(), '\\', '/');
                 return t;
             }())) {
            if (q == "..") return bad("has a \"..\" part");
        }
        if (p.empty() || p == ".") continue;
        out += (out.empty() ? "" : "/") + p;
    }
    if (out.empty()) return bad("names no file");
    return std::variant<std::string, std::string>(std::in_place_index<0>, out);
}

std::variant<std::string, NoMatch> ApplyHunks(std::string_view content, const std::vector<Hunk>& hunks, std::vector<Offset>* offsets) {
    std::vector<FileLine> file = split(content);
    std::int64_t delta = 0;
    std::size_t lower = 0;
    for (std::size_t k = 0; k < hunks.size(); ++k) {
        const Hunk& h = hunks[k];
        std::vector<FileLine> olds, news;
        for (const auto& l : h.lines) {
            if (l.op != '+') olds.push_back(FileLine{l.text, l.eol});
            if (l.op != '-') news.push_back(FileLine{l.text, l.eol});
        }
        const bool atEnd = !news.empty() && !news.back().eol;
        auto matches = [&](std::int64_t pos) {
            if (pos < static_cast<std::int64_t>(lower) || pos + static_cast<std::int64_t>(olds.size()) > static_cast<std::int64_t>(file.size())) return false;
            for (std::size_t i = 0; i < olds.size(); ++i) {
                const FileLine& f = file[static_cast<std::size_t>(pos) + i];
                if (f.text != olds[i].text || f.eol != olds[i].eol) return false;
            }
            // A new last line without a newline must end the file.
            if (atEnd && pos + static_cast<std::int64_t>(olds.size()) != static_cast<std::int64_t>(file.size())) return false;
            return true;
        };
        std::int64_t expected = (h.old_count == 0 ? h.old_start : h.old_start - 1) + delta;
        if (expected < 0) expected = 0;
        std::optional<std::int64_t> found;
        const std::int64_t span = static_cast<std::int64_t>(file.size()) + 1;
        for (std::int64_t d = 0; d <= span + std::abs(expected) && !found; ++d) {
            if (matches(expected + d)) found = expected + d;
            else if (d > 0 && matches(expected - d)) found = expected - d;
        }
        if (!found) return NoMatch{k};
        if (*found != expected && offsets) offsets->push_back(Offset{k, *found - expected});
        auto pos = file.begin() + *found;
        pos = file.erase(pos, pos + static_cast<std::ptrdiff_t>(olds.size()));
        file.insert(pos, news.begin(), news.end());
        delta += static_cast<std::int64_t>(news.size()) - static_cast<std::int64_t>(olds.size());
        lower = static_cast<std::size_t>(*found) + news.size();
    }
    return join(file);
}

std::variant<Applied, std::string> Apply(const std::vector<FilePatch>& files, const std::string& name, std::int64_t strip, const std::string& tree) {
    Applied out;
    for (const auto& f : files) {
        auto at = [&](std::size_t line, const std::string& why) { return std::format("{}:{}: {}", name, line, why); };
        // Every name is checked before anything of this file is written.
        const std::int64_t s = f.unprefixed ? std::max<std::int64_t>(0, strip - 1) : strip;
        std::string oldRel, newRel;
        for (auto [given, rel] : {std::pair{&f.old_name, &oldRel}, std::pair{&f.new_name, &newRel}}) {
            if (given->empty()) continue;
            auto r = StripName(*given, s);
            if (r.index() == 1) return at(f.line, std::get<1>(r));
            *rel = std::get<0>(r);
        }
        // The hunks applied to content, with a note for each at an offset.
        auto patched = [&](const std::string& file, const std::string& content) -> std::variant<std::string, std::string> {
            std::vector<Offset> offsets;
            auto r = ApplyHunks(content, f.hunks, &offsets);
            if (auto* m = std::get_if<NoMatch>(&r)) {
                const Hunk& h = f.hunks[m->hunk];
                return std::variant<std::string, std::string>(std::in_place_index<1>,
                                                              at(h.line, std::format("hunk #{} of {} matches no line of the file", m->hunk + 1, file)));
            }
            for (const auto& o : offsets) {
                const Hunk& h = f.hunks[o.hunk];
                out.notes.push_back(std::format("note: {}:{}: hunk #{} of {} applied at an offset of {} line{}", name, h.line, o.hunk + 1, file, o.offset,
                                                o.offset == 1 || o.offset == -1 ? "" : "s"));
            }
            return std::variant<std::string, std::string>(std::in_place_index<0>, std::get<std::string>(r));
        };
        if (f.created) {
            auto p = place(tree, newRel);
            if (p.index() == 1) return at(f.line, std::get<1>(p));
            const std::string& to = std::get<0>(p);
            if (exists(to)) return at(f.line, std::format("the new file {} already exists", newRel));
            auto r = patched(newRel, "");
            if (r.index() == 1) return std::get<1>(r);
            if (gos::MkdirAll(filepath::Dir(to), 0777) || !writeFile(to, std::get<0>(r))) return at(f.line, std::format("{} can't be written", newRel));
            setExecutable(to, f.executable.value_or(false));
            continue;
        }

        // The file it changes, deletes or renames, which must exist: a git
        // diff's old name; for diff -u, the new name, or else the old one.
        std::vector<std::string> candidates = f.git || f.deleted ? std::vector<std::string>{oldRel} : std::vector<std::string>{newRel, oldRel};
        std::string file;
        std::string src;
        for (const auto& c : candidates) {
            if (c.empty()) continue;
            auto p = place(tree, c);
            if (p.index() == 1) return at(f.line, std::get<1>(p));
            if (exists(std::get<0>(p))) {
                src = std::get<0>(p);
                file = c;
                break;
            }
        }
        if (file.empty()) return at(f.line, std::format("{} doesn't exist", candidates.front()));
        auto [st, serr] = gos::Lstat(src);
        if (!serr && (st->Mode() & gos::ModeSymlink)) return at(f.line, std::format("{} is a symbolic link, which a patch can't change", file));
        if (serr || !st->Mode().IsRegular()) return at(f.line, std::format("{} isn't a file", file));
        auto content = readFile(src);
        if (!content) return at(f.line, std::format("{} can't be read", file));
        const bool exec = isExecutable(src);
        auto r = patched(file, *content);
        if (r.index() == 1) return std::get<1>(r);

        if (f.deleted) {
            if (!std::get<0>(r).empty() && !f.hunks.empty()) return at(f.line, std::format("{} keeps lines that the patch doesn't remove, so it isn't deleted", file));
            if (auto err = gos::Remove(src)) return at(f.line, std::format("{} can't be deleted: {}", file, errorText(err)));
            removeEmptyParents(tree, src);
            continue;
        }
        std::string dest = src;
        if (f.renamed) {
            auto p = place(tree, newRel);
            if (p.index() == 1) return at(f.line, std::get<1>(p));
            dest = std::get<0>(p);
            if (exists(dest)) return at(f.line, std::format("{} can't be renamed to {}, which exists", file, newRel));
            if (gos::MkdirAll(filepath::Dir(dest), 0777)) return at(f.line, std::format("{} can't be written", newRel));
        }
        if ((!f.hunks.empty() || f.renamed) && !writeFile(dest, std::get<0>(r))) return at(f.line, std::format("{} can't be written", f.renamed ? newRel : file));
        setExecutable(dest, f.executable.value_or(exec));
        if (f.renamed) {
            if (auto err = gos::Remove(src)) return at(f.line, std::format("{} can't be removed: {}", file, errorText(err)));
            removeEmptyParents(tree, src);
        }
    }
    return out;
}

}  // namespace jolt::patch
