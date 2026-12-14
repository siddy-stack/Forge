#!/usr/bin/env bash
set -euo pipefail

# Integration test: ephemeral SSH daemon, key-only authentication, restricted
# forwarding, and the real Forge management dashboard through the SSH tunnel.
# Requires Ubuntu runner with sshd installed and Compose M11 already running.
# This test generates only disposable keys; none are committed or uploaded.

test_dir="$(mktemp -d)"
ssh_pid=""
cleanup() {
    if [[ -n "$ssh_pid" ]]; then
        kill "$ssh_pid" 2>/dev/null || true
        wait "$ssh_pid" 2>/dev/null || true
    fi
    if [[ -f "$test_dir/sshd.pid" ]]; then
        sudo kill "$(cat "$test_dir/sshd.pid")" 2>/dev/null || true
    fi
    rm -rf "$test_dir"
}
trap cleanup EXIT

ssh-keygen -q -t ed25519 -N '' -f "$test_dir/client"
ssh-keygen -q -t ed25519 -N '' -f "$test_dir/host"
cp "$test_dir/client.pub" "$test_dir/authorized_keys"
chmod 0600 "$test_dir/authorized_keys"

printf '[127.0.0.1]:2222 %s\n' "$(cat "$test_dir/host.pub")" \
    > "$test_dir/known_hosts"

runner_user="$(id -un)"

cat > "$test_dir/sshd.conf" <<EOF
Port 2222
ListenAddress 127.0.0.1
HostKey $test_dir/host
AuthorizedKeysFile $test_dir/authorized_keys
PidFile $test_dir/sshd.pid
UsePAM yes
PubkeyAuthentication yes
PasswordAuthentication no
KbdInteractiveAuthentication no
PermitRootLogin no
StrictModes no
AllowUsers $runner_user
Match User $runner_user
    AllowTcpForwarding local
    PermitOpen 127.0.0.1:18081
    PermitTTY no
    X11Forwarding no
    AllowAgentForwarding no
    PermitTunnel no
    MaxSessions 0
EOF

cat > "$test_dir/client.conf" <<EOF
Host forge-ci
    HostName 127.0.0.1
    Port 2222
    User $runner_user
    IdentityFile $test_dir/client
    IdentitiesOnly yes
    UserKnownHostsFile $test_dir/known_hosts
    StrictHostKeyChecking yes
EOF

sudo mkdir -p /run/sshd
sudo /usr/sbin/sshd -t -f "$test_dir/sshd.conf"
sudo /usr/sbin/sshd -f "$test_dir/sshd.conf" -E "$test_dir/sshd.log"

# Validate the restrictive tunnel-only policy is actually in effect.
effective="$(sudo /usr/sbin/sshd -T -f "$test_dir/sshd.conf" \
    -C "user=$runner_user,host=localhost,addr=127.0.0.1")"
grep -qx 'allowtcpforwarding local' <<< "$effective"
grep -qx 'permitopen 127.0.0.1:18081' <<< "$effective"
grep -qx 'maxsessions 0' <<< "$effective"
grep -qx 'passwordauthentication no' <<< "$effective"

FORGE_SSH_CONFIG_FILE="$test_dir/client.conf" \
    bash scripts/forge_management_tunnel.sh forge-ci docker \
    > "$test_dir/tunnel.log" 2>&1 &
ssh_pid="$!"

ready=0
for attempt in $(seq 1 40); do
    if curl --silent --fail --max-time 2 \
        http://127.0.0.1:8081/api/status > /dev/null; then
        ready=1
        break
    fi
    if ! kill -0 "$ssh_pid" 2>/dev/null; then
        echo "SSH tunnel exited before becoming ready." >&2
        cat "$test_dir/tunnel.log" >&2
        sudo cat "$test_dir/sshd.log" >&2
        exit 1
    fi
    sleep 0.25
done
if [[ "$ready" -ne 1 ]]; then
    echo "SSH tunnel could not reach Forge management API." >&2
    cat "$test_dir/tunnel.log" >&2
    exit 1
fi

python3 - <<'PY'
import pathlib
import urllib.error
import urllib.request

env_file = pathlib.Path(".env")
token = next(
    line.split("=", 1)[1].strip()
    for line in env_file.read_text().splitlines()
    if line.startswith("FORGE_MANAGEMENT_TOKEN=")
)

for expected, secret in [(403, None), (200, token)]:
    headers = {"Origin": "http://127.0.0.1:8081"}
    if secret is not None:
        headers["Authorization"] = "Bearer " + secret
    req = urllib.request.Request(
        "http://127.0.0.1:8081/api/control/pause",
        method="POST", headers=headers,
    )
    try:
        with urllib.request.urlopen(req, timeout=3) as response:
            actual = response.status
    except urllib.error.HTTPError as error:
        actual = error.code
    assert actual == expected, f"SSH-forwarded admin request: {actual} != {expected}"

request = urllib.request.Request(
    "http://127.0.0.1:8081/api/control/resume",
    method="POST",
    headers={
        "Origin": "http://127.0.0.1:8081",
        "Authorization": "Bearer " + token,
    },
)
with urllib.request.urlopen(request, timeout=3) as response:
    assert response.status == 200

with urllib.request.urlopen(
    "http://127.0.0.1:8081/dashboard", timeout=3
) as response:
    assert b"Forge Control Room" in response.read()

print("M11 end-to-end SSH management tunnel and authorization passed.")
PY
