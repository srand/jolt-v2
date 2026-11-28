#include "dist/tree.hpp"

#include <format>
#include <functional>

namespace jolt::dist {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view magic = "JTRE";
constexpr char version = 1;

void putU32(std::string& out, std::uint32_t v) {
    for (int k = 0; k < 4; ++k) out.push_back(static_cast<char>((v >> (8 * k)) & 0xff));
}
void putU64(std::string& out, std::uint64_t v) {
    for (int k = 0; k < 8; ++k) out.push_back(static_cast<char>((v >> (8 * k)) & 0xff));
}
void putString(std::string& out, std::string_view s) {
    putU32(out, static_cast<std::uint32_t>(s.size()));
    out.append(s);
}

struct Reader {
    std::string_view d;
    bool ok = true;
    std::uint64_t le(int n) {
        if (d.size() < static_cast<std::size_t>(n)) {
            ok = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (int k = n - 1; k >= 0; --k) v = v << 8 | static_cast<unsigned char>(d[static_cast<std::size_t>(k)]);
        d.remove_prefix(static_cast<std::size_t>(n));
        return v;
    }
    std::string bytes(std::size_t n) {
        if (d.size() < n) {
            ok = false;
            return {};
        }
        std::string s(d.substr(0, n));
        d.remove_prefix(n);
        return s;
    }
    std::string str() { return bytes(static_cast<std::size_t>(le(4))); }
};

bool validName(std::string_view n) { return !n.empty() && n != "." && n != ".." && n.find('/') == std::string_view::npos && n.find('\0') == std::string_view::npos; }

}  // namespace

std::string Tree::Encode() const {
    std::string out(magic);
    out.push_back(version);
    for (const auto& e : entries) {
        out.push_back(static_cast<char>(e.kind));
        putString(out, e.name);
        out.append(reinterpret_cast<const char*>(e.digest.data()), e.digest.size());
        putU64(out, e.size);
        putU64(out, e.objects);
        if (e.kind == EntryKind::symlink) putString(out, e.target);
    }
    return out;
}

std::optional<Tree> Tree::Decode(std::string_view data) {
    if (!data.starts_with(magic) || data.size() < magic.size() + 1 || data[magic.size()] != version) return std::nullopt;
    Reader r{data.substr(magic.size() + 1)};
    Tree t;
    while (r.ok && !r.d.empty()) {
        TreeEntry e;
        char k = r.bytes(1).c_str()[0];
        if (k != 'f' && k != 'x' && k != 'd' && k != 'l') return std::nullopt;
        e.kind = static_cast<EntryKind>(k);
        e.name = r.str();
        std::string d = r.bytes(e.digest.size());
        if (!r.ok) return std::nullopt;
        std::copy(d.begin(), d.end(), e.digest.begin());
        e.size = r.le(8);
        e.objects = r.le(8);
        if (e.kind == EntryKind::symlink) e.target = r.str();
        if (!r.ok || !validName(e.name)) return std::nullopt;
        if (!t.entries.empty() && !(t.entries.back().name < e.name)) return std::nullopt;  // sorted, unique
        t.entries.push_back(std::move(e));
    }
    if (!r.ok) return std::nullopt;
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

std::variant<MerkleTree, std::string> BuildTree(const std::vector<FileInput>& files, const fs::path& base) {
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
                out.files.emplace(in.digest, MerkleTree::File{base / in.path, in.size});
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

std::variant<MerkleTree, std::string> InputTree(const std::vector<std::string>& paths, const fs::path& workspace, ident::DigestIndex& index) {
    std::vector<FileInput> files;
    std::function<std::optional<std::string>(const std::string&)> add = [&](const std::string& rel) -> std::optional<std::string> {
        fs::path p = workspace / rel;
        std::error_code ec;
        auto st = fs::status(p, ec);
        if (ec || !fs::exists(st)) return std::format("{}: no such file", rel);
        if (fs::is_directory(st)) {
            for (const auto& e : fs::directory_iterator(p, ec)) {
                if (auto err = add(rel + "/" + e.path().filename().string())) return err;
            }
            return std::nullopt;
        }
        auto d = index.Hash(p);
        if (!d) return std::format("{}: can't read the file", rel);
        auto size = fs::file_size(p, ec);
        if (ec) return std::format("{}: can't read the file", rel);
        bool exec = (st.permissions() & fs::perms::owner_exec) != fs::perms::none;
        files.push_back(FileInput{rel, *d, size, exec});
        return std::nullopt;
    };
    for (const auto& p : paths) {
        if (auto err = add(p)) return *err;
    }
    return BuildTree(files, workspace);
}

}  // namespace jolt::dist
