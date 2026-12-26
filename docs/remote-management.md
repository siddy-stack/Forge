# M11 — Secure remote management with SSH

## Security model

Forge runs a binary TCP server on port 8080 and an **HTTP management
API on 127.0.0.1:8081**. Do not expose the management API directly
on the internet. Remote administration uses an authenticated,
encrypted OpenSSH tunnel, not a public HTTP endpoint.

The Docker deployment optionally runs a `socat` TCP proxy **inside the same
Forge container**. This avoids stale network namespace references when the
Forge container restarts independently:

```text
Your laptop                    VPS host                 Forge container
Browser http://127.0.0.1:8081 --SSH--> 127.0.0.1:18081 --> socat:18081
                                                              |
                                                              v
                                                  Forge 127.0.0.1:8081
```

Only TCP 18081 (the bridge) is published to **host loopback**, never
a public host interface. TCP 8081 remains inaccessible from the VPS
host and any remote public interface. SSH transports and authenticates
the remote connection, then Forge's separate bearer token is required
for administrative POST operations. Read-only GET endpoints are
accessible to users with tunnel access.

This is a **private dashboard deployment**, not a publicly reachable
Vercel UI or generic HTTPS reverse proxy. It requires an SSH session
while the dashboard is in use. Both SSH and Forge admin credentials
must stay private.

## Docker VPS setup (preferred)

Prerequisites: a Linux VPS, Docker Engine + Compose v2, working SSH
public-key login, and the Forge repository checked out on the VPS.

From the repository root on the VPS:

```bash
# Only on the first deployment. Never reuse production secrets.
bash scripts/generate_management_env.sh .env

docker compose -f compose.yaml -f compose.management-ssh.yaml config --quiet
docker compose -f compose.yaml -f compose.management-ssh.yaml up -d --build --remove-orphans
docker compose -f compose.yaml -f compose.management-ssh.yaml ps

# Management must NOT be published on 0.0.0.0 or on host TCP 8081.
docker compose -f compose.yaml -f compose.management-ssh.yaml port forge 18081
docker compose -f compose.yaml -f compose.management-ssh.yaml port forge 8080
curl --fail --max-time 3 http://127.0.0.1:18081/api/status
```

Expected host port mapping: `127.0.0.1:18081`. The Compose
override must be included for `up`, `down`, `ps`, and upgrades.
Do not add `0.0.0.0:18081:18081` or `8081:8081`.

The management bridge is an opt-in **process inside the Forge container**,
not a second public management server or a separate Docker sidecar.
The Compose override replaces the entrypoint with a small launcher
that starts `socat` and then `exec`s Forge. Both run under the same
unprivileged `forge` user. The default Compose file still runs only
Forge and never starts the bridge.

**Migrating from the M11 sidecar:** use `up -d --build --remove-orphans`
with both Compose files to delete the obsolete
`forge-management-bridge-1` container. The running game clients will
disconnect during the upgrade. No AWS Security Group changes or token
rotation are required. Keep untrusted containers off the Compose
network; restrict Docker daemon access as host-level control.

**Restart regression check** (on the VPS, not your laptop):
```bash
docker restart "$(docker compose -f compose.yaml \
  -f compose.management-ssh.yaml ps -q forge)"
curl --retry 10 --retry-delay 1 --retry-connrefused --fail --max-time 3 \
  http://127.0.0.1:18081/api/status
```
After restart, both Forge and the management proxy restart together.
The dashboard should reconnect through the existing SSH tunnel.
A production healthcheck on the override covers the proxy endpoint.

## SSH access — dedicated tunnel-only identity

On the VPS, provision a separate **unprivileged** SSH account
named `forge-tunnel`. Do not give it sudo or Docker privileges.
Use its public-key authentication; never copy or upload your
private SSH key to the VPS.

The administrator can create the account and authorized key:

```bash
sudo useradd --create-home --shell /bin/bash forge-tunnel
sudo install -d -o forge-tunnel -g forge-tunnel -m 0700 /home/forge-tunnel/.ssh
sudo touch /home/forge-tunnel/.ssh/authorized_keys
sudo chown forge-tunnel:forge-tunnel /home/forge-tunnel/.ssh/authorized_keys
sudo chmod 0600 /home/forge-tunnel/.ssh/authorized_keys
```

Append the *public* key from your own workstation to
`/home/forge-tunnel/.ssh/authorized_keys`, prefixed with:

```text
restrict,port-forwarding,permitopen="127.0.0.1:18081" ssh-ed25519 <YOUR_PUBLIC_KEY> forge-management
```

This is a template, not a real key. On the VPS, the file is
writable only by `forge-tunnel` and its directory is mode 0700.

Also append the Match block from
`deploy/ssh/forge-tunnel-sshd.conf.example` to the **end** of
`/etc/ssh/sshd_config` (or in the correct place in your site's
configuration), then validate:

```bash
sudo sshd -t
sudo sshd -T -C user=forge-tunnel,host=localhost,addr=127.0.0.1 \
  | grep -E '^(allowtcpforwarding|permitopen|passwordauthentication|authenticationmethods|maxsessions) '
```

Expected: local-only forwarding, `permitopen 127.0.0.1:18081`,
public-key-only authentication and `maxsessions 0`. Keep an
existing administrator SSH session open while applying SSH changes,
and verify another admin session works before reloading SSH.
A `Match` block placed in an early included file can accidentally
affect unrelated users; do not blindly copy it to
`sshd_config.d/`.

For a native systemd deployment instead of Docker, change
`PermitOpen` and the authorized-key restriction to
`127.0.0.1:8081`, and use `systemd` mode in the client script.
No Docker bridge is necessary for native systemd.

## Connect from your own laptop

First, verify the VPS's SSH host fingerprint through a trusted
channel and add the host to your `known_hosts`. Use a private SSH
key stored **on your laptop**, not in the GitHub repository.
Create a suitable `Host` entry in your local `~/.ssh/config`
for the VPS if you use a nondefault key or SSH port.

```bash
bash scripts/forge_management_tunnel.sh forge-tunnel@YOUR_VPS_HOST docker
```

Keep the SSH process running. Browse to:

```text
http://127.0.0.1:8081/dashboard
```

The UI needs the independent `FORGE_MANAGEMENT_TOKEN` for control
actions. Treat it as a secret; never send it through issues, PRs,
screenshots or ChatGPT. The UI currently stores it in browser
`sessionStorage` for the tab session. Browser extensions or
malicious scripts on your machine may still compromise it.

Stop the SSH tunnel with Ctrl+C. By default the script uses
`BatchMode=yes`, strict host-key verification, no remote shell,
SSH keepalives, and forwards **only** laptop loopback to the VPS
loopback bridge. It will fail rather than prompt for a password.

## Public-network firewall

- Allow inbound SSH only from the operator's trusted address range
  when possible. Harden SSH and use public-key authentication.
- Deny public inbound TCP 8081 and 18081 in both the cloud firewall
  and host firewall. Neither should be published in Compose.
- TCP 8080 is a separate game-client listener. Keep it host-local
  for staging; explicitly publish it only when clients need access
  and abuse protections are ready.
- Never expose `/var/run/docker.sock`, the Docker daemon API or
  raw management HTTP to the internet.
- SSH encryption protects the tunnel over the network. The local
  browser URL uses HTTP on loopback; that is intentional.

## Smoke tests and rollback

CI checks a fully started Forge-with-bridge deployment, performs a
Forge-only Docker restart and validates automatic bridge recovery, verifies
host-loopback-only port mappings, confirms TCP 8081 is unavailable
on the host, checks authentication and Origin rejection, and runs
existing binary PING/PONG and sanitizer suites.

Rollback the optional gateway without changing Forge's binary
protocol:

```bash
docker compose -f compose.yaml -f compose.management-ssh.yaml down
docker compose -f compose.yaml up -d
```

This stops and recreates Forge, disconnecting existing clients.
SSH host fingerprints and deploy secrets are not stored in Git.

## Limitations and next milestone

M11 provides **authenticated private remote management via SSH**.
It is not a public browser-facing deployment. A Vercel dashboard
would need a distinct, audited HTTPS backend with identity-based
authorization before public access. Native systemd may be simpler
than Docker if you do not need container isolation.

M12 is the actual VPS rollout: provision the host, configure SSH
accounts and firewalls, install Docker/Compose, set secrets and
deploy, then confirm off-host reachability and a live dashboard.
Do not commit VPS IPs, access tokens, SSH private keys, or root
passwords to GitHub.
