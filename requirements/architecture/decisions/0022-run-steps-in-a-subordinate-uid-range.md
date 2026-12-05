# ADR-0022: Run Dockerfile RUN steps natively in a user namespace with a subordinate uid range

- **Status:** accepted
- **Date:** 2026-12-05
- **Requirements:** DOCKER-004, DOCKER-006; affects DOCKER-001, SANDBOX-001, SANDBOX-002, DIST-001, DIST-002; revises ADR-0008; completes ADR-0018's second step

## Context

ADR-0018 has Jolt assemble images itself and leaves RUN for a second step,
"executed natively in its own sandbox". RUN commands need root inside the
image with more than one uid: package managers switch to their own users
(apt's `_apt`), call `setgroups`, and chown files to many owners. Jolt's
sandbox (ADR-0008) maps one uid (1000 inside, the invoking user outside),
and the kernel denies `setgroups` in an unprivileged user namespace and in
every namespace nested in it.

An unprivileged process can map a range of ids only through the setuid
helpers newuidmap and newgidmap, within the ranges `/etc/subuid` and
`/etc/subgid` give the user. Rootless podman, buildah and BuildKit rely on
them; Ubuntu, Debian, Fedora and Arch install them (`uidmap` or
`shadow-utils`) and give new users a range of 65536 ids by default.

Foreign-architecture RUN steps need either a machine of that architecture
or an emulator the kernel runs for foreign binaries (binfmt_misc). With the
F flag, the kernel opens the interpreter when it is registered, so it works
inside mount namespaces where its path doesn't exist.

## Decision

An oci.run job (DOCKER-004) runs in a sandbox like any job's (ADR-0008), with
these differences:

- **User namespace.** sandbox-init's parent writes the job's uid and gid maps
  with newuidmap and newgidmap: ids 0 to 65535 inside map to the first 65536
  ids of the user's subordinate ranges, and `setgroups` is allowed. The
  command runs as the Dockerfile's USER, else uid 0. A machine without the
  helpers or a range of at least 65536 ids fails the job, saying what is
  missing.
- **Root file system.** The image's layers before the step, unpacked
  read-only in the local cache (one directory per layer digest, shared by
  jobs), are the lower directories of an overlay mounted in the job's mount
  namespace (unprivileged overlayfs, Linux 5.11 and later); the upper
  directory is in the job's stage. After the command, Jolt turns the upper
  directory into the step's layer: entries sorted, times 0, overlay
  whiteouts (character devices 0/0 and the opaque xattr) written as OCI
  whiteouts. RUN mounts (bind, tmpfs, secret, cache) are mounted over the
  overlay and never enter the upper directory's layer.
- **Detection.** The seccomp violation listener (ADR-0008, 2026-12-05
  amendment) watches the job as any other; paths inside the overlay are
  the job's own and never violations.
- **Network.** As SANDBOX-004: the private loopback, or the machine's
  network with caps.network; resolv.conf and hosts are bind-mounted over the
  image's for the step.
- **Emulation.** A machine runs an oci.run job for a foreign platform when
  `/proc/sys/fs/binfmt_misc` has an enabled entry with the F flag whose
  magic matches that platform's ELF machine. Workers report the uid range
  and the emulated platforms at registration (scheduler.proto,
  `RegisterWorker.oci_run` and `RegisterWorker.emulated_platforms`), and the
  scheduler places oci.run jobs only on workers that can run them.

The rest of ADR-0008 (namespaces, mounts of inputs, seccomp filter, resource
limits) applies unchanged. Other jobs keep the single-uid mapping.

## Alternatives considered

- **Faked root through the seccomp supervisor** (fakeroot-like: chown,
  setuid and setgroups succeed and owners are recorded): works on any
  machine, but programs that check their uids after switching misbehave,
  and the supervisor would have to emulate a growing set of calls.
- **buildah or BuildKit in the sandbox (ADR-0017):** they need the same uid
  range, and add a tool on every machine.
- **The Docker daemon:** not hermetic, and its socket is root-equivalent
  (ADR-0017).

## Consequences

- RUN works with distribution package managers, without a daemon or tool
  beyond newuidmap/newgidmap, which most Linux distributions ship.
- Machines without a subordinate range can't run RUN steps; distributed
  builds route them to workers that can. CI images must provide the helpers
  and `/etc/subuid`.
- The overlay and layer conversion add a step's file-tree walk; layers are
  unpacked once per digest and shared.
- Wrong if most users' machines lack subordinate ranges and can't add them;
  then the faked-root alternative becomes the fallback.
