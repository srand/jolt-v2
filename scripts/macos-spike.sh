#!/bin/bash
# Temporary: see .github/workflows/macos-spike.yml.
[ "$(uname)" = Darwin ] || { echo "macOS only"; exit 1; }
sw_vers; id
D=$(mktemp -d /private/tmp/spike.XXXX); chmod 755 "$D"; echo secret > "$D/secret"; echo ok > "$D/ok"; mkdir -m 777 "$D/out"
cat > "$D/p.sb" <<PROFILE_EOF
(version 1)
(deny default)
(import "system.sb")
(allow process-exec* process-fork)
(allow file-read* (subpath "/usr") (subpath "/bin") (subpath "/System") (subpath "/Library") (subpath "/private/var/db/dyld") (literal "/") (literal "/dev/null"))
(allow file-read* (literal "$D/ok"))
(allow file-write* (subpath "$D/out"))
PROFILE_EOF
sed 's/^(deny default)/(deny default (with send-signal SIGUSR1))/' "$D/p.sb" > "$D/sig.sb"
cat > "$D/run.sh" <<'RUN_EOF'
#!/bin/bash
D=$1; S=/tmp/stream.$(id -un)
echo "== user $(id -un), groups $(id -Gn)"
echo "-- a stream started before the job"
/usr/bin/log stream --style ndjson --level debug --predicate 'eventMessage CONTAINS "deny(" OR sender == "Sandbox"' > $S 2>&1 &
L=$!
sleep 3
for k in 1 2 3; do
  /usr/bin/sandbox-exec -f $D/p.sb /bin/cat $D/ok
  /usr/bin/sandbox-exec -f $D/p.sb /bin/cat $D/missing.$k $D/secret
  /usr/bin/sandbox-exec -f $D/p.sb /usr/bin/touch /private/tmp/spike-write.$k
done
/usr/bin/sandbox-exec -f $D/p.sb /usr/bin/nc -z -w 2 1.1.1.1 80; echo "nc $?"
for t in 0.1 0.3 1 3; do sleep $t; echo "after $t s more: $(grep -c 'spike' $S) lines"; done
kill $L; head -c 3000 $S
echo; echo "-- log show"
time /usr/bin/log show --last 1m --style compact --predicate 'sender == "Sandbox"' > /tmp/show.$(id -un) 2>&1
wc -l /tmp/show.$(id -un); head -3 /tmp/show.$(id -un); grep -E "spike|nc\(" /tmp/show.$(id -un) | head -12
echo "-- send-signal"
/usr/bin/sandbox-exec -f $D/sig.sb /bin/cat $D/secret; echo "exit $?"
RUN_EOF
bash "$D/run.sh" "$D"
echo; echo "######## a standard user"
sudo sysadminctl -addUser spike -password "$(uuidgen)" -home /private/tmp/spikehome 2>&1 | tail -2
sudo mkdir -p /private/tmp/spikehome; sudo chown spike /private/tmp/spikehome; dseditgroup -o checkmember -m spike admin
cd /private/tmp && sudo -u spike -H bash "$D/run.sh" "$D"
echo "-- memory"; sysctl hw.memsize kern.memorystatus_level hw.ncpu; vm_stat | head -6
echo "-- libsandbox"
grep -oh "_sandbox_[a-z_]*" "$(xcrun --show-sdk-path)"/usr/lib/libsandbox*.tbd "$(xcrun --show-sdk-path)"/usr/lib/system/libsystem_sandbox.tbd | sort -u | head -70
