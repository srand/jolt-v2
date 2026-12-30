#!/usr/bin/env bash
# Builds with a mixed cluster (docs/macos-port.md, milestone 4): the
# scheduler, the shared cache and a worker on Linux, in a virtual machine of
# QEMU's on this computer, and a client and a worker here, on macOS.
#
#   scripts/macos_cluster.sh <jolt> <Linux jolt> [<directory>]
#
# <jolt> runs here, and <Linux jolt>, a static x86-64 binary, in the virtual
# machine (Alpine Linux in memory, which nothing survives). The directory
# (default: a new temporary one) gets the logs. Every job runs on the
# cluster (-rr), so each goes to the worker of its execution platform:
#
#   1. a client here builds and tests a program for Linux and for macOS;
#   2. the same with an empty local cache: everything is in the shared cache;
#   3. a client on Linux builds both after a change.
#
# On Linux, JOLT_HERE=linux JOLT_VM_ACCEL=kvm tries the script itself: both
# workers are Linux's then.
#
# It needs qemu, python3, curl and the ports 9090 to 9093 of this computer.
set -euo pipefail
[[ $# -ge 2 ]] || { sed -n 2,22s/^#.//p "$0" >&2; exit 2; }
JOLT=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
LINUX_JOLT=$2
DIR=${3:-$(mktemp -d)}
ALPINE=https://dl-cdn.alpinelinux.org/alpine/v3.21
mkdir -p "$DIR"; DIR=$(cd "$DIR" && pwd)
mkdir -p "$DIR/www" "$DIR/ovl"
pids=()
finish() {
    code=$?
    kill "${pids[@]}" 2>/dev/null || true
    if [[ $code -ne 0 ]]; then
        for f in console worker; do echo "== $f.log"; tail -60 "$DIR/$f.log" 2>/dev/null || true; done
    fi
    exit $code
}
trap finish EXIT
say() { echo "== $(date +%T) $*"; }

# The workspace: a library, a program and a test of it, for both.
make_workspace() {
    mkdir -p "$1/hello"
    cat > "$1/jolt.workspace" <<'W'
workspace {
  default_config = linux
}

config linux {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}

config macos {
  os        = "macos"
  arch      = "arm64"
  toolchain = "clang"
}
W
    cat > "$1/hello/jolt.build" <<'W'
task greet {
  use rule.cxx.library
  cxx.sources = ["greet.cpp"]
  cxx.headers = ["greet.h"]
  cxx.shared  = true
}

task app {
  requires = [greet]
  use rule.cxx.executable
  cxx.sources = ["main.cpp"]
}
W
    echo 'const char* greet();' > "$1/hello/greet.h"
    printf '#include "greet.h"\n#ifdef __APPLE__\nconst char* greet() { return "hello from macOS"; }\n#else\nconst char* greet() { return "hello from Linux"; }\n#endif\n' > "$1/hello/greet.cpp"
    printf '#include "greet.h"\n#include <iostream>\nint main() { std::cout << greet() << std::endl; }\n' > "$1/hello/main.cpp"
}

say "the Linux machine"
for f in vmlinuz-virt initramfs-virt modloop-virt; do
    [[ -s $DIR/www/$f ]] || curl -fsSL --retry 5 -o "$DIR/www/$f" "$ALPINE/releases/x86_64/netboot/$f"
done
cp "$LINUX_JOLT" "$DIR/www/jolt"
make_workspace "$DIR/www/ws"
tar czf "$DIR/www/ws.tar.gz" -C "$DIR/www/ws" .
mkdir -p "$DIR/ovl/etc/"{local.d,network,apk,runlevels/default}
printf 'auto lo\niface lo inet loopback\nauto eth0\niface eth0 inet dhcp\n' > "$DIR/ovl/etc/network/interfaces"
echo linux > "$DIR/ovl/etc/hostname"
printf 'alpine-base\ngcc\ng++\nmusl-dev\nbinutils\n' > "$DIR/ovl/etc/apk/world"
printf '%s/main\n' "$ALPINE" > "$DIR/ovl/etc/apk/repositories"
cat > "$DIR/ovl/etc/local.d/jolt.start" <<'V'
#!/bin/sh
exec > /dev/ttyS0 2>&1
export HOME=/root PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin
ip link set lo up
hostname linux
host=http://10.0.2.2:9093
wget -q -O /usr/local/bin/jolt $host/jolt && chmod +x /usr/local/bin/jolt
mkdir -p /root/ws && wget -q -O - $host/ws.tar.gz | tar xz -C /root/ws
g++ --version | head -1
jolt cluster init --advertise-addr 127.0.0.1 > /root/strings 2> /dev/ttyS0 &
until grep -q "standard input" /root/strings; do sleep 1; done
after() { grep -A1 "^$1:" /root/strings | tail -1; }
(after worker | jolt cluster join --name linux-worker; echo "the Linux worker ended: $?") &
# On port 9092: the join strings first, then a shell for each connection.
{ after ci; after worker; } | nc -l -p 9092
after ci | jolt cluster join --name linux-client --force
while :; do
    nc -l -p 9092 -e sh -c 'read -r command; eval "$command" 2>&1; echo "exit $?"'
done &
V
chmod +x "$DIR/ovl/etc/local.d/jolt.start"
ln -sf /etc/init.d/local "$DIR/ovl/etc/runlevels/default/local"
tar czf "$DIR/www/vm.apkovl.tar.gz" -C "$DIR/ovl" etc
python3 -m http.server 9093 --bind 127.0.0.1 --directory "$DIR/www" > "$DIR/http.log" 2>&1 &
pids+=($!)
qemu-system-x86_64 -M "q35,accel=${JOLT_VM_ACCEL:-tcg}" -cpu max -smp 3 -m 3072 -nographic -no-reboot \
    -kernel "$DIR/www/vmlinuz-virt" -initrd "$DIR/www/initramfs-virt" \
    -append "console=ttyS0 ip=dhcp alpine_repo=$ALPINE/main modloop=http://10.0.2.2:9093/modloop-virt apkovl=http://10.0.2.2:9093/vm.apkovl.tar.gz" \
    -netdev user,id=n,hostfwd=tcp:127.0.0.1:9090-:9090,hostfwd=tcp:127.0.0.1:9091-:9091,hostfwd=tcp:127.0.0.1:9092-:9092 \
    -device virtio-net-pci,netdev=n < /dev/null > "$DIR/console.log" 2>&1 &
pids+=($!)
for _ in $(seq 1 300); do
    (nc -w 10 127.0.0.1 9092 < /dev/null || true) > "$DIR/strings"
    [[ $(grep -c '^jolt_join_' "$DIR/strings") -eq 2 ]] && break
    sleep 2
done
chmod 600 "$DIR/strings"
[[ $(grep -c '^jolt_join_' "$DIR/strings") -eq 2 ]] || { echo "the Linux machine gave no join strings"; exit 1; }

say "the worker and the client here"
export XDG_CONFIG_HOME=$DIR/config
mkdir -p "$DIR/worker"
sed -n 2p "$DIR/strings" | HOME=$DIR/worker XDG_CACHE_HOME=$DIR/worker "$JOLT" cluster join --config "$DIR/worker/worker.conf" --name here-worker > "$DIR/worker.log" 2>&1 &
pids+=($!)
sed -n 1p "$DIR/strings" | "$JOLT" cluster join --name here-client
for _ in $(seq 1 180); do grep -q "registered" "$DIR/worker.log" && break; sleep 1; done
cat "$DIR/worker.log"

make_workspace "$DIR/ws"
cd "$DIR/ws"
build() { # <local cache> <request>...
    local cache=$1; shift
    mkdir -p "$DIR/$cache"
    HOME=$DIR/$cache XDG_CACHE_HOME=$DIR/$cache "$JOLT" build -rr -v "$@"
}
HERE=${JOLT_HERE:-macos}
say "1. a client here"
build cache1 "app@linux" "app@$HERE"
file ".jolt/out/linux/app/bin/app" ".jolt/out/$HERE/app/bin/app"
[[ $HERE != macos || $(.jolt/out/macos/app/bin/app) == "hello from macOS" ]]
say "2. the same from the shared cache"
rm -rf .jolt
build cache2 "app@linux" "app@$HERE" | tee "$DIR/second.log"
! grep -qE "^succeeded [^ ]+@[^ ]+ cxx\." "$DIR/second.log" || { echo "a job ran again"; exit 1; }
say "3. a client on Linux"
echo "cd /root/ws && echo '// changed' >> hello/greet.cpp && jolt build -rr -v app@linux app@$HERE" | nc -w 600 127.0.0.1 9092 | tee "$DIR/third.log"
grep -q "^exit 0" "$DIR/third.log"
say "done"
