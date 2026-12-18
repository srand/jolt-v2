// Unit tests of the credentials of the downloads Jolt performs
// (DOWNLOAD-003): the credentials block of client.conf and worker.conf,
// how an entry matches a URL, the headers it sends, the errors of a
// refused request and a missing secret, redaction, and the checks of ssh
// keys.
#include "download/credentials.hpp"

#include "dsl/parser.hpp"
#include "engine/client_config.hpp"
#include "dist/worker_config.hpp"
#include "dsl/format.hpp"
#include "sandbox/helper.hpp"

#include <gopp/encoding/base64.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

using namespace jolt;
using namespace jolt::testing;

namespace {

// The credentials of a client.conf whose text is conf, or its error.
std::variant<std::vector<download::Credential>, std::string> load(const std::string& conf) {
    dsl::SourceFile src{"client.conf", conf, dsl::FileKind::workspace};
    auto parsed = dsl::Parse(src);
    if (parsed.error) return parsed.error->String();
    for (const auto& s : parsed.file->stmts) {
        if (s.kind == dsl::Stmt::Kind::block && s.keyword == "credentials") {
            auto r = download::LoadCredentials("client.conf", s);
            if (auto* e = std::get_if<dsl::Error>(&r)) return e->String();
            return std::get<std::vector<download::Credential>>(r);
        }
    }
    return std::string("no credentials block");
}

std::string errorOf(const std::string& conf) {
    auto r = load(conf);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    return {};
}

std::vector<download::Credential> entries(const std::string& conf) {
    auto r = load(conf);
    if (auto* e = std::get_if<std::string>(&r)) ADD_FAILURE() << *e;
    auto* v = std::get_if<std::vector<download::Credential>>(&r);
    return v ? *v : std::vector<download::Credential>{};
}

// The SSH wire format's string.
std::string sshString(const std::string& s) {
    std::string out(4, '\0');
    for (int k = 0; k < 4; ++k) out[static_cast<std::size_t>(k)] = static_cast<char>((s.size() >> (24 - 8 * k)) & 0xff);
    return out + s;
}

std::string b64(const std::string& s) { return gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(s))).str(); }

const std::string ed25519Blob = sshString("ssh-ed25519") + sshString(std::string(32, '\x42'));
const std::string hostKey = "ssh-ed25519 " + b64(ed25519Blob);

// An OpenSSH private key file whose public key is pub, encrypted with
// cipher ("none" for no passphrase).
std::string privateKey(const std::string& pub, const std::string& cipher = "none") {
    std::string blob = std::string("openssh-key-v1", 14) + '\0' + sshString(cipher) + sshString(cipher == "none" ? "none" : "bcrypt") + sshString("") +
                       std::string("\0\0\0\1", 4) + sshString(pub) + sshString(std::string(64, '\x07'));
    std::string text = b64(blob), wrapped;
    for (std::size_t k = 0; k < text.size(); k += 70) wrapped += text.substr(k, 70) + "\n";
    return "-----BEGIN OPENSSH PRIVATE KEY-----\n" + wrapped + "-----END OPENSSH PRIVATE KEY-----\n";
}

// An rsa public key of bits bits.
std::string rsaBlob(std::size_t bits) {
    std::string n(bits / 8, '\x55');
    n[0] = '\xc1';
    return sshString("ssh-rsa") + sshString("\x01\x00\x01") + sshString(std::string(1, '\0') + n);
}

const char* background = R"(credentials {
  "npm.example.com" {
    kind   = "bearer"
    secret = "npm_token"
  }
  "git.example.com" {
    kind     = "basic"
    secret   = "git_token"
    username = "ci"
  }
}
)";

}  // namespace

TEST(DOWNLOAD003, Rule1_TheBlockMapsHostsToAKindAndASecret) {
    auto e = entries(background);
    ASSERT_EQ(e.size(), 2u);
    EXPECT_EQ(e[0].host, "npm.example.com");
    EXPECT_EQ(e[0].kind, download::CredentialKind::bearer);
    EXPECT_EQ(e[0].secret, "npm_token");
    EXPECT_EQ(e[0].line, 2);
    EXPECT_EQ(e[1].host, "git.example.com");
    EXPECT_EQ(e[1].kind, download::CredentialKind::basic);
    EXPECT_EQ(e[1].username, "ci");
    auto more = entries("credentials {\n  \"crates.example.com:8443\" {\n    kind   = \"token\"\n    secret = \"cargo_token\"\n  }\n  \"git.example.com\" {\n"
                        "    kind     = \"ssh\"\n    secret   = \"deploy_key\"\n    host_key = \"" + hostKey + "\"\n  }\n}\n");
    ASSERT_EQ(more.size(), 2u);
    EXPECT_EQ(more[0].host, "crates.example.com:8443");
    EXPECT_EQ(more[1].kind, download::CredentialKind::ssh);
    EXPECT_EQ(more[1].host_key, hostKey);
}

// jolt fmt keeps an entry's form (DSL-017).
TEST(DOWNLOAD003, Rule1_FormattingKeepsTheEntries) {
    dsl::SourceFile src{"client.conf", background, dsl::FileKind::workspace};
    auto parsed = dsl::Parse(src);
    ASSERT_FALSE(parsed.error) << parsed.error->String();
    auto f = dsl::Format(*parsed.file);
    ASSERT_TRUE(std::holds_alternative<std::string>(f));
    EXPECT_EQ(std::get<std::string>(f), background);
}

// A quoted name starts a statement only inside a credentials block.
TEST(DOWNLOAD003, Rule1_AQuotedEntryOutsideTheBlockIsASyntaxError) {
    dsl::SourceFile src{"client.conf", "email {\n  \"npm.example.com\" {\n    kind = \"bearer\"\n  }\n}\n", dsl::FileKind::workspace};
    auto parsed = dsl::Parse(src);
    ASSERT_TRUE(parsed.error);
    EXPECT_NE(parsed.error->String().find("client.conf:"), std::string::npos) << parsed.error->String();
    EXPECT_NE(parsed.error->String().find("found a string"), std::string::npos) << parsed.error->String();
}

TEST(DOWNLOAD003, S11_AMalformedBlockNamesTheFileTheLineAndTheEntry) {
    const std::string entry = "\"npm.example.com\"";
    auto block = [](const std::string& body) { return "credentials {\n  \"npm.example.com\" {\n" + body + "  }\n}\n"; };
    struct Case {
        std::string conf, line, says;
    };
    const std::vector<Case> cases = {
        {block("    kind   = \"password\"\n    secret = \"npm_token\"\n"), "client.conf:3:", "kind \"password\" isn't bearer, basic, token or ssh"},
        {block("    secret = \"npm_token\"\n"), "client.conf:2:", "has no kind"},
        {block("    kind = \"bearer\"\n"), "client.conf:2:", "has no secret"},
        {block("    kind = \"basic\"\n    secret = \"t\"\n"), "client.conf:2:", "has no username"},
        {block("    kind = \"ssh\"\n    secret = \"t\"\n"), "client.conf:2:", "has no host_key"},
        {block("    kind = \"bearer\"\n    secret = \"t\"\n    password = \"x\"\n"), "client.conf:5:", "unknown field \"password\""},
        {block("    kind = \"bearer\"\n    secret = \"t\"\n    username = \"ci\"\n"), "client.conf:5:", "unknown field \"username\""},
        {block("    kind = \"bearer\"\n    secret = \"t\"\n    host_key = \"" + hostKey + "\"\n"), "client.conf:5:", "unknown field \"host_key\""},
        {block("    kind = \"ssh\"\n    secret = \"t\"\n    host_key = \"ssh-ed25519 notbase64!\"\n"), "client.conf:5:", "host_key isn't one OpenSSH public key"},
        {block("    kind = \"bearer\"\n    secret = \"Not-A-Name\"\n"), "client.conf:4:", "isn't a secret's name"},
    };
    for (const auto& c : cases) {
        std::string e = errorOf(c.conf);
        for (const std::string& s : {c.line, entry, c.says}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    for (const std::string key : {"NPM.example.com", "https://npm.example.com", "npm.example.com:0", "npm.example.com:99999", "npm..example.com", "npm/x",
                                  ""}) {
        std::string e = errorOf("credentials {\n  \"" + key + "\" {\n    kind   = \"bearer\"\n    secret = \"t\"\n  }\n}\n");
        EXPECT_NE(e.find("client.conf:2:"), std::string::npos) << key << ": " << e;
        EXPECT_NE(e.find("isn't a host name or host:port in lower case"), std::string::npos) << key << ": " << e;
    }
    std::string twice = errorOf("credentials {\n  \"a.example\" {\n    kind   = \"bearer\"\n    secret = \"t\"\n  }\n  \"a.example\" {\n    kind   = "
                                "\"bearer\"\n    secret = \"u\"\n  }\n}\n");
    for (const char* s : {"client.conf:6:", "\"a.example\"", "given twice; the first is on line 2"}) EXPECT_NE(twice.find(s), std::string::npos) << s << "\n" << twice;
}

// The block in client.conf (DSL-026) and worker.conf (DIST-002).
TEST(DOWNLOAD003, S11_ClientConfAndWorkerConfReadTheBlock) {
    const std::string dir = Join(TempDir(), "download003-conf-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(dir);
    WriteFile(Join(dir, "client.conf"), background);
    auto c = engine::LoadClientConfig(Join(dir, "client.conf"));
    ASSERT_TRUE(std::holds_alternative<engine::ClientConfig>(c)) << std::get<std::string>(c);
    EXPECT_EQ(std::get<engine::ClientConfig>(c).credentials.size(), 2u);
    WriteFile(Join(dir, "client.conf"), "credentials {\n  \"npm.example.com\" {\n    kind   = \"password\"\n    secret = \"npm_token\"\n  }\n}\n");
    auto bad = engine::LoadClientConfig(Join(dir, "client.conf"));
    ASSERT_TRUE(std::holds_alternative<std::string>(bad));
    for (const std::string& s : {Join(dir, "client.conf") + ":3:", std::string("\"npm.example.com\""), std::string("password")}) {
        EXPECT_NE(std::get<std::string>(bad).find(s), std::string::npos) << s << "\n" << std::get<std::string>(bad);
    }
    WriteFile(Join(dir, "worker.conf"), "worker {\n  scheduler = \"https://s.example:9091\"\n  cache     = \"https://c.example:9092\"\n  credentials {\n"
                                        "    \"npm.example.com\" {\n      kind   = \"bearer\"\n      secret = \"npm_token\"\n    }\n  }\n}\n");
    auto w = dist::LoadWorkerConfig(Join(dir, "worker.conf"));
    ASSERT_TRUE(std::holds_alternative<dist::WorkerFileConfig>(w)) << std::get<std::string>(w);
    ASSERT_EQ(std::get<dist::WorkerFileConfig>(w).credentials.size(), 1u);
    EXPECT_EQ(std::get<dist::WorkerFileConfig>(w).credentials[0].host, "npm.example.com");
    WriteFile(Join(dir, "worker.conf"), "worker {\n  credentials {\n    \"npm.example.com\" {\n      kind   = \"bearer\"\n    }\n  }\n}\n");
    auto wbad = dist::LoadWorkerConfig(Join(dir, "worker.conf"));
    ASSERT_TRUE(std::holds_alternative<std::string>(wbad));
    for (const std::string& s : {Join(dir, "worker.conf") + ":3:", std::string("\"npm.example.com\""), std::string("has no secret")}) {
        EXPECT_NE(std::get<std::string>(wbad).find(s), std::string::npos) << s << "\n" << std::get<std::string>(wbad);
    }
    RemoveAll(dir);
}

TEST(DOWNLOAD003, Rule2_AnEntryMatchesItsSchemeHostAndPort) {
    auto e = entries("credentials {\n  \"npm.example.com\" {\n    kind   = \"bearer\"\n    secret = \"a\"\n  }\n  \"npm.example.com:8443\" {\n    kind   = "
                     "\"bearer\"\n    secret = \"b\"\n  }\n  \"git.example.com\" {\n    kind     = \"ssh\"\n    secret   = \"c\"\n    host_key = \"" +
                     hostKey + "\"\n  }\n}\n");
    auto secret = [&](const std::string& url) {
        const download::Credential* c = download::Match(e, url);
        return c ? c->secret : std::string("-");
    };
    EXPECT_EQ(secret("https://npm.example.com/a.tgz"), "a");
    EXPECT_EQ(secret("https://NPM.Example.com:443/a.tgz"), "a");
    EXPECT_EQ(secret("https://npm.example.com:8443/a.tgz"), "b");
    EXPECT_EQ(secret("https://npm.example.com:9000/a.tgz"), "-");
    EXPECT_EQ(secret("http://npm.example.com/a.tgz"), "-");  // never over plain http
    EXPECT_EQ(secret("https://cdn.example.net/a.tgz"), "-");
    // An ssh entry only for ssh URLs, and an https entry only for https.
    EXPECT_EQ(secret("https://git.example.com/team/lib.git"), "-");
    EXPECT_EQ(secret("git@git.example.com:team/lib.git"), "c");
    EXPECT_EQ(secret("ssh://git@git.example.com/team/lib.git"), "c");
    EXPECT_EQ(secret("ssh://git.example.com:22/team/lib.git"), "c");
    EXPECT_EQ(secret("ssh://git.example.com:2222/team/lib.git"), "-");
    EXPECT_EQ(secret("npm.example.com:x"), "-");
}

TEST(DOWNLOAD003, Rule2_TheHeadersOfEachKind) {
    download::Credential c;
    c.kind = download::CredentialKind::bearer;
    EXPECT_EQ(download::AuthorizationValue(c, "s3cr3t-npm"), "Bearer s3cr3t-npm");
    EXPECT_EQ(download::AuthorizationValue(c, "s3cr3t-npm\n"), "Bearer s3cr3t-npm");  // a secret file's line break
    c.kind = download::CredentialKind::basic;
    c.username = "ci";
    EXPECT_EQ(download::AuthorizationValue(c, "s3cr3t-git"), "Basic " + b64("ci:s3cr3t-git"));
    c.kind = download::CredentialKind::token;
    EXPECT_EQ(download::AuthorizationValue(c, "cargo-abc"), "cargo-abc");
}

TEST(DOWNLOAD003, S06_ARefusedRequestSaysHowToFixIt) {
    std::string e = download::RefusedError("https://files.example.com/a.tgz", 401, nullptr);
    for (const char* s : {"files.example.com", "401", "credentials block of client.conf or worker.conf"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    download::Credential c;
    c.kind = download::CredentialKind::bearer;
    c.secret = "npm_token";
    e = download::RefusedError("https://npm.example.com:8443/a.tgz", 403, &c);
    for (const char* s : {"npm.example.com:8443", "403", "bearer", "npm_token"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST(DOWNLOAD003, S07_AMissingSecretNamesTheHostTheSecretAndWhereItWasLookedFor) {
    download::Credentials creds(entries(background), [](const std::string& name) {
        return download::SecretLookup{std::nullopt, "it was looked for in the environment variable JOLT_SECRET_" + std::string(name == "npm_token" ? "NPM_TOKEN" : "X")};
    });
    auto r = creds.Resolve("https://npm.example.com/a.tgz");
    ASSERT_TRUE(r.entry);
    ASSERT_TRUE(r.error);
    for (const char* s : {"npm.example.com", "npm_token", "JOLT_SECRET_NPM_TOKEN"}) EXPECT_NE(r.error->find(s), std::string::npos) << s << "\n" << *r.error;
    EXPECT_FALSE(creds.Resolve("https://other.example.com/").entry);
}

// Security: every form a value is sent in is redacted (rule 6).
TEST(DOWNLOAD003, Rule6_RedactionCoversTheValueAndTheFormsItIsSentIn) {
    download::Credentials creds(entries(background), [](const std::string& name) {
        return download::SecretLookup{name == "npm_token" ? std::optional<std::string>("s3cr3t-npm\n") : std::optional<std::string>("s3cr3t-git"), ""};
    });
    EXPECT_EQ(creds.Redact("s3cr3t-npm"), "s3cr3t-npm");  // nothing handed out yet
    (void)creds.Resolve("https://npm.example.com/");
    (void)creds.Resolve("https://git.example.com/");
    const std::string text = "Bearer s3cr3t-npm; Basic " + b64("ci:s3cr3t-git") + "; s3cr3t-git";
    std::string r = creds.Redact(text);
    for (const std::string& s : {std::string("s3cr3t"), b64("ci:s3cr3t-git")}) EXPECT_EQ(r.find(s), std::string::npos) << r;
    EXPECT_EQ(r, "Bearer ****; Basic ****; ****");
    EXPECT_EQ(creds.HostsOf({"https://npm.example.com/x", "https://npm.example.com/y", "git@git.example.com:x", "https://git.example.com/z"}),
              (std::vector<std::string>{"git.example.com", "npm.example.com"}));
}

TEST(DOWNLOAD003, Rule3_SshKeysAreCheckedAndFingerprinted) {
    EXPECT_EQ(download::PrivateKeyProblem(privateKey(ed25519Blob)), std::nullopt);
    EXPECT_EQ(download::PrivateKeyProblem(privateKey(sshString("ecdsa-sha2-nistp256") + sshString("nistp256") + sshString(std::string(65, '\x04')))),
              std::nullopt);
    EXPECT_EQ(download::PrivateKeyProblem(privateKey(rsaBlob(3072))), std::nullopt);
    auto small = download::PrivateKeyProblem(privateKey(rsaBlob(2048)));
    ASSERT_TRUE(small);
    EXPECT_NE(small->find("2048 bits"), std::string::npos) << *small;
    auto pass = download::PrivateKeyProblem(privateKey(ed25519Blob, "aes256-ctr"));
    ASSERT_TRUE(pass);
    EXPECT_NE(pass->find("passphrase"), std::string::npos) << *pass;
    auto dsa = download::PrivateKeyProblem(privateKey(sshString("ssh-dss") + sshString("x")));
    ASSERT_TRUE(dsa);
    EXPECT_NE(dsa->find("ssh-dss"), std::string::npos) << *dsa;
    EXPECT_TRUE(download::PrivateKeyProblem("-----BEGIN RSA PRIVATE KEY-----\nMIIE\n-----END RSA PRIVATE KEY-----\n"));
    // As ssh-keygen -l prints it: SHA256 of the blob, base64 without padding.
    auto fp = download::HostKeyFingerprint(hostKey + " comment");
    ASSERT_TRUE(fp);
    EXPECT_TRUE(fp->starts_with("SHA256:")) << *fp;
    EXPECT_EQ(fp->size(), 7u + 43u) << *fp;
    EXPECT_FALSE(download::HostKeyFingerprint("ssh-rsa " + b64(ed25519Blob)));  // the blob's own type differs
}

TEST(DOWNLOAD003, Rule3_SshUrls) {
    auto e = download::EndpointOf("git@git.example.com:team/lib.git");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->scheme, "ssh");
    EXPECT_EQ(e->user, "git");
    EXPECT_EQ(e->host, "git.example.com");
    EXPECT_EQ(e->path, "team/lib.git");
    e = download::EndpointOf("ssh://deploy@Git.Example.com:2222/team/lib.git");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->user, "deploy");
    EXPECT_EQ(e->host, "git.example.com");
    EXPECT_EQ(e->port, "2222");
    EXPECT_EQ(e->path, "/team/lib.git");
    for (const char* not_ssh : {"/srv/r.git", "./r", "C:/r.git", "file:///r.git", "https://git.example.com/r.git"}) EXPECT_FALSE(download::IsSshUrl(not_ssh)) << not_ssh;
}
