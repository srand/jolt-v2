#!/usr/bin/env bash
# Runs a jolt scheduler, shared cache and worker on another Linux machine
# over ssh, as the ssh user, without root: everything lives in
# ~/jolt-servers there.
#
#   scripts/servers.sh up       copy jolt, start (or restart) the servers and the worker
#   scripts/servers.sh down     stop them
#   scripts/servers.sh status   show whether they run
#
# up creates, once, a test CA and a server certificate for the machine's
# address, and a developer, a ci and a worker token valid on both servers.
# They are kept on this machine in $XDG_STATE_HOME/jolt-servers/<host>
# (~/.local/state/... by default), with a worker.conf for a local worker.
#
# Environment:
#   JOLT_SERVERS_SSH    ssh host to use (default: mac)
#   JOLT_SERVERS_ADDR   address clients use for it (default: ssh -G's hostname)
#   JOLT_SERVERS_DIR    directory on the host, relative to its home (default: jolt-servers)
#   JOLT_BIN            the jolt binary to copy (default: artifacts/jolt/bin/jolt)
#   JOLT_CACHE_PORT     (default: 9190)
#   JOLT_SCHEDULER_PORT (default: 9191)
#   JOLT_SERVERS_WORKER 0 to start no worker on the host (default: 1)
#
# Where AppArmor restricts unprivileged user namespaces (Ubuntu 23.10 and
# newer), the worker needs Jolt's AppArmor profile for the host's jolt
# (packaging/apparmor/jolt, ADR-0008). Without a loaded one, up leaves the
# profile for that path in the server directory as apparmor-jolt, prints the
# sudo command that installs it, and starts no worker.
set -euo pipefail

usage() { echo "usage: $0 up|down|status" >&2; exit 2; }
[[ $# -eq 1 ]] || usage

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
HOST=${JOLT_SERVERS_SSH:-mac}
BIN=${JOLT_BIN:-$ROOT/artifacts/jolt/bin/jolt}
CACHE_PORT=${JOLT_CACHE_PORT:-9190}
SCHED_PORT=${JOLT_SCHEDULER_PORT:-9191}
RDIR=${JOLT_SERVERS_DIR:-jolt-servers}
WORKER=${JOLT_SERVERS_WORKER:-1}
STATE=${XDG_STATE_HOME:-$HOME/.local/state}/jolt-servers/$HOST

addr() {
    if [[ -n ${JOLT_SERVERS_ADDR:-} ]]; then echo "$JOLT_SERVERS_ADDR"; return; fi
    ssh -G "$HOST" | awk '$1 == "hostname" { print $2; exit }'
}

# Runs a bash script on the host, in its server directory, with arguments.
remote() {
    local script=$1; shift
    ssh "$HOST" bash -s -- "$RDIR" "$@" <<<"set -euo pipefail; mkdir -p \"\$HOME/\$1\"; cd \"\$HOME/\$1\"; shift
$script"
}

# The servers' process handling on the host, shared by up, down and status.
REMOTE_LIB='
alive() { [[ -s run/$1.pid ]] && kill -0 "$(cat run/$1.pid)" 2>/dev/null; }
stop() {
    alive "$1" || { rm -f "run/$1.pid"; return 0; }
    local pid; pid=$(cat "run/$1.pid")
    kill -TERM "$pid"
    for _ in $(seq 70); do kill -0 "$pid" 2>/dev/null || break; sleep 0.5; done
    kill -0 "$pid" 2>/dev/null && kill -KILL "$pid"
    rm -f "run/$1.pid"
    echo "stopped $1"
}
'

# A test CA and a certificate for the host's address, both servers share it.
make_certificates() {
    local a=$1 san
    mkdir -p "$STATE"
    chmod 700 "$STATE"
    if [[ ! -s $STATE/ca.pem ]]; then
        openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
            -days 3650 -subj "/CN=jolt test CA ($HOST)" \
            -addext basicConstraints=critical,CA:TRUE \
            -addext keyUsage=critical,keyCertSign,cRLSign \
            -keyout "$STATE/ca.key" -out "$STATE/ca.pem" 2>/dev/null
        rm -f "$STATE/server.pem"
    fi
    if [[ ! -s $STATE/server.pem || $(cat "$STATE/server.addr" 2>/dev/null) != "$a" ]]; then
        if [[ $a =~ ^[0-9.]+$ || $a == *:* ]]; then san="IP:$a"; else san="DNS:$a"; fi
        openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
            -subj "/CN=$a" -keyout "$STATE/server.key" -out "$STATE/server.csr" 2>/dev/null
        openssl x509 -req -in "$STATE/server.csr" -CA "$STATE/ca.pem" -CAkey "$STATE/ca.key" \
            -CAcreateserial -days 825 -out "$STATE/server.pem" \
            -extfile <(printf 'subjectAltName=%s\nextendedKeyUsage=serverAuth\nbasicConstraints=CA:FALSE\n' "$san") 2>/dev/null
        rm -f "$STATE/server.csr"
        echo "$a" > "$STATE/server.addr"
    fi
    chmod 600 "$STATE"/*.key
}

# jolt and what it needs to run, in $1: the binary itself if it is static,
# else the binary with its shared libraries and dynamic loader beside it
# (until jolt is linked statically, ADR-0016, it needs glibc from the Nix
# store, which the host need not have).
bundle() {
    local d=$1 interp=""
    rm -rf "$d"; mkdir -p "$d/bin"
    if ! ldd "$BIN" >/dev/null 2>&1; then
        cp "$BIN" "$d/bin/jolt"
        return
    fi
    mkdir -p "$d/lib" "$d/libexec"
    cp "$BIN" "$d/libexec/jolt"
    while read -r line; do
        local path
        if [[ $line == *"=>"* ]]; then path=$(awk '{ print $3 }' <<<"$line"); else path=$(awk '{ print $1 }' <<<"$line"); fi
        [[ $path == /* ]] || continue
        cp -L "$path" "$d/lib/"
        [[ $(basename "$path") == ld-linux* ]] && interp=$(basename "$path")
    done < <(ldd "$BIN")
    [[ -n $interp ]] || { echo "error: no dynamic loader found in ldd $BIN" >&2; exit 1; }
    cat > "$d/bin/jolt" <<EOF
#!/bin/sh
d=\$(dirname "\$(readlink -f "\$0")")/..
exec "\$d/lib/$interp" --library-path "\$d/lib" "\$d/libexec/jolt" "\$@"
EOF
    chmod +x "$d/bin/jolt"
}

up() {
    [[ -x $BIN ]] || { echo "error: $BIN doesn't exist; build it with: nix-shell --run 'python3 -m jolt build jolt'" >&2; exit 1; }
    local a; a=$(addr)
    local os; os=$(ssh "$HOST" uname -sm)
    [[ $os == "Linux x86_64" ]] || { echo "error: $HOST is $os; the servers run on Linux x86_64" >&2; exit 1; }

    make_certificates "$a"
    local stage; stage=$(mktemp -d); trap 'rm -rf "$stage"' RETURN
    bundle "$stage/jolt"
    mkdir -p "$stage/tls"
    cp "$STATE/server.pem" "$STATE/server.key" "$STATE/ca.pem" "$stage/tls/"
    # The host's own worker: it reaches the servers by the address their
    # certificate names, and keeps its token in tokens/ (copied below).
    cat > "$stage/worker.conf" <<EOF
worker {
  scheduler  = "https://$a:$SCHED_PORT"
  cache      = "https://$a:$CACHE_PORT"
  ca         = "tls/ca.pem"
  token_file = "tokens/worker.token"
  cache_dir  = "worker-cache"
}
EOF
    cat > "$stage/cache.conf" <<EOF
cache {
  listen      = ":$CACHE_PORT"
  storage     = "cache"
  certificate = "tls/server.pem"
  key         = "tls/server.key"
  token_store = "tokens/cache"
}
EOF
    cat > "$stage/scheduler.conf" <<EOF
scheduler {
  listen      = ":$SCHED_PORT"
  certificate = "tls/server.pem"
  key         = "tls/server.key"
  token_store = "tokens/scheduler"
}
EOF

    # Stop what runs, then replace the binary and configuration.
    remote "$REMOTE_LIB"'stop worker; stop scheduler; stop cache'
    ssh "$HOST" "rm -rf ~/$RDIR/jolt && mkdir -p ~/$RDIR"
    tar -C "$stage" -czf - . | ssh "$HOST" "tar -C ~/$RDIR -xzf - && chmod 700 ~/$RDIR/tls && chmod 600 ~/$RDIR/tls/server.key"

    remote "$REMOTE_LIB"'
mkdir -p run logs tokens
chmod 700 tokens
start() {
    local name=$1; shift
    setsid nohup jolt/bin/jolt "$@" >> "logs/$name.log" 2>&1 < /dev/null &
    echo $! > "run/$name.pid"
}
wait_ready() {
    local name=$1 check=$2
    for _ in $(seq 40); do
        if ! alive "$name"; then
            echo "error: the $name exited; the end of logs/$name.log:" >&2
            tail -n 20 "logs/$name.log" >&2
            return 1
        fi
        if jolt/bin/jolt $check >/dev/null 2>&1; then echo "$name ready"; return 0; fi
        sleep 0.5
    done
    echo "error: the $name isn'"'"'t ready after 20 s; the end of logs/$name.log:" >&2
    tail -n 20 "logs/$name.log" >&2
    return 1
}
# Both ports must be free: another program on them would make the
# server exit, or worse, answer in its place.
for port in "$1" "$2"; do
    if ss -ltnH "sport = :$port" 2>/dev/null | grep -q .; then
        echo "error: port $port on $(hostname) is already in use; pick others with JOLT_CACHE_PORT and JOLT_SCHEDULER_PORT" >&2
        exit 1
    fi
done
# If either server fails to come up, stop both, so that up leaves nothing
# half started behind.
trap "stop scheduler; stop cache" ERR
start cache cache serve --config cache.conf
start scheduler scheduler --config scheduler.conf
wait_ready cache "cache check --config cache.conf"
wait_ready scheduler "scheduler check --config scheduler.conf"
trap - ERR
' "$CACHE_PORT" "$SCHED_PORT"

    # Tokens, valid on both servers: created on the cache, imported on the
    # scheduler. Created again if the host's token stores were removed.
    local role have
    have=$(remote 'test -s tokens/cache && test -s tokens/scheduler && echo yes || true')
    for role in developer ci worker; do
        if [[ $have != yes || ! -s $STATE/$role.token ]]; then
            ( umask 077
              remote 'jolt/bin/jolt token create --role "$1" --config cache.conf' "$role" > "$STATE/$role.token"
              ssh "$HOST" "cd ~/$RDIR && jolt/bin/jolt token import --role $role --config scheduler.conf" < "$STATE/$role.token" >/dev/null )
            echo "created a $role token"
        fi
    done

    # The worker's sandbox needs unprivileged user namespaces (ADR-0008).
    # Where AppArmor restricts them (Ubuntu 23.10 and newer), only for a
    # binary that a loaded profile allows them to: Jolt's profile
    # (packaging/apparmor/jolt) is named after the binary's real path. Without
    # one the worker would exit at once, so it isn't started; the profile for
    # the host's path is left in the server directory, with the command that
    # installs it.
    local started=0 sandbox="" apparmor_exe="" apparmor_dir=""
    if [[ $WORKER == 1 ]]; then
        sandbox=$(remote '
restricted=$(cat /proc/sys/kernel/apparmor_restrict_unprivileged_userns 2>/dev/null || echo 0)
[[ $restricted != 0 ]] || { echo ok; exit 0; }
# The executable the kernel runs: the dynamic loader of a bundle, else jolt.
exe=$(readlink -f jolt/bin/jolt)
for l in jolt/lib/ld-linux*; do
    if [[ -e $l ]]; then exe=$(readlink -f "$l"); fi
done
for n in /sys/kernel/security/apparmor/policy/profiles/*/name; do
    if [[ -r $n && $(cat "$n") == "$exe" ]]; then echo ok; exit 0; fi
done
echo "restricted $exe $PWD"')
        if [[ $sandbox != ok ]]; then
            read -r _ apparmor_exe apparmor_dir <<<"$sandbox"
            sed "s|^profile [^ ]*|profile $apparmor_exe|" "$ROOT/packaging/apparmor/jolt" |
                ssh "$HOST" "cat > ~/$RDIR/apparmor-jolt"
        fi
    fi

    # The worker on the host, with the worker token, once both servers run.
    if [[ $WORKER == 1 && $sandbox == ok ]]; then
        started=1
        ssh "$HOST" "umask 077 && cat > ~/$RDIR/tokens/worker.token" < "$STATE/worker.token"
        remote "$REMOTE_LIB"'
start() {
    local name=$1; shift
    setsid nohup jolt/bin/jolt "$@" >> "logs/$name.log" 2>&1 < /dev/null &
    echo $! > "run/$name.pid"
}
# Ready once the scheduler logs a registration after the start.
seen=$(wc -c < logs/scheduler.log)
# A multi-user Nix puts its programs on PATH only for login shells; ssh
# runs this one without, so the worker gets them here, or it would register
# without Nix and never get the jobs of a workspace with a Nix shell.
for d in /nix/var/nix/profiles/default/bin "$HOME/.nix-profile/bin"; do
    if [[ -x $d/nix-store ]]; then export PATH="$d:$PATH"; break; fi
done
start worker worker --config worker.conf
for _ in $(seq 60); do
    if ! alive worker; then
        echo "error: the worker exited; the end of logs/worker.log:" >&2
        tail -n 20 logs/worker.log >&2
        exit 1
    fi
    if tail -c +$((seen + 1)) logs/scheduler.log | grep -qE "worker [^ ]+ (re-)?registered:"; then echo "worker ready"; exit 0; fi
    sleep 0.5
done
echo "error: the worker didn'"'"'t register within 30 s; the end of logs/worker.log:" >&2
tail -n 20 logs/worker.log >&2
stop worker
exit 1
'
    fi

    cat > "$STATE/worker.conf" <<EOF
worker {
  scheduler  = "https://$a:$SCHED_PORT"
  cache      = "https://$a:$CACHE_PORT"
  ca         = "ca.pem"
  token_file = "worker.token"
  cache_dir  = "worker-cache"
}
EOF

    cat <<EOF

The scheduler and shared cache$([[ $started == 1 ]] && echo ", and a worker,") run on $HOST ($a).
Logs: ssh $HOST tail -f $RDIR/logs/cache.log $RDIR/logs/scheduler.log$([[ $started == 1 ]] && echo " $RDIR/logs/worker.log")

In a workspace, copy the CA:
  cp $STATE/ca.pem certs/jolt-test-ca.pem
and add to jolt.workspace:
  ca = "certs/jolt-test-ca.pem"
  cache     { url = "https://$a:$CACHE_PORT" }
  scheduler { url = "https://$a:$SCHED_PORT" }

Store a token (developer reads, ci also uploads):
  jolt login < $STATE/ci.token

Run another worker on this machine:
  jolt worker --config $STATE/worker.conf
EOF

    if [[ $WORKER == 1 && $started == 0 ]]; then
        cat >&2 <<EOF

No worker was started on $HOST: AppArmor restricts unprivileged user namespaces
there (kernel.apparmor_restrict_unprivileged_userns=1), and no AppArmor profile
allows them for $apparmor_exe, so the worker's sandbox can't be set up
(ADR-0008). Jolt's profile for that path is in $apparmor_dir/apparmor-jolt.
Install it once, with sudo, then run $0 up again:
  ssh -t $HOST 'sudo install -m 644 $apparmor_dir/apparmor-jolt /etc/apparmor.d/jolt-servers && sudo apparmor_parser -r /etc/apparmor.d/jolt-servers'
EOF
    fi
}

down() {
    remote "$REMOTE_LIB"'stop worker; stop scheduler; stop cache'
}

status() {
    remote "$REMOTE_LIB"'
for s in cache scheduler worker; do
    if alive "$s"; then echo "$s: running (pid $(cat run/$s.pid))"; else echo "$s: stopped"; fi
done'
}

case $1 in
    up) up ;;
    down) down ;;
    status) status ;;
    *) usage ;;
esac
