#!/bin/sh
# Installs Jolt's client on Linux or macOS (DIST-011):
#
#   curl -fsSL https://srand.github.io/jolt-v2/install.sh | sh
#
# It downloads the newest release from https://github.com/srand/jolt-v2,
# checks its SHA-256 and puts the program jolt in ~/.local/bin, or in
# /usr/local/bin when root runs it. On Linux it then installs, with sudo,
# what jolt's sandbox needs and the machine lacks: Jolt's AppArmor profile
# and newuidmap and newgidmap. Run it again to upgrade.
#
# Environment:
#   JOLT_VERSION      the release to install, such as 2027.1.1
#   JOLT_INSTALL_DIR  the directory to install jolt in
#
# Everything is in functions, called on the last line: a script that was
# cut off on its way into sh does nothing.

set -u

releases=https://github.com/srand/jolt-v2/releases
platforms="linux-amd64, macos-arm64 and windows-amd64"
tmp=

say() { printf '%s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
fail() {
  printf 'error: %s\n' "$*" >&2
  exit 1
}
have() { command -v "$1" >/dev/null 2>&1; }

cleanup() {
  if [ -n "$tmp" ]; then rm -rf "$tmp"; fi
}

# fetch <url>: the file, on stdout.
fetch() {
  if have curl; then
    curl -fsSL --proto '=https' "$1"
  else
    wget -qO- "$1"
  fi
}

sha256() {
  if have sha256sum; then
    sha256sum <"$1"
  else
    shasum -a 256 <"$1"
  fi | cut -d ' ' -f 1
}

find_platform() {
  os=$(uname -s)
  arch=$(uname -m)
  case $os in
    Linux) os=linux ;;
    Darwin)
      os=macos
      # Under Rosetta uname names the processor that is emulated.
      if [ "$(sysctl -n sysctl.proc_translated 2>/dev/null)" = 1 ]; then arch=arm64; fi
      ;;
    *) os=$(say "$os" | tr '[:upper:]' '[:lower:]') ;;
  esac
  case $arch in
    x86_64 | amd64) arch=amd64 ;;
    aarch64 | arm64) arch=arm64 ;;
  esac
  platform=$os-$arch
  case $platform in
    linux-amd64) ;;
    macos-arm64)
      macos=$(sw_vers -productVersion)
      if [ "${macos%%.*}" -lt 15 ]; then
        fail "this is macOS $macos, and Jolt needs macOS 15 or later. Jolt has releases for $platforms."
      fi
      ;;
    *) fail "Jolt has no release for $platform, only for $platforms." ;;
  esac
}

find_version() {
  if [ -n "${JOLT_VERSION:-}" ]; then
    version=$JOLT_VERSION
    case $version in
      *[!0-9.]*) fail "JOLT_VERSION is $version, which isn't a version such as 2027.1.1" ;;
    esac
    url=$releases/download/v$version/SHA256SUMS
    sums=$(fetch "$url") || fail "can't download $url. Is $version a release of Jolt? $releases lists them."
  else
    url=$releases/latest/download/SHA256SUMS
    sums=$(fetch "$url") || fail "can't download $url"
    version=$(say "$sums" | sed -n 's/.* \*\{0,1\}jolt-\([0-9][0-9.]*\)-.*/\1/p' | head -n 1)
    [ -n "$version" ] || fail "$url names no version of Jolt"
  fi
}

install_program() {
  if [ -n "${JOLT_INSTALL_DIR:-}" ]; then
    dir=$JOLT_INSTALL_DIR
  elif [ "$uid" = 0 ]; then
    dir=/usr/local/bin
  else
    dir=${HOME:?}/.local/bin
  fi
  archive=jolt-$version-$platform.tar.gz
  url=$releases/download/v$version/$archive
  expected=$(say "$sums" | sed -n "s/^\([0-9a-f]\{64\}\) [ *]$archive\$/\1/p")
  [ -n "$expected" ] || fail "the release's SHA256SUMS has no checksum for $archive. Nothing is installed."

  mkdir -p -- "$dir" || fail "can't create the directory $dir"
  dir=$(CDPATH='' cd -- "$dir" && pwd) || fail "can't open the directory $dir"
  program=$dir/jolt
  if [ -d "$program" ]; then fail "$program is a directory"; fi

  # In the directory itself, so that the last step is a rename within one
  # file system: the old program or the new one, never a part of one.
  tmp=$(mktemp -d "$dir/.jolt-install.XXXXXX") || fail "can't write to the directory $dir"
  say "Downloading Jolt $version for $platform"
  fetch "$url" >"$tmp/$archive" || fail "can't download $url"
  actual=$(sha256 "$tmp/$archive")
  [ "$actual" = "$expected" ] ||
    fail "the SHA-256 of $archive is $actual, and the release's SHA256SUMS says $expected. Nothing is installed."
  tar -xzof "$tmp/$archive" -C "$tmp" jolt || fail "can't unpack $archive"
  { chmod 755 "$tmp/jolt" && mv -f "$tmp/jolt" "$program"; } || fail "can't write $program"
  say "Installed Jolt $version as $program"
}

check_path() {
  first=$(command -v jolt) || first=
  if [ -n "$first" ] && [ "$(readlink -f "$first")" != "$(readlink -f "$program")" ]; then
    warn "another jolt comes first on PATH: $first"
  fi
  case :$PATH: in
    *:"$dir":*) ;;
    *)
      say
      say "$dir isn't on your PATH. Add this line to your shell's startup file,"
      say "such as ~/.bashrc or ~/.zshrc:"
      say
      say "  export PATH=\"$dir:\$PATH\""
      ;;
  esac
}

# Jolt's AppArmor profile for $real, the program's real path. It is
# packaging/apparmor/jolt of Jolt's repository.
apparmor_profile() {
  cat <<END
# AppArmor profile for Jolt, written by its install.sh. It allows
# unprivileged user namespaces, which Jolt's sandbox is made of, for the
# jolt binary, and confines nothing else.

abi <abi/4.0>,
include <tunables/global>

profile "$real" flags=(unconfined) {
  userns,

  # Site-specific additions and overrides. See local/README for details.
  include if exists <local/jolt>
}
END
}

# Whether a command can run as root, and sets $sudo to what runs it: sudo
# may ask for a password only where there is a terminal to ask on.
can_root() {
  sudo=
  if [ "$uid" = 0 ]; then return 0; fi
  have sudo || return 1
  sudo="sudo -n"
  if sudo -n true </dev/null >/dev/null 2>&1; then return 0; fi
  sudo=sudo
  (: </dev/tty) 2>/dev/null
}

# as_root <command>...: never with this script's stdin, which may be the
# rest of the script.
as_root() {
  $sudo "$@" </dev/null
}

load_profile() {
  apparmor_profile >"$tmp/profile" || return 1
  as_root install -m 644 "$tmp/profile" "$profile" || return 1
  if as_root apparmor_parser -r "$profile"; then return 0; fi
  # Not left behind, or the next run would take it for installed.
  as_root rm -f "$profile"
  return 1
}

# The command that installs newuidmap and newgidmap with the distribution's
# package manager, in $uidmap_command; empty if it is none of these.
find_uidmap_command() {
  if have apt-get; then # Debian, Ubuntu, Mint
    uidmap_command="env DEBIAN_FRONTEND=noninteractive apt-get install -y uidmap"
  elif have dnf; then # Fedora, Red Hat Enterprise Linux, CentOS Stream, Rocky, Alma
    uidmap_command="dnf install -y shadow-utils"
  elif have pacman; then # Arch Linux, Manjaro
    uidmap_command="pacman -S --noconfirm shadow"
  elif have zypper; then # openSUSE, SUSE Linux Enterprise
    uidmap_command="zypper --non-interactive install shadow"
  elif have apk; then # Alpine
    uidmap_command="apk add --no-cache shadow-uidmap"
  else
    uidmap_command=
  fi
}

install_uidmap() {
  # Words of the command, so not quoted. apt-get's package lists may be
  # missing or old.
  # shellcheck disable=SC2086
  as_root $uidmap_command ||
    { have apt-get && as_root apt-get update && as_root $uidmap_command; } || return 1
  have newuidmap && have newgidmap
}

# What jolt needs root for, and the machine lacks.
prepare_linux() {
  need_profile=
  real=$(readlink -f "$program")
  if [ "$(cat /proc/sys/kernel/apparmor_restrict_unprivileged_userns 2>/dev/null)" = 1 ] &&
    ! grep -qsF -e "profile $real " -e "profile \"$real\" " /etc/apparmor.d/*; then
    need_profile=1
    profile=/etc/apparmor.d/jolt
    # Another jolt's, such as another user's.
    if [ -e "$profile" ]; then profile=$profile$(say "$real" | tr -c 'A-Za-z0-9_\n-' .); fi
  fi
  need_uidmap=
  if ! have newuidmap || ! have newgidmap; then
    find_uidmap_command
    if [ -n "$uidmap_command" ]; then
      need_uidmap=1
    else
      say
      say "newuidmap and newgidmap aren't on your PATH. Only rule.oci.build needs them, to"
      say "run the RUN steps of a Dockerfile. Your distribution's package with them is"
      say "called uidmap, shadow-uidmap, shadow or shadow-utils."
    fi
  fi
  if [ -z "$need_profile$need_uidmap" ]; then return; fi

  say
  say "Jolt's sandbox needs this on the machine, which takes root:"
  if [ -n "$need_profile" ]; then
    say "- an AppArmor profile, $profile, that lets $real create user"
    say "  namespaces: every build needs it"
  fi
  if [ -n "$need_uidmap" ]; then
    say "- newuidmap and newgidmap: rule.oci.build needs them to run the RUN steps of a"
    say "  Dockerfile. The package ${uidmap_command##* } has them"
  fi
  if can_root; then
    if [ -n "$sudo" ]; then say "Installing it with sudo."; fi
    if [ -n "$need_profile" ] && load_profile; then need_profile=; fi
    if [ -n "$need_uidmap" ] && install_uidmap; then need_uidmap=; fi
  fi
  if [ -z "$need_profile$need_uidmap" ]; then return; fi

  say
  if [ -n "$need_profile" ]; then
    warn "Jolt's AppArmor profile isn't installed: builds fail until it is. These commands install it:"
    say
    say "sudo tee '$profile' >/dev/null <<'EOF'"
    apparmor_profile
    say "EOF"
    say "sudo apparmor_parser -r '$profile'"
    say
  fi
  if [ -n "$need_uidmap" ]; then
    warn "newuidmap and newgidmap aren't installed: the RUN steps of rule.oci.build fail until they are. This command installs them:"
    say
    say "sudo $uidmap_command"
    say
  fi
}

main() {
  trap cleanup EXIT
  trap 'exit 129' HUP
  trap 'exit 130' INT
  trap 'exit 143' TERM

  find_platform
  have curl || have wget || fail "curl or wget is needed, and neither is on PATH"
  have sha256sum || have shasum || fail "sha256sum or shasum is needed, and neither is on PATH"
  have tar || fail "tar is needed, and isn't on PATH"
  uid=$(id -u)
  find_version
  install_program
  if [ "$os" = linux ]; then prepare_linux; fi
  check_path
}

main
