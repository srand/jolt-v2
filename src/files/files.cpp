#include "files/files.hpp"
#include "files/inputs.hpp"
#include "files/paths.hpp"

#include "cache/links.hpp"
#include "cache/local.hpp"

#include <algorithm>
#include <format>
#include <map>

#include <gopp/archive/tar.hpp>
#include <gopp/archive/zip.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/io/fs.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/time.hpp>
#include <gopp/zstd.hpp>

namespace jolt::files {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
using cxx::FieldDecl;
using dsl::Value;
using dsl::ValueType;

namespace {

FieldDecl field(std::string name, ValueType type, std::vector<std::string> allowed = {}, bool required = false, bool directory = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.allowed = std::move(allowed);
    d.required = required;
    d.directory = directory;
    return d;
}

const std::vector<std::string> formats = {"tar", "tar.gz", "tar.zst", "zip"};

const std::vector<FieldDecl> treeFields = {
    field("files", ValueType::MapOf(ValueType::Of(ValueType::Kind::path))),
};

const std::vector<FieldDecl> archiveFields = {
    field("dir", ValueType::Of(ValueType::Kind::path), {}, true, true),
    field("format", ValueType::Of(ValueType::Kind::string), formats),
    field("name", ValueType::Of(ValueType::Kind::string)),
};

std::string errorText(const gopp::error& err) { return err ? std::string(err.Error().view()) : std::string(); }

// The parent directories of a relative path, outermost first: a/b/c gives
// a and a/b.
std::vector<std::string> parents(const std::string& p) {
    std::vector<std::string> out;
    for (std::size_t at = p.find('/'); at != std::string::npos; at = p.find('/', at + 1)) out.push_back(p.substr(0, at));
    return out;
}

// The name an archive gives an item: a directory's ends with /.
std::string entryName(const Item& i) { return i.kind == Item::Kind::dir ? i.path + "/" : i.path; }

}  // namespace

const std::vector<FieldDecl>& TreeFields() { return treeFields; }
const std::vector<FieldDecl>& ArchiveFields() { return archiveFields; }
const std::vector<std::string>& Formats() { return formats; }

std::optional<std::string> BadDestination(const std::string& key) {
    if (key == ".") return std::nullopt;
    if (key.empty()) return "is empty";
    if (key.find('\\') != std::string::npos) return "has a \\; parts are separated by /";
    if (key.starts_with('/')) return "is absolute; a destination is a relative path in the tree";
    if (key.ends_with('/')) return "ends with /";
    std::size_t k = 0;
    while (k <= key.size()) {
        std::size_t slash = key.find('/', k);
        if (slash == std::string::npos) slash = key.size();
        const std::string part = key.substr(k, slash - k);
        if (part.empty()) return "has an empty part";
        if (part == "." || part == "..") return std::format("has a \"{}\" part", part);
        k = slash + 1;
    }
    return std::nullopt;
}

std::variant<TreeJob, FieldError> CheckTree(const cxx::FieldValues& f, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    TreeJob j;
    // A layout, as the evaluation wrote its entries (DSL-039 rule 5).
    if (auto it = f.find("files"); it != f.end() && it->second.kind == Value::Kind::list) {
        auto entries = dsl::EntriesOfList(it->second);
        if (auto* e = std::get_if<std::string>(&entries)) return FieldError{"files", std::format("the task \"{}\": {}: {}", task, n("files"), *e)};
        j.layout = std::move(std::get<std::vector<dsl::LayoutEntry>>(entries));
        return j;
    }
    if (auto it = f.find("files"); it != f.end()) {
        for (const auto& [key, v] : it->second.entries) {
            if (auto why = BadDestination(key)) {
                return FieldError{"files",
                                  std::format("the task \"{}\": {} has the key \"{}\", which {}: a key is a destination in the tree, a relative path such "
                                              "as \"bin/app\", or \".\" for its root",
                                              task, n("files"), key, *why),
                                  key};
            }
            if (v.kind != Value::Kind::path) {
                return FieldError{"files", std::format("the task \"{}\": {} maps \"{}\" to {}, which isn't a path", task, n("files"), key, v.String()), key};
            }
            j.entries.push_back(TreeEntry{key, v});
        }
    }
    std::sort(j.entries.begin(), j.entries.end(), [](const TreeEntry& a, const TreeEntry& b) { return a.dest < b.dest; });
    return j;
}

std::vector<std::string> TreeOutputs() { return {"tree/"}; }

std::vector<dsl::Value> TreeSources(const TreeJob& j) {
    std::vector<dsl::Value> out;
    if (j.layout) {
        for (const auto& e : *j.layout) out.push_back(e.pattern ? dsl::Value::Generated(e.source.producer, dsl::PatternDir(e)) : e.source);
        return out;
    }
    for (const auto& e : j.entries) out.push_back(e.source);
    return out;
}

std::optional<std::string> BadArchiveName(const std::string& name) {
    if (name.empty()) return "is empty";
    if (name == "." || name == "..") return std::format("is \"{}\"", name);
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) return "has a / or \\; it is a file name";
    return std::nullopt;
}

std::variant<ArchiveJob, FieldError> CheckArchive(const cxx::FieldValues& f, const std::string& task,
                                                  const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    ArchiveJob j;
    if (auto it = f.find("dir"); it != f.end()) j.dir = it->second;
    j.format = "tar.gz";
    if (auto it = f.find("format"); it != f.end()) j.format = it->second.Plain();
    if (std::find(formats.begin(), formats.end(), j.format) == formats.end()) {
        return FieldError{"format", std::format("the task \"{}\": {} can't be \"{}\"; it is one of \"tar\", \"tar.gz\", \"tar.zst\", \"zip\"", task, n("format"), j.format)};
    }
    if (auto it = f.find("name"); it != f.end()) j.name = it->second.Plain();
    if (j.name.empty()) j.name = task;
    if (auto why = BadArchiveName(j.name)) {
        return FieldError{"name", std::format("the task \"{}\": {} \"{}\" {}: it names the archive's file, without its extension", task, n("name"), j.name, *why)};
    }
    return j;
}

std::vector<std::string> ArchiveOutputs(const ArchiveJob& j) { return {j.name + "." + j.format}; }

// ---- entries

std::optional<Conflict> FindConflict(const std::vector<Item>& items) {
    struct Placed {
        bool dir = false;
        std::string key;
    };
    std::map<std::string, Placed> placed;
    for (const auto& i : items) {
        for (const auto& p : parents(i.path)) {
            auto [it, fresh] = placed.try_emplace(p, Placed{true, i.key});
            if (!fresh && !it->second.dir) return Conflict{p, it->second.key, i.key};
        }
        const bool dir = i.kind == Item::Kind::dir;
        auto [it, fresh] = placed.try_emplace(i.path, Placed{dir, i.key});
        if (!fresh && !(dir && it->second.dir)) return Conflict{i.path, it->second.key, i.key};
    }
    return std::nullopt;
}

std::string ConflictMessage(const Conflict& c) {
    return std::format("the path \"{}\" of the tree is placed by both \"{}\" and \"{}\"", c.path, c.first, c.second);
}

std::optional<std::string> BadLink(const std::vector<Item>& items) {
    // The tree as an artifact's entries: its files, links and empty
    // directories; the other directories are those that hold them.
    std::map<std::string, bool> holds;  // a directory -> whether something is below it
    for (const auto& i : items) {
        for (const auto& p : parents(i.path)) holds[p] = true;
    }
    std::vector<cache::FileEntry> entries;
    bool links = false;
    for (const auto& i : items) {
        cache::FileEntry e;
        e.path = i.path;
        if (i.kind == Item::Kind::link) {
            e.link_target = i.target;
            links = true;
        } else if (i.kind == Item::Kind::dir) {
            if (holds.contains(i.path)) continue;
            e.directory = true;
        } else {
            e.executable = i.executable;
        }
        entries.push_back(std::move(e));
    }
    if (!links) return std::nullopt;
    auto bad = cache::CheckLinks(entries);
    if (!bad) return std::nullopt;
    // Said of the tree, not of an artifact.
    for (std::size_t at; (at = bad->find("the artifact")) != std::string::npos;) bad->replace(at, 12, "the tree");
    for (std::size_t at; (at = bad->find("the same artifact")) != std::string::npos;) bad->replace(at, 17, "the same tree");
    return bad;
}

std::variant<std::vector<Item>, std::string> ListDirectory(const std::string& dir, bool emptyDirs, bool skipJolt) {
    std::vector<Item> out;
    std::map<std::string, bool> dirs;  // every directory that holds an item
    std::optional<std::string> failure;
    auto walked = filepath::WalkDir(dir, [&](std::string_view at, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return err;
        const std::string p(at);
        // A directory jolt monitor watches, when it lists a directory input
        // (ENGINE-017).
        if (p == dir) {
            RecordDir(p);
            return nullptr;
        }
        if (skipJolt && d->IsDir() && d->Name() == ".jolt") return filepath::SkipDir;
        if (d->IsDir()) RecordDir(p);
        auto [rel, rerr] = filepath::Rel(dir, p);
        if (rerr) return rerr;
        std::string r = filepath::ToSlash(rel).str();
        const gos::FileMode t = d->Type();
        Item i;
        i.path = r;
        i.from = p;
        if (t & gos::ModeSymlink) {
            auto [target, lerr] = filepath::Readlink(p);
            if (lerr) return lerr;
            i.kind = Item::Kind::link;
            i.target = target.str();
        } else if (t.IsDir()) {
            if (!emptyDirs || !cache::IsEmptyDirectory(p)) return nullptr;
            i.kind = Item::Kind::dir;
        } else if (t.IsRegular()) {
            auto [info, ierr] = d->Info();
            if (ierr) return ierr;
            i.executable = (info->Mode().Perm() & 0100) != 0;
        } else {
            failure = std::format("{} is neither a file, a directory nor a symbolic link", r);
            return filepath::SkipAll;
        }
        for (const auto& parent : parents(r)) dirs[parent] = true;
        out.push_back(std::move(i));
        return nullptr;
    });
    if (failure) return *failure;
    if (walked) return std::format("{} can't be read: {}", dir, errorText(walked));
    for (const auto& [p, _] : dirs) {
        Item i;
        i.path = p;
        i.kind = Item::Kind::dir;
        out.push_back(std::move(i));
    }
    std::sort(out.begin(), out.end(), [](const Item& a, const Item& b) { return a.path < b.path; });
    // An empty directory that is also a parent can't be: it holds nothing.
    out.erase(std::unique(out.begin(), out.end(), [](const Item& a, const Item& b) { return a.path == b.path; }), out.end());
    return out;
}

void SortForArchive(std::vector<Item>& items) {
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return entryName(a) < entryName(b); });
}

namespace {

// Each item's content, written by add to the archive.
std::optional<std::string> copyContent(const Item& i, gopp::io::Writer& w) {
    auto [in, err] = gos::Open(i.from);
    if (err) return std::format("{} can't be read: {}", i.path, errorText(err));
    auto [n, cerr] = gopp::io::Copy(w, *in);
    in->Close();
    if (cerr) return std::format("{} can't be packed: {}", i.path, errorText(cerr));
    return std::nullopt;
}

std::int64_t modeOf(const Item& i) {
    if (i.kind == Item::Kind::link) return 0777;
    return i.kind == Item::Kind::dir || i.executable ? 0755 : 0644;
}

std::optional<std::string> writeTar(const std::vector<Item>& items, const gopp::ptr<gopp::io::Writer>& out) {
    namespace tar = gopp::tar;
    auto tw = tar::NewWriter(out);
    for (const auto& i : items) {
        tar::Header h;
        h.Name = gopp::string(entryName(i));
        h.Mode = modeOf(i);
        h.Uid = 0;
        h.Gid = 0;
        // Modification time 0, no access or change time (FILES-002 rule 4).
        h.ModTime = gopp::time::Unix(0, 0);
        if (i.kind == Item::Kind::dir) {
            h.Typeflag = tar::TypeDir;
        } else if (i.kind == Item::Kind::link) {
            h.Typeflag = tar::TypeSymlink;
            h.Linkname = gopp::string(i.target);
        } else {
            h.Typeflag = tar::TypeReg;
            auto [fi, err] = gos::Stat(i.from);
            if (err) return std::format("{} can't be read: {}", i.path, errorText(err));
            h.Size = fi->Size();
        }
        if (auto err = tw->WriteHeader(h)) return std::format("{} can't be packed: {}", i.path, errorText(err));
        if (i.kind == Item::Kind::file) {
            if (auto e = copyContent(i, *tw)) return e;
        }
    }
    if (auto err = tw->Close()) return std::format("the archive can't be written: {}", errorText(err));
    return std::nullopt;
}

// 1980-01-01 00:00:00 as MS-DOS writes a date: (year - 1980) << 9 | month << 5 | day.
constexpr gopp::uint16 dosDate1980 = (0 << 9) | (1 << 5) | 1;

std::optional<std::string> writeZip(const std::vector<Item>& items, const gopp::ptr<gopp::io::Writer>& out) {
    namespace zip = gopp::zip;
    auto zw = zip::NewWriter(out);
    for (const auto& i : items) {
        zip::FileHeader h;
        h.Name = gopp::string(entryName(i));
        // The MS-DOS time only: a Modified time would add an extended
        // timestamp extra field (FILES-002 rule 4).
        h.ModifiedDate = dosDate1980;
        h.ModifiedTime = 0;
        gopp::fs::FileMode mode(static_cast<gopp::uint32>(modeOf(i)));
        if (i.kind == Item::Kind::dir) mode = mode | gopp::fs::ModeDir;
        if (i.kind == Item::Kind::link) mode = mode | gopp::fs::ModeSymlink;
        h.SetMode(mode);
        h.Method = i.kind == Item::Kind::file ? zip::Deflate : zip::Store;
        auto [w, err] = zw->CreateHeader(h);
        if (err) return std::format("{} can't be packed: {}", i.path, errorText(err));
        if (i.kind == Item::Kind::file) {
            if (auto e = copyContent(i, *w)) return e;
        } else if (i.kind == Item::Kind::link) {
            if (auto [n, werr] = gopp::io::WriteString(*w, i.target); werr) return std::format("{} can't be packed: {}", i.path, errorText(werr));
        }
    }
    if (auto err = zw->Close()) return std::format("the archive can't be written: {}", errorText(err));
    return std::nullopt;
}

}  // namespace

std::optional<std::string> WriteArchive(std::vector<Item> items, const std::string& format, const std::string& to) {
    SortForArchive(items);
    auto [f, err] = gos::Create(to);
    if (err) return std::format("{} can't be written: {}", to, errorText(err));
    std::optional<std::string> failed;
    if (format == "zip") {
        failed = writeZip(items, f);
    } else if (format == "tar") {
        failed = writeTar(items, f);
    } else if (format == "tar.gz") {
        // gzip's default level, 6, with no file name, comment or
        // modification time in its header.
        auto [zw, zerr] = gopp::gzip::NewWriterLevel(f, 6);
        if (zerr) {
            failed = errorText(zerr);
        } else {
            failed = writeTar(items, zw);
            if (auto cerr = zw->Close(); !failed && cerr) failed = std::format("the archive can't be written: {}", errorText(cerr));
        }
    } else if (format == "tar.zst") {
        // libzstd's level 3, its default.
        auto [zw, zerr] = gopp::zstd::NewWriter(f, {gopp::zstd::WithEncoderLevel(gopp::zstd::SpeedDefault)});
        if (zerr) {
            failed = errorText(zerr);
        } else {
            failed = writeTar(items, zw);
            if (auto cerr = zw->Close(); !failed && cerr) failed = std::format("the archive can't be written: {}", errorText(cerr));
        }
    } else {
        failed = std::format("there is no archive format \"{}\"", format);
    }
    if (auto cerr = f->Close(); !failed && cerr) failed = std::format("{} can't be written: {}", to, errorText(cerr));
    return failed;
}

}  // namespace jolt::files
