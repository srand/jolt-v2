#include "perl/modules.hpp"
#include "files/paths.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <map>

namespace jolt::perl {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::vector<std::string> words(std::string_view s) {
    std::vector<std::string> out;
    std::size_t k = 0;
    while (k < s.size()) {
        while (k < s.size() && (s[k] == ' ' || s[k] == '\t')) ++k;
        std::size_t start = k;
        while (k < s.size() && s[k] != ' ' && s[k] != '\t') ++k;
        if (k > start) out.emplace_back(s.substr(start, k - start));
    }
    return out;
}

bool upper(char c) { return c >= 'A' && c <= 'Z'; }
bool hexLower(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

// <letter>/<two letters>/<author>/<archive>.tar.gz, the author's
// directories as CPAN lays them out (E/ET/ETHER).
bool validPath(const std::string& p) {
    std::vector<std::string> parts;
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t slash = p.find('/', k);
        parts.push_back(p.substr(k, slash == std::string::npos ? std::string::npos : slash - k));
        if (slash == std::string::npos) break;
        k = slash + 1;
    }
    if (parts.size() != 4) return false;
    const auto& a = parts[0];
    const auto& ab = parts[1];
    const auto& author = parts[2];
    const auto& archive = parts[3];
    if (a.size() != 1 || !upper(a[0])) return false;
    if (ab.size() != 2 || !upper(ab[0]) || !(upper(ab[1]) || (ab[1] >= '0' && ab[1] <= '9') || ab[1] == '-')) return false;
    if (author.empty()) return false;
    for (char c : author) {
        if (!upper(c) && !(c >= '0' && c <= '9') && c != '-') return false;
    }
    if (!archive.ends_with(".tar.gz") || archive.size() <= std::string_view(".tar.gz").size() || archive.starts_with(".")) return false;
    return true;
}

std::string hexOf(const std::array<gopp::byte, 32>& sum) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto b : sum) {
        out += digits[static_cast<unsigned>(b) >> 4];
        out += digits[static_cast<unsigned>(b) & 0xf];
    }
    return out;
}

std::optional<std::string> sha256Of(const std::string& file) {
    auto [data, err] = os::ReadFile(file);
    if (err) return std::nullopt;
    return hexOf(gopp::sha256::Sum256(gopp::asStringView(data)));
}

}  // namespace

std::string DistributionOf(const std::string& archive) {
    std::string name = archive;
    if (name.ends_with(".tar.gz")) name.resize(name.size() - std::string_view(".tar.gz").size());
    // The last -<version>, which starts with a digit or v and a digit.
    auto dash = name.rfind('-');
    if (dash == std::string::npos || dash + 1 >= name.size()) return name;
    char c = name[dash + 1];
    bool version = (c >= '0' && c <= '9') || (c == 'v' && dash + 2 < name.size() && name[dash + 2] >= '0' && name[dash + 2] <= '9');
    return version ? name.substr(0, dash) : name;
}

std::variant<std::vector<Module>, ModulesError> ParseModules(std::string_view text) {
    std::vector<Module> out;
    std::map<std::string, int> dists;  // name -> line
    int line = 0;
    for (std::size_t at = 0; at <= text.size();) {
        std::size_t nl = text.find('\n', at);
        std::string_view raw = text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at);
        at = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        ++line;
        std::string_view l = trim(raw);
        if (l.empty() || l.starts_with("#")) continue;
        // A comment after the entry.
        if (auto hash = l.find(" #"); hash != std::string_view::npos) l = trim(l.substr(0, hash));
        if (auto hash = l.find("\t#"); hash != std::string_view::npos) l = trim(l.substr(0, hash));
        const std::string entry(l);
        auto w = words(l);
        auto fail = [&](std::string message) { return ModulesError{line, entry, std::move(message)}; };
        Module m;
        m.line = line;
        m.path = w[0];
        if (!validPath(m.path)) {
            return fail(std::format("\"{}\" isn't the path of a distribution archive below authors/id/ of a CPAN mirror, of the form "
                                    "<letter>/<two letters>/<author>/<archive>.tar.gz, as E/ET/ETHER/Try-Tiny-0.31.tar.gz",
                                    m.path));
        }
        if (w.size() == 1) return fail("it has no hash; each entry is <path> --hash=sha256:<64 lower-case hexadecimal characters>");
        if (w.size() > 2) return fail("an entry is <path> --hash=sha256:<64 lower-case hexadecimal characters>, and nothing else");
        const std::string& h = w[1];
        constexpr std::string_view prefix = "--hash=sha256:";
        if (!h.starts_with(prefix)) {
            return fail(std::format("\"{}\" isn't a sha256 hash; each entry is <path> --hash=sha256:<64 lower-case hexadecimal characters>", h));
        }
        m.sha256 = h.substr(prefix.size());
        if (m.sha256.size() != 64 || !std::all_of(m.sha256.begin(), m.sha256.end(), hexLower)) {
            return fail(std::format("the hash \"{}\" isn't 64 lower-case hexadecimal characters", m.sha256));
        }
        m.archive = m.path.substr(m.path.rfind('/') + 1);
        m.dist = DistributionOf(m.archive);
        if (auto it = dists.find(m.dist); it != dists.end()) {
            return fail(std::format("the distribution {} is also pinned on line {}; a modules file pins each distribution once", m.dist, it->second));
        }
        dists.emplace(m.dist, line);
        out.push_back(std::move(m));
    }
    return out;
}

std::string MirrorOf(const std::string& cpan_mirror) {
    std::string v(trim(cpan_mirror));
    if (v.empty()) return DefaultMirror;
    while (v.size() > 1 && v.ends_with("/")) v.pop_back();
    return v;
}

std::optional<std::string> CheckMirror(const std::string& mirror) {
    if (mirror.starts_with("https://") && mirror.size() > std::string_view("https://").size()) return std::nullopt;
    return std::format("CPAN_MIRROR is \"{}\", which isn't an https:// URL; Jolt fetches CPAN distributions only from a mirror over https, as "
                       "CPAN_MIRROR=https://cpan.metacpan.org",
                       mirror);
}

std::optional<std::string> FetchArchives(const std::vector<Module>& modules, const std::string& mirror, const std::string& dir, const std::string& tmp,
                                         const download::Options& o, std::vector<std::string>* fetched) {
    if (auto e = CheckMirror(mirror)) return e;
    (void)os::MkdirAll(dir, 0777);
    (void)os::MkdirAll(tmp, 0777);
    for (const auto& m : modules) {
        download::Job j;
        j.method = "GET";
        j.url = std::format("{}/authors/id/{}", mirror, m.path);
        j.redirect = "follow";
        j.sha256 = "";  // checked below, for an error naming both hashes
        j.extract = false;
        j.filename = m.archive;
        if (fetched) fetched->push_back(j.url);
        const std::string file = filepath::Join(tmp, m.archive).str();
        if (auto e = download::Fetch(j, file, o)) return std::format("{}: {}", m.archive, *e);
        auto sum = sha256Of(file);
        if (!sum) return std::format("{}: can't read {}", m.archive, file);
        if (*sum != m.sha256) {
            return std::format("{}: the archive fetched from {} has the sha256 {}, but line {} of the modules file expects {}", m.archive, j.url, *sum, m.line,
                               m.sha256);
        }
        if (auto err = os::Rename(file, filepath::Join(dir, m.archive).str())) return std::format("{}: can't keep it: {}", m.archive, err.Error().str());
    }
    return std::nullopt;
}

std::string_view LibScript() {
    // Only core modules: Archive::Tar (with IO::Zlib) reads the archives
    // and JSON::PP their META.json. Nothing of a distribution runs.
    static const std::string script = R"PERL(use strict;
use warnings;
use Archive::Tar;
use JSON::PP;
use File::Path qw(make_path);
use File::Basename qw(dirname);

my ($archives, $lib, $lockname, $errfile, @names) = @ARGV;

sub fail {
    my ($message) = @_;
    open(my $f, '>', $errfile) or die "can't write $errfile: $!";
    print $f $message;
    close($f);
    exit 0;
}

my %provided;
my @dists;
for my $name (@names) {
    my $tar = Archive::Tar->new("$archives/$name");
    fail("$name can't be unpacked: " . (Archive::Tar->error() || 'not a tar.gz archive')) unless $tar;
    my $meta;
    my %files;
    for my $f ($tar->get_files) {
        next unless $f->is_file;
        my $p = $f->full_path;
        $p =~ s{^\./}{};
        $p =~ s{^[^/]*/}{} or next;
        fail("$name holds XS code ($p): only pure-Perl distributions are installed") if $p =~ /\.xs$/;
        $meta = $f->get_content if $p eq 'META.json';
        $files{$1} = $f->get_content if $p =~ m{^lib/(.+\.(?:pm|pod))$};
    }
    my $requires = {};
    if (defined $meta) {
        my $m = eval { JSON::PP->new->decode($meta) };
        fail("$name: its META.json can't be read: $@") unless ref $m eq 'HASH';
        fail("$name declares dynamic_config true in its META.json: only pure-Perl distributions are installed") if $m->{dynamic_config};
        $requires = $m->{prereqs}{runtime}{requires} || {};
    }
    for my $rel (keys %files) {
        (my $module = $rel) =~ s{\.pm$}{} or next;
        $module =~ s{/}{::}g;
        $provided{$module} = 1;
    }
    push @dists, [$name, \%files, $requires];
}

for my $d (@dists) {
    my ($name, $files, $requires) = @$d;
    for my $module (sort keys %$requires) {
        next if $module eq 'perl' || $provided{$module};
        (my $file = "$module.pm") =~ s{::}{/}g;
        next if grep { !ref($_) && -f "$_/$file" } @INC;
        fail("$name requires $module at runtime, which neither the interpreter's core library directories nor another entry of $lockname provides");
    }
}

make_path($lib);
for my $d (@dists) {
    my ($name, $files) = @$d;
    for my $rel (sort keys %$files) {
        my $to = "$lib/$rel";
        make_path(dirname($to));
        open(my $o, '>:raw', $to) or fail("$name: can't write $rel: $!");
        print $o $files->{$rel};
        close($o) or fail("$name: can't write $rel: $!");
    }
}
)PERL";
    return script;
}

}  // namespace jolt::perl
