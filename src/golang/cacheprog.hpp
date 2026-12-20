// Jolt's GOCACHEPROG (GO-001 rule 9): with a go toolchain of version 1.24
// or later, a go.build or go.test job runs go with GOCACHEPROG set to
// Jolt's Go helper, `jolt-go cacheprog --cache=<dir>... --dir=<dir>`. It
// answers go's get requests from the go.stdcache and go.depcache outputs,
// --cache, in place and read-only, and then from the job's own GOCACHE,
// --dir; it writes every put to --dir, so that nothing go writes reaches
// the caches it reads. With an older go, the job's GOCACHE starts as a copy
// of the caches instead.
//
// The protocol is cmd/go/internal/cacheprog's: JSON on the helper's stdin
// and stdout, one value a line. The helper first writes a response of ID 0
// with the commands it knows, get, put and close. go then sends requests
// {ID, Command, ActionID, OutputID, BodySize}, each followed by an empty
// line; a put with a BodySize above 0 then by a line with its body, a JSON
// string of its bytes in base64. A get's response is {ID, Miss} or {ID,
// OutputID, Size, Time, DiskPath}, a put's {ID, DiskPath}, the file that
// holds the output; an error is {ID, Err}.
//
// The caches are in go's own layout (cmd/go/internal/cache): an action's
// entry <hh>/<action ID>-a, a line "v1 <action ID> <output ID> <size>
// <time>\n" with the size and Unix nanoseconds right-aligned in 20
// characters, and the output <hh>/<output ID>-d, hh being the first byte
// of the ID, in hex like the IDs. The puts are kept the same way.
#pragma once

#include <gopp/io.hpp>

#include <string>
#include <vector>

namespace jolt::golang {

struct CacheProgOptions {
    std::vector<std::string> caches;  // read-only caches, asked in order
    std::string dir;                  // the job's own GOCACHE: every put, asked last
};

// Serves go's requests from in until it closes the cache or in ends,
// writing the responses to out: 0, or 1 after a request it can't read,
// which it names on err.
int ServeCacheProg(gopp::io::Reader& in, gopp::io::Writer& out, gopp::io::Writer& err, const CacheProgOptions& o);

// Whether a go of the version (go env GOVERSION without "go", as 1.26.8 or
// 1.24rc1) has GOCACHEPROG: 1.24 or later. A version that isn't a release
// version, as a development build's, hasn't.
bool HasCacheProg(const std::string& version);

// The variable the helper finds the job's go toolchain's version in.
inline constexpr const char* VersionVariable = "JOLT_GO_VERSION";

}  // namespace jolt::golang
