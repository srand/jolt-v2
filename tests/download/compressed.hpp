// Test data compressed in the formats Jolt unpacks (DOWNLOAD-001 rule 10)
// and writes (DOCKER-001), with go++'s writers: the same codecs as the
// gzip, xz, bzip2, zstd and lz4 tools, whose output they decode.
#pragma once

#include <gopp/bytes.hpp>
#include <gopp/compress/bzip2.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/io.hpp>
#include <gopp/lz4.hpp>
#include <gopp/xz.hpp>
#include <gopp/zstd.hpp>

#include <string>
#include <tuple>

namespace jolt::testing {

// data compressed as format says: gz, xz, bz2, zst or lz4 (the extension
// of a single compressed file); anything else leaves it as it is.
inline std::string Compressed(const std::string& data, const std::string& format) {
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    gopp::ptr<gopp::io::WriteCloser> w;
    gopp::error err;
    if (format == "gz") w = gopp::gzip::NewWriter(buf);
    else if (format == "xz") std::tie(w, err) = gopp::xz::NewWriter(buf);
    else if (format == "bz2") w = gopp::bzip2::NewWriter(buf);
    else if (format == "zst") std::tie(w, err) = gopp::zstd::NewWriter(buf);
    else if (format == "lz4") w = gopp::lz4::NewWriter(buf);
    else return data;
    if (err) gopp::panic(err.Error().view());
    if (auto [_, werr] = gopp::io::WriteString(*w, data); werr) gopp::panic(werr.Error().view());
    if (auto cerr = w->Close()) gopp::panic(cerr.Error().view());
    return std::string(gopp::asStringView(buf->Bytes()));
}

// The compression of a file name's extension, as Compressed takes it:
// lib.tar.xz and lib.txz are xz, lib.tbz2 bz2, lib.tar plain.
inline std::string CompressionOf(const std::string& filename) {
    struct Ext {
        const char* ext;
        const char* format;
    };
    for (Ext e : {Ext{".tgz", "gz"}, Ext{".txz", "xz"}, Ext{".tbz2", "bz2"}, Ext{".tbz", "bz2"}, Ext{".tzst", "zst"}, Ext{".gz", "gz"}, Ext{".xz", "xz"},
                  Ext{".bz2", "bz2"}, Ext{".zst", "zst"}, Ext{".lz4", "lz4"}}) {
        if (filename.ends_with(e.ext)) return e.format;
    }
    return "";
}

}  // namespace jolt::testing
