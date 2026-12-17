// Unit tests of unpacking an image as the root file system a
// configuration's jobs run in (SANDBOX-008 rule 2): layers applied in
// order, links made relative (CACHE-004), digests checked, and the image's
// platform and environment from its config.
#include "oci/build.hpp"
#include "files/paths.hpp"
#include "oci/layout.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <format>
#include <string>
#include <vector>

using namespace jolt;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
namespace tar = gopp::tar;

namespace {

struct Entry {
    char type;  // 'f', 'd', 'l'
    std::string path, text;
    std::int64_t mode = 0644;
};

std::string layer(const std::vector<Entry>& entries) {
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto tw = tar::NewWriter(buf);
    for (const auto& e : entries) {
        tar::Header h;
        h.Name = gopp::string(e.path);
        h.Mode = e.mode;
        if (e.type == 'd') {
            h.Typeflag = tar::TypeDir;
        } else if (e.type == 'l') {
            h.Typeflag = tar::TypeSymlink;
            h.Linkname = gopp::string(e.text);
        } else {
            h.Typeflag = tar::TypeReg;
            h.Size = static_cast<gopp::int64>(e.text.size());
        }
        EXPECT_FALSE(tw->WriteHeader(h));
        if (e.type == 'f') {
            EXPECT_FALSE(gopp::io::WriteString(*tw, e.text).second);
        }
    }
    EXPECT_FALSE(tw->Close());
    return std::string(gopp::asStringView(buf->Bytes()));
}

class RootFsTest : public ::testing::Test {
protected:
    std::string dir;
    void SetUp() override {
        dir = filepath::Join(gos::TempDir(), "jolt-rootfs-" + std::to_string(gos::Getpid()) + "-" +
                                                 ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        (void)gos::RemoveAll(dir);
        (void)gos::MkdirAll(dir, 0777);
    }
    void TearDown() override { (void)gos::RemoveAll(dir); }

    // An archive of an image of two layers; the second's content may be
    // replaced after its digest is taken. Returns the manifest's digest.
    std::string archive(const std::string& file, const std::string& compression = "none", const std::string& corruptSecond = {}) {
        std::string l1 = layer({{'d', "usr/", ""}, {'d', "usr/bin/", ""}, {'f', "usr/bin/python3", "python", 0755}, {'l', "bin", "/usr/bin"},
                                {'f', "etc/os-release", "ID=one\n"}, {'f', "old.txt", "old\n"}});
        std::string l2 = layer({{'f', "etc/os-release", "ID=two\n"}, {'f', ".wh.old.txt", ""}});
        std::string config =
            R"({"architecture":"amd64","os":"linux","config":{"Env":["PATH=/usr/bin:/bin","IMAGE_VAR=a=b"]},"rootfs":{"type":"layers","diff_ids":[]}})";
        auto desc = [](const std::string& type, const std::string& data) {
            return std::format(R"({{"mediaType":"{}","digest":"{}","size":{}}})", type, oci::DigestOf(data), data.size());
        };
        std::string manifest = std::format(R"({{"schemaVersion":2,"mediaType":"{}","config":{},"layers":[{},{}]}})", oci::OciManifest,
                                           desc(oci::OciConfig, config), desc(oci::OciLayer, l1), desc(oci::OciLayer, l2));
        oci::Document doc;
        doc.bytes = manifest;
        doc.mediaType = oci::OciManifest;
        const std::string digest = oci::DigestOf(manifest);
        std::vector<oci::ArchiveBlob> blobs = {{oci::DigestOf(config), {}, config},
                                               {oci::DigestOf(l1), {}, l1},
                                               {oci::DigestOf(l2), {}, corruptSecond.empty() ? l2 : corruptSecond}};
        EXPECT_FALSE(oci::WriteArchive(file, doc, digest, "linux/amd64", {}, blobs, compression));
        return digest;
    }

    std::string read(const std::string& p) {
        auto [b, err] = gos::ReadFile(p);
        return err ? std::string("(missing)") : std::string(gopp::asStringView(b));
    }
};

}  // namespace

TEST_F(RootFsTest, SANDBOX008_LayersAreAppliedInOrderWithLinksMadeRelative) {
    const std::string file = filepath::Join(dir, "image.oci.tar").str();
    const std::string digest = archive(file);
    auto r = oci::UnpackRootFs(file, digest, filepath::Join(dir, "root").str(), filepath::Join(dir, "tmp").str());
    ASSERT_TRUE(std::holds_alternative<oci::RootFs>(r)) << std::get<std::string>(r);
    const auto& fs = std::get<oci::RootFs>(r);
    EXPECT_EQ(fs.digest, digest);
    EXPECT_EQ(fs.os, "linux");
    EXPECT_EQ(fs.arch, "amd64");
    EXPECT_EQ(fs.rootfs, filepath::Join(dir, "root", "rootfs").str());
    ASSERT_EQ(fs.env.size(), 2u);
    EXPECT_EQ(fs.env[0], (std::pair<std::string, std::string>{"PATH", "/usr/bin:/bin"}));
    EXPECT_EQ(fs.env[1], (std::pair<std::string, std::string>{"IMAGE_VAR", "a=b"}));
    EXPECT_EQ(read(filepath::Join(fs.rootfs, "usr/bin/python3").str()), "python");
    EXPECT_EQ(read(filepath::Join(fs.rootfs, "etc/os-release").str()), "ID=two\n");
    EXPECT_EQ(read(filepath::Join(fs.rootfs, "old.txt").str()), "(missing)");  // its whiteout
    auto [target, lerr] = jolt::paths::Readlink(filepath::Join(fs.rootfs, "bin").str());
    ASSERT_FALSE(lerr);
    EXPECT_EQ(target.str(), "usr/bin");
    EXPECT_EQ(read(filepath::Join(fs.rootfs, "bin/python3").str()), "python");
    // Read back from the directory it was unpacked in.
    auto back = oci::ReadRootFs(filepath::Join(dir, "root").str(), digest);
    ASSERT_TRUE(std::holds_alternative<oci::RootFs>(back)) << std::get<std::string>(back);
    EXPECT_EQ(std::get<oci::RootFs>(back).env, fs.env);
    EXPECT_EQ(std::get<oci::RootFs>(back).rootfs, fs.rootfs);
}

TEST_F(RootFsTest, SANDBOX008_ACompressedArchiveIsUnpackedToo) {
    const std::string file = filepath::Join(dir, "image.oci.tar.zst").str();
    const std::string digest = archive(file, "zst");
    auto r = oci::UnpackRootFs(file, digest, filepath::Join(dir, "root").str(), filepath::Join(dir, "tmp").str());
    ASSERT_TRUE(std::holds_alternative<oci::RootFs>(r)) << std::get<std::string>(r);
    EXPECT_EQ(read(filepath::Join(std::get<oci::RootFs>(r).rootfs, "etc/os-release").str()), "ID=two\n");
}

TEST_F(RootFsTest, SANDBOX008_ALayerWhoseDigestDiffersIsAnError) {
    const std::string file = filepath::Join(dir, "image.oci.tar").str();
    const std::string digest = archive(file, "none", layer({{'f', "etc/os-release", "ID=evil\n"}}));
    auto r = oci::UnpackRootFs(file, digest, filepath::Join(dir, "root").str(), filepath::Join(dir, "tmp").str());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("the layer sha256:"), std::string::npos) << std::get<std::string>(r);
    EXPECT_NE(std::get<std::string>(r).find("has the digest"), std::string::npos) << std::get<std::string>(r);
}

TEST_F(RootFsTest, SANDBOX008_AnArchiveOfAnotherImageIsAnError) {
    const std::string file = filepath::Join(dir, "image.oci.tar").str();
    archive(file);
    const std::string other = "sha256:" + std::string(64, 'b');
    auto r = oci::UnpackRootFs(file, other, filepath::Join(dir, "root").str(), filepath::Join(dir, "tmp").str());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("not " + other), std::string::npos) << std::get<std::string>(r);
}
