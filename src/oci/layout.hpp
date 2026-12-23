// OCI image layouts and archives (DOCKER-001, DOCKER-002, DOCKER-003):
// manifests and their blobs, an archive unpacked, and an archive written
// reproducibly, with sorted entries and every time 0.
#pragma once

#include <gopp/encoding/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::oci {

inline constexpr const char* OciManifest = "application/vnd.oci.image.manifest.v1+json";
inline constexpr const char* OciIndex = "application/vnd.oci.image.index.v1+json";
inline constexpr const char* OciConfig = "application/vnd.oci.image.config.v1+json";
inline constexpr const char* OciLayer = "application/vnd.oci.image.layer.v1.tar";
inline constexpr const char* OciLayerGzip = "application/vnd.oci.image.layer.v1.tar+gzip";

// sha256:<hex> of data.
std::string DigestOf(std::string_view data);
// The hex part of a digest.
inline std::string HexPart(const std::string& digest) { return digest.substr(7); }

// A manifest or index, with its media type.
struct Document {
    std::string bytes;
    std::string mediaType;
    gopp::json::Value value;
};

// The document bytes are, typed by its mediaType field, else contentType.
std::variant<Document, std::string> ParseDocument(std::string bytes, const std::string& contentType);

bool IsIndex(const std::string& mediaType);

// A blob of an image: its digest, size and media type, from a descriptor.
struct Blob {
    std::string digest;
    std::int64_t size = -1;
    std::string mediaType;
};

// The config, then the layers, of an image manifest.
std::variant<std::vector<Blob>, std::string> BlobsOf(const Document& manifest);

// An OCI image archive, unpacked: its one image's manifest, the references
// its index names, and where its blobs are.
struct Image {
    Document manifest;
    std::string digest;
    std::vector<std::string> names;  // org.opencontainers.image.ref.name
    std::string blobs;               // blobs/sha256/
    std::vector<Blob> parts;         // config first
    // Of an archive that holds an image index (DOCKER-006): its digest, and
    // the platforms it has images for.
    std::string index;
    std::vector<std::string> platforms;
};

// Unpacks archive's layout into dir; an error names the archive. An
// archive that holds an image index gives the image of platform, which
// must be given (DOCKER-006).
std::variant<Image, std::string> UnpackImage(const std::string& archive, const std::string& dir, const std::string& platform = "");

// An image of an index: its platform and its manifest's descriptor.
struct IndexEntry {
    std::string platform;
    std::string digest;
    std::int64_t size = 0;
    std::string mediaType = OciManifest;
};

// The image index of images, in their order: its bytes depend only on
// theirs (DOCKER-006).
Document IndexOf(const std::vector<IndexEntry>& images);

// A blob to write in an archive: a file, or bytes.
struct ArchiveBlob {
    std::string digest;
    std::string file;
    std::optional<std::string> bytes;
};

// Writes an OCI image archive of one image: oci-layout, an index.json with
// one entry per name (org.opencontainers.image.ref.name; one entry without
// it if names is empty), the manifest and the blobs, every time 0; the
// whole archive compressed as compression says: off (not at all), gz (gzip), bz2
// (bzip2), xz, zst (zstd) or lz4 (LZ4 frames), DOCKER-001.
std::optional<std::string> WriteArchive(const std::string& archive, const Document& manifest, const std::string& digest,
                                        const std::string& platform, const std::vector<std::string>& names, const std::vector<ArchiveBlob>& blobs,
                                        const std::string& compression = "off");

}  // namespace jolt::oci
