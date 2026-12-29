// A job's private directory on macOS (SANDBOX-001 rule 18): what a rule
// shows the job at a fixed path below /jolt is below
// /private/tmp/jolt-job-<id> there, as macOS shows no process a file
// elsewhere than where it is. The id differs from job to job and always has
// the same length, so that it can be replaced in place, in programs too: by
// the shared id of twelve zeros in what the job writes, and by the job's in
// what it is shown. Portable, so that it is tested on every OS.
#pragma once

#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::sandbox {

inline constexpr std::string_view PrivateParent = "/private/tmp";
inline constexpr std::size_t PrivateIdSize = 12;

// The directory's name for an id, and the shared one, of twelve zeros. Made
// when asked for, so that Jolt's own program doesn't hold it, in which it
// would be replaced as well.
std::string PrivateName(std::string_view id);
const std::string& SharedPrivateName();

// text with the paths below the shared private directory as the fixed ones
// they stand for, /jolt/<...>: what Jolt reads of a job's outputs. Text of
// a Linux job has none.
std::string FixedPaths(std::string text);

// The reverse, for what Jolt writes for a macOS job to read: text's paths
// at, below or on the way to one of places, below the shared directory.
std::string SharedPaths(const std::string& text, const std::vector<std::string>& places);

// text (an argument, a value of the environment) with the paths at, below
// or on the way to one of places as they are below dir instead of /jolt.
std::string PrivatePaths(const std::string& text, const std::vector<std::string>& places, const std::string& dir);

// from, a private directory's name, replaced by to, of the same length, in
// the names, the contents and the links' targets at and below path, not
// following links. A file keeps its mode and times; a Mach-O one is renewed.
// An error, naming the file, if one can't be changed.
std::optional<std::string> ReplaceName(const std::string& path, const std::string& from, const std::string& to, bool new_uuid);

// Makes the changed content of a Mach-O file whole again: the hashes of its
// ad hoc signature, and first, with new_uuid, its UUID, from its content.
// Content that isn't Mach-O stays as it is.
void RenewMachO(std::string& content, bool new_uuid);

// Replaces a private directory by /jolt in output that comes in pieces: it
// holds back an end that may be the start of the directory's path.
class PrivateOutput {
public:
    explicit PrivateOutput(std::string dir) : dir_(std::move(dir)) {}
    std::string Write(std::string_view data);
    std::string Close();  // what it still holds

private:
    std::string dir_, held_;
};

class PrivateView {
public:
    // Whether spec has a mount below /jolt that this makes.
    static bool Needed(const Spec& spec);
    // Makes the private directory of spec's job below parent. Writable
    // mounts are moved into it, and back by Close.
    static std::variant<std::unique_ptr<PrivateView>, std::string> Make(const Spec& spec, const std::string& parent = std::string(PrivateParent));
    ~PrivateView();
    PrivateView(const PrivateView&) = delete;
    PrivateView& operator=(const PrivateView&) = delete;

    const Spec& JobSpec() const { return spec_; }  // spec as the job is run with it
    const std::string& Dir() const { return dir_; }
    // After the job's command: the shared id in what it may write, which
    // goes back to where it was, and the directory removed.
    std::optional<std::string> Close();

private:
    PrivateView() = default;
    std::optional<std::string> place(const Mount& m, const std::string& to);
    gopp::error linkTo(const std::string& from, const std::string& to);

    Spec spec_;
    std::string dir_, name_;
    gopp::ptr<gopp::os::File> lock_;
    struct Moved {
        std::string from, to;
    };
    std::vector<Moved> moved_;
    std::vector<std::string> at_;      // where the job's mounts are shown
    std::vector<std::string> placed_;  // in a writable mount, to remove from it
    bool closed_ = false;
};

}  // namespace jolt::sandbox
