// What Dockerfile RUN steps need of a machine and of its file systems
// (DOCKER-004, DOCKER-006, ADR-0022): the subordinate id range and the
// helpers that map it, the platforms the kernel emulates through
// binfmt_misc, and the layers of a step: those before it unpacked with
// their owners, and what the command changed written as its layer.
#pragma once

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace jolt::oci {

// Whether this machine can run oci.run jobs (DOCKER-004 rule 4): newuidmap
// and newgidmap on path (a PATH value), and at least 65536 ids each for the
// user (by name or uid) in the subuid and subgid files.
struct RunSupport {
    std::optional<std::string> missing;  // what is missing, as an error's text
    std::string newuidmap, newgidmap;    // their paths
    long subuid = 0, subgid = 0;         // the first id of each range
};
RunSupport CheckRunSupport(const std::string& path, const std::string& subuidFile, const std::string& subgidFile, const std::string& user,
                           unsigned uid);

// The name of the user with uid in /etc/passwd, or "" if there is none.
std::string UserName(unsigned uid);

// The platform of this machine's programs: linux/amd64, linux/arm64.
std::string MachinePlatform();

// The platforms, as <os>/<arch>, whose programs the kernel runs through an
// emulator registered in dir (/proc/sys/fs/binfmt_misc) that is enabled,
// has the F flag and whose magic matches an ELF executable of the
// platform; sorted, without MachinePlatform (DOCKER-004 rule 11).
std::vector<std::string> EmulatedPlatforms(const std::string& dir = "/proc/sys/fs/binfmt_misc");

// Whether a step for platform runs on this machine: natively, or through
// an emulator of EmulatedPlatforms(dir). Only <os>/<arch> counts.
bool RunsPlatform(const std::string& platform, const std::string& dir = "/proc/sys/fs/binfmt_misc");

// Unpacks the layers (tar files, gzip-compressed or not), in order, into
// dir, with whiteouts applied, each entry owned by its uid and gid plus
// owners and with its whole mode; hard links stay hard links. A step's
// lower directory, in its user namespace, where an image's id n is
// owners + n (ADR-0022). An entry below a link that leads outside dir fails
// as for rule.oci.build's extract (DOCKER-001).
std::optional<std::string> UnpackOwned(const std::vector<std::string>& layers, const std::string& dir, int owners);

// Writes the overlay's upper directory upper as a layer, an uncompressed
// tar, to file: its entries sorted by path, every time 0, owners less
// owners (the image's ids), overlay whiteouts (character devices 0/0, or
// files with the xattr user.overlay.whiteout) as .wh.<name>, and opaque
// directories (user.overlay.opaque or trusted.overlay.opaque "y") with
// .wh..wh..opq; hard links within it as hard links. A path of made (relative to the root,
// without a leading "/") is left out when it is a file, or a directory that
// holds nothing else but such paths: the mount points the sandbox made.
std::optional<std::string> WriteUpperLayer(const std::string& upper, const std::string& file, int owners, const std::set<std::string>& made);

}  // namespace jolt::oci
