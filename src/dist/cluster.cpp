#include "dist/cluster.hpp"

#include "cache/server_config.hpp"
#include "dist/default_paths.hpp"
#include "dist/server_config.hpp"

#include "scheduler_grpc.pb.hpp"
#include "util/errors.hpp"
#include "util/files.hpp"

#include <gopp/context.hpp>
#include <gopp/crypto/ecdsa.hpp>
#include <gopp/crypto/elliptic.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/crypto/subtle.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/crypto/x509.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/pem.hpp>
#include <gopp/errors.hpp>
#include <gopp/grpc.hpp>
#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>

namespace jolt::dist {

using namespace gopp;
namespace codes = gopp::grpc::codes;

namespace {

std::string bytesText(std::span<const byte> b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }

slice<byte> toSlice(std::span<const byte> b) {
    auto out = slice<byte>::make(b.size());
    std::copy(b.begin(), b.end(), out.data());
    return out;
}

}  // namespace

std::optional<std::string> WriteClusterFile(const std::string& p, std::string_view data, gopp::os::FileMode mode) {
    const std::string tmp = std::format("{}.tmp-{}", p, os::Getpid());
    auto [f, err] = os::OpenFile(tmp, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, mode);
    if (err) return std::format("can't write {}: {}", p, util::ErrnoText(err));
    bool ok = !f->Chmod(mode);
    if (ok) ok = !f->WriteString(data).second;
    ok = !f->Sync() && ok;
    ok = !f->Close() && ok;
    if (!ok) {
        (void)os::Remove(tmp);
        return std::format("can't write {}", p);
    }
    if (auto rerr = os::Rename(tmp, p)) {
        (void)os::Remove(tmp);
        return std::format("can't write {}: {}", p, util::ErrnoText(rerr));
    }
    return std::nullopt;
}

namespace {

std::optional<std::string> writeAtomic(const std::string& p, std::string_view data, os::FileMode mode) { return WriteClusterFile(p, data, mode); }

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

std::string pemOf(std::string_view type, std::span<const byte> der) {
    pem::Block b;
    b.Type = string(type);
    b.Bytes = toSlice(der);
    return bytesText(pem::EncodeToMemory(b));
}

// The DER of the first block of type in a PEM text, or nothing.
std::optional<slice<byte>> derOf(std::string_view text, std::string_view type) {
    slice<byte> rest = toSlice(as_bytes(text));
    for (;;) {
        auto [block, more] = pem::Decode(rest);
        if (!block) return std::nullopt;
        if (block->Type.view() == type) return block->Bytes;
        rest = more;
    }
}

std::array<std::uint8_t, 32> sha256Of(std::span<const byte> der) {
    auto sum = sha256::Sum256(der);
    std::array<std::uint8_t, 32> out{};
    std::copy(sum.begin(), sum.end(), out.begin());
    return out;
}

std::string hostPort(const std::string& host, int port) { return net::JoinHostPort(host, std::to_string(port)).str(); }

std::optional<int> portOf(std::string_view listen) {
    auto [host, port, err] = net::SplitHostPort(listen);
    if (err) return std::nullopt;
    int n = 0;
    auto pv = port.view();
    auto [p, ec] = std::from_chars(pv.data(), pv.data() + pv.size(), n);
    if (ec != std::errc() || p != pv.data() + pv.size()) return std::nullopt;
    return n;
}

std::string secretText(std::string_view secret) {
    return std::string(base64::RawURLEncoding.EncodeToString(as_bytes(secret)).view());
}

// A new ECDSA P-256 key.
std::variant<ptr<ecdsa::PrivateKey>, std::string> newKey() {
    auto [key, err] = ecdsa::GenerateKey(elliptic::P256(), nullptr);
    if (err) return std::format("can't generate a key: {}", util::ErrnoText(err));
    return key;
}

// Index 0 the value, index 1 an error.
using TextOr = std::variant<std::string, std::string>;
TextOr ok(std::string s) { return TextOr(std::in_place_index<0>, std::move(s)); }
TextOr failed(std::string s) { return TextOr(std::in_place_index<1>, std::move(s)); }

TextOr keyPem(const ecdsa::PrivateKey& key) {
    auto [der, err] = x509::MarshalPKCS8PrivateKey(key);
    if (err) return failed(std::format("can't encode a key: {}", util::ErrnoText(err)));
    return ok(pemOf("PRIVATE KEY", der));
}

// The ECDSA key of a PEM file.
std::variant<ptr<ecdsa::PrivateKey>, std::string> loadKey(const std::string& file) {
    auto text = util::ReadFile(file);
    if (!text) return std::format("can't read {}", file);
    auto der = derOf(*text, "PRIVATE KEY");
    if (!der) return std::format("{} holds no PKCS #8 private key", file);
    auto [key, err] = x509::ParsePKCS8PrivateKey(*der);
    if (err) return std::format("{}: {}", file, util::ErrnoText(err));
    auto ec = dynamic_pointer_cast<ecdsa::PrivateKey>(key);
    if (!ec) return std::format("{} holds no ECDSA key", file);
    return ec;
}

// The first certificate of a PEM file.
std::variant<ptr<x509::Certificate>, std::string> loadCert(const std::string& file) {
    auto text = util::ReadFile(file);
    if (!text) return std::format("can't read {}", file);
    auto der = derOf(*text, "CERTIFICATE");
    if (!der) return std::format("{} holds no certificate", file);
    auto [cert, err] = x509::ParseCertificate(*der);
    if (err) return std::format("{}: {}", file, util::ErrnoText(err));
    return cert;
}

// The names a server certificate is for: the advertise address and the
// host name, as IP addresses or DNS names.
void addName(x509::Certificate& t, const std::string& name) {
    if (name.empty()) return;
    if (auto ip = net::ParseIP(name); ip.size() > 0) {
        for (const auto& have : t.IPAddresses) {
            if (have.Equal(ip)) return;
        }
        t.IPAddresses.push_back(ip);
        return;
    }
    for (const auto& have : t.DNSNames) {
        if (have.view() == name) return;
    }
    t.DNSNames.push_back(string(name));
}

// How long before it is made a certificate starts: a client whose clock is
// a little behind accepts it.
constexpr time::Duration ClockSkew = time::Hour;

// A server certificate from the CA, valid 1 year from now, for the names of
// names (a template's DNSNames and IPAddresses), in PEM with the CA's.
TextOr issueServer(const x509::Certificate& ca, ecdsa::PrivateKey& caKey, const ecdsa::PrivateKey& key,
                                                   const std::string& commonName, const std::vector<string>& dns,
                                                   const std::vector<net::IP>& ips, time::Time now) {
    x509::Certificate t;
    t.Subject.CommonName = string(commonName);
    t.NotBefore = now.Add(-ClockSkew);
    t.NotAfter = now.AddDate(1, 0, 0);
    t.KeyUsage = x509::KeyUsageDigitalSignature;
    t.ExtKeyUsage = {x509::ExtKeyUsageServerAuth};
    t.BasicConstraintsValid = true;
    t.DNSNames = dns;
    t.IPAddresses = ips;
    auto [der, err] = x509::CreateCertificate(nullptr, t, ca, key.PublicKey, caKey);
    if (err) return failed(std::format("can't issue the server certificate: {}", util::ErrnoText(err)));
    return ok(pemOf("CERTIFICATE", der) + pemOf("CERTIFICATE", ca.Raw));
}

std::string schedulerConf(int port) {
    return std::format(
        "# The scheduler of the cluster of jolt cluster init (DIST-004, DIST-008).\n"
        "scheduler {{\n"
        "  listen      = \":{}\"\n"
        "  certificate = \"server.pem\"\n"
        "  key         = \"server.key\"\n"
        "  token_store = \"scheduler.tokens\"\n"
        "}}\n",
        port);
}

std::string cacheConf(int port) {
    return std::format(
        "# The shared cache of the cluster of jolt cluster init (CACHE-003, DIST-008).\n"
        "cache {{\n"
        "  listen      = \":{}\"\n"
        "  storage     = \"cache\"\n"
        "  certificate = \"server.pem\"\n"
        "  key         = \"server.key\"\n"
        "  token_store = \"cache.tokens\"\n"
        "}}\n",
        port);
}

std::string hostnameOf(const ClusterInitOptions& o) { return o.hostname ? o.hostname() : os::Hostname().first.str(); }
time::Time nowOf(const ClusterInitOptions& o) { return o.now ? o.now() : time::Now(); }

// A new server certificate from the cluster's CA for commonName and the
// names, with a new key, written in place of the old ones: the key first,
// so that a reload between the two writes fails to pair the new key with
// the old certificate and keeps the pair in use, and the next one, once
// the certificate is there too, loads the new pair together (SEC-001).
std::optional<std::string> reissueServer(const ClusterFiles& f, const std::string& commonName, const std::vector<string>& dns,
                                         const std::vector<net::IP>& ips, time::Time now) {
    auto ca = loadCert(f.CaCert());
    if (auto* e = std::get_if<std::string>(&ca)) return *e;
    auto caKey = loadKey(f.CaKey());
    if (auto* e = std::get_if<std::string>(&caKey)) return *e;
    auto key = newKey();
    if (auto* e = std::get_if<std::string>(&key)) return *e;
    auto chain = issueServer(*std::get<0>(ca), *std::get<0>(caKey), *std::get<0>(key), commonName, dns, ips, now);
    if (chain.index() == 1) return std::get<1>(chain);
    auto keyText = keyPem(*std::get<0>(key));
    if (keyText.index() == 1) return std::get<1>(keyText);
    if (auto e = writeAtomic(f.ServerKey(), std::get<0>(keyText), 0600)) return e;
    return writeAtomic(f.ServerCert(), std::get<0>(chain), 0644);
}

// Gives the cluster in c a new advertise address (DIST-008 rule 5).
std::optional<std::string> readdress(const ClusterInfo& c, const std::string& addr, const ClusterInitOptions& o) {
    x509::Certificate names;
    addName(names, addr);
    addName(names, hostnameOf(o));
    if (auto e = reissueServer(c.files, addr, names.DNSNames, names.IPAddresses, nowOf(o))) return e;
    return writeAtomic(c.files.Advertise(), addr + "\n", 0600);
}

// The configuration file with the port of its listen setting replaced,
// keeping everything else (DIST-008 rule 5).
std::optional<std::string> changePort(const std::string& file, int port) {
    auto text = util::ReadFile(file);
    if (!text) return std::format("can't read {}", file);
    std::string out;
    bool done = false;
    std::string_view rest = *text;
    while (!rest.empty()) {
        auto nl = rest.find('\n');
        std::string_view line = rest.substr(0, nl == std::string_view::npos ? rest.size() : nl + 1);
        rest.remove_prefix(line.size());
        std::string_view body = line;
        while (!body.empty() && (body.front() == ' ' || body.front() == '\t')) body.remove_prefix(1);
        if (!done && body.starts_with("listen") && body.size() > 6 && (body[6] == ' ' || body[6] == '\t' || body[6] == '=')) {
            auto open = line.find('"'), close = open == std::string_view::npos ? open : line.find('"', open + 1);
            if (close != std::string_view::npos) {
                auto [host, oldPort, err] = net::SplitHostPort(line.substr(open + 1, close - open - 1));
                if (!err) {
                    out += std::string(line.substr(0, open + 1)) + hostPort(host.str(), port) + std::string(line.substr(close));
                    done = true;
                    continue;
                }
            }
        }
        out += line;
    }
    if (!done) return std::format("{} has no listen setting with a port", file);
    return writeAtomic(file, out, 0644);
}

}  // namespace

std::string ClusterFiles::Path(std::string_view name) const { return filepath::Join(dir, name).str(); }

std::string ClusterFiles::Secret(sec::Role r) const { return Path(std::format("join-secret-{}", sec::RoleName(r))); }

std::string ClusterInfo::SchedulerAddress() const { return hostPort(advertise, scheduler_port); }
std::string ClusterInfo::CacheAddress() const { return hostPort(advertise, cache_port); }
std::string ClusterInfo::SchedulerUrl() const { return "https://" + SchedulerAddress(); }
std::string ClusterInfo::CacheUrl() const { return "https://" + CacheAddress(); }

bool HoldsCluster(const std::string& dir) { return util::Exists(ClusterFiles{dir}.Advertise()); }

std::variant<ClusterInfo, std::string> LoadCluster(const std::string& dir) {
    ClusterInfo c;
    c.files.dir = dir;
    if (!HoldsCluster(dir)) {
        std::string why = std::format("{} holds no cluster: create one with jolt cluster init --dir {}", dir, dir);
        // A user who looks for the cluster that root set up (rule 7).
        if (dir != SystemClusterDir && util::Exists(std::string(SystemClusterDir)) && dir == DefaultClusterDir()) {
            why += std::format("; {} exists: to use that cluster, run the command as the user that owns it", SystemClusterDir);
        }
        return why;
    }
    auto addr = util::ReadFile(c.files.Advertise());
    if (!addr) return std::format("can't read {}", c.files.Advertise());
    c.advertise = trim(*addr);
    auto ca = util::ReadFile(c.files.CaCert());
    if (!ca) return std::format("can't read {}", c.files.CaCert());
    c.ca_pem = *ca;
    auto der = derOf(*ca, "CERTIFICATE");
    if (!der) return std::format("{} holds no certificate", c.files.CaCert());
    c.ca_hash = sha256Of(*der);
    auto sc = LoadSchedulerConfig(c.files.SchedulerConf());
    if (auto* e = std::get_if<std::string>(&sc)) return *e;
    auto cc = cache::LoadServerConfig(c.files.CacheConf());
    if (auto* e = std::get_if<std::string>(&cc)) return *e;
    auto sp = portOf(std::get<SchedulerFileConfig>(sc).listen);
    auto cp = portOf(std::get<cache::ServerConfig>(cc).listen);
    if (!sp) return std::format("{}: listen has no port", c.files.SchedulerConf());
    if (!cp) return std::format("{}: listen has no port", c.files.CacheConf());
    c.scheduler_port = *sp;
    c.cache_port = *cp;
    return c;
}

std::vector<std::string> MachineAddresses() {
    std::vector<std::string> out;
    auto [addrs, err] = net::InterfaceAddrs();
    if (err) return out;
    for (const auto& a : addrs) {
        net::IP ip;
        if (auto n = dynamic_pointer_cast<net::IPNet>(a)) ip = n->IP;
        else if (auto i = dynamic_pointer_cast<net::IPAddr>(a)) ip = i->IP;
        if (ip.size() > 0) out.push_back(ip.String().str());
    }
    return out;
}

std::vector<std::string> AdvertiseCandidates(const std::vector<std::string>& addresses) {
    std::vector<std::string> out;
    for (const auto& a : addresses) {
        // An address with a zone, such as fe80::1%eth0, is link-local.
        if (a.find('%') != std::string::npos) continue;
        net::IP ip = net::ParseIP(a);
        if (ip.size() == 0 || ip.IsLoopback() || ip.IsLinkLocalUnicast() || ip.IsUnspecified()) continue;
        std::string s = ip.String().str();
        if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
    }
    return out;
}

std::optional<std::string> EnsureJoinSecrets(const ClusterFiles& f) {
    for (sec::Role r : JoinRoles) {
        if (util::Exists(f.Secret(r))) continue;
        if (auto e = writeAtomic(f.Secret(r), secretText(sec::NewJoinSecret()) + "\n", 0600)) return e;
    }
    return std::nullopt;
}

std::variant<ClusterInitResult, ClusterInitError> InitCluster(const ClusterInitOptions& o) {
    const std::string& dir = o.dir;
    if (HoldsCluster(dir)) {
        auto loaded = LoadCluster(dir);
        if (auto* e = std::get_if<std::string>(&loaded)) return ClusterInitError{1, *e};
        ClusterInfo c = std::get<ClusterInfo>(loaded);
        // Rule 5: what is given and differs from the cluster's changes;
        // everything else is kept.
        const bool newAddr = o.advertise_addr && !o.advertise_addr->empty() && *o.advertise_addr != c.advertise;
        const bool newSchedulerPort = o.scheduler_port && *o.scheduler_port != c.scheduler_port;
        const bool newCachePort = o.cache_port && *o.cache_port != c.cache_port;
        if (!newAddr && !newSchedulerPort && !newCachePort) {
            return ClusterInitError{1, std::format("{} already holds a cluster: start it with jolt cluster serve --dir {}", dir, dir)};
        }
        ClusterInitResult res;
        if (newSchedulerPort) {
            if (auto e = changePort(c.files.SchedulerConf(), *o.scheduler_port)) return ClusterInitError{1, std::format("{}: {}", dir, *e)};
            c.scheduler_port = *o.scheduler_port;
            res.changed.push_back(std::format("the scheduler's port {}", c.scheduler_port));
        }
        if (newCachePort) {
            if (auto e = changePort(c.files.CacheConf(), *o.cache_port)) return ClusterInitError{1, std::format("{}: {}", dir, *e)};
            c.cache_port = *o.cache_port;
            res.changed.push_back(std::format("the shared cache's port {}", c.cache_port));
        }
        if (newAddr) {
            if (auto e = readdress(c, *o.advertise_addr, o)) return ClusterInitError{1, std::format("{}: {}", dir, *e)};
            c.advertise = *o.advertise_addr;
            res.changed.insert(res.changed.begin(), std::format("the advertise address {}", c.advertise));
            res.readdressed = true;
        }
        if (auto e = EnsureJoinSecrets(c.files)) return ClusterInitError{1, std::format("{}: {}", dir, *e)};
        res.cluster = c;
        return res;
    }

    // The advertise address, before anything is written (rule 3).
    std::string addr;
    if (o.advertise_addr) {
        addr = *o.advertise_addr;
        if (addr.empty()) return ClusterInitError{2, "--advertise-addr is empty: give the host name or IP address the cluster is reached at"};
    } else {
        auto all = AdvertiseCandidates(o.addresses ? o.addresses() : MachineAddresses());
        if (all.size() != 1) {
            std::string list;
            for (const auto& a : all) list += (list.empty() ? "" : ", ") + a;
            if (all.empty()) {
                return ClusterInitError{2, "this machine has no IP address that is neither loopback nor link-local: choose the address the "
                                           "cluster is reached at with --advertise-addr"};
            }
            return ClusterInitError{2, std::format("this machine has more than one IP address that is neither loopback nor link-local ({}): "
                                                   "choose the one the cluster is reached at with --advertise-addr",
                                                   list)};
        }
        addr = all.front();
    }

    // What init created, removed again if it fails (rule 4).
    const bool created = !util::Exists(dir);
    std::vector<std::string> written;
    auto fail = [&](const std::string& why) -> ClusterInitError {
        if (created) {
            (void)os::RemoveAll(dir);
        } else {
            for (auto it = written.rbegin(); it != written.rend(); ++it) (void)os::RemoveAll(*it);
        }
        return ClusterInitError{1, std::format("can't set up a cluster in {}: {}", dir, why)};
    };
    auto denied = [](const gopp::error& err) {
        return util::ErrnoText(err) + (os::IsPermission(err) ? ": choose another directory with --dir" : "");
    };
    if (auto err = os::MkdirAll(dir, 0700)) return fail(denied(err));
    if (auto err = os::Chmod(dir, 0700)) return fail(denied(err));
    ClusterFiles f{dir};
    auto write = [&](const std::string& p, std::string_view data, os::FileMode mode) -> std::optional<std::string> {
        written.push_back(p);
        return writeAtomic(p, data, mode);
    };

    const time::Time now = nowOf(o);
    // The CA (rule 2): ECDSA P-256, valid 10 years.
    auto caKey = newKey();
    if (auto* e = std::get_if<std::string>(&caKey)) return fail(*e);
    x509::Certificate t;
    t.Subject.CommonName = string(std::format("Jolt cluster CA {}", addr));
    t.NotBefore = now.Add(-ClockSkew);
    t.NotAfter = now.AddDate(10, 0, 0);
    t.KeyUsage = x509::KeyUsageCertSign | x509::KeyUsageCRLSign | x509::KeyUsageDigitalSignature;
    t.BasicConstraintsValid = true;
    t.IsCA = true;
    t.MaxPathLen = 0;
    t.MaxPathLenZero = true;
    auto& ck = *std::get<0>(caKey);
    auto [caDer, cerr] = x509::CreateCertificate(nullptr, t, t, ck.PublicKey, ck);
    if (cerr) return fail(std::format("can't create the CA certificate: {}", util::ErrnoText(cerr)));
    auto [ca, perr] = x509::ParseCertificate(caDer);
    if (perr) return fail(util::ErrnoText(perr));

    auto key = newKey();
    if (auto* e = std::get_if<std::string>(&key)) return fail(*e);
    x509::Certificate names;
    addName(names, addr);
    addName(names, hostnameOf(o));
    auto chain = issueServer(*ca, ck, *std::get<0>(key), addr, names.DNSNames, names.IPAddresses, now);
    if (chain.index() == 1) return fail(std::get<1>(chain));
    auto caKeyPem = keyPem(ck);
    auto keyText = keyPem(*std::get<0>(key));
    if (caKeyPem.index() == 1) return fail(std::get<1>(caKeyPem));
    if (keyText.index() == 1) return fail(std::get<1>(keyText));

    std::optional<std::string> e;
    if (!e) e = write(f.CaKey(), std::get<0>(caKeyPem), 0600);
    if (!e) e = write(f.CaCert(), pemOf("CERTIFICATE", caDer), 0644);
    if (!e) e = write(f.ServerKey(), std::get<0>(keyText), 0600);
    if (!e) e = write(f.ServerCert(), std::get<0>(chain), 0644);
    if (!e) e = write(f.SchedulerConf(), schedulerConf(o.scheduler_port.value_or(DefaultClusterSchedulerPort)), 0644);
    if (!e) e = write(f.CacheConf(), cacheConf(o.cache_port.value_or(DefaultClusterCachePort)), 0644);
    for (sec::Role r : JoinRoles) {
        if (!e) e = write(f.Secret(r), secretText(sec::NewJoinSecret()) + "\n", 0600);
    }
    for (const auto& store : {f.SchedulerTokens(), f.CacheTokens()}) {
        if (e) break;
        written.push_back(store);
        if (auto se = sec::TokenStore(store).Init()) e = se->message;
    }
    if (!e) {
        written.push_back(f.Storage());
        if (auto err = os::MkdirAll(f.Storage(), 0700)) e = std::format("can't create {}: {}", f.Storage(), util::ErrnoText(err));
    }
    // Last: from here on the directory holds a cluster.
    if (!e) e = write(f.Advertise(), addr + "\n", 0600);
    if (e) return fail(*e);

    auto loaded = LoadCluster(dir);
    if (auto* le = std::get_if<std::string>(&loaded)) return fail(*le);
    ClusterInitResult res;
    res.cluster = std::get<ClusterInfo>(loaded);
    return res;
}

namespace {

// The role's join secret, or an error naming the file.
TextOr readSecret(const ClusterFiles& f, sec::Role role) {
    auto text = util::ReadFile(f.Secret(role));
    if (!text) return failed(std::format("can't read {}", f.Secret(role)));
    auto [raw, err] = base64::RawURLEncoding.DecodeString(trim(*text));
    if (err || raw.size() != sec::JoinSecretSize) return failed(std::format("{} holds no join secret", f.Secret(role)));
    return ok(bytesText(raw));
}

}  // namespace

std::variant<std::string, ClusterInitError> JoinStringOf(const ClusterInfo& c, sec::Role role) {
    auto secret = readSecret(c.files, role);
    if (secret.index() == 1) return ClusterInitError{1, std::get<1>(secret)};
    sec::JoinString j;
    j.role = role;
    j.scheduler_url = c.SchedulerUrl();
    j.cache_url = c.CacheUrl();
    j.ca_hash = c.ca_hash;
    j.secret = std::get<0>(secret);
    return sec::EncodeJoinString(j);
}

std::optional<std::string> RotateJoinSecret(const ClusterInfo& c, sec::Role role) {
    return writeAtomic(c.files.Secret(role), secretText(sec::NewJoinSecret()) + "\n", 0600);
}

std::variant<std::optional<sec::Role>, std::string> RoleOfJoinSecret(const ClusterFiles& f, std::string_view secret) {
    std::optional<sec::Role> found;
    for (sec::Role r : JoinRoles) {
        auto held = readSecret(f, r);
        if (held.index() == 1) return std::get<1>(held);
        const std::string& h = std::get<0>(held);
        if (subtle::ConstantTimeCompare(as_bytes(std::string_view(h)), as_bytes(secret)) == 1) found = r;
    }
    return found;
}

Renewal RenewServerCertificate(const ClusterFiles& f, time::Time now) {
    Renewal r;
    auto cur = loadCert(f.ServerCert());
    if (auto* e = std::get_if<std::string>(&cur)) {
        r.error = *e;
        return r;
    }
    const auto& leaf = *std::get<0>(cur);
    r.not_after = leaf.NotAfter;
    if (!leaf.NotAfter.Before(now.Add(time::Duration(RenewWithin)))) return r;
    if (auto e = reissueServer(f, leaf.Subject.CommonName.str(), leaf.DNSNames, leaf.IPAddresses, now)) {
        r.error = *e;
        return r;
    }
    r.renewed = true;
    r.not_after = now.AddDate(1, 0, 0);
    return r;
}

namespace {

// The host of an https url, without brackets, and its "host:port".
struct Target {
    std::string host, address;
};

std::optional<Target> targetOf(std::string_view url) {
    constexpr std::string_view scheme = "https://";
    if (!url.starts_with(scheme)) return std::nullopt;
    std::string_view rest = url.substr(scheme.size());
    while (rest.ends_with('/')) rest.remove_suffix(1);
    auto [host, port, err] = net::SplitHostPort(rest);
    if (err || host.view().empty()) return std::nullopt;
    return Target{host.str(), std::string(rest)};
}

// The check of rule 12: the chain verifies against the CA certificate the
// server presents, whose SHA-256 is pin, and the leaf is valid for host.
gopp::error verifyPinned(const std::vector<slice<byte>>& raw, const std::array<std::uint8_t, 32>& pin, const std::string& host) {
    if (raw.empty()) return errors::New("it presented no certificate");
    ptr<x509::Certificate> ca;
    for (const auto& der : raw) {
        if (sha256Of(der) != pin) continue;
        auto [c, err] = x509::ParseCertificate(der);
        if (err) return errors::New(string(std::format("its CA certificate doesn't parse: {}", util::ErrnoText(err))));
        ca = c;
    }
    if (!ca) return errors::New("its CA doesn't match the join string");
    auto [leaf, lerr] = x509::ParseCertificate(raw.front());
    if (lerr) return errors::New(string(std::format("its certificate doesn't parse: {}", util::ErrnoText(lerr))));
    auto roots = x509::NewCertPool();
    roots->AddCert(ca);
    x509::VerifyOptions vo;
    vo.Roots = roots;
    vo.DNSName = string(host);
    auto [chains, verr] = leaf->Verify(vo);
    if (verr) {
        if (errors::As<x509::HostnameError>(verr)) return errors::New(string(std::format("its certificate isn't valid for {}", host)));
        return errors::New(string(std::format("its certificate doesn't verify against its CA: {}", util::ErrnoText(verr))));
    }
    return nullptr;
}

tls::Config pinnedTLS(const std::array<std::uint8_t, 32>& pin, const std::string& host) {
    tls::Config cfg;
    cfg.MinVersion = tls::VersionTLS13;
    cfg.MaxVersion = tls::VersionTLS13;
    cfg.NextProtos = {string("h2")};
    // Verified only by VerifyPeerCertificate: the OS's roots play no part.
    cfg.InsecureSkipVerify = true;
    cfg.VerifyPeerCertificate = [pin, host](const std::vector<slice<byte>>& raw, const std::vector<std::vector<slice<byte>>>&) {
        return verifyPinned(raw, pin, host);
    };
    return cfg;
}

}  // namespace

std::variant<Enrolled, std::string> EnrollWith(const sec::JoinString& j, const std::string& machine, std::chrono::milliseconds timeout) {
    auto target = targetOf(j.scheduler_url);
    if (!target) return std::format("the join string's scheduler url {} isn't https://<host>:<port>", j.scheduler_url);
    tls::Config cfg = pinnedTLS(j.ca_hash, target->host);

    // The check first, on a connection of its own that sends nothing but
    // the handshake, so that its error is the reason.
    {
        net::Dialer d;
        d.Timeout = time::Duration(timeout);
        auto [conn, derr] = d.Dial("tcp", target->address);
        if (derr) return std::format("can't reach the scheduler {}: {}", j.scheduler_url, util::ErrnoText(derr));
        (void)conn->SetDeadline(time::Now().Add(time::Duration(timeout)));
        auto t = tls::Client(conn, cfg);
        auto herr = t->Handshake();
        t->Close();
        if (herr) {
            std::string why = util::ErrnoText(herr);
            for (std::string_view known : {"its CA doesn't match the join string", "isn't valid for", "doesn't verify against its CA",
                                           "presented no certificate", "doesn't parse"}) {
                if (auto at = why.find(known); at != std::string::npos) {
                    // The reason alone, from "its ..." on.
                    auto its = why.rfind("its ", at);
                    why = why.substr(its == std::string::npos ? at : its);
                    break;
                }
            }
            return std::format("the scheduler {} was refused: {}", j.scheduler_url, why);
        }
    }

    auto [cc, err] = grpc::NewClient(target->address, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(cfg))});
    if (err) return std::format("can't reach the scheduler {}: {}", j.scheduler_url, util::ErrnoText(err));
    auto [ctx, cancel] = context::WithTimeout(context::Background(), time::Duration(timeout));
    pb::EnrollRequest req;
    req.JoinSecret = toSlice(as_bytes(std::string_view(j.secret)));
    req.Machine = string(machine);
    auto [res, cerr] = pb::NewClusterClient(cc)->Enroll(ctx, req);
    cancel();
    cc->Close();
    if (cerr) {
        auto s = grpc::status::Convert(cerr);
        switch (s->Code()) {
        case codes::Unimplemented:
            return std::format("the scheduler {} wasn't set up with jolt cluster init: it offers no enrollment", j.scheduler_url);
        case codes::Unauthenticated:
            return std::format("the join string is no longer valid: the cluster of {} doesn't hold its join secret (it was rotated, or the "
                               "join string is another cluster's)",
                               j.scheduler_url);
        default: return std::format("the scheduler {} refused the enrollment: {}", j.scheduler_url, s->Message().str());
        }
    }
    Enrolled e;
    e.token = res->Token.str();
    e.token_id = res->TokenId.str();
    auto role = sec::ParseRole(res->Role.view());
    if (!sec::IsToken(e.token) || !role || *role != j.role) {
        return std::format("the scheduler {} answered the enrollment with something that isn't a token of the join string's role", j.scheduler_url);
    }
    e.role = *role;
    if (sha256Of(res->CaCertificate) != j.ca_hash) return std::format("the scheduler {} answered with a CA that doesn't match the join string", j.scheduler_url);
    e.ca_pem = pemOf("CERTIFICATE", res->CaCertificate);
    return e;
}

}  // namespace jolt::dist
