// What a machine offers the jobs it runs beyond SANDBOX-001: its CPU limit
// (ENGINE-005), /dev/kvm (SANDBOX-005), its named devices (SANDBOX-006) and
// its secrets (SANDBOX-007). The client's come from its machine file,
// $XDG_CONFIG_HOME/jolt/machine.conf, in the block syntax of DSL-001:
//
//   machine {
//     cpus        = 8                                  // the CPU limit (ENGINE-005)
//     devices     { board1 = "/dev/ttyUSB0" }          // SANDBOX-006
//     secrets_dir = "/home/me/.config/jolt/secrets"    // SANDBOX-007
//   }
//
// and a worker's from worker.conf (DIST-002).
#pragma once

#include "download/credentials.hpp"

#include <gopp/os.hpp>
#include <memory>

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::engine {

// The settings of the client's machine file (SANDBOX-006, SANDBOX-007).
struct MachineFile {
    std::optional<int> cpus;                            // the logical CPUs if unset (ENGINE-005)
    std::map<std::string, std::string> devices;  // by name
    std::optional<std::string> secrets_dir;
};

// $XDG_CONFIG_HOME/jolt/machine.conf, by default ~/.config/jolt/machine.conf
// (%APPDATA%\jolt\machine.conf on Windows).
std::string DefaultMachineFile();

// The machine file's settings; none if the file doesn't exist. An error
// names the file and its line, and the value if one is at fault, such as a
// cpus that isn't an integer of at least 1 (SANDBOX-006).
std::variant<MachineFile, std::string> LoadMachineFile(const std::string& file);

// A machine's capabilities, as the jobs it runs use them.
struct Machine {
    std::string name;  // the host name, or the worker's id, for errors
    std::map<std::string, std::string> devices;  // SANDBOX-006
    std::optional<std::string> secrets_dir;      // SANDBOX-007
    // The environment of the Jolt process, whose JOLT_SECRET_<NAME> gives a
    // secret (SANDBOX-007); this process's if unset.
    std::optional<std::vector<std::pair<std::string, std::string>>> environment;
    // Where the locks of devices are shared by every Jolt process of the
    // machine (SANDBOX-006); DefaultDeviceLocksDir if empty. Tests give
    // their own.
    std::string device_locks_dir;
    // The KVM device (SANDBOX-005); tests name a path that doesn't exist.
    std::string kvm = "/dev/kvm";
    // What Dockerfile RUN steps need (DOCKER-004 rules 4 and 11): the
    // subordinate id files, the binfmt_misc directory whose emulators run
    // other platforms' programs, and the PATH newuidmap and newgidmap are
    // found on (this process's if unset). Tests give their own.
    std::string subuid_file = "/etc/subuid";
    std::string subgid_file = "/etc/subgid";
    std::string binfmt_dir = "/proc/sys/fs/binfmt_misc";
    std::optional<std::string> path;
    // The credentials block of client.conf or worker.conf (DOWNLOAD-003
    // rule 1): the credentials of the downloads Jolt performs on it.
    std::vector<download::Credential> credentials;
};

// The one place of the machine where device locks are, whatever TMPDIR:
// /tmp/jolt-device-locks (%ProgramData%\jolt\device-locks on Windows).
std::string DefaultDeviceLocksDir();

// Whether the machine offers kvm: its KVM device exists and this process
// can read and write it (SANDBOX-005).
bool OffersKvm(const Machine& m);

// Whether the machine offers emulation: binfmt_misc is mounted at its
// binfmt_dir and has at least one enabled registration (SANDBOX-010).
bool OffersEmulation(const Machine& m);

// A secret's value, or an error naming the secret and where it was looked
// for: JOLT_SECRET_<NAME> of the environment, then the file <name> of the
// secrets directory. A secrets directory or file that others than its
// owner can read or write is refused with an error saying to run chmod 700
// or chmod 600 (SANDBOX-007, as for the token file of SEC-001).
struct SecretValue {
    std::optional<std::string> value;
    std::string error;
};
SecretValue LookUpSecret(const Machine& m, const std::string& name);

// The credentials of the downloads Jolt performs on the machine
// (DOWNLOAD-003): its credentials, whose secrets LookUpSecret finds. The
// one lookup every download of DOWNLOAD-003 rule 2 uses, through
// download::Options::credentials and git::Options::credentials.
std::shared_ptr<download::Credentials> MachineCredentials(const Machine& m);

// The environment variable of a secret: JOLT_SECRET_<NAME> (SANDBOX-007).
std::string SecretVariable(const std::string& name);

// The capabilities the machine offers besides network, sorted, as
// RegisterWorker.caps lists them: "kvm", "emulation", "device.<name>" for each declared
// device, "secret.<name>" for each secret in the environment or the
// secrets directory, and "credential.<host>" for each entry of its
// credentials whose secret it has (DOWNLOAD-003 rule 7), never a value
// (DIST-002). An error if the secrets
// directory or one of its files is refused (LookUpSecret).
std::variant<std::vector<std::string>, std::string> OfferedCaps(const Machine& m);

// Notices that the capabilities a machine offers changed while it runs
// (DIST-002): /dev/kvm appeared or became unusable, an emulator was
// registered or the last one removed, or a secret was added to
// or removed from the secrets directory. Each Check computes OfferedCaps
// again and compares it with the list it holds; a worker checks with each
// heartbeat and registers again when the list changed.
class CapsWatch {
public:
    CapsWatch(Machine m, std::vector<std::string> caps) : machine_(std::move(m)), caps_(std::move(caps)) {}
    // The list last computed (or given).
    const std::vector<std::string>& Caps() const { return caps_; }
    // True if the capabilities differ from Caps(), which then holds the new
    // list. If OfferedCaps fails (a secrets directory or file others can
    // read or write, SANDBOX-007), Caps() is kept, *error says why, and
    // Check returns false.
    bool Check(std::string* error = nullptr);

private:
    Machine machine_;
    std::vector<std::string> caps_;
};

// Every occurrence of each secret's value in text replaced by ****
// (SANDBOX-007); the longest values first, so that one inside another
// leaves nothing of it. Empty values are ignored.
std::string Redact(std::string text, const std::vector<std::string>& secrets);

// A device held by one job (SANDBOX-006): released when it goes out of
// scope. Held through a lock file of the device's path in the machine's
// device locks directory, so that one job at a time uses the device across
// every Jolt build and worker of the machine; the kernel releases it if the
// process dies.
class DeviceLock {
public:
    DeviceLock() = default;
    DeviceLock(DeviceLock&& o) noexcept : f_(std::move(o.f_)) { o.f_ = nullptr; }
    DeviceLock& operator=(DeviceLock&& o) noexcept;
    DeviceLock(const DeviceLock&) = delete;
    DeviceLock& operator=(const DeviceLock&) = delete;
    ~DeviceLock();

    // Takes the device at path if it is free; nothing if another job holds
    // it, or an error if the lock file can't be opened.
    static std::variant<DeviceLock, std::monostate, std::string> TryAcquire(const std::string& dir, const std::string& path);
    // Waits until the device is free and takes it, polling; stopped() ends
    // the wait with an error.
    static std::variant<DeviceLock, std::string> Acquire(const std::string& dir, const std::string& path,
                                                         const std::function<bool()>& stopped = {});
    bool Held() const { return f_ != nullptr; }

private:
    explicit DeviceLock(gopp::ptr<gopp::os::File> f) : f_(std::move(f)) {}
    gopp::ptr<gopp::os::File> f_;  // the lock file, locked
};

}  // namespace jolt::engine
