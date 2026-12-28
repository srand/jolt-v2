// Symbolic links in artifacts (CACHE-004): an artifact holds files and
// symbolic links, each link by its path and its target string. A link's
// target must be relative and, resolved from the link's directory, name a
// file or directory of the same artifact, an empty directory among them
// (CACHE-005); a chain of links names what its
// last link names, and a cycle names nothing.
//
// The local cache, the shared cache's server, http's extract and
// rule.oci.build's extract all check links with CheckLinks, and every
// placement of an artifact recreates them with PlaceLink.
#pragma once

#include "cache/local.hpp"

#include <gopp/errors.hpp>

#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace jolt::cache {

// The first link of entries, by path, that breaks the target rule, as
// "the symbolic link "<path>" has the target "<target>", which ...";
// nothing if every link keeps it. Callers put the job's name first.
std::optional<std::string> CheckLinks(const std::vector<FileEntry>& entries);

// What the link at path names, relative to the artifact's root ("" for the
// root itself), with chains of links followed; nothing if path isn't a link
// of entries or breaks the target rule.
std::optional<std::string> ResolveLink(const std::vector<FileEntry>& entries, const std::string& path);

// What placing the link at path of entries by name also places, so that it
// names what it names where it is placed (CACHE-004 rule 9): each link its
// target leads through, and what the last one names, a file or a directory
// with every entry below it. Each by its path in the artifact and where it
// is counted from the link's directory, "/"-separated and perhaps starting
// with "..", as the OS resolves the target there. Nothing if path isn't a
// link of entries or breaks the target rule. A link among them places what
// it names in turn: callers ask again for each link they place.
struct LinkNeed {
    std::string path;  // in the artifact
    std::string at;    // from the link's directory
};
std::vector<LinkNeed> LinkNeeds(const std::vector<FileEntry>& entries, const std::string& path);

// Unpacking (CACHE-004): the relative target that names the same path as
// the absolute target, counted from the root that holds the link at path
// (relative to that root, with "/"). bin/sh with target /bin/busybox gives
// busybox; lib with target /usr/lib gives usr/lib. A ".." that climbs
// above the root is kept as a climb out of it, so that the target rule
// still refuses it; a target naming the link's own directory gives ".".
std::string RelativeLinkTarget(const std::string& path, const std::string& target);

// Whether this machine can't create symbolic links: on Windows, without the
// privilege or developer mode (CACHE-004). Never on Linux and macOS.
bool LinksUnavailable();

// Before the link at path of entries is made at to, that artifact's file
// path: on Windows, where a link is made as one to a file or as one to a
// directory, as what it names is when it is made, makes the directory that
// it names, which may be placed only after it. Nothing on Linux and macOS.
void MakeLinkedDirectory(const std::vector<FileEntry>& entries, const std::string& path, const std::string& to);

// Places the link at to with its target, replacing a file or link there.
std::error_code PlaceLink(const std::string& target, const std::string& to);

// Where links can't be created (LinksUnavailable): places at to a copy of
// what the link at path of entries names, a file or, for a directory, a
// copy of the directory with the links below it placed the same way
// (CACHE-004). source gives where a file entry's content is read. An
// error if the link breaks the target rule, or its copies nest too deep,
// as a link to a directory that holds it would make them.
std::optional<std::string> PlaceLinkCopy(const std::vector<FileEntry>& entries, const std::string& path, const std::string& to,
                                         const std::function<std::string(const FileEntry&)>& source);

// The digest that stands for an entry's content where a fingerprint
// identifies a generated file by content (IDENT-002 include records, a
// configure job's files): a file's hash, and for a link the hash of its
// target string, so that changing only the target changes it (IDENT-001);
// for an empty directory one digest for all, so that its path alone counts
// (CACHE-005).
ident::Digest ContentDigest(const FileEntry& e);

// Copies a file's content, and its mode whatever the umask, in place of a
// file at to. Until its content is there, only its owner can write it.
gopp::error ReplaceByCopy(const std::string& from, const std::string& to);

}  // namespace jolt::cache
