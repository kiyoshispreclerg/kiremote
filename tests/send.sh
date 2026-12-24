#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# `kiremote-cli --send` (the kifiles "Send via Kiremote" service menu):
# asks which device through `xisserve --question`, one button per paired
# and reachable device, then shares to the chosen one. A fake daemon on a
# unix socket and a fake xisserve first in PATH stand in for the real
# ones; no network, no X.
#
#   tests/send.sh BUILD_DIR
set -eu

build=$(cd "${1:-build}" && pwd)
export LC_ALL=C LANGUAGE=en
unset DISPLAY XAUTHORITY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS

tmp=$(mktemp -d /tmp/kiremote-send-XXXXXX)
daemon_pid=""
cleanup() {
    [ -n "$daemon_pid" ] && kill "$daemon_pid" 2>/dev/null || true
    wait 2>/dev/null || true
    if [ "${keep:-}" ]; then echo "logs kept in $tmp"; else rm -rf "$tmp"; fi
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    for l in "$tmp"/*.log; do echo "--- $l"; cat "$l"; done >&2
    exit 1
}

mkdir -p "$tmp/bin"
cat > "$tmp/bin/xisserve" <<'EOF'
#!/bin/sh
# Records the question, answers $FAKE_ANSWER (empty: dismissed, like
# Escape -- no stdout, exit 1).
printf '%s\n' "$*" >> "$FAKE_QUESTION_LOG"
[ -n "${FAKE_ANSWER:-}" ] || exit 1
echo "$FAKE_ANSWER"
exit "$FAKE_ANSWER"
EOF
cat > "$tmp/bin/kiconf" <<'EOF'
#!/bin/sh
printf '%s\n' "$*" >> "$FAKE_KICONF_LOG"
EOF
chmod +x "$tmp/bin/xisserve" "$tmp/bin/kiconf"
export PATH="$tmp/bin:$PATH"
export FAKE_QUESTION_LOG="$tmp/question.log" FAKE_KICONF_LOG="$tmp/kiconf.log"

# The fake daemon: one JSON line per connection. The device list comes
# from $tmp/devices.json, reread per request so a scenario can swap it;
# every request is logged to $tmp/requests.log.
cat > "$tmp/fake_daemon.py" <<'EOF'
import json, socket, sys
sock_path, devices_path, log_path = sys.argv[1:4]
srv = socket.socket(socket.AF_UNIX)
srv.bind(sock_path)
srv.listen(5)
while True:
    conn, _ = srv.accept()
    data = b""
    while not data.endswith(b"\n"):
        chunk = conn.recv(65536)
        if not chunk:
            break
        data += chunk
    req = json.loads(data or b"{}")
    with open(log_path, "a") as f:
        f.write(json.dumps(req) + "\n")
    if req.get("type") == "devices":
        with open(devices_path) as f:
            reply = {"ok": True, "devices": json.load(f)}
    elif req.get("type") == "share":
        reply = {"ok": True, "sent": len(req.get("paths", []))}
    else:
        reply = {"ok": False, "error": "unknown request"}
    conn.sendall((json.dumps(reply) + "\n").encode())
    conn.close()
EOF

sock="$tmp/kiremote.sock"
: > "$tmp/requests.log"
python3 "$tmp/fake_daemon.py" "$sock" "$tmp/devices.json" "$tmp/requests.log" &
daemon_pid=$!
i=0
while [ ! -S "$sock" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ -S "$sock" ] || fail "fake daemon did not start"

echo hello > "$tmp/a.txt"
echo world > "$tmp/b.txt"

reset_logs() {
    : > "$tmp/question.log"
    : > "$tmp/kiconf.log"
    : > "$tmp/requests.log"
}

# run ANSWER [CLI ARGS...]: sets $rc, output in $tmp/out.log
run() {
    answer=$1
    shift
    rc=0
    FAKE_ANSWER=$answer "$build/kiremote-cli" -s "$sock" "$@" > "$tmp/out.log" 2>&1 || rc=$?
}

# Two eligible devices, one unpaired, one paired but unreachable: only
# the eligible two get buttons, Cancel last; answering 2 shares both
# files to the second device.
cat > "$tmp/devices.json" <<'EOF'
[{"id":"id-one","name":"Phone One","type":"phone","paired":true,"reachable":true,"state":"paired"},
 {"id":"id-two","name":"Tablet","type":"tablet","paired":true,"reachable":true,"state":"paired"},
 {"id":"id-new","name":"Stranger","type":"phone","paired":false,"reachable":true,"state":"none"},
 {"id":"id-away","name":"Away","type":"phone","paired":true,"reachable":false,"state":"paired"}]
EOF
reset_logs
run 2 --send "$tmp/a.txt" "$tmp/b.txt"
[ "$rc" -eq 0 ] || fail "send to second device: rc=$rc"
grep -q -- '--button=Phone One:1' "$tmp/question.log" || fail "first button missing"
grep -q -- '--button=Tablet:2' "$tmp/question.log" || fail "second button missing"
grep -q -- '--button=Cancel:3' "$tmp/question.log" || fail "cancel button missing"
grep -q 'Stranger\|Away' "$tmp/question.log" && fail "ineligible device got a button"
grep -q '"type": "share", "device": "id-two"' "$tmp/requests.log" || fail "share not sent to id-two"
grep -q "$tmp/a.txt" "$tmp/requests.log" && grep -q "$tmp/b.txt" "$tmp/requests.log" ||
    fail "both files not in the share request"
grep -q 'Sending 2 files to Tablet' "$tmp/out.log" || fail "no sending line"

# Cancel and dismissal both send nothing and are not errors.
reset_logs
run 3 --send "$tmp/a.txt"
[ "$rc" -eq 0 ] || fail "cancel: rc=$rc"
grep -q '"share"' "$tmp/requests.log" && fail "cancel still shared"
reset_logs
run "" --send "$tmp/a.txt"
[ "$rc" -eq 0 ] || fail "dismissed: rc=$rc"
grep -q '"share"' "$tmp/requests.log" && fail "dismissed still shared"

# Same name twice: the type tells the buttons apart.
cat > "$tmp/devices.json" <<'EOF'
[{"id":"id-p","name":"Galaxy","type":"phone","paired":true,"reachable":true,"state":"paired"},
 {"id":"id-t","name":"Galaxy","type":"tablet","paired":true,"reachable":true,"state":"paired"}]
EOF
reset_logs
run 1 --send "$tmp/a.txt"
[ "$rc" -eq 0 ] || fail "duplicate names: rc=$rc"
grep -q -- '--button=Galaxy (phone):1' "$tmp/question.log" || fail "phone button not disambiguated"
grep -q -- '--button=Galaxy (tablet):2' "$tmp/question.log" || fail "tablet button not disambiguated"

# No eligible device: a dialog, not silence; "Open Kiremote" opens the tab.
cat > "$tmp/devices.json" <<'EOF'
[{"id":"id-new","name":"Stranger","type":"phone","paired":false,"reachable":true,"state":"none"}]
EOF
reset_logs
run 2 --send "$tmp/a.txt"
[ "$rc" -eq 1 ] || fail "no device, close: rc=$rc"
grep -q 'No paired device is reachable' "$tmp/question.log" || fail "no-device dialog missing"
grep -q '"share"' "$tmp/requests.log" && fail "no device still shared"
reset_logs
run 1 --send "$tmp/a.txt"
[ "$rc" -eq 1 ] || fail "no device, open: rc=$rc"
sleep 0.2 # the tab is spawned detached
grep -q -- '--tab kiremote' "$tmp/kiconf.log" || fail "kiconf tab not opened"

# -d chooses already: no question at all.
reset_logs
run "" -d id-two --send "$tmp/a.txt"
[ "$rc" -eq 0 ] || fail "-d send: rc=$rc"
[ ! -s "$tmp/question.log" ] || fail "-d still asked"
grep -q '"device": "id-two"' "$tmp/requests.log" || fail "-d share not sent"

# A folder is refused in a dialog before the daemon is even asked.
reset_logs
run 1 --send "$tmp"
[ "$rc" -eq 1 ] || fail "folder: rc=$rc"
grep -q 'not a regular file' "$tmp/question.log" || fail "folder dialog missing"
[ ! -s "$tmp/requests.log" ] || fail "folder reached the daemon"

# Daemon down: dialog saying so, rc 1.
kill "$daemon_pid" 2>/dev/null || true
wait "$daemon_pid" 2>/dev/null || true
daemon_pid=""
rm -f "$sock"
reset_logs
run 2 --send "$tmp/a.txt"
[ "$rc" -eq 1 ] || fail "daemon down: rc=$rc"
grep -q 'Cannot talk to kiremoted' "$tmp/question.log" || fail "daemon-down dialog missing"

echo "tests/send.sh: ok"
