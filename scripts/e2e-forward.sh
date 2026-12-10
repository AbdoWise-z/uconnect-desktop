#!/usr/bin/env bash
# End-to-end check of port forwarding and the uconnect command-line tool, on
# macOS: two copies of the real app (profiles e2e-fwd-a and e2e-fwd-b) meet
# through a local rendezvous server, B exposes ports, and the command-line
# tool drives A. It checks the exit codes, a 10 MB transfer, a local forward,
# and real ssh and scp against a throwaway sshd.
#
#   bash scripts/e2e-forward.sh [build dir]        (default build/macos)
#
# Both apps start in the menu bar and are removed again, with their settings.
set -euo pipefail

project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${1:-$project_dir/build/macos}"
app="$build/uConnect.app/Contents/MacOS/uConnect"
cli="$build/cli/uconnect"
server="$build/uconnect-rendezvous"
for f in "$app" "$cli" "$server"; do [[ -x "$f" ]] || { echo "missing: $f" >&2; exit 1; }; done

A=e2e-fwd-a
B=e2e-fwd-b
domain() { echo "com.uconnect.uConnect Desktop ($1)"; }
work="$(mktemp -d)"
pids=()
passed=0
failed=0

cleanup() {
    for pid in "${pids[@]:-}"; do kill "$pid" 2>/dev/null || true; done
    sleep 1
    for p in $A $B; do
        defaults delete "$(domain $p)" >/dev/null 2>&1 || true
        rm -f "$HOME/Library/Preferences/$(domain $p).plist"
        rm -rf "$HOME/Library/Application Support/uConnect/uConnect Desktop ($p)"
    done
    rm -rf "$work"
}
trap cleanup EXIT

ok()   { passed=$((passed + 1)); echo "ok    $1"; }
bad()  { failed=$((failed + 1)); echo "FAIL  $1"; }
# check <what> <expected exit code> <command...>: stdout to $work/out, stderr to $work/err
check() {
    local what="$1" want="$2" got=0
    shift 2
    "$@" >"$work/out" 2>"$work/err" </dev/null || got=$?
    if [[ "$got" == "$want" ]]; then ok "$what (exit $got)"; else bad "$what: exit $got, wanted $want: $(head -c 300 "$work/err")"; fi
}
free_port() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'; }
hex() { head -c "$1" /dev/urandom | xxd -p | tr -d '\n'; }

server_port="$(free_port)"
echo_port="$(free_port)"
dead_port="$(free_port)"
hidden_port="$(free_port)"
ssh_port="$(free_port)"
topic="uconn://$(hex 16)#$(hex 32)"

"$server" --port "$server_port" --quiet >"$work/server.log" 2>&1 &
pids+=($!)
disown

# An echo service for B to expose: sends back what it gets, until the client is done.
python3 - "$echo_port" >"$work/echo.log" 2>&1 <<'EOF' &
import socket, sys, threading
srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", int(sys.argv[1]))); srv.listen(16)
def serve(c):
    with c:
        while True:
            data = c.recv(65536)
            if not data: break
            c.sendall(data)
while True:
    c, _ = srv.accept()
    threading.Thread(target=serve, args=(c,), daemon=True).start()
EOF
pids+=($!)
disown

start_app() {  # profile, device name
    "$app" --profile "$1" --device-name "$2" --server "127.0.0.1:$server_port" --topic "$topic" \
           --connect --minimized >"$work/app-$1.log" 2>&1 &
    eval "pid_$(echo "$1" | tr - _)=$!"
    pids+=($!)
    disown
}
stop_app() {  # profile
    local var="pid_$(echo "$1" | tr - _)"
    kill "${!var}" 2>/dev/null || true
    for _ in $(seq 50); do kill -0 "${!var}" 2>/dev/null || break; sleep 0.1; done
}
wait_status() {  # profile
    for _ in $(seq 100); do "$cli" --profile "$1" status >/dev/null 2>&1 && return 0; sleep 0.2; done
    return 1
}

for p in $A $B; do
    defaults delete "$(domain $p)" >/dev/null 2>&1 || true
    defaults write "$(domain $p)" server -string "127.0.0.1:$server_port"
done
defaults write "$(domain $B)" services -array forward
defaults write "$(domain $B)" forward.exposedPorts -array -int "$echo_port" -int "$dead_port" -int "$ssh_port"
defaults write "$(domain $B)" forward.commandLine -bool true

echo "--- the command line is off until the user allows it"
check "no app running" 3 "$cli" --profile "$A" status
start_app $A "Fwd A"
sleep 4
check "app running, command line not allowed" 3 "$cli" --profile "$A" status
grep -q cli_disabled "$work/err" && ok "says cli_disabled" || bad "did not say cli_disabled: $(cat "$work/err")"
stop_app $A
defaults write "$(domain $A)" forward.commandLine -bool true
start_app $A "Fwd A"
start_app $B "Fwd B"
wait_status $A && wait_status $B || { echo "the apps did not start; see $work" >&2; trap - EXIT; exit 1; }

echo "--- finding each other"
seen() {  # profile, host: prints "key fingerprint" once that device is connected and proven
    "$cli" --profile "$1" devices --json 2>/dev/null | python3 -c '
import json, sys
for d in json.load(sys.stdin)["devices"]:
    if d["host"] == sys.argv[1] and d["connected"] and d["identity"] == "verified":
        print(d["key"], d["fingerprint"].replace(" ", "")[:16])' "$2" 2>/dev/null
}
for _ in $(seq 300); do b_seen="$(seen $A fwd-b)"; a_seen="$(seen $B fwd-a)"; [[ -n "$b_seen" && -n "$a_seen" ]] && break; sleep 0.2; done
key_b="${b_seen%% *}"; print_b="${b_seen##* }"; key_a="${a_seen%% *}"
[[ -n "$key_a" && -n "$key_b" ]] && ok "A and B see each other, identities proven" || bad "they did not meet"
check "status" 0 "$cli" --profile "$A" status --json
check "devices" 0 "$cli" --profile "$A" devices
grep -q '^fwd-b ' "$work/out" && ok "devices lists fwd-b" || bad "devices: $(cat "$work/out")"
# A terminal, an SSH login and the app do not always share TMPDIR.
check "status, from a shell with another TMPDIR" 0 env TMPDIR="$work" "$cli" --profile "$A" status
check "unknown device" 4 "$cli" --profile "$A" connect no-such-device "$echo_port"
check "usage" 2 "$cli" --profile "$A" connect fwd-b
check "a name without special rules picks nobody" 4 "$cli" --profile "$A" connect fwd-b "$echo_port"
grep -q '^uconnect: not_trusted: ' "$work/err" && ok "says not_trusted" || bad "stderr: $(cat "$work/err")"
# wait gives the trusted bearer of the name its time before saying so
t0=$SECONDS
check "wait for a name without special rules" 4 "$cli" --profile "$A" wait fwd-b --timeout 3
[[ $((SECONDS - t0)) -ge 2 ]] && grep -q '^uconnect: not_trusted: ' "$work/err" && ok "waited, then said not_trusted" || bad "wait: $((SECONDS - t0)) s, $(cat "$work/err")"

echo "--- without the grant"
check "not allowed yet, by fingerprint" 6 "$cli" --profile "$A" connect "$print_b" "$echo_port"
grep -q '^uconnect: forbidden: ' "$work/err" && ok "says forbidden" || bad "stderr: $(cat "$work/err")"

echo "--- B gives A's key the permission; A gives B special rules, so its name counts"
stop_app $A
stop_app $B
defaults write "$(domain $B)" "special.$key_a.name" -string "Fwd A"
defaults write "$(domain $B)" "special.$key_a.permissions" -array forward.connect
defaults write "$(domain $B)" "special.$key_a.exception" -bool false
defaults write "$(domain $A)" "special.$key_b.name" -string "Fwd B"
defaults write "$(domain $A)" "special.$key_b.permissions" -array
defaults write "$(domain $A)" "special.$key_b.exception" -bool false
start_app $A "Fwd A"
start_app $B "Fwd B"
wait_status $A && wait_status $B
sleep 3
check "wait for B, by name" 0 "$cli" --profile "$A" wait fwd-b --timeout 90
for _ in $(seq 50); do "$cli" --profile "$A" devices | grep -q '^fwd-b .* yes ' && break; sleep 0.2; done
check "devices shows the grant" 0 bash -c "'$cli' --profile $A devices | grep -q '^fwd-b .* yes '"

echo "--- connect"
got="$(printf 'hello over uconnect' | "$cli" --profile "$A" connect fwd-b "$echo_port")" && rc=0 || rc=$?
[[ "$rc" == 0 && "$got" == "hello over uconnect" ]] && ok "echo through connect" || bad "echo: exit $rc, got '$got'"
got="$(printf 'by fingerprint' | "$cli" --profile "$A" connect "$print_b" "$echo_port")" && rc=0 || rc=$?
[[ "$rc" == 0 && "$got" == "by fingerprint" ]] && ok "device named by the start of its fingerprint" || bad "fingerprint: exit $rc, got '$got'"
head -c 10485760 /dev/urandom >"$work/big"
"$cli" --profile "$A" connect fwd-b.uc "$echo_port" <"$work/big" >"$work/big.back" && rc=0 || rc=$?
[[ "$rc" == 0 ]] && cmp -s "$work/big" "$work/big.back" && ok "10 MB there and back, identical" || bad "10 MB: exit $rc, $(wc -c <"$work/big.back") bytes back"
check "port not exposed" 7 "$cli" --profile "$A" connect fwd-b "$hidden_port"
grep -q '^uconnect: not_exposed: ' "$work/err" && ok "says not_exposed" || bad "stderr: $(cat "$work/err")"
check "nothing listening" 7 "$cli" --profile "$A" connect fwd-b "$dead_port"
grep -q '^uconnect: refused: ' "$work/err" && ok "says refused" || bad "stderr: $(cat "$work/err")"

echo "--- a stream that is cut is not a success"
# stdin stays open and silent, as an idle terminal would
mkfifo "$work/idle-in"
exec 9<>"$work/idle-in"
"$cli" --profile "$A" connect fwd-b "$echo_port" <"$work/idle-in" >/dev/null 2>"$work/cut.err" &
cut_pid=$!
( sleep 40; kill "$cut_pid" 2>/dev/null ) &
watchdog=$!
sleep 3
stop_app $B
rc=0; wait "$cut_pid" 2>/dev/null || rc=$?
kill "$watchdog" 2>/dev/null || true
exec 9>&-
[[ "$rc" == 1 ]] && grep -q '^uconnect: cut: ' "$work/cut.err" && ok "the other device leaving mid-stream: exit 1, cut" \
    || bad "cut: exit $rc, $(cat "$work/cut.err")"
start_app $B "Fwd B"
wait_status $B
sleep 3
check "wait for B after its restart" 0 "$cli" --profile "$A" wait fwd-b --timeout 90
for _ in $(seq 50); do "$cli" --profile "$A" devices | grep -q '^fwd-b .* yes ' && break; sleep 0.2; done

echo "--- forward"
"$cli" --profile "$A" forward fwd-b "0:$echo_port" --json >"$work/forward.out" 2>"$work/forward.err" &
forward_pid=$!
pids+=($forward_pid)
disown
for _ in $(seq 50); do [[ -s "$work/forward.out" ]] && break; sleep 0.1; done
local_port="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["port"])' "$work/forward.out" 2>/dev/null || echo 0)"
got="$(python3 - "$local_port" <<'EOF'
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=20)
s.sendall(b"through a local port"); s.shutdown(socket.SHUT_WR)
out = b""
while True:
    d = s.recv(65536)
    if not d: break
    out += d
print(out.decode())
EOF
)" || true
[[ "$got" == "through a local port" ]] && ok "a program reaches the echo service through 127.0.0.1:$local_port" || bad "forward: got '$got' ($(cat "$work/forward.err"))"
kill "$forward_pid" 2>/dev/null || true
sleep 1
python3 -c 'import socket,sys; socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=3)' "$local_port" 2>/dev/null \
    && bad "the local port is still open after the tool stopped" || ok "the local port closes when the tool stops"

echo "--- ssh and scp"
ssh-keygen -q -t ed25519 -N '' -f "$work/host_key"
ssh-keygen -q -t ed25519 -N '' -f "$work/user_key"
cat >"$work/sshd_config" <<EOF
Port $ssh_port
ListenAddress 127.0.0.1
HostKey $work/host_key
PidFile $work/sshd.pid
AuthorizedKeysFile $work/user_key.pub
PubkeyAuthentication yes
PasswordAuthentication no
KbdInteractiveAuthentication no
UsePAM no
StrictModes no
Subsystem sftp internal-sftp
EOF
/usr/sbin/sshd -D -e -f "$work/sshd_config" >"$work/sshd.log" 2>&1 &
pids+=($!)
disown
sleep 1
"$cli" --profile "$A" ssh-config >"$work/ssh_config"
cat >>"$work/ssh_config" <<EOF
    Port $ssh_port
    IdentityFile $work/user_key
    IdentitiesOnly yes
    UserKnownHostsFile $work/known_hosts
    StrictHostKeyChecking accept-new
    BatchMode yes
EOF
got="$(ssh -F "$work/ssh_config" "$USER@fwd-b.uc" 'echo ran-over-ssh; exit 7' 2>"$work/ssh.err")" && rc=0 || rc=$?
[[ "$rc" == 7 && "$got" == "ran-over-ssh" ]] && ok "ssh runs a command on B and returns its exit code" \
    || bad "ssh: exit $rc, got '$got': $(tail -3 "$work/ssh.err")"
head -c 5242880 /dev/urandom >"$work/file"
scp -q -F "$work/ssh_config" "$work/file" "$USER@fwd-b.uc:$work/file.copy" 2>"$work/scp.err" && rc=0 || rc=$?
[[ "$rc" == 0 ]] && cmp -s "$work/file" "$work/file.copy" && ok "scp copies 5 MB, identical" || bad "scp: exit $rc: $(tail -3 "$work/scp.err")"

echo "--- B's record of it"
log="$HOME/Library/Application Support/uConnect/uConnect Desktop ($B)/forward-activity.jsonl"
grep -q '"action":"opened"' "$log" 2>/dev/null && grep -q '"action":"refused"' "$log" && ok "B logged who connected and who was refused" \
    || bad "no activity log at $log"

echo
echo "$passed passed, $failed failed"
if [[ "$failed" != 0 ]]; then
    echo "logs kept in $work" >&2
    trap - EXIT
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
    exit 1
fi
