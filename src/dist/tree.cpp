#include "dist/tree.hpp"
#include "files/paths.hpp"

#include "cache.pb.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/proto.hpp>

#include <cstring>
#include <format>
#include <functional>

namespace jolt::dist {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

namespace pb = cache::v1;

bool validName(std::string_view n) { return !n.empty() && n != "." && n != ".." && n.find('/') == std::string_view::npos && n.find('\0') == std::string_view::npos; }

pb::TreeEntry_Kind kindToWire(EntryKind k) {
    switch (k) {
        case EntryKind::file: return pb::TreeEntry_Kind::KIND_FILE;
        case EntryKind::executable: return pb::TreeEntry_Kind::KIND_EXECUTABLE;
        case EntryKind::directory: return pb::TreeEntry_Kind::KIND_DIRECTORY;
        case EntryKind::symlink: return pb::TreeEntry_Kind::KIND_SYMLINK;
    }
    return pb::TreeEntry_Kind::KIND_UNSPECIFIED;
}

std::optional<EntryKind> kindFromWire(pb::TreeEntry_Kind k) {
    switch (k) {
        case pb::TreeEntry_Kind::KIND_FILE: return EntryKind::file;
        case pb::TreeEntry_Kind::KIND_EXECUTABLE: return EntryKind::executable;
        case pb::TreeEntry_Kind::KIND_DIRECTORY: return EntryKind::directory;
        case pb::TreeEntry_Kind::KIND_SYMLINK: return EntryKind::symlink;
        default: return std::nullopt;
    }
}

}  // namespace

// contracts/cache.proto TreeObject. go++'s generated messages write their
// fields in field-number order and only those that aren't their default;
// a symbolic link's digest is empty, and only a symbolic link has a target.
std::string Tree::Encode() const {
    pb::TreeObject t;
    for (const auto& e : entries) {
        auto w = gopp::make_ptr<pb::TreeEntry>();
        w->Name = gopp::string(e.name);
        w->Kind = kindToWire(e.kind);
        if (e.kind != EntryKind::symlink) {
            w->Digest = gopp::slice<gopp::byte>::make(e.digest.size());
            std::memcpy(w->Digest.data(), e.digest.data(), e.digest.size());
        } else {
            w->Target = gopp::string(e.target);
        }
        w->Size_ = e.size;
        w->Objects = e.objects;
        t.Entries = gopp::append(std::move(t.Entries), std::move(w));
    }
    auto [b, err] = gopp::proto::Marshal(t);
    if (err) return {};
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

// The contract's rules are checked by encoding the entries again: bytes
// that aren't exactly the deterministic encoding of what they decode to
// (fields out of order, defaults written, unknown fields, a field twice,
// a digest on a symbolic link or a target on anything else) are refused.
std::optional<Tree> Tree::Decode(std::string_view data) {
    pb::TreeObject w;
    if (gopp::proto::Unmarshal(std::span<const gopp::byte>(reinterpret_cast<const gopp::byte*>(data.data()), data.size()), w)) return std::nullopt;
    if (!w.unknownFields_.empty()) return std::nullopt;
    Tree t;
    t.entries.reserve(w.Entries.size());
    for (std::size_t k = 0; k < w.Entries.size(); ++k) {
        const auto& we = w.Entries[k];
        if (!we || !we->unknownFields_.empty()) return std::nullopt;
        TreeEntry e;
        auto kind = kindFromWire(we->Kind);
        if (!kind) return std::nullopt;
        e.kind = *kind;
        e.name = std::string(std::string_view(we->Name));
        if (!validName(e.name)) return std::nullopt;
        if (e.kind == EntryKind::symlink) {
            if (!we->Digest.empty()) return std::nullopt;
            e.target = std::string(std::string_view(we->Target));
        } else {
            if (we->Digest.size() != e.digest.size() || !std::string_view(we->Target).empty()) return std::nullopt;
            std::memcpy(e.digest.data(), we->Digest.data(), e.digest.size());
        }
        e.size = we->Size_;
        e.objects = we->Objects;
        if (!t.entries.empty() && !(t.entries.back().name < e.name)) return std::nullopt;  // sorted, unique
        t.entries.push_back(std::move(e));
    }
    if (t.Encode() != data) return std::nullopt;
    return t;
}

const Tree* MerkleTree::TreeOf(const Digest& digest) const {
    if (auto it = decoded_.find(digest); it != decoded_.end()) return &it->second;
    auto it = trees.find(digest);
    if (it == trees.end()) return nullptr;
    auto t = Tree::Decode(it->second);
    if (!t) return nullptr;
    return &decoded_.emplace(digest, std::move(*t)).first->second;
}

std::variant<MerkleTree, std::string> BuildTree(const std::vector<FileInput>& files, const std::string& base) {
    struct Node {
        std::map<std::string, Node> dirs;
        std::map<std::string, const FileInput*> files;
    };
    Node top;
    for (const auto& f : files) {
        Node* n = &top;
        std::string_view rest = f.path;
        if (rest.empty() || rest.starts_with('/')) return std::format("\"{}\" isn't a relative path", f.path);
        for (;;) {
            auto slash = rest.find('/');
            std::string part(rest.substr(0, slash));
            if (!validName(part)) return std::format("\"{}\" isn't a path of a tree", f.path);
            if (slash == std::string_view::npos) {
                if (n->dirs.contains(part)) return std::format("\"{}\" is both a file and a directory", f.path);
                n->files[part] = &f;
                break;
            }
            if (n->files.contains(part)) return std::format("\"{}\" is both a file and a directory", f.path);
            n = &n->dirs[part];
            rest.remove_prefix(slash + 1);
        }
    }
    MerkleTree out;
    std::function<TreeEntry(const Node&, const std::string&)> encode = [&](const Node& n, const std::string& name) {
        Tree t;
        // Both maps are sorted; the entries are merged in name order.
        auto d = n.dirs.begin();
        auto f = n.files.begin();
        while (d != n.dirs.end() || f != n.files.end()) {
            if (f == n.files.end() || (d != n.dirs.end() && d->first < f->first)) {
                t.entries.push_back(encode(d->second, d->first));
                ++d;
            } else {
                const FileInput& in = *f->second;
                t.entries.push_back(TreeEntry{f->first, in.executable ? EntryKind::executable : EntryKind::file, in.digest, in.size, 1, {}});
                out.files.emplace(in.digest, MerkleTree::File{filepath::Join(base, in.path).str(), in.size});
                ++f;
            }
        }
        TreeEntry e{name, EntryKind::directory, {}, 0, 1, {}};
        for (const auto& c : t.entries) {
            e.size += c.size;
            e.objects += c.objects;
        }
        std::string encoded = t.Encode();
        e.digest = ObjectDigest(encoded);
        out.trees.emplace(e.digest, std::move(encoded));
        return e;
    };
    TreeEntry root = encode(top, "");
    out.root = root.digest;
    out.size = root.size;
    out.objects = root.objects;
    return out;
}

std::variant<MerkleTree, std::string> InputTree(const std::vector<std::string>& paths, const std::string& workspace, ident::WorkspaceIndex& index) {
    std::vector<FileInput> files;
    std::function<std::optional<std::string>(const std::string&)> add = [&](const std::string& rel) -> std::optional<std::string> {
        std::string p = filepath::Join(workspace, rel).str();
        auto [st, serr] = os::Stat(p);
        if (serr) return std::format("{}: no such file", rel);
        if (st->IsDir()) {
            auto [entries, derr] = os::ReadDir(p);
            for (const auto& e : entries) {
                if (auto err = add(rel + "/" + e->Name().str())) return err;
            }
            return std::nullopt;
        }
        auto d = index.Hash(p);
        if (!d) return std::format("{}: can't read the file", rel);
        // Its content must be the one the build indexed, which its
        // fingerprint covers (DIST-001).
        if (auto changed = index.Changed(p)) return *changed;
        auto [now, nerr] = os::Stat(p);
        if (nerr || !now->Mode().IsRegular()) return std::format("{}: can't read the file", rel);
        auto size = static_cast<std::uint64_t>(now->Size());
        bool exec = (st->Mode() & gopp::fs::FileMode(0100)) != gopp::fs::FileMode(0);
        files.push_back(FileInput{rel, *d, size, exec});
        return std::nullopt;
    };
    for (const auto& p : paths) {
        if (auto err = add(p)) return *err;
    }
    return BuildTree(files, workspace);
}

}  // namespace jolt::dist
